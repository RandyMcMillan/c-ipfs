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

/* Collect the node's configured listen addrs as binary multiaddr byte strings
 * for the CONNECT ObsAddrs. (On a real NAT these would be the NAT-observed
 * public addrs; the configured listen addrs are what a directly-reachable or
 * localhost peer can be dialed at.) */
static size_t dcutr_collect_listen_addrs(struct IpfsNode *node,
                                         uint8_t addrs[][DCUTR_MAX_ADDR_LEN],
                                         size_t *lens, size_t max) {
    size_t count = 0;
    if (node == NULL || node->repo == NULL || node->repo->config == NULL ||
        node->repo->config->addresses == NULL)
        return 0;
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
 * binary multiaddr to a string and dials (reusing the cached v2 session
 * machinery, which runs the accept loop). Returns 1 on the first that connects. */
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
        int rc = ipfs_v2_dial_cached(ma->string, peer_id,
                                     &node->identity->private_key, node, &session);
        multiaddress_free(ma);
        if (rc == 0 && session != NULL) {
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

    /* 3. Send SYNC (its arrival is the trigger for the simultaneous dial). */
    n = dcutr_encode_sync(out, sizeof(out));
    if (n == 0 || !dcutr_write_body(stream, out, n))
        return 0;

    /* 4. Read the initiator's SYNC, then dial simultaneously. */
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
static int dcutr_read_frame(struct Libp2pV2Stream *stream, struct dcutr_message *out) {
    uint8_t buf[8192];
    size_t got = 0;
    while (got < sizeof(buf)) {
        ssize_t r = stream->read(stream, buf + got, sizeof(buf) - got);
        if (r <= 0)
            return 0;
        got += (size_t)r;
        uint64_t body_len = 0;
        size_t consumed = 0;
        for (size_t i = 0; i < got && i < 10; i++) {
            uint8_t b = buf[i];
            body_len |= (uint64_t)(b & 0x7F) << (7 * i);
            consumed = i + 1;
            if (!(b & 0x80))
                break;
        }
        if (body_len > 0 && consumed + body_len <= got)
            return dcutr_decode(buf + consumed, (size_t)body_len, out);
    }
    return 0;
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
    if (n == 0 || stream->write(stream, out, n) != (ssize_t)n)
        return 0;

    /* Read responder's CONNECT (its observed addrs). */
    struct dcutr_message connect;
    if (!dcutr_read_frame(stream, &connect) || !connect.has_type || connect.type != DCUTR_CONNECT) {
        libp2p_v2_logger_error("dcutr", "initiate: expected CONNECT\n");
        return 0;
    }

    /* Read responder's SYNC. */
    struct dcutr_message sync;
    if (!dcutr_read_frame(stream, &sync) || !sync.has_type || sync.type != DCUTR_SYNC) {
        libp2p_v2_logger_error("dcutr", "initiate: expected SYNC\n");
        return 0;
    }

    /* Send our SYNC, then dial simultaneously. */
    n = dcutr_encode_sync_frame(out, sizeof(out));
    if (n == 0 || stream->write(stream, out, n) != (ssize_t)n)
        return 0;

    return dcutr_dial_peer(node, peer_id, &connect);
}
