#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "libp2p/conn/session.h"
#include "libp2p/net/protocol.h"
#include "libp2p/net/tcp.h"
#include "libp2p/utils/debug.h"
#include "libp2p/utils/logger.h"
/* v2 logger lives in c-libp2p/v2 under the same relative header name; the
   extern declarations are the established idiom in transport/. */
extern void libp2p_v2_logger_info(const char *subsystem, const char *format, ...);
#include "ipfs/core/ipfs_node.h"
#include "ipfs/core/v2_dispatch.h"
#include "varint.h"

/*
 * Maximum accepted message size on a dispatched stream. Bitswap blocks are
 * far smaller; this is only a sanity bound against a corrupt length prefix.
 */
#define V2_DISPATCH_MAX_MESSAGE (32u * 1024u * 1024u)

struct v2_dispatch_ctx {
    struct Libp2pV2Stream* v2;
    char* protocol_line;            /* negotiated id incl. "\n", owned */
    int raw_mode;                   /* ping-style: payloads are unframed */
    uint8_t* stash;                 /* bytes past the last message, owned */
    size_t stash_len;
    struct Stream* root;            /* fabricated chain root, owned */
    struct ConnectionContext* conn_ctx;
    struct SessionContext* session;
    pthread_mutex_t write_mutex;
    /* pre-free liveness hook (bitswap arrival registry); fired at the top
     * of dispatch_close, before v2/context frees, then cleared */
    ipfs_v2_dispatch_on_close_cb on_close;
    void* on_close_user;
};

static struct v2_dispatch_ctx* dispatch_ctx(void* stream_context) {
    return (struct v2_dispatch_ctx*)stream_context;
}

/**
 * Try to interpret buf as a varint-length-prefixed message.
 * Returns 1 if the prefix parses plausibly (want/prefix filled), 0 otherwise.
 */
static int try_parse_prefix(const uint8_t* buf, size_t len,
                            unsigned long long* want, size_t* prefix_len) {
    if (len == 0)
        return 0;
    if (buf[0] < 0x80) {
        *want = buf[0];
        *prefix_len = 1;
        return 1;
    }
    size_t consumed = 0;
    unsigned long long v = varint_decode(buf, (int)(len < 9 ? len : 9), &consumed);
    if (consumed == 0 || v > V2_DISPATCH_MAX_MESSAGE)
        return 0;
    *want = v;
    *prefix_len = consumed;
    return 1;
}

