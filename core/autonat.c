#include "ipfs/core/autonat.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "libp2p/autonat/autonat.h"
#include "libp2p/net/connectionstream.h"
#include "libp2p/net/protocol.h"
#include "libp2p/utils/logger.h"
#include "ipfs/core/ipfs_node.h"
#include "ipfs/transport/swarm_dialer_v2_bridge.h"

/* v2 logger (see core/relay.c for why this is declared by hand). */
extern void libp2p_v2_logger_info(const char *subsystem, const char *format, ...);
extern void libp2p_v2_logger_error(const char *subsystem, const char *format, ...);

#define AUTONAT_PROTOCOL_ID "/libp2p/autonat/1.0.0"
#define AUTONAT_DIAL_TIMEOUT_SEC 10

static int ipfs_autonat_can_handle(const struct StreamMessage *msg)
{
    if (msg == NULL || msg->data == NULL || msg->data_size == 0)
        return 0;
    size_t id_len = strlen(AUTONAT_PROTOCOL_ID);
    return msg->data_size >= id_len &&
           strncmp((char *)msg->data, AUTONAT_PROTOCOL_ID, id_len) == 0;
}

static int ipfs_autonat_noop_shutdown(void *context)
{
    (void)context;
    return 1;
}

/* Read one msgio-varint-framed message body (the dispatch adapter strips
 * the varint prefix). */
static int ipfs_autonat_read_body(struct Stream *stream, uint8_t *buf, size_t cap, size_t *out_len)
{
    struct StreamMessage *msg = NULL;
    if (!stream->read(stream->stream_context, &msg, 5) || msg == NULL)
        return 0;
    size_t n = msg->data_size < cap ? msg->data_size : cap;
    memcpy(buf, msg->data, n);
    *out_len = n;
    libp2p_stream_message_free(msg);
    return 1;
}

static int ipfs_autonat_write_body(struct Stream *stream, const uint8_t *buf, size_t len)
{
    struct StreamMessage out;
    out.data = (uint8_t *)buf;
    out.data_size = len;
    return stream->write(stream->stream_context, &out) > 0;
}

int ipfs_autonat_handle_message(const struct StreamMessage *first,
                                struct Stream *stream,
                                void *protocol_context)
{
    (void)first;
    struct IpfsNode *node = (struct IpfsNode *)protocol_context;
    struct SessionContext *sc = libp2p_net_connection_get_session_context(stream);
    const char *remote_id = sc ? sc->remote_peer_id : NULL;

    uint8_t body[2048];
    size_t body_len = 0;
    uint8_t resp[1024];

    if (!ipfs_autonat_read_body(stream, body, sizeof(body), &body_len)) {
        libp2p_v2_logger_error("autonat", "failed to read DialRequest\n");
        return 0;
    }

    autonat_message_t msg;
    if (!autonat_decode_message(body, body_len, &msg) ||
        !msg.has_type || msg.is_dial_response != 0 || !msg.has_peer) {
        size_t n = autonat_encode_dial_response(AUTONAT_STATUS_E_BAD_REQUEST,
                                                "malformed request", NULL, 0, resp, sizeof(resp));
        ipfs_autonat_write_body(stream, resp, n);
        return 0;
    }

    /* Dial-back only: the requester must be the peer on this stream. */
    if (remote_id == NULL || msg.peer.id_len != strlen(remote_id) ||
        memcmp(msg.peer.id, remote_id, msg.peer.id_len) != 0) {
        size_t n = autonat_encode_dial_response(AUTONAT_STATUS_E_BAD_REQUEST,
                                                "peer id mismatch", NULL, 0, resp, sizeof(resp));
        ipfs_autonat_write_body(stream, resp, n);
        libp2p_v2_logger_info("autonat", "dial-back refused: peer id mismatch\n");
        return 0;
    }

    if (msg.peer.addr_count == 0) {
        size_t n = autonat_encode_dial_response(AUTONAT_STATUS_E_BAD_REQUEST,
                                                "no addresses", NULL, 0, resp, sizeof(resp));
        ipfs_autonat_write_body(stream, resp, n);
        return 0;
    }

    /* Attempt each advertised address until one dials. */
    for (size_t i = 0; i < msg.peer.addr_count; i++) {
        char addr_str[AUTONAT_MAX_ADDR_LEN + 1];
        size_t alen = msg.peer.addr_lens[i] < sizeof(addr_str) - 1
                          ? msg.peer.addr_lens[i] : sizeof(addr_str) - 1;
        memcpy(addr_str, msg.peer.addrs[i], alen);
        addr_str[alen] = 0;

        ipfs_v2_stream_bridge_t *bridge = NULL;
        int dial_rc = ipfs_swarm_connect_v2_bridge(addr_str, NULL,
                                                   &node->identity->private_key, &bridge);
        if (dial_rc == 0 && bridge != NULL) {
            ipfs_v2_stream_free(bridge);
            size_t n = autonat_encode_dial_response(AUTONAT_STATUS_OK, NULL,
                                                    (const uint8_t *)addr_str, alen,
                                                    resp, sizeof(resp));
            ipfs_autonat_write_body(stream, resp, n);
            libp2p_v2_logger_info("autonat", "dial-back OK via %s\n", addr_str);
            return 1;
        }
        libp2p_v2_logger_info("autonat", "dial-back attempt failed: %s\n", addr_str);
    }

    size_t n = autonat_encode_dial_response(AUTONAT_STATUS_E_DIAL_ERROR,
                                            "all dials failed", NULL, 0, resp, sizeof(resp));
    ipfs_autonat_write_body(stream, resp, n);
    libp2p_v2_logger_info("autonat", "dial-back failed for all %zu addrs\n", msg.peer.addr_count);
    return 1;
}

struct Libp2pProtocolHandler* ipfs_autonat_build_protocol_handler(struct IpfsNode *node)
{
    struct Libp2pProtocolHandler *handler = libp2p_protocol_handler_new();
    if (handler) {
        handler->context = node;
        handler->CanHandle = ipfs_autonat_can_handle;
        handler->HandleMessage = ipfs_autonat_handle_message;
        handler->Shutdown = ipfs_autonat_noop_shutdown;
    }
    return handler;
}

int ipfs_autonat_register_handlers(struct IpfsNode *node)
{
    if (!node || !node->protocol_handlers)
        return 0;
    libp2p_utils_vector_add(node->protocol_handlers, ipfs_autonat_build_protocol_handler(node));
    libp2p_v2_logger_info("autonat", "/libp2p/autonat/1.0.0 handler registered\n");
    return 1;
}
