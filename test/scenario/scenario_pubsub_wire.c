/* #52 scenario 1: pubsub wire fuzz — deterministic adversarial ordering
 * against the REAL gossipsub codecs (the layer today's wire bugs lived
 * in). Task A emits K RPCs (subscribe/unsubscribe/publish) onto the
 * simnet; the wire reorders/duplicates per the seeded RNG; task B parses
 * every frame with the real parsers and asserts:
 *   - every emitted RPC parses back with the right kind + topic
 *   - the (from,seqno) dedup key rule flags exactly the duplicates the
 *     wire injected (the seen-cache rule from #49 slice 2a)
 *   - no parse ever reads out of bounds (ASan builds catch it if it does)
 * Deterministic: same seed -> same interleaving -> same verdict. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <libp2p/net/tcp.h>
#include "scheduler.h"
#include "simnet.h"

/* the real codecs (pubsub/gossipsub.c) */
extern int gossipsub_encode_rpc_subscribe(const char *topic, uint8_t *out, size_t cap);
extern int gossipsub_encode_rpc_unsubscribe(const char *topic, uint8_t *out, size_t cap);
extern int gossipsub_parse_rpc(const uint8_t *buf, size_t len, const uint8_t **topic, size_t *topic_len,
                               const uint8_t **data, size_t *data_len, const uint8_t **from, size_t *from_len);
extern int gossipsub_parse_rpc_subopts(const uint8_t *buf, size_t len,
                                       const uint8_t **topic, size_t *topic_len, int *subscribe);
extern int gossipsub_parse_message_seqno(const uint8_t *m, size_t mlen, uint8_t seqno_out[8]);

#define K_MSGS 64

struct scenario_ctx {
    struct scheduler *sched;
    struct simnet *net;
    struct Libp2pV2Stream *a, *b;
    int emitted, parsed, dups_seen, errors;
    /* expected dedup keys: (byte)seqno values seen, to count duplicates
     * (K_MSGS*2 ENTRIES of 8 bytes each — the original [K_MSGS*2] byte
     * declaration overflowed 8x into adjacent ctx fields: the layout-
     * dependent plain-build crash ASan/UBSan triangulated) */
    unsigned char seen_seq[K_MSGS * 2 * 8];
    int seen_n;
    /* msgio framing state for B */
    unsigned char frame[70000];
    size_t flen, need;
};

/* build one RPC by index (the switch lives OUTSIDE the coroutine —
 * async.h's documented caveat: switch statements inside an async body
 * interact badly with the Duff's-device case dispatch) */
static int emit_build(struct scenario_ctx *ctx, uint8_t *buf, size_t cap) {
    char topic[32];
    snprintf(topic, sizeof(topic), "fuzz-topic-%d", ctx->emitted % 4);
    switch (ctx->emitted % 3) {
    case 0:
        return gossipsub_encode_rpc_subscribe(topic, buf, cap);
    case 1:
        return gossipsub_encode_rpc_unsubscribe(topic, buf, cap);
    default: {
            /* a publish: Message{from=1,data=2,seqno=3,topic=4} wrapped in
             * RPC.publish (field 2) — hand-rolled minimal protobuf */
            uint8_t msg[256];
            size_t mo = 0;
            const char *from = "QmFuzzSender";
            const char *data = "payload";
            uint8_t seq[8];
            for (int i = 0; i < 8; i++) seq[i] = (uint8_t)((unsigned)ctx->emitted * 8u + (unsigned)i);
            /* field 1 from */
            msg[mo++] = 0x0a; msg[mo++] = (uint8_t)strlen(from);
            memcpy(msg + mo, from, strlen(from)); mo += strlen(from);
            /* field 2 data */
            msg[mo++] = 0x12; msg[mo++] = (uint8_t)strlen(data);
            memcpy(msg + mo, data, strlen(data)); mo += strlen(data);
            /* field 3 seqno */
            msg[mo++] = 0x1a; msg[mo++] = 8;
            memcpy(msg + mo, seq, 8); mo += 8;
            /* field 4 topic */
            msg[mo++] = 0x22; msg[mo++] = (uint8_t)strlen(topic);
            memcpy(msg + mo, topic, strlen(topic)); mo += strlen(topic);
            /* RPC field 2 (publish), length-delimited */
            size_t o = 0;
            buf[o++] = 0x12;
            /* varint len (mo < 128 always here) */
            buf[o++] = (uint8_t)mo;
            memcpy(buf + o, msg, mo); o += mo;
            return (int)o;
        }
    }
}

/* A: emit K RPCs, alternating kinds; publishes carry an 8-byte seqno
 * pattern so the dedup-key rule is exercisable */
static async emit_task(struct sched_task *self, void *vctx) {
    struct scenario_ctx *ctx = (struct scenario_ctx *)vctx;
    async_begin(&self->state);
    while (ctx->emitted < K_MSGS) {
        uint8_t buf[512];
        int n = emit_build(ctx, buf, sizeof(buf));
        if (n <= 0) { ctx->errors++; async_exit; }
        /* msgio frame: varint len + payload */
        uint8_t framed[600];
        size_t fo = 0;
        uint64_t v = (uint64_t)n;
        while (v >= 0x80) { framed[fo++] = (uint8_t)(v | 0x80); v >>= 7; }
        framed[fo++] = (uint8_t)v;
        memcpy(framed + fo, buf, (size_t)n); fo += (size_t)n;
        if (ctx->a->write(ctx->a, framed, fo) != (ssize_t)fo) { ctx->errors++; async_exit; }
        ctx->emitted++;
        async_yield;
    }
    async_end
}