static int dispatch_read(void* stream_context, struct StreamMessage** out, int timeout_secs) {
    (void)timeout_secs; /* v2 streams have no read timeout; kad/bitswap blocking reads are fine */
    struct v2_dispatch_ctx* ctx = dispatch_ctx(stream_context);
    if (ctx == NULL || out == NULL || ctx->v2 == NULL || ctx->v2->read == NULL)
        return 0;
    *out = NULL;

    if (ctx->raw_mode) {
        /* Raw protocols (ping): payloads are unframed; deliver one wire
         * chunk as-is. */
        if (ctx->stash != NULL) {
            struct StreamMessage* msg = libp2p_stream_message_new();
            if (msg == NULL)
                return 0;
            msg->data = ctx->stash;
            msg->data_size = ctx->stash_len;
            ctx->stash = NULL;
            ctx->stash_len = 0;
            *out = msg;
            return 1;
        }
        uint8_t* buf = (uint8_t*)malloc(65536);
        if (buf == NULL)
            return 0;
        ssize_t n = ctx->v2->read(ctx->v2, buf, 65536);
        if (n <= 0) {
            free(buf);
            return 0;
        }
        struct StreamMessage* msg = libp2p_stream_message_new();
        if (msg == NULL) {
            free(buf);
            return 0;
        }
        msg->data = buf;
        msg->data_size = (size_t)n;
        DBG_SCOPE("v2_dispatch", "read: raw chunk (%zu bytes)\n", msg->data_size);
        *out = msg;
        return 1;
    }

    size_t cap = 65536;
    size_t len = 0;
    uint8_t* buf = (uint8_t*)malloc(cap);
    if (buf == NULL)
        return 0;

    if (ctx->stash != NULL) {
        if (ctx->stash_len > cap) {
            cap = ctx->stash_len;
            uint8_t* nb = (uint8_t*)realloc(buf, cap);
            if (nb == NULL) { free(buf); return 0; }
            buf = nb;
        }
        memcpy(buf, ctx->stash, ctx->stash_len);
        len = ctx->stash_len;
        free(ctx->stash);
        ctx->stash = NULL;
        ctx->stash_len = 0;
    }

    for (;;) {
        unsigned long long want = 0;
        size_t prefix_len = 0;
        if (len > 0 && try_parse_prefix(buf, len, &want, &prefix_len)) {
            if (want > V2_DISPATCH_MAX_MESSAGE)
                break; /* implausible; fall back to raw delivery below */
            if (len - prefix_len == want) {
                struct StreamMessage* msg = libp2p_stream_message_new();
                if (msg == NULL) { free(buf); return 0; }
                msg->data = (uint8_t*)malloc((size_t)want + 1);
                if (msg->data == NULL) { free(msg); free(buf); return 0; }
                memcpy(msg->data, buf + prefix_len, (size_t)want);
                msg->data[(size_t)want] = 0;
                msg->data_size = (size_t)want;
                free(buf);
                DBG_SCOPE("v2_dispatch", "read: varint-framed message (%llu bytes)\n", want);
                *out = msg;
                return 1;
            }
            if (len - prefix_len > want) {
                struct StreamMessage* msg = libp2p_stream_message_new();
                if (msg == NULL) { free(buf); return 0; }
                msg->data = (uint8_t*)malloc((size_t)want + 1);
                if (msg->data == NULL) { free(msg); free(buf); return 0; }
                memcpy(msg->data, buf + prefix_len, (size_t)want);
                msg->data[(size_t)want] = 0;
                msg->data_size = (size_t)want;
                size_t rest = len - prefix_len - (size_t)want;
                ctx->stash = (uint8_t*)malloc(rest + 1);
                if (ctx->stash != NULL) {
                    memcpy(ctx->stash, buf + prefix_len + (size_t)want, rest);
                    ctx->stash[rest] = 0;
                    ctx->stash_len = rest;
                }
                free(buf);
                DBG_SCOPE("v2_dispatch", "read: varint-framed message (%llu bytes), %zu stashed\n",
                          want, rest);
                *out = msg;
                return 1;
            }
            /* len - prefix_len < want: need more bytes */
        }

        if (len >= V2_DISPATCH_MAX_MESSAGE) {
            libp2p_logger_error("v2_dispatch", "read: message exceeds sanity bound\n");
            free(buf);
            return 0;
        }
        if (cap - len < 4096) {
            cap *= 2;
            uint8_t* nb = (uint8_t*)realloc(buf, cap);
            if (nb == NULL) { free(buf); return 0; }
            buf = nb;
        }
        ssize_t n = ctx->v2->read(ctx->v2, buf + len, cap - len);
        if (n <= 0)
            break;
        if (libp2p_debug_scope_enabled("v2_dispatch")) {
            fprintf(stderr, "[v2_dispatch] raw read (%zd bytes):", n);
            for (ssize_t i = 0; i < n; i++)
                fprintf(stderr, " %02x", buf[len + i]);
            fprintf(stderr, "\n");
            fflush(stderr);
        }
        len += (size_t)n;
    }

    if (len == 0) {
        free(buf);
        return 0;
    }
    /* Legacy fallback: deliver the raw chunk (unframed legacy c-ipfs peer). */
    struct StreamMessage* msg = libp2p_stream_message_new();
    if (msg == NULL) { free(buf); return 0; }
    msg->data = buf;
    msg->data_size = len;
    DBG_SCOPE("v2_dispatch", "read: raw unframed chunk (%zu bytes)\n", len);
    *out = msg;
    return 1;
}

