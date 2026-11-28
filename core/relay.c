#include "ipfs/core/relay.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "libp2p/net/protocol.h"
#include "libp2p/net/connectionstream.h"
#include "libp2p/relay/relay.h"
#include "libp2p/utils/linked_list.h"
#include "libp2p/utils/logger.h"
#include "ipfs/core/ipfs_node.h"

/* v2 logger lives in c-libp2p/v2 under the same relative header name; the
 * include path collides with v1, so declare it directly. */
extern void libp2p_v2_logger_info(const char *subsystem, const char *format, ...);
extern void libp2p_v2_logger_error(const char *subsystem, const char *format, ...);

#define RELAY_RESERVATION_TTL_SECONDS (2 * 60 * 60)
#define RELAY_MAX_RESERVATIONS 256
#define RELAY_HOP_PROTOCOL_ID "/libp2p/circuit/relay/0.2.0/hop"
#define RELAY_STOP_PROTOCOL_ID "/libp2p/circuit/relay/0.2.0/stop"

static int ipfs_relay_msg_is_protocol(const struct StreamMessage *msg, const char *proto) {
    if (msg == NULL || msg->data == NULL || msg->data_size == 0)
        return 0;
    size_t id_len = strlen(proto);
    return msg->data_size >= id_len &&
           strncmp((char *)msg->data, proto, id_len) == 0;
}

static int ipfs_relay_hop_can_handle(const struct StreamMessage *msg) {
    return ipfs_relay_msg_is_protocol(msg, RELAY_HOP_PROTOCOL_ID);
}

static int ipfs_relay_stop_can_handle(const struct StreamMessage *msg) {
    return ipfs_relay_msg_is_protocol(msg, RELAY_STOP_PROTOCOL_ID);
}

struct relay_reservation_entry {
    char peer_id[96];
    uint64_t expire;
    struct relay_reservation_entry *next;
};

struct IpfsRelay {
    struct IpfsNode *node;
    pthread_mutex_t lock;
    struct relay_reservation_entry *reservations;
    size_t count;
};

/* The relay store hangs off the node via a static slot; the daemon runs a
 * single node process, and the protocol handler context is the node itself. */
static struct IpfsRelay g_relay = {0};

static struct IpfsRelay* ipfs_relay_get(struct IpfsNode *node) {
    if (g_relay.node == NULL) {
        memset(&g_relay, 0, sizeof(g_relay));
        g_relay.node = node;
        pthread_mutex_init(&g_relay.lock, NULL);
    }
    return &g_relay;
}

static uint64_t ipfs_relay_now_seconds(void) {
    return (uint64_t)time(NULL);
}

