#include "ipfs/core/dcutr.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "libp2p/net/protocol.h"
#include "libp2p/net/connectionstream.h"
#include "libp2p/relay/dcutr.h"
#include "libp2p/utils/debug.h"
#include "libp2p/utils/linked_list.h"
#include "libp2p/utils/logger.h"
#include "libp2p/conn/multistream.h"
#include "libp2p/conn/yamux.h"
#include "multiaddr/multiaddr.h"
#include "ipfs/core/ipfs_node.h"
#include "ipfs/core/v2_listen.h"
#include "ipfs/transport/swarm_dialer_v2_bridge.h"

extern void libp2p_v2_logger_info(const char *subsystem, const char *format, ...);
extern void libp2p_v2_logger_error(const char *subsystem, const char *format, ...);

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

/* Read one msgio-framed message body from a dispatch-wrapped stream (the
 * dispatch adapter strips the varint prefix). */
static int dcutr_read_body(struct Stream *stream, uint8_t *buf, size_t cap, size_t *out_len) {
    struct StreamMessage *msg = NULL;
    if (!stream->read(stream->stream_context, &msg, 10) || msg == NULL)
        return 0;
    size_t n = msg->data_size < cap ? msg->data_size : cap;
    memcpy(buf, msg->data, n);
    *out_len = n;
    libp2p_stream_message_free(msg);
    return 1;
}

static int dcutr_write_body(struct Stream *stream, const uint8_t *buf, size_t len) {
    struct StreamMessage out;
    out.data = (uint8_t *)buf;
    out.data_size = len;
    return stream->write(stream->stream_context, &out) > 0;
}

/* Observed-address registry: multiaddrs peers report seeing us at (Identify
 * observedAddr, field 4 — on a NAT this is our public ip:port as the relay
 * or any peer sees it). The DCUtR CONNECT payload must carry these, not the
 * configured listen addrs, or the simultaneous dial targets unreachable
 * private addresses. Fed by the /ipfs/id/push handler in v2_listen.c. */
#define DCUTR_MAX_OBSERVED 8
static pthread_mutex_t g_observed_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_observed[DCUTR_MAX_OBSERVED][128];
static size_t g_observed_count = 0;

size_t ipfs_dcutr_observed_count(void) {
    pthread_mutex_lock(&g_observed_lock);
    size_t n = g_observed_count;
    pthread_mutex_unlock(&g_observed_lock);
    return n;
}

size_t ipfs_dcutr_observed_copy(char out[][128], size_t max) {
    if (out == NULL || max == 0) return 0;
    pthread_mutex_lock(&g_observed_lock);
    size_t n = g_observed_count < max ? g_observed_count : max;
    for (size_t i = 0; i < n; i++) strcpy(out[i], g_observed[i]);
    pthread_mutex_unlock(&g_observed_lock);
    return n;
}

void ipfs_dcutr_note_observed_addr(const char *ma_string) {
    if (ma_string == NULL || ma_string[0] != '/' || strlen(ma_string) >= 128)
        return;
    pthread_mutex_lock(&g_observed_lock);
    for (size_t i = 0; i < g_observed_count; i++) {
        if (strcmp(g_observed[i], ma_string) == 0) {
            pthread_mutex_unlock(&g_observed_lock);
            return;
        }
    }
    if (g_observed_count < DCUTR_MAX_OBSERVED) {
        strcpy(g_observed[g_observed_count], ma_string);
        g_observed_count++;
    } else {
        /* Full: replace the oldest so fresh NAT mappings win. */
        memmove(g_observed[0], g_observed[1], sizeof(g_observed[0]) * (DCUTR_MAX_OBSERVED - 1));
        strcpy(g_observed[DCUTR_MAX_OBSERVED - 1], ma_string);
    }
    pthread_mutex_unlock(&g_observed_lock);
    libp2p_v2_logger_info("dcutr", "noted observed addr %s (%zu known)\n", ma_string, g_observed_count);
}

/* Collect our reachable addrs as binary multiaddr byte strings for the
 * CONNECT ObsAddrs: peer-observed public addrs first (what a hole punch can
 * actually dial on a NAT), then the configured listen addrs. */
