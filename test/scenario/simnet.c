/* #52: see simnet.h */
#include <stdlib.h>
#include <string.h>
#include <libp2p/net/tcp.h> /* struct Libp2pV2Stream */
#include "simnet.h"

/* per-endpoint read buffer: frames pop from the inbound direction */
struct simnet_ep_ctx {
    struct simnet *net;
    int side;
    unsigned char *rbuf;
    size_t rlen, rpos;
    int closed;
};

static struct simnet_dir *inbound(struct simnet_ep_ctx *c) {
    return c->side == 0 ? &c->net->b2a : &c->net->a2b;
}
static struct simnet_dir *outbound(struct simnet_ep_ctx *c) {
    return c->side == 0 ? &c->net->a2b : &c->net->b2a;
}

static ssize_t sim_read(struct Libp2pV2Stream *st, unsigned char *buf, size_t count) {
    struct simnet_ep_ctx *c = (struct simnet_ep_ctx *)st->stream_context;
    if (c->rpos >= c->rlen) {
        struct simnet_dir *in = inbound(c);
        if (in->count == 0) {
            /* cooperative wire: no data ready. A real blocking read would
             * park; scenarios pump the wire between steps, so signal
             * "try later" with EAGAIN-style 0-length... the v2 readers
             * treat <=0 as EOF, so block-by-yield is modeled by the
             * scenario never reading before pumping. Return -2 as a
             * distinct would-block the scenario code checks. */
            return -2;
        }
        struct simnet_frame *f = &in->frames[in->head];
        c->rbuf = f->data;
        c->rlen = f->len;
        c->rpos = 0;
        in->head = (in->head + 1) % SIMNET_MAX_FRAMES;
        in->count--;
    }
    size_t avail = c->rlen - c->rpos;
    size_t n = count < avail ? count : avail;
    memcpy(buf, c->rbuf + c->rpos, n);
    c->rpos += n;
    if (c->rpos >= c->rlen) {
        free(c->rbuf);
        c->rbuf = NULL;
        c->rlen = c->rpos = 0;
    }
    return (ssize_t)n;
}

static ssize_t sim_write(struct Libp2pV2Stream *st, const unsigned char *buf, size_t count) {
    struct simnet_ep_ctx *c = (struct simnet_ep_ctx *)st->stream_context;
    if (c->closed)
        return -1;
    struct simnet_dir *out = outbound(c);
    if (out->count >= SIMNET_MAX_FRAMES)
        return -1;
    int dup = 0, drop = 0;
    struct scheduler *s = c->net->sched;
    if (c->net->drop_pct && (sched_rand(s) % 100) < (uint64_t)c->net->drop_pct)
        drop = 1;
    if (c->net->duplicate_pct && (sched_rand(s) % 100) < (uint64_t)c->net->duplicate_pct)
        dup = 1;
    if (drop)
        return (ssize_t)count; /* silently dropped on the wire */
    int copies = dup ? 2 : 1;
    for (int k = 0; k < copies; k++) {
        if (out->count >= SIMNET_MAX_FRAMES)
            break;
        struct simnet_frame *f = &out->frames[(out->head + out->count) % SIMNET_MAX_FRAMES];
        f->data = (unsigned char *)malloc(count ? count : 1);
        memcpy(f->data, buf, count);
        f->len = count;
        f->deliver_at_ms = s->now_ms;
        out->count++;
    }
    return (ssize_t)count;
}

static void sim_close(struct Libp2pV2Stream *st) {
    struct simnet_ep_ctx *c = (struct simnet_ep_ctx *)st->stream_context;
    c->closed = 1;
    if (c->side == 0)
        c->net->a_closed = 1;
    else
        c->net->b_closed = 1;
}

void simnet_init(struct simnet *net, struct scheduler *sched) {
    memset(net, 0, sizeof(*net));
    net->sched = sched;
}

static void *simnet_endpoint(struct simnet *net, int side) {
    struct Libp2pV2Stream *st = (struct Libp2pV2Stream *)calloc(1, sizeof(*st));
    struct simnet_ep_ctx *c = (struct simnet_ep_ctx *)calloc(1, sizeof(*c));
    c->net = net;
    c->side = side;
    st->stream_context = c;
    st->read = sim_read;
    st->write = sim_write;
    st->close = sim_close;
    return st;
}

void *simnet_endpoint_a(struct simnet *net) { return simnet_endpoint(net, 0); }
void *simnet_endpoint_b(struct simnet *net) { return simnet_endpoint(net, 1); }

/* deliver everything queued (reorder knob: with the given chance, rotate
 * the oldest frame behind the next one before delivering) */
void simnet_pump(struct simnet *net) {
    struct simnet_dir *dirs[2] = { &net->a2b, &net->b2a };
    for (int d = 0; d < 2; d++) {
        struct simnet_dir *dir = dirs[d];
        if (net->reorder_pct && dir->count >= 2 &&
            (sched_rand(net->sched) % 100) < (uint64_t)net->reorder_pct) {
            /* swap head with the next frame */
            size_t i0 = dir->head;
            size_t i1 = (dir->head + 1) % SIMNET_MAX_FRAMES;
            struct simnet_frame tmp = dir->frames[i0];
            dir->frames[i0] = dir->frames[i1];
            dir->frames[i1] = tmp;
        }
    }
}