static int dispatch_write(void* stream_context, struct StreamMessage* msg) {
    struct v2_dispatch_ctx* ctx = dispatch_ctx(stream_context);
    if (ctx == NULL || msg == NULL || ctx->v2 == NULL || ctx->v2->write == NULL)
        return 0;

    /* The v2 multistream negotiation already acked the protocol; drop the
     * duplicate ack some handlers (bitswap) write after seeing the proposal. */
    if (ctx->protocol_line != NULL && msg->data != NULL &&
        msg->data_size == strlen(ctx->protocol_line) &&
        memcmp(msg->data, ctx->protocol_line, msg->data_size) == 0) {
        DBG_SCOPE("v2_dispatch", "write: swallowing duplicate negotiation ack\n");
        return 1;
    }

    uint8_t prefix[12];
    size_t prefix_len = 0;

    if (ctx->raw_mode) {
        pthread_mutex_lock(&ctx->write_mutex);
        /* Write-all: the underlying yamux stream caps a single write at
         * 65535 bytes, and Noise caps each record below that — a single-call
         * write silently truncated messages larger than the cap
         * (2026-12-08: cross-node cat answers corrupted mid-frame). */
        size_t raw_off = 0;
        while (raw_off < msg->data_size) {
            ssize_t n = ctx->v2->write(ctx->v2, msg->data + raw_off, msg->data_size - raw_off);
            if (n <= 0) {
                pthread_mutex_unlock(&ctx->write_mutex);
                libp2p_logger_error("v2_dispatch", "write: raw write failed at %zu/%zu\n",
                                    raw_off, msg->data_size);
                return 0;
            }
            raw_off += (size_t)n;
        }
        pthread_mutex_unlock(&ctx->write_mutex);
        DBG_SCOPE("v2_dispatch", "write: raw chunk (%zu bytes)\n", msg->data_size);
        return 1;
    }

    varint_encode((unsigned long long)msg->data_size, prefix, sizeof(prefix), &prefix_len);

    /* Write-all both frames — same cap rationale as raw_mode above. */
    pthread_mutex_lock(&ctx->write_mutex);
    size_t prefix_off = 0;
    while (prefix_off < prefix_len) {
        ssize_t n = ctx->v2->write(ctx->v2, prefix + prefix_off, prefix_len - prefix_off);
        if (n <= 0)
            break;
        prefix_off += (size_t)n;
    }
    size_t body_off = 0;
    while (prefix_off == prefix_len && body_off < msg->data_size) {
        ssize_t n = ctx->v2->write(ctx->v2, msg->data + body_off, msg->data_size - body_off);
        if (n <= 0)
            break;
        body_off += (size_t)n;
    }
    pthread_mutex_unlock(&ctx->write_mutex);

    if (prefix_off != prefix_len || body_off != msg->data_size) {
        libp2p_logger_error("v2_dispatch", "write: short write (%zu/%zu, %zu/%zu)\n",
                            prefix_off, prefix_len, body_off, msg->data_size);
        return 0;
    }
    DBG_SCOPE("v2_dispatch", "write: varint-framed message (%zu bytes)\n", msg->data_size);
    return 1;
}

static int dispatch_close(struct Stream* stream);

int ipfs_v2_dispatch_set_on_close(struct Stream* stream, ipfs_v2_dispatch_on_close_cb cb, void* user) {
    if (stream == NULL || stream->close != dispatch_close)
        return 0; /* not a dispatch stream — hook not applicable */
    struct v2_dispatch_ctx* ctx = dispatch_ctx(stream->stream_context);
    if (ctx == NULL)
        return 0;
    ctx->on_close = cb;
    ctx->on_close_user = user;
    return 1;
}

static int dispatch_close(struct Stream* stream) {
    if (stream == NULL)
        return 0;
    struct v2_dispatch_ctx* ctx = dispatch_ctx(stream->stream_context);
    if (ctx != NULL) {
        /* liveness hook FIRST: retainers (bitswap arrival registry)
         * invalidate their pointer while the stream is still fully valid */
        if (ctx->on_close != NULL) {
            ipfs_v2_dispatch_on_close_cb cb = ctx->on_close;
            ctx->on_close = NULL;
            cb(stream, ctx->on_close_user);
        }
        if (ctx->v2 != NULL && ctx->v2->close != NULL)
            ctx->v2->close(ctx->v2);
        free(ctx->stash);
        free(ctx->protocol_line);
        if (ctx->session != NULL) {
            pthread_mutex_destroy(&ctx->session->stream_mutex);
            free(ctx->session->remote_peer_id);
        }
        free(ctx->session);
        free(ctx->conn_ctx);
        free(ctx->root);
        pthread_mutex_destroy(&ctx->write_mutex);
        free(ctx);
    }
    if (stream->socket_mutex != NULL) {
        pthread_mutex_destroy(stream->socket_mutex);
        free(stream->socket_mutex);
    }
    free(stream);
    return 1;
}