static int ipfs_relay_reservation_lookup(const char *peer_id, uint64_t *expire_out) {
    int found = 0;
    pthread_mutex_lock(&g_relay.lock);
    for (struct relay_reservation_entry *e = g_relay.reservations; e; e = e->next) {
        if (strcmp(e->peer_id, peer_id) == 0) {
            if (expire_out)
                *expire_out = e->expire;
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_relay.lock);
    return found;
}

static void ipfs_relay_reservation_store(const char *peer_id, uint64_t expire) {
    pthread_mutex_lock(&g_relay.lock);
    /* refresh existing */
    for (struct relay_reservation_entry *e = g_relay.reservations; e; e = e->next) {
        if (strcmp(e->peer_id, peer_id) == 0) {
            e->expire = expire;
            pthread_mutex_unlock(&g_relay.lock);
            return;
        }
    }
    if (g_relay.count >= RELAY_MAX_RESERVATIONS) {
        pthread_mutex_unlock(&g_relay.lock);
        return;
    }
    struct relay_reservation_entry *e =
        (struct relay_reservation_entry *)calloc(1, sizeof(*e));
    if (e) {
        strncpy(e->peer_id, peer_id, sizeof(e->peer_id) - 1);
        e->expire = expire;
        e->next = g_relay.reservations;
        g_relay.reservations = e;
        g_relay.count++;
    }
    pthread_mutex_unlock(&g_relay.lock);
}

/* Build "<listen-addr>/p2p/<relay-id>/p2p-circuit/p2p/<reserver-id>" for each
 * configured swarm listen address. Only ip4/ip6 transports are usable as
 * relay addresses; loopback is included (hermetic tests) but 127.0.0.1 is
 * what kubo clients will actually dial in production setups. */
static size_t ipfs_relay_build_reservation_addrs(struct IpfsNode *node,
                                                 const char *reserver_id,
                                                 struct relay_reservation *out) {
    const char *relay_id = node->identity->peer ? node->identity->peer->id : NULL;
    if (!relay_id || !reserver_id)
        return 0;
    size_t count = 0;
    struct Libp2pLinkedList *cur = node->repo->config->addresses->swarm_head;
    for (; cur && count < RELAY_MAX_ADDRS; cur = cur->next) {
        const char *ma = (const char *)cur->item;
        if (!ma)
            continue;
        if (strncmp(ma, "/ip4/", 5) != 0 && strncmp(ma, "/ip6/", 5) != 0)
            continue;
        int n = snprintf((char *)out->addrs[count], RELAY_MAX_ADDR_LEN,
                         "%s/p2p/%s/p2p-circuit/p2p/%s",
                         ma, relay_id, reserver_id);
        if (n > 0 && (size_t)n < RELAY_MAX_ADDR_LEN) {
            out->addr_lens[count] = (size_t)n;
            count++;
        }
    }
    out->addr_count = count;
    return count;
}

/* Read one msgio-varint-framed message body (the dispatch adapter strips the
 * varint prefix before handing messages to handlers). */
static int ipfs_relay_read_body(struct Stream *stream, uint8_t *buf, size_t buf_cap, size_t *out_len) {
    struct StreamMessage *msg = NULL;
    if (!stream->read(stream->stream_context, &msg, 5) || msg == NULL)
        return 0;
    size_t n = msg->data_size < buf_cap ? msg->data_size : buf_cap;
    memcpy(buf, msg->data, n);
    *out_len = n;
    libp2p_stream_message_free(msg);
    return 1;
}

static int ipfs_relay_write_body(struct Stream *stream, const uint8_t *buf, size_t len) {
    struct StreamMessage out;
    out.data = (uint8_t *)buf;
    out.data_size = len;
    return stream->write(stream->stream_context, &out) > 0;
}

static void ipfs_relay_hop_handle_reserve(struct IpfsRelay *relay,
                                          struct Stream *stream,
                                          const char *remote_id) {
    uint8_t buf[1024];
    if (!remote_id) {
        size_t n = relay_encode_hop_status(RELAY_STATUS_MALFORMED_MESSAGE, NULL, buf, sizeof(buf));
        ipfs_relay_write_body(stream, buf, n);
        return;
    }
    uint64_t expire = ipfs_relay_now_seconds() + RELAY_RESERVATION_TTL_SECONDS;
    struct relay_reservation res;
    memset(&res, 0, sizeof(res));
    res.expire = expire;
    if (ipfs_relay_build_reservation_addrs(relay->node, remote_id, &res) == 0) {
        libp2p_v2_logger_error("relay", "RESERVE from %s refused: no usable listen addrs\n", remote_id);
        size_t n = relay_encode_hop_status(RELAY_STATUS_RESERVATION_REFUSED, NULL, buf, sizeof(buf));
        ipfs_relay_write_body(stream, buf, n);
        return;
    }
    ipfs_relay_reservation_store(remote_id, expire);
    size_t n = relay_encode_hop_status(RELAY_STATUS_OK, &res, buf, sizeof(buf));
    ipfs_relay_write_body(stream, buf, n);
    libp2p_v2_logger_info("relay", "RESERVE ok for %s, expire=%llu, addrs=%zu\n",
                          remote_id, (unsigned long long)expire, res.addr_count);
}

static void ipfs_relay_hop_handle_connect(struct IpfsRelay *relay,
                                          struct Stream *stream,
                                          const struct relay_hop_message *msg) {
    (void)relay;
    uint8_t buf[256];
    /* Stream bridging between the hop connection and the reserved peer's
     * stop connection is implemented with the CONNECT/stop relay step; until
     * then answer honestly so clients fail fast. */
    (void)msg;
    size_t n = relay_encode_hop_status(RELAY_STATUS_CONNECTION_FAILED, NULL, buf, sizeof(buf));
    ipfs_relay_write_body(stream, buf, n);
    libp2p_v2_logger_info("relay", "CONNECT received but bridging not yet enabled\n");
}

int ipfs_relay_hop_handle_message(const struct StreamMessage *first,
                                  struct Stream *stream,
                                  void *protocol_context) {
    (void)first;
    struct IpfsNode *node = (struct IpfsNode *)protocol_context;
    struct IpfsRelay *relay = ipfs_relay_get(node);
    struct SessionContext *sc = libp2p_net_connection_get_session_context(stream);
    const char *remote_id = sc ? sc->remote_peer_id : NULL;

    uint8_t body[1024];
    size_t body_len = 0;
    if (!ipfs_relay_read_body(stream, body, sizeof(body), &body_len)) {
        libp2p_v2_logger_error("relay", "hop: failed to read HopMessage\n");
        return 0;
    }
    struct relay_hop_message msg;
    if (!relay_decode_hop(body, body_len, &msg) || !msg.has_type) {
        uint8_t buf[128];
        size_t n = relay_encode_hop_status(RELAY_STATUS_MALFORMED_MESSAGE, NULL, buf, sizeof(buf));
        ipfs_relay_write_body(stream, buf, n);
        return 0;
    }

    switch (msg.type) {
    case RELAY_HOP_RESERVE:
        ipfs_relay_hop_handle_reserve(relay, stream, remote_id);
        break;
    case RELAY_HOP_CONNECT:
        ipfs_relay_hop_handle_connect(relay, stream, &msg);
        break;
    default:
        {
            uint8_t buf[128];
            size_t n = relay_encode_hop_status(RELAY_STATUS_UNEXPECTED_MESSAGE, NULL, buf, sizeof(buf));
            ipfs_relay_write_body(stream, buf, n);
        }
        break;
    }
    return 1;
}

int ipfs_relay_stop_handle_message(const struct StreamMessage *first,
                                   struct Stream *stream,
                                   void *protocol_context) {
    (void)first;
    (void)protocol_context;
    /* The stop side of a relayed connection is handled by the CONNECT
     * bridging step; a bare stop handler here responds MALFORMED so
     * misdirected streams fail fast. */
    uint8_t body[1024];
    size_t body_len = 0;
    if (!ipfs_relay_read_body(stream, body, sizeof(body), &body_len)) {
        return 0;
    }
    struct relay_stop_message msg;
    if (!relay_decode_stop(body, body_len, &msg)) {
        uint8_t buf[128];
        size_t n = relay_encode_stop_status(RELAY_STATUS_MALFORMED_MESSAGE, buf, sizeof(buf));
        ipfs_relay_write_body(stream, buf, n);
        return 0;
    }
    if (msg.has_type && msg.type == RELAY_STOP_CONNECT) {
        uint8_t buf[128];
        size_t n = relay_encode_stop_status(RELAY_STATUS_UNEXPECTED_MESSAGE, buf, sizeof(buf));
        ipfs_relay_write_body(stream, buf, n);
        return 0;
    }
    uint8_t buf[128];
    size_t n = relay_encode_stop_status(RELAY_STATUS_UNEXPECTED_MESSAGE, buf, sizeof(buf));
    ipfs_relay_write_body(stream, buf, n);
    return 1;
}

static int ipfs_relay_noop_shutdown(void *context) {
    (void)context;
    return 1;
}

struct Libp2pProtocolHandler* ipfs_relay_build_hop_protocol_handler(struct IpfsNode *node) {
    struct Libp2pProtocolHandler *handler = libp2p_protocol_handler_new();
    if (handler) {
        handler->context = node;
        handler->CanHandle = ipfs_relay_hop_can_handle;
        handler->HandleMessage = ipfs_relay_hop_handle_message;
        handler->Shutdown = ipfs_relay_noop_shutdown;
    }
    return handler;
}

struct Libp2pProtocolHandler* ipfs_relay_build_stop_protocol_handler(struct IpfsNode *node) {
    struct Libp2pProtocolHandler *handler = libp2p_protocol_handler_new();
    if (handler) {
        handler->context = node;
        handler->CanHandle = ipfs_relay_stop_can_handle;
        handler->HandleMessage = ipfs_relay_stop_handle_message;
        handler->Shutdown = ipfs_relay_noop_shutdown;
    }
    return handler;
}

int ipfs_relay_register_handlers(struct IpfsNode *node) {
    if (!node || !node->protocol_handlers)
        return 0;
    libp2p_utils_vector_add(node->protocol_handlers, ipfs_relay_build_hop_protocol_handler(node));
    libp2p_utils_vector_add(node->protocol_handlers, ipfs_relay_build_stop_protocol_handler(node));
    ipfs_relay_get(node);
    libp2p_v2_logger_info("relay", "circuit relay v2 hop/stop handlers registered\n");
    return 1;
}

void ipfs_relay_free(struct IpfsNode *node) {
    (void)node;
    pthread_mutex_lock(&g_relay.lock);
    struct relay_reservation_entry *e = g_relay.reservations;
    while (e) {
        struct relay_reservation_entry *next = e->next;
        free(e);
        e = next;
    }
    g_relay.reservations = NULL;
    g_relay.count = 0;
    pthread_mutex_unlock(&g_relay.lock);
}