static size_t dcutr_collect_listen_addrs(struct IpfsNode *node,
                                         uint8_t addrs[][DCUTR_MAX_ADDR_LEN],
                                         size_t *lens, size_t max) {
    size_t count = 0;
    pthread_mutex_lock(&g_observed_lock);
    size_t nobs = g_observed_count;
    char obs[DCUTR_MAX_OBSERVED][128];
    memcpy(obs, g_observed, sizeof(obs));
    pthread_mutex_unlock(&g_observed_lock);
    for (size_t i = 0; i < nobs && count < max; i++) {
        struct MultiAddress *ma = multiaddress_new_from_string(obs[i]);
        if (ma == NULL)
            continue;
        if (ma->bsize > 0 && ma->bsize <= DCUTR_MAX_ADDR_LEN) {
            memcpy(addrs[count], ma->bytes, ma->bsize);
            lens[count] = ma->bsize;
            count++;
        }
        multiaddress_free(ma);
    }
    if (node == NULL || node->repo == NULL || node->repo->config == NULL ||
        node->repo->config->addresses == NULL)
        return count;
    struct Libp2pLinkedList *cur = node->repo->config->addresses->swarm_head;
    for (; cur != NULL && count < max; cur = cur->next) {
        const char *s = (const char *)cur->item;
        if (s == NULL)
            continue;
        struct MultiAddress *ma = multiaddress_new_from_string(s);
        if (ma == NULL)
            continue;
        if (ma->bsize > 0 && ma->bsize <= DCUTR_MAX_ADDR_LEN) {
            memcpy(addrs[count], ma->bytes, ma->bsize);
            lens[count] = ma->bsize;
            count++;
        }
        multiaddress_free(ma);
    }
    return count;
}

/* Best-effort direct dial of the peer's observed addresses. Converts each
 * binary multiaddr to a string and dials with the FRESH-dial path (the
 * cache would hand back the relayed session we're upgrading away from —
 * #24 remnant). On success the new direct session replaces the cached one
 * and any superseded relayed session (dialer cache or inbound listener
 * registry) is shut down. Returns 1 on the first that connects. */
static int dcutr_dial_peer(struct IpfsNode *node, const char *peer_id, const struct dcutr_message *connect) {
    if (node == NULL || connect == NULL || connect->addr_count == 0)
        return 0;
    for (size_t i = 0; i < connect->addr_count; i++) {
        struct MultiAddress *ma = multiaddress_new_from_bytes(connect->addrs[i], (int)connect->addr_lens[i]);
        if (ma == NULL || ma->string == NULL) {
            if (ma) multiaddress_free(ma);
            continue;
        }
        libp2p_v2_logger_info("dcutr", "dialing peer %s at observed addr %s\n",
                              peer_id ? peer_id : "?", ma->string);
        struct YamuxSession *session = NULL;
        int rc = ipfs_v2_dial_fresh(ma->string, peer_id,
                                    &node->identity->private_key, node, &session);
        multiaddress_free(ma);
        if (rc == 0 && session != NULL) {
            /* the inbound half of the relayed connection lives in the
             * listener registry — supersede it too */
            struct YamuxSession *relayed = ipfs_v2_listen_session_take(peer_id);
            if (relayed != NULL && relayed != session) {
                libp2p_v2_logger_info("dcutr",
                    "closing superseded inbound relayed session for %s\n",
                    peer_id ? peer_id : "?");
                libp2p_yamux_session_goaway(relayed, 0);
            }
            libp2p_v2_logger_info("dcutr", "hole punch: direct connection to %s established\n",
                                  peer_id ? peer_id : "?");
            return 1;
        }
    }
    libp2p_v2_logger_error("dcutr", "hole punch: all direct dials to %s failed\n",
                           peer_id ? peer_id : "?");
    return 0;
}

/* ------------------------------------------------------------------ */
/* Responder: /libp2p/dcutr handler                                     */
/* ------------------------------------------------------------------ */

static int ipfs_dcutr_can_handle(const struct StreamMessage *msg) {
    if (msg == NULL || msg->data == NULL || msg->data_size == 0)
        return 0;
    size_t id_len = strlen(DCUTR_PROTOCOL_ID);
    return msg->data_size >= id_len && strncmp((char *)msg->data, DCUTR_PROTOCOL_ID, id_len) == 0;
}

static int ipfs_dcutr_noop_shutdown(void *context) {
    (void)context;
    return 1;
}