struct Stream* ipfs_v2_dispatch_wrap(struct Libp2pV2Stream* v2,
                                     const char* protocol_line,
                                     const struct Libp2pPeer* remote_peer) {
    if (v2 == NULL || protocol_line == NULL)
        return NULL;

    struct v2_dispatch_ctx* ctx = (struct v2_dispatch_ctx*)calloc(1, sizeof(*ctx));
    if (ctx == NULL)
        return NULL;
    pthread_mutex_init(&ctx->write_mutex, NULL);
    ctx->v2 = v2;
    ctx->protocol_line = strdup(protocol_line);
    if (ctx->protocol_line == NULL)
        goto fail;
    /* go-libp2p's ping protocol exchanges RAW 32-byte payloads (no msgio
     * framing) on the negotiated stream; kad/bitswap are msgio-framed. */
    ctx->raw_mode = strcmp(protocol_line, "/ipfs/ping/1.0.0\n") == 0;

    /* Fabricated root chain so libp2p_net_connection_get_session_context()
     * (used by the bitswap handler) resolves to a session with a peer id. */
    ctx->session = (struct SessionContext*)calloc(1, sizeof(struct SessionContext));
    ctx->conn_ctx = (struct ConnectionContext*)calloc(1, sizeof(struct ConnectionContext));
    ctx->root = (struct Stream*)calloc(1, sizeof(struct Stream));
    if (ctx->session == NULL || ctx->conn_ctx == NULL || ctx->root == NULL)
        goto fail;
    pthread_mutex_init(&ctx->session->stream_mutex, NULL);
    ctx->conn_ctx->socket_descriptor = -1;
    ctx->conn_ctx->session_context = ctx->session;
    ctx->root->stream_context = ctx->conn_ctx;
    if (remote_peer != NULL && remote_peer->id != NULL && remote_peer->id_size > 0) {
        /* Defensive: the id must be printable ASCII of plausible length;
         * garbage here means the caller handed us a stale pointer. */
        size_t plaus = remote_peer->id_size;
        if (plaus > 128)
            plaus = 128;
        int printable = 1;
        for (size_t i = 0; i < plaus; i++) {
            unsigned char c = (unsigned char)remote_peer->id[i];
            if (c < 0x21 || c > 0x7e) { printable = 0; break; }
        }
        if (printable && remote_peer->id_size <= 128) {
            ctx->session->remote_peer_id = (char*)malloc(remote_peer->id_size + 1);
            if (ctx->session->remote_peer_id == NULL)
                goto fail;
            memcpy(ctx->session->remote_peer_id, remote_peer->id, remote_peer->id_size);
            ctx->session->remote_peer_id[remote_peer->id_size] = 0;
            libp2p_v2_logger_info("v2-dispatch", "wrap: remote_peer_id=%s (id_size=%zu)\n",
                                  ctx->session->remote_peer_id, remote_peer->id_size);
        } else {
            libp2p_logger_error("v2_dispatch",
                                "wrap: rejecting implausible remote peer id (size=%zu first=%02x)\n",
                                remote_peer->id_size,
                                (unsigned char)remote_peer->id[0]);
        }
    }

    struct Stream* out = (struct Stream*)calloc(1, sizeof(struct Stream));
    if (out == NULL)
        goto fail;
    out->stream_context = ctx;
    out->parent_stream = ctx->root;
    out->stream_type = STREAM_TYPE_RAW;
    out->read = dispatch_read;
    out->write = dispatch_write;
    out->close = dispatch_close;
    out->socket_mutex = (pthread_mutex_t*)malloc(sizeof(pthread_mutex_t));
    if (out->socket_mutex == NULL) {
        free(out);
        goto fail;
    }
    pthread_mutex_init(out->socket_mutex, NULL);
    return out;

fail:
    free(ctx->protocol_line);
    if (ctx->session != NULL) {
        pthread_mutex_destroy(&ctx->session->stream_mutex);
        free(ctx->session->remote_peer_id);
    }
    free(ctx->session);
    free(ctx->conn_ctx);
    free(ctx->root);
    pthread_mutex_destroy(&ctx->write_mutex);
    free(ctx);
    return NULL;
}

struct Libp2pV2Stream* ipfs_v2_dispatch_get_v2(struct Stream* wrapped) {
    if (wrapped == NULL || wrapped->read != dispatch_read || wrapped->stream_context == NULL)
        return NULL;
    struct v2_dispatch_ctx* ctx = dispatch_ctx(wrapped->stream_context);
    return ctx != NULL ? ctx->v2 : NULL;
}