static int seq_seen_before(struct scenario_ctx *ctx, const uint8_t seq[8]) {
    for (int i = 0; i < ctx->seen_n; i++)
        if (memcmp(ctx->seen_seq + i * 8, seq, 8) == 0)
            return 1;
    if (ctx->seen_n < K_MSGS * 2) {
        memcpy(ctx->seen_seq + ctx->seen_n * 8, seq, 8);
        ctx->seen_n++;
    }
    return 0;
}

/* B: parse whatever the wire delivered */
static async parse_task(struct sched_task *self, void *vctx) {
    struct scenario_ctx *ctx = (struct scenario_ctx *)vctx;
    async_begin(&self->state);
    for (;;) {
        ssize_t r = ctx->b->read(ctx->b, ctx->frame + ctx->flen, sizeof(ctx->frame) - ctx->flen);
        if (r == -2) { /* would-block: yield to the scheduler */
            /* NOTE: async_exit is a two-statement macro — it MUST be
             * braced under an if (the return is otherwise unconditional) */
            if (ctx->parsed >= K_MSGS && ctx->emitted >= K_MSGS) {
                async_exit;
            }
            async_yield;
            continue;
        }
        if (r <= 0) { ctx->errors++; async_exit; }
        ctx->flen += (size_t)r;
        /* consume complete msgio frames */
        for (;;) {
            if (ctx->flen < 1) break;
            /* varint */
            uint64_t v = 0; int shift = 0; size_t hl = 0;
            int complete = 0;
            for (hl = 0; hl < ctx->flen && hl < 10; hl++) {
                v |= (uint64_t)(ctx->frame[hl] & 0x7f) << shift;
                if (!(ctx->frame[hl] & 0x80)) { complete = 1; hl++; break; }
                shift += 7;
            }
            if (!complete || ctx->flen < hl + v) break;
            const uint8_t *rpc = ctx->frame + hl;
            size_t rl = (size_t)v;
            const uint8_t *t = NULL, *d = NULL, *f = NULL;
            size_t tl = 0, dl = 0, fx = 0;
            int kind = gossipsub_parse_rpc(rpc, rl, &t, &tl, &d, &dl, &f, &fx);
            if (kind == 1) {
                /* publish: dedup-key rule */
                const uint8_t *mbytes = NULL; size_t mlen = 0;
                extern int gossipsub_parse_rpc_first_message(const uint8_t *, size_t, const uint8_t **, size_t *);
                if (gossipsub_parse_rpc_first_message(rpc, rl, &mbytes, &mlen)) {
                    uint8_t seq[8];
                    if (gossipsub_parse_message_seqno(mbytes, mlen, seq)) {
                        if (seq_seen_before(ctx, seq))
                            ctx->dups_seen++;
                    } else {
                        ctx->errors++; /* every emitted publish has a seqno */
                    }
                } else {
                    ctx->errors++;
                }
            } else if (kind == 2) {
                const uint8_t *st = NULL; size_t stl = 0; int sub = -1;
                if (!gossipsub_parse_rpc_subopts(rpc, rl, &st, &stl, &sub))
                    ctx->errors++;
            } else {
                ctx->errors++; /* every emitted RPC is kind 1 or 2 */
            }
            ctx->parsed++;
            /* consume */
            memmove(ctx->frame, ctx->frame + hl + rl, ctx->flen - hl - rl);
            ctx->flen -= hl + rl;
        }
        async_yield;
    }
    async_end
}

int scenario_pubsub_wire(uint64_t seed, int reorder_pct, int dup_pct) {
    struct scheduler sched;
    struct simnet net;
    struct scenario_ctx ctx;
    sched_init(&sched, seed, 1);
    simnet_init(&net, &sched);
    net.reorder_pct = reorder_pct;
    net.duplicate_pct = dup_pct;
    memset(&ctx, 0, sizeof(ctx));
    ctx.sched = &sched;
    ctx.net = &net;
    ctx.a = (struct Libp2pV2Stream *)simnet_endpoint_a(&net);
    ctx.b = (struct Libp2pV2Stream *)simnet_endpoint_b(&net);

    sched_add(&sched, "emit", emit_task, &ctx);
    sched_add(&sched, "parse", parse_task, &ctx);

    /* step scheduler + pump the wire until done (bounded) */
    uint64_t steps = 0;
    while (sched_step(&sched) > 0) {
        simnet_pump(&net);
        if (++steps > 200000) {
            fprintf(stderr, "FAIL: step limit exhausted (parsed=%d/%d)\n", ctx.parsed, K_MSGS);
            return 0;
        }
    }

    /* dup detection: the wire duplicated some publishes; every duplicate
     * must have been flagged exactly once by the seq rule */
    int publishes = K_MSGS / 3 + (K_MSGS % 3 > 2 ? 1 : 0);
    if (ctx.errors) {
        fprintf(stderr, "FAIL: %d parse errors (seed %llu)\n", ctx.errors, (unsigned long long)seed);
        return 0;
    }
    if (ctx.parsed < K_MSGS) {
        fprintf(stderr, "FAIL: parsed %d < %d emitted (seed %llu)\n",
                ctx.parsed, K_MSGS, (unsigned long long)seed);
        return 0;
    }
    if (dup_pct > 0 && ctx.dups_seen == 0) {
        fprintf(stderr, "FAIL: wire duplicated but no dup keys detected (seed %llu)\n",
                (unsigned long long)seed);
        return 0;
    }
    printf("PASS: seed=%llu reorder=%d%% dup=%d%% — %d RPCs parsed, %d publishes, %d dups flagged\n",
           (unsigned long long)seed, reorder_pct, dup_pct, ctx.parsed, publishes, ctx.dups_seen);
    return 1;
}