int ipfs_dcutr_handle_message(const struct StreamMessage *first, struct Stream *stream, void *protocol_context) {
    (void)first;
    struct IpfsNode *node = (struct IpfsNode *)protocol_context;
    struct SessionContext *sc = libp2p_net_connection_get_session_context(stream);
    const char *peer_id = sc ? sc->remote_peer_id : NULL;

    /* 1. Read the initiator's CONNECT (its observed addrs). */
    uint8_t body[8192];
    size_t body_len = 0;
    if (!dcutr_read_body(stream, body, sizeof(body), &body_len))
        return 0;
    struct dcutr_message connect;
    int dec_ok = dcutr_decode(body, body_len, &connect);
    DBG_SCOPE("dcutr", "responder: read %zu bytes, decode=%d has_type=%d type=%d addrs=%zu\n",
              body_len, dec_ok, connect.has_type, (int)connect.type, connect.addr_count);
    if (!dec_ok || !connect.has_type || connect.type != DCUTR_CONNECT) {
        libp2p_v2_logger_error("dcutr", "expected CONNECT from %s (len=%zu dec=%d type=%d)\n",
                               peer_id ? peer_id : "?", body_len, dec_ok, (int)connect.type);
        return 0;
    }
    libp2p_v2_logger_info("dcutr", "CONNECT from %s with %zu observed addr(s)\n",
                          peer_id ? peer_id : "?", connect.addr_count);

    /* 2. Send our CONNECT (our observed/listen addrs). */
    uint8_t our_addrs[DCUTR_MAX_ADDRS][DCUTR_MAX_ADDR_LEN];
    size_t our_lens[DCUTR_MAX_ADDRS];
    size_t our_count = dcutr_collect_listen_addrs(node, our_addrs, our_lens, DCUTR_MAX_ADDRS);
    const uint8_t *aptrs[DCUTR_MAX_ADDRS];
    for (size_t i = 0; i < our_count; i++)
        aptrs[i] = our_addrs[i];
    uint8_t out[8192];
    size_t n = dcutr_encode_connect(aptrs, our_lens, our_count, out, sizeof(out));
    if (n == 0 || !dcutr_write_body(stream, out, n))
        return 0;

    /* 3. Read the initiator's SYNC (go-libp2p: SYNC is initiator-only; its
     * arrival triggers the simultaneous dial and measures the RTT). */
    if (!dcutr_read_body(stream, body, sizeof(body), &body_len))
        return 0;
    struct dcutr_message sync;
    if (!dcutr_decode(body, body_len, &sync) || !sync.has_type || sync.type != DCUTR_SYNC) {
        libp2p_v2_logger_error("dcutr", "expected SYNC from %s\n", peer_id ? peer_id : "?");
        return 0;
    }

    dcutr_dial_peer(node, peer_id, &connect);
    return 1;
}

struct Libp2pProtocolHandler* ipfs_dcutr_build_protocol_handler(struct IpfsNode *node) {
    struct Libp2pProtocolHandler *handler = libp2p_protocol_handler_new();
    if (handler) {
        handler->context = node;
        handler->CanHandle = ipfs_dcutr_can_handle;
        handler->HandleMessage = ipfs_dcutr_handle_message;
        handler->Shutdown = ipfs_dcutr_noop_shutdown;
    }
    return handler;
}

int ipfs_dcutr_register_handler(struct IpfsNode *node) {
    if (node == NULL || node->protocol_handlers == NULL)
        return 0;
    libp2p_utils_vector_add(node->protocol_handlers, ipfs_dcutr_build_protocol_handler(node));
    libp2p_v2_logger_info("dcutr", "/libp2p/dcutr handler registered\n");
    return 1;
}

/* ------------------------------------------------------------------ */
/* Initiator                                                            */
/* ------------------------------------------------------------------ */

/* Read one varint-framed HolePunch from a raw v2 stream. */
/* Framed reader with a stash: responders (go-libp2p included) write CONNECT
 * and SYNC back-to-back and the transport coalesces them into one read — a
 * read-one-frame-and-drop-the-rest reader deadlocks the handshake (observed
 * against kubo: got CONNECT, waited forever for SYNC, relayed conn died). */
struct dcutr_reader {
    struct Libp2pV2Stream *stream;
    uint8_t buf[8192];
    size_t len;
    size_t pos;
};