int ipfs_v2_dispatch_take_stash(struct Stream* wrapped, uint8_t** out_buf, size_t* out_len) {
    if (wrapped == NULL || wrapped->read != dispatch_read || wrapped->stream_context == NULL)
        return 0;
    struct v2_dispatch_ctx* ctx = dispatch_ctx(wrapped->stream_context);
    if (ctx == NULL)
        return 0;
    if (out_buf)
        *out_buf = NULL;
    if (out_len)
        *out_len = 0;
    if (ctx->stash == NULL || ctx->stash_len == 0)
        return 1; /* nothing stashed — success with empty result */
    if (out_buf == NULL || out_len == NULL)
        return 0;
    *out_buf = ctx->stash;
    *out_len = ctx->stash_len;
    ctx->stash = NULL;
    ctx->stash_len = 0;
    return 1;
}

void ipfs_v2_dispatch_release_v2(struct Stream* wrapped) {
    if (wrapped == NULL || wrapped->read != dispatch_read || wrapped->stream_context == NULL)
        return;
    struct v2_dispatch_ctx* ctx = dispatch_ctx(wrapped->stream_context);
    if (ctx == NULL)
        return;
    /* Ownership of the underlying v2 stream moved to the caller (relay
     * bridging closed it already); dispatch_close must not close it again. */
    ctx->v2 = NULL;
}

struct dispatch_thread_args {
    const struct Libp2pProtocolHandler* handler;
    struct Stream* wrapped;
    struct StreamMessage first;
};

static void* dispatch_thread(void* arg) {
    struct dispatch_thread_args* dta = (struct dispatch_thread_args*)arg;
    if (dta == NULL)
        return NULL;
    const struct Libp2pProtocolHandler* handler = dta->handler;
    struct Stream* wrapped = dta->wrapped;
    struct StreamMessage first = dta->first;
    free(dta);

    libp2p_v2_logger_info("v2-dispatch", "handler %p invoked for protocol stream\n",
                          (const void*)handler);
    handler->HandleMessage(&first, wrapped, handler->context);
    free(first.data);
    wrapped->close(wrapped);
    libp2p_v2_logger_info("v2-dispatch", "protocol stream handler done\n");
    return NULL;
}

int ipfs_v2_dispatch_stream(struct Libp2pV2Stream* v2,
                            const char* protocol,
                            struct IpfsNode* node,
                            const struct Libp2pPeer* remote_peer) {
    if (v2 == NULL || protocol == NULL || node == NULL)
        return 0;

    char* line = (char*)malloc(strlen(protocol) + 2);
    if (line == NULL) {
        v2->close(v2);
        return 0;
    }
    strcpy(line, protocol);
    strcat(line, "\n");

    const struct Libp2pProtocolHandler* handler =
        libp2p_protocol_get_handler(node->protocol_handlers, line);
    if (handler == NULL || handler->HandleMessage == NULL) {
        libp2p_v2_logger_info("v2-dispatch", "no handler for %s; closing stream\n", line);
        free(line);
        v2->close(v2);
        return 0;
    }

    struct Stream* wrapped = ipfs_v2_dispatch_wrap(v2, line, remote_peer);
    if (wrapped == NULL) {
        libp2p_logger_error("v2_dispatch", "wrap failed for %s\n", line);
        free(line);
        v2->close(v2);
        return 0;
    }

    struct dispatch_thread_args* dta =
        (struct dispatch_thread_args*)calloc(1, sizeof(*dta));
    if (dta == NULL) {
        free(line);
        wrapped->close(wrapped);
        return 0;
    }
    dta->handler = handler;
    dta->wrapped = wrapped;
    dta->first.data_size = strlen(line);
    dta->first.data = (uint8_t*)malloc(dta->first.data_size + 1);
    if (dta->first.data == NULL) {
        free(dta);
        free(line);
        wrapped->close(wrapped);
        return 0;
    }
    memcpy(dta->first.data, line, dta->first.data_size);
    dta->first.data[dta->first.data_size] = 0;
    free(line);

    pthread_t tid;
    if (pthread_create(&tid, NULL, dispatch_thread, dta) != 0) {
        free(dta->first.data);
        free(dta);
        wrapped->close(wrapped);
        return 0;
    }
    pthread_detach(tid);
    return 1;
}