static int dcutr_reader_next(struct dcutr_reader *r, struct dcutr_message *out) {
    for (;;) {
        size_t avail = r->len - r->pos;
        if (avail > 0) {
            uint64_t body_len = 0;
            size_t consumed = 0;
            int complete_prefix = 0;
            for (size_t i = 0; i < avail && i < 10; i++) {
                uint8_t b = r->buf[r->pos + i];
                body_len |= (uint64_t)(b & 0x7F) << (7 * i);
                consumed = i + 1;
                if (!(b & 0x80)) {
                    complete_prefix = 1;
                    break;
                }
            }
            if (complete_prefix && consumed + body_len > sizeof(r->buf))
                return 0; /* implausible frame */
            if (complete_prefix && body_len > 0 && consumed + body_len <= avail) {
                int ok = dcutr_decode(r->buf + r->pos + consumed, (size_t)body_len, out);
                r->pos += consumed + (size_t)body_len;
                if (r->pos == r->len) {
                    r->pos = 0;
                    r->len = 0;
                }
                return ok;
            }
            if (r->pos > 0) { /* compact so the read below appends */
                memmove(r->buf, r->buf + r->pos, avail);
                r->len = avail;
                r->pos = 0;
            }
        }
        ssize_t n = r->stream->read(r->stream, r->buf + r->len, sizeof(r->buf) - r->len);
        if (n <= 0)
            return 0;
        r->len += (size_t)n;
    }
}

int ipfs_dcutr_initiate(struct IpfsNode *node, struct Libp2pV2Stream *stream, const char *peer_id) {
    if (node == NULL || stream == NULL)
        return 0;

    /* Negotiate /libp2p/dcutr (the stream is raw; the caller opened it on the
     * relayed connection). */
    char proto[128];
    proto[0] = 0;
    if (!libp2p_net_multistream_write_protocol(stream, "/multistream/1.0.0\n") ||
        !libp2p_net_multistream_read_protocol(stream, proto, sizeof(proto)) ||
        strcmp(proto, "/multistream/1.0.0\n") != 0) {
        libp2p_v2_logger_error("dcutr", "initiate: multistream header negotiation failed (got '%s')\n", proto);
        return 0;
    }
    proto[0] = 0;
    if (!libp2p_net_multistream_write_protocol(stream, DCUTR_PROTOCOL_ID "\n") ||
        !libp2p_net_multistream_read_protocol(stream, proto, sizeof(proto)) ||
        strcmp(proto, DCUTR_PROTOCOL_ID "\n") != 0) {
        libp2p_v2_logger_error("dcutr", "initiate: peer did not accept %s (got '%s')\n", DCUTR_PROTOCOL_ID, proto);
        return 0;
    }

    /* Send CONNECT with our observed/listen addrs. */
    uint8_t our_addrs[DCUTR_MAX_ADDRS][DCUTR_MAX_ADDR_LEN];
    size_t our_lens[DCUTR_MAX_ADDRS];
    size_t our_count = dcutr_collect_listen_addrs(node, our_addrs, our_lens, DCUTR_MAX_ADDRS);
    const uint8_t *aptrs[DCUTR_MAX_ADDRS];
    for (size_t i = 0; i < our_count; i++)
        aptrs[i] = our_addrs[i];
    uint8_t out[8192];
    size_t n = dcutr_encode_connect_frame(aptrs, our_lens, our_count, out, sizeof(out));
    DBG_SCOPE("dcutr", "initiate: sending CONNECT with %zu addr(s) (%zu bytes)\n", our_count, n);
    if (n == 0 || stream->write(stream, out, n) != (ssize_t)n) {
        libp2p_v2_logger_error("dcutr", "initiate: CONNECT write failed (%zu bytes)\n", n);
        return 0;
    }

    /* Read responder's CONNECT (its observed addrs), then its SYNC — both
     * may arrive coalesced in one read; the stashing reader handles that. */
    struct dcutr_reader reader = { .stream = stream, .len = 0, .pos = 0 };
    DBG_SCOPE("dcutr", "initiate: waiting for responder CONNECT\n");
    struct dcutr_message connect;
    if (!dcutr_reader_next(&reader, &connect) || !connect.has_type || connect.type != DCUTR_CONNECT) {
        libp2p_v2_logger_error("dcutr", "initiate: expected CONNECT\n");
        return 0;
    }
    DBG_SCOPE("dcutr", "initiate: got responder CONNECT with %zu addr(s)\n", connect.addr_count);

    /* go-libp2p's responder does NOT send a SYNC — the initiator's SYNC is
     * the only one on the wire (its arrival is the responder's punch trigger
     * and RTT measurement). Send ours and dial simultaneously. */
    n = dcutr_encode_sync_frame(out, sizeof(out));
    DBG_SCOPE("dcutr", "initiate: sending SYNC; dialing\n");
    if (n == 0 || stream->write(stream, out, n) != (ssize_t)n)
        return 0;

    return dcutr_dial_peer(node, peer_id, &connect);
}
