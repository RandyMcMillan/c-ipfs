#include "ipfs/core/relay.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "libp2p/net/protocol.h"
#include "libp2p/net/connectionstream.h"
#include "libp2p/relay/relay.h"
#include "libp2p/utils/debug.h"
#include "libp2p/utils/linked_list.h"
#include "libp2p/utils/logger.h"
#include "libp2p/conn/multistream.h"
#include "libp2p/conn/yamux.h"
#include "multiaddr/multiaddr.h"
#include "multiaddr/base58.h"
#include "ipfs/core/ipfs_node.h"
#include "ipfs/core/v2_dispatch.h"
#include "ipfs/core/v2_listen.h"
#include "ipfs/transport/swarm_dialer_v2_bridge.h"
#include "ipfs/core/v2_listen.h"
#include "ipfs/transport/swarm_dialer_v2_bridge.h"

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
    if (libp2p_debug_scope_enabled("relay")) {
        fprintf(stderr, "[relay] write body (%zu bytes):", len);
        for (size_t i = 0; i < len; i++)
            fprintf(stderr, " %02x", buf[i]);
        fprintf(stderr, "\n");
        fflush(stderr);
    }
    struct StreamMessage out;
    out.data = (uint8_t *)buf;
    out.data_size = len;
    return stream->write(stream->stream_context, &out) > 0;
}

/* Status responses here use the codec's BARE relay_encode_*_status builders:
 * the dispatch adapter adds the msgio varint framing itself.  The *_frame
 * variants are only for raw streams (the stop connection to the reserver,
 * the c-ipfs test client); using them here would double-frame the message
 * and kubo's protobuf parser would reject it. */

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

struct relay_pump_args {
    struct Libp2pV2Stream *from;
    struct Libp2pV2Stream *to;
    uint8_t *prefix;   /* written to `to` before pumping (drained stash) */
    size_t prefix_len;
    struct Libp2pV2Stream *peer_a;  /* closed when the pump ends (if close_on_end) */
    struct Libp2pV2Stream *peer_b;
    int close_on_end;
};

/* Byte bridge between the two halves of a relayed connection.  Ends when
 * either side reaches EOF or errors.  Exactly one pump of the pair sets
 * close_on_end so the two streams are closed once; its peer pump just
 * exits (closing both would double-free the yamux stream wrappers). */
static void *ipfs_relay_pump_thread(void *arg)
{
    struct relay_pump_args *pa = (struct relay_pump_args *)arg;
    if (pa == NULL)
        return NULL;
    if (pa->prefix != NULL && pa->prefix_len > 0) {
        ssize_t w = pa->to->write(pa->to, pa->prefix, pa->prefix_len);
        (void)w;
        free(pa->prefix);
        pa->prefix = NULL;
    }
    uint8_t buf[16384];
    for (;;) {
        ssize_t n = pa->from->read(pa->from, buf, sizeof(buf));
        if (n <= 0)
            break;
        ssize_t w = pa->to->write(pa->to, buf, (size_t)n);
        if (w != n)
            break;
    }
    if (pa->close_on_end) {
        if (pa->peer_a)
            pa->peer_a->close(pa->peer_a);
        if (pa->peer_b)
            pa->peer_b->close(pa->peer_b);
    }
    /* `pa` is owned by the caller: the inline forward pump runs on the
     * handler's stack. */
    return NULL;
}

/* Read one varint-delimited StopMessage frame from a raw v2 stream. */
static int ipfs_relay_read_stop_frame(struct Libp2pV2Stream *stream,
                                      struct relay_stop_message *out)
{
    uint8_t buf[768];
    size_t got = 0;
    while (got < sizeof(buf)) {
        ssize_t n = stream->read(stream, buf + got, sizeof(buf) - got);
        if (n <= 0)
            return 0;
        got += (size_t)n;
        uint64_t body_len = 0;
        size_t consumed = 0;
        for (size_t i = 0; i < got && i < 10; i++) {
            uint8_t b = buf[i];
            body_len |= (uint64_t)(b & 0x7F) << (7 * i);
            consumed = i + 1;
            if (!(b & 0x80))
                break;
        }
        if (consumed + body_len <= got)
            return relay_decode_stop(buf + consumed, (size_t)body_len, out);
    }
    return 0;
}

static void ipfs_relay_hop_handle_connect(struct IpfsRelay *relay,
                                          struct Stream *stream,
                                          const struct relay_hop_message *msg,
                                          const char *remote_id)
{
    uint8_t buf[256];
    (void)remote_id;

    if (!msg->has_peer || msg->peer.id_len == 0 || msg->peer.id_len >= 96) {
        size_t n = relay_encode_hop_status(RELAY_STATUS_MALFORMED_MESSAGE, NULL, buf, sizeof(buf));
        ipfs_relay_write_body(stream, buf, n);
        return;
    }
    /* msg->peer.id is the raw multihash of the target; the reservation store
     * and the session registry are keyed by the base58 peer-id string, so
     * encode it before looking anything up. */
    char target_id[96];
    {
        unsigned char b58_buf[96];
        unsigned char *b58_ptr = b58_buf;
        size_t b58_len = sizeof(b58_buf);
        if (msg->peer.id_len > 0 &&
            multiaddr_encoding_base58_encode(msg->peer.id, msg->peer.id_len, &b58_ptr, &b58_len) &&
            b58_len < sizeof(target_id)) {
            memcpy(target_id, b58_buf, b58_len);
            target_id[b58_len] = 0;
        } else {
            size_t n = msg->peer.id_len < sizeof(target_id) - 1 ? msg->peer.id_len : sizeof(target_id) - 1;
            memcpy(target_id, msg->peer.id, n);
            target_id[n] = 0;
        }
    }

    uint64_t expire = 0;
    if (!ipfs_relay_reservation_lookup(target_id, &expire) ||
        expire <= ipfs_relay_now_seconds()) {
        size_t n = relay_encode_hop_status(RELAY_STATUS_NO_RESERVATION, NULL, buf, sizeof(buf));
        ipfs_relay_write_body(stream, buf, n);
        libp2p_v2_logger_info("relay", "CONNECT refused: no reservation for %s\n", target_id);
        return;
    }

    struct YamuxSession *session = ipfs_v2_listen_session_find(relay->node, target_id);
    if (session == NULL) {
        size_t n = relay_encode_hop_status(RELAY_STATUS_CONNECTION_FAILED, NULL, buf, sizeof(buf));
        ipfs_relay_write_body(stream, buf, n);
        libp2p_v2_logger_info("relay", "CONNECT refused: %s not connected\n", target_id);
        return;
    }

    /* Open the stop stream to the reserver and negotiate the protocol. */
    struct Libp2pV2Stream *stop = libp2p_yamux_stream_open(session);
    if (stop == NULL) {
        size_t n = relay_encode_hop_status(RELAY_STATUS_CONNECTION_FAILED, NULL, buf, sizeof(buf));
        ipfs_relay_write_body(stream, buf, n);
        return;
    }
    char proto[128];
    if (!libp2p_net_multistream_write_protocol(stop, "/multistream/1.0.0\n") ||
        !libp2p_net_multistream_read_protocol(stop, proto, sizeof(proto)) ||
        strcmp(proto, "/multistream/1.0.0\n") != 0 ||
        !libp2p_net_multistream_write_protocol(stop, "/libp2p/circuit/relay/0.2.0/stop\n") ||
        !libp2p_net_multistream_read_protocol(stop, proto, sizeof(proto)) ||
        strcmp(proto, "/libp2p/circuit/relay/0.2.0/stop\n") != 0) {
        libp2p_v2_logger_error("relay", "stop protocol negotiation failed for %s\n", target_id);
        stop->close(stop);
        size_t n = relay_encode_hop_status(RELAY_STATUS_CONNECTION_FAILED, NULL, buf, sizeof(buf));
        ipfs_relay_write_body(stream, buf, n);
        return;
    }

    /* Relay the CONNECT: src is the dialer (remote_id of this hop stream).
     * The stop stream is raw (no dispatch framing), so use the *_frame
     * variant that prepends the msgio varint. */
    uint8_t frame[256];
    size_t frame_len = 0;
    if (remote_id != NULL)
        frame_len = relay_encode_stop_connect_frame((const uint8_t *)remote_id, strlen(remote_id),
                                                    frame, sizeof(frame));
    else
        frame_len = relay_encode_stop_connect_frame((const uint8_t *)"", 0, frame, sizeof(frame));
    if (frame_len == 0 || stop->write(stop, frame, frame_len) != (ssize_t)frame_len) {
        stop->close(stop);
        size_t n = relay_encode_hop_status(RELAY_STATUS_CONNECTION_FAILED, NULL, buf, sizeof(buf));
        ipfs_relay_write_body(stream, buf, n);
        return;
    }

    struct relay_stop_message stop_resp;
    if (!ipfs_relay_read_stop_frame(stop, &stop_resp) ||
        !stop_resp.has_type || stop_resp.type != RELAY_STOP_STATUS ||
        !stop_resp.has_status || stop_resp.status != RELAY_STATUS_OK) {
        libp2p_v2_logger_info("relay", "reserver %s rejected the stop connection\n", target_id);
        stop->close(stop);
        size_t n = relay_encode_hop_status(RELAY_STATUS_CONNECTION_FAILED, NULL, buf, sizeof(buf));
        ipfs_relay_write_body(stream, buf, n);
        return;
    }

    /* STATUS OK to the dialer (dispatch adapter varint-frames the body). */
    size_t n = relay_encode_hop_status(RELAY_STATUS_OK, NULL, buf, sizeof(buf));
    if (!ipfs_relay_write_body(stream, buf, n)) {
        stop->close(stop);
        return;
    }
    libp2p_v2_logger_info("relay", "CONNECT ok: %s <-> %s, bridging\n",
                          remote_id ? remote_id : "?", target_id);

    /* Switch both halves to raw byte bridging.  Bytes the dialer pipelined
     * after its CONNECT frame are in the dispatch stash — drain them so
     * they reach the reserver ahead of the pump.  The reverse pump runs
     * detached; the forward pump runs INLINE: the dispatch thread closes
     * the wrapped stream as soon as this handler returns, so returning
     * before the pump ends would tear down the relayed connection.  The
     * forward pump owns the close; the reverse pump exits silently. */
    struct Libp2pV2Stream *hop_raw = ipfs_v2_dispatch_get_v2(stream);
    if (hop_raw == NULL) {
        stop->close(stop);
        return;
    }
    uint8_t *stash = NULL;
    size_t stash_len = 0;
    ipfs_v2_dispatch_take_stash(stream, &stash, &stash_len);

    struct relay_pump_args *rev = (struct relay_pump_args *)calloc(1, sizeof(*rev));
    if (rev == NULL) {
        free(stash);
        hop_raw->close(hop_raw);
        stop->close(stop);
        return;
    }
    rev->from = stop;
    rev->to = hop_raw;
    rev->peer_a = NULL;
    rev->peer_b = NULL;
    rev->close_on_end = 0; /* the handler closes after joining; see below */

    pthread_t tid;
    if (pthread_create(&tid, NULL, ipfs_relay_pump_thread, rev) != 0) {
        free(rev);
        free(stash);
        hop_raw->close(hop_raw);
        stop->close(stop);
        return;
    }

    struct relay_pump_args fwd = {
        .from = hop_raw,
        .to = stop,
        .prefix = stash,
        .prefix_len = stash_len,
        .peer_a = NULL,
        .peer_b = NULL,
        .close_on_end = 0,
    };
    ipfs_relay_pump_thread(&fwd); /* runs until the relayed connection ends */

    /* Teardown, ordered to keep every access valid:
     *  1. stop is closed first so the reverse pump's read unblocks and it
     *     exits WITHOUT touching hop_raw afterwards;
     *  2. join the reverse pump — no thread may still write hop_raw;
     *  3. detach hop_raw from the dispatch ctx so dispatch_close (which
     *     the dispatch thread runs when this handler returns) does not
     *     close it a second time;
     *  4. close hop_raw. */
    stop->close(stop);
    pthread_join(tid, NULL);
    ipfs_v2_dispatch_release_v2(stream);
    hop_raw->close(hop_raw);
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
    if (libp2p_debug_scope_enabled("relay")) {
        fprintf(stderr, "[relay] hop msg from %s (%zu bytes):", remote_id ? remote_id : "(null)", body_len);
        for (size_t i = 0; i < body_len; i++)
            fprintf(stderr, " %02x", body[i]);
        fprintf(stderr, "\n");
        fflush(stderr);
    }
    struct relay_hop_message msg;
    int dec_ok = relay_decode_hop(body, body_len, &msg);
    DBG_SCOPE("relay", "hop: decode=%d has_type=%d type=%d has_status=%d\n",
              dec_ok, msg.has_type, (int)msg.type, msg.has_status);
    if (!dec_ok) {
        uint8_t buf[128];
        size_t n = relay_encode_hop_status(RELAY_STATUS_MALFORMED_MESSAGE, NULL, buf, sizeof(buf));
        ipfs_relay_write_body(stream, buf, n);
        return 0;
    }
    /* proto3: an absent type field defaults to 0 (RESERVE).  go's relay
     * server treats a type-less HopMessage as RESERVE, so do the same —
     * this also tolerates a stray empty frame ahead of the real reserve. */
    if (!msg.has_type)
        msg.type = RELAY_HOP_RESERVE;

    switch (msg.type) {
    case RELAY_HOP_RESERVE:
        ipfs_relay_hop_handle_reserve(relay, stream, remote_id);
        break;
    case RELAY_HOP_CONNECT:
        ipfs_relay_hop_handle_connect(relay, stream, &msg, remote_id);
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

/* ------------------------------------------------------------------ */
/* /p2p-circuit listener: a relayed inbound connection (a stop stream   */
/* carrying the dialer's multistream->noise->yamux handshake) is handed */
/* to ipfs_v2_handle_inbound_stream so it becomes a real swarm          */
/* connection, exactly as if it had arrived on the TCP listener.        */
/* ------------------------------------------------------------------ */

/* A v2 stream that first drains a small prefix (bytes the dispatch adapter
 * already read past the stop CONNECT message) and then delegates to the raw
 * relayed stream. */
struct relayed_prefix_ctx {
    struct Libp2pV2Stream *inner;
    uint8_t *prefix;
    size_t prefix_len;
    size_t prefix_pos;
};

static ssize_t relayed_prefix_read(struct Libp2pV2Stream *s, unsigned char *buf, size_t count) {
    struct relayed_prefix_ctx *c = (struct relayed_prefix_ctx *)s->stream_context;
    if (c->prefix_pos < c->prefix_len) {
        size_t avail = c->prefix_len - c->prefix_pos;
        size_t n = count < avail ? count : avail;
        memcpy(buf, c->prefix + c->prefix_pos, n);
        c->prefix_pos += n;
        return (ssize_t)n;
    }
    return c->inner->read(c->inner, buf, count);
}

static ssize_t relayed_prefix_write(struct Libp2pV2Stream *s, const unsigned char *buf, size_t count) {
    struct relayed_prefix_ctx *c = (struct relayed_prefix_ctx *)s->stream_context;
    return c->inner->write(c->inner, buf, count);
}

static void relayed_prefix_close(struct Libp2pV2Stream *s) {
    struct relayed_prefix_ctx *c = (struct relayed_prefix_ctx *)s->stream_context;
    if (c) {
        if (c->inner)
            c->inner->close(c->inner);
        free(c->prefix);
        free(c);
    }
    free(s);
}

static struct Libp2pV2Stream *relayed_prefix_wrap(struct Libp2pV2Stream *inner,
                                                  uint8_t *prefix, size_t prefix_len) {
    struct relayed_prefix_ctx *c = (struct relayed_prefix_ctx *)calloc(1, sizeof(*c));
    struct Libp2pV2Stream *s = (struct Libp2pV2Stream *)calloc(1, sizeof(*s));
    if (c == NULL || s == NULL) {
        free(c);
        free(s);
        return NULL;
    }
    c->inner = inner;
    c->prefix = prefix;
    c->prefix_len = prefix_len;
    c->prefix_pos = 0;
    s->stream_context = c;
    s->read = relayed_prefix_read;
    s->write = relayed_prefix_write;
    s->close = relayed_prefix_close;
    return s;
}

struct relayed_inbound_arg {
    struct Libp2pV2Stream *stream;
    struct IpfsNode *node;
};

static void *ipfs_relay_relayed_inbound_thread(void *arg) {
    struct relayed_inbound_arg *a = (struct relayed_inbound_arg *)arg;
    if (a != NULL) {
        /* Runs the full inbound handshake and hands the yamux session to its
         * own dispatch thread; closes the stream on all paths. */
        ipfs_v2_handle_inbound_stream(a->stream, a->node, NULL, 1);
        free(a);
    }
    return NULL;
}

int ipfs_relay_stop_handle_message(const struct StreamMessage *first,
                                   struct Stream *stream,
                                   void *protocol_context) {
    (void)first;
    struct IpfsNode *node = (struct IpfsNode *)protocol_context;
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
    /* proto3: absent type defaults to 0 (CONNECT), matching go's server. */
    if (msg.type != RELAY_STOP_CONNECT) {
        uint8_t buf[128];
        size_t n = relay_encode_stop_status(RELAY_STATUS_UNEXPECTED_MESSAGE, buf, sizeof(buf));
        ipfs_relay_write_body(stream, buf, n);
        return 0;
    }

    /* Accept the relayed connection: in circuitv2 this stop stream now carries
     * the dialer's libp2p connection (multistream -> noise -> yamux -> ...).
     * Hand it to the v2 inbound handler so it becomes a real swarm connection
     * (the /p2p-circuit listener), instead of the old byte-echo loopback. */
    uint8_t buf[128];
    size_t n = relay_encode_stop_status(RELAY_STATUS_OK, buf, sizeof(buf));
    if (!ipfs_relay_write_body(stream, buf, n))
        return 0;

    struct Libp2pV2Stream *raw = ipfs_v2_dispatch_get_v2(stream);
    if (raw == NULL)
        return 1;
    uint8_t *stash = NULL;
    size_t stash_len = 0;
    ipfs_v2_dispatch_take_stash(stream, &stash, &stash_len);
    /* Detach the raw stream from the dispatch wrapper so the dispatch thread's
     * close (when this handler returns) does not close it out from under the
     * inbound handler we are about to hand it to. */
    ipfs_v2_dispatch_release_v2(stream);

    if (node == NULL) {
        free(stash);
        raw->close(raw);
        return 1;
    }

    struct Libp2pV2Stream *relayed = relayed_prefix_wrap(raw, stash, stash_len);
    if (relayed == NULL) {
        free(stash);
        raw->close(raw);
        return 1;
    }

    struct relayed_inbound_arg *a = (struct relayed_inbound_arg *)calloc(1, sizeof(*a));
    if (a == NULL) {
        relayed->close(relayed);
        return 1;
    }
    a->stream = relayed;
    a->node = node;

    libp2p_v2_logger_info("relay", "stop CONNECT accepted; handing relayed connection to swarm (/p2p-circuit listener)\n");

    pthread_t tid;
    if (pthread_create(&tid, NULL, ipfs_relay_relayed_inbound_thread, a) != 0) {
        free(a);
        relayed->close(relayed);
        return 1;
    }
    pthread_detach(tid);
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

/* ------------------------------------------------------------------ */
/* Relay CLIENT (autorelay): reserve on a relay so this node can be     */
/* dialed through it. The daemon keeps a persistent v2 session to the   */
/* relay (ipfs_v2_dial_cached runs the client accept loop that receives */
/* the relay's inbound stop streams -> the /p2p-circuit listener).      */
/* ------------------------------------------------------------------ */

/* Read one varint-length-delimited HopMessage from a raw v2 stream and decode
 * it. Returns 1 on success. */
static int ipfs_relay_client_read_hop(struct Libp2pV2Stream *stream, struct relay_hop_message *out) {
    uint8_t buf[1024];
    size_t got = 0;
    while (got < sizeof(buf)) {
        ssize_t n = stream->read(stream, buf + got, sizeof(buf) - got);
        if (n <= 0)
            return 0;
        got += (size_t)n;
        /* Try to parse a varint-framed message from what we have. */
        uint64_t body_len = 0;
        size_t consumed = 0;
        for (size_t i = 0; i < got && i < 10; i++) {
            uint8_t b = buf[i];
            body_len |= (uint64_t)(b & 0x7F) << (7 * i);
            consumed = i + 1;
            if (!(b & 0x80))
                break;
        }
        if (body_len > 0 && body_len <= sizeof(buf) && consumed + body_len <= got) {
            if (relay_decode_hop(buf + consumed, (size_t)body_len, out))
                return 1;
        }
    }
    return 0;
}

/* Open a stream on the relay session and negotiate the hop protocol.
 * Retries a few times: the first stream on a fresh session can race the
 * relay's Identify exchange on its accept loop and come back with an empty
 * negotiation (the same transient the autorelay reserve retries around).
 * Returns the negotiated stream, or NULL (streams closed) on failure. */
static struct Libp2pV2Stream *relay_open_hop_stream(struct YamuxSession *session) {
    for (int attempt = 0; attempt < 4; attempt++) {
        if (attempt > 0)
            usleep(300000);
        struct Libp2pV2Stream *hop = libp2p_yamux_stream_open(session);
        if (hop == NULL)
            continue;
        char proto[128];
        proto[0] = 0;
        int ok = libp2p_net_multistream_write_protocol(hop, "/multistream/1.0.0\n") &&
                 libp2p_net_multistream_read_protocol(hop, proto, sizeof(proto)) &&
                 strcmp(proto, "/multistream/1.0.0\n") == 0 &&
                 libp2p_net_multistream_write_protocol(hop, "/libp2p/circuit/relay/0.2.0/hop\n") &&
                 libp2p_net_multistream_read_protocol(hop, proto, sizeof(proto)) &&
                 strcmp(proto, "/libp2p/circuit/relay/0.2.0/hop\n") == 0;
        if (ok)
            return hop;
        DBG_SCOPE("relay", "hop negotiation attempt %d failed (got '%s')\n", attempt + 1, proto);
        hop->close(hop);
    }
    libp2p_v2_logger_error("relay", "hop protocol negotiation failed after retries\n");
    return NULL;
}

/* Circuit-dial a peer through a relay:
 *   /ip4/.../p2p/<relay-id>/p2p-circuit/p2p/<dest-id>
 * Dials (or reuses) the relay session, sends hop CONNECT for the destination,
 * and on STATUS_OK runs the v2 client pipeline over the hop stream — which
 * from that point is the raw relayed transport — so the destination gets a
 * full noise+yamux session exactly as if it had been dialed directly. The
 * session is cached under the destination peer id and the DCUtR auto-trigger
 * fires (this is a relayed connection). Returns 1 on success. */
int ipfs_relay_circuit_dial(struct IpfsNode *node, const char *circuit_multiaddr,
                            struct YamuxSession **out_session) {
    if (out_session != NULL)
        *out_session = NULL;
    if (node == NULL || circuit_multiaddr == NULL)
        return 0;

    const char *marker = strstr(circuit_multiaddr, "/p2p-circuit/p2p/");
    if (marker == NULL) {
        libp2p_v2_logger_error("relay", "circuit dial: %s has no /p2p-circuit/p2p/<peer>\n", circuit_multiaddr);
        return 0;
    }
    const char *dest_id = marker + strlen("/p2p-circuit/p2p/");
    if (dest_id[0] == '\0' || strchr(dest_id, '/') != NULL) {
        libp2p_v2_logger_error("relay", "circuit dial: bad destination in %s\n", circuit_multiaddr);
        return 0;
    }
    size_t relay_len = (size_t)(marker - circuit_multiaddr);
    char *relay_addr = (char *)malloc(relay_len + 1);
    if (relay_addr == NULL)
        return 0;
    memcpy(relay_addr, circuit_multiaddr, relay_len);
    relay_addr[relay_len] = 0;

    char *relay_peer_id = NULL;
    struct MultiAddress *ma = multiaddress_new_from_string(relay_addr);
    if (ma != NULL) {
        relay_peer_id = multiaddress_get_peer_id(ma);
        multiaddress_free(ma);
    }
    if (relay_peer_id == NULL || relay_peer_id[0] == '\0') {
        libp2p_v2_logger_error("relay", "circuit dial: relay addr %s has no /p2p/<peer-id>\n", relay_addr);
        free(relay_addr);
        free(relay_peer_id);
        return 0;
    }

    struct YamuxSession *relay_session = NULL;
    if (ipfs_v2_dial_cached(relay_addr, relay_peer_id,
                            &node->identity->private_key, node, &relay_session) != 0 ||
        relay_session == NULL) {
        libp2p_v2_logger_error("relay", "circuit dial: dial to relay %s failed\n", relay_addr);
        free(relay_addr);
        free(relay_peer_id);
        return 0;
    }

    struct Libp2pV2Stream *hop = relay_open_hop_stream(relay_session);
    if (hop == NULL) {
        libp2p_v2_logger_error("relay", "circuit dial: hop stream open/negotiation failed\n");
        free(relay_addr);
        free(relay_peer_id);
        return 0;
    }

    /* CONNECT carries the destination as a raw multihash. The c-multiaddr
     * base58 decoder requires a caller-allocated buffer. */
    size_t dst_cap = multiaddr_encoding_base58_decode_max_size((const unsigned char *)dest_id);
    unsigned char *dst_bin = (unsigned char *)malloc(dst_cap > 0 ? dst_cap : 1);
    size_t dst_len = dst_cap;
    if (dst_bin == NULL ||
        multiaddr_encoding_base58_decode(dest_id, strlen(dest_id), &dst_bin, &dst_len) == 0 ||
        dst_len == 0) {
        libp2p_v2_logger_error("relay", "circuit dial: cannot decode destination peer id %s\n", dest_id);
        free(relay_addr);
        free(relay_peer_id);
        hop->close(hop);
        return 0;
    }
    uint8_t req[512];
    size_t req_len = relay_encode_hop_connect_frame(dst_bin, dst_len, req, sizeof(req));
    free(dst_bin);
    if (req_len == 0 || hop->write(hop, req, req_len) != (ssize_t)req_len) {
        libp2p_v2_logger_error("relay", "circuit dial: CONNECT write failed\n");
        free(relay_addr);
        free(relay_peer_id);
        hop->close(hop);
        return 0;
    }

    struct relay_hop_message resp;
    if (!ipfs_relay_client_read_hop(hop, &resp) ||
        !resp.has_type || resp.type != RELAY_HOP_STATUS ||
        !resp.has_status || resp.status != RELAY_STATUS_OK) {
        libp2p_v2_logger_error("relay", "circuit dial: CONNECT to %s refused (status=%d)\n",
                               dest_id, resp.has_status ? (int)resp.status : -1);
        free(relay_addr);
        free(relay_peer_id);
        hop->close(hop);
        return 0;
    }
    libp2p_v2_logger_info("relay", "circuit dial: relay accepted CONNECT to %s; handshaking over the circuit\n",
                          dest_id);

    /* The hop stream is now the raw relayed transport: run the full v2 client
     * pipeline over it (noise verifies we reach the real destination).
     * #14: our observed addr for the destination here is the circuit
     * TRANSPORT addr (no /p2p suffix). */
    char circuit_obs[600];
    snprintf(circuit_obs, sizeof(circuit_obs), "%s/p2p-circuit", relay_addr);
    struct YamuxSession *session = NULL;
    int rc = ipfs_v2_session_over_stream(hop, dest_id, &node->identity->private_key,
                                         node, &session, circuit_obs);
    free(relay_addr);
    free(relay_peer_id);
    if (rc != 0 || session == NULL) {
        libp2p_v2_logger_error("relay", "circuit dial: handshake over the circuit to %s failed\n", dest_id);
        return 0;
    }
    libp2p_v2_logger_info("relay", "circuit dial: connected to %s through the relay\n", dest_id);

    /* A relayed connection: try to upgrade it via DCUtR (best effort). */
    ipfs_v2_dcutr_autotrigger_start(session, node, dest_id);

    if (out_session != NULL)
        *out_session = session;
    return 1;
}

/* Reserve on a relay: dial (or reuse) a persistent session, negotiate hop on a
 * new stream, send RESERVE, and read the STATUS response. Logs the relay's
 * circuit addresses on success. Returns 1 on a confirmed reservation. */
int ipfs_relay_client_reserve(struct IpfsNode *node, const char *relay_multiaddr) {
    if (node == NULL || relay_multiaddr == NULL)
        return 0;

    /* Extract the relay peer id from the /p2p/<id> suffix. */
    char *relay_peer_id = NULL;
    struct MultiAddress *ma = multiaddress_new_from_string(relay_multiaddr);
    if (ma != NULL) {
        relay_peer_id = multiaddress_get_peer_id(ma);
        multiaddress_free(ma);
    }
    if (relay_peer_id == NULL || relay_peer_id[0] == '\0') {
        libp2p_v2_logger_error("relay", "autorelay: %s has no /p2p/<peer-id>\n", relay_multiaddr);
        free(relay_peer_id);
        return 0;
    }

    struct YamuxSession *session = NULL;
    if (ipfs_v2_dial_cached(relay_multiaddr, relay_peer_id,
                            &node->identity->private_key, node, &session) != 0 || session == NULL) {
        libp2p_v2_logger_error("relay", "autorelay: dial to relay %s failed\n", relay_multiaddr);
        free(relay_peer_id);
        return 0;
    }
    DBG_SCOPE("relay", "reserve: dial_cached returned session=%p; opening hop stream\n", (void*)session);

    struct Libp2pV2Stream *hop = relay_open_hop_stream(session);
    if (hop == NULL) {
        libp2p_v2_logger_error("relay", "autorelay: hop stream open/negotiation failed\n");
        free(relay_peer_id);
        return 0;
    }
    DBG_SCOPE("relay", "reserve: hop negotiated; sending RESERVE\n");

    uint8_t req[64];
    size_t req_len = relay_encode_hop_reserve_frame(req, sizeof(req));
    if (req_len == 0 || hop->write(hop, req, req_len) != (ssize_t)req_len) {
        libp2p_v2_logger_error("relay", "autorelay: RESERVE write failed\n");
        hop->close(hop);
        free(relay_peer_id);
        return 0;
    }

    struct relay_hop_message resp;
    int reserved = 0;
    if (ipfs_relay_client_read_hop(hop, &resp) &&
        resp.has_type && resp.type == RELAY_HOP_STATUS &&
        resp.has_status && resp.status == RELAY_STATUS_OK) {
        reserved = 1;
        libp2p_v2_logger_info("relay", "autorelay: RESERVED on %s\n", relay_peer_id);
        for (size_t i = 0; i < resp.reservation.addr_count; i++)
            libp2p_v2_logger_info("relay", "autorelay: circuit addr: %.*s\n",
                                  (int)resp.reservation.addr_lens[i], resp.reservation.addrs[i]);
    } else {
        libp2p_v2_logger_error("relay", "autorelay: RESERVE refused by %s (status=%d)\n",
                               relay_peer_id, resp.has_status ? (int)resp.status : -1);
    }

    /* Keep the session (and its accept loop) alive; just close the hop stream. */
    hop->close(hop);
    free(relay_peer_id);
    return reserved;
}

struct autorelay_arg {
    struct IpfsNode *node;
    char *relays; /* owned copy of the IPFS_RELAY_STATIC value (may be NULL) */
};

/* ---- client circuit-addr registry (#13) ----------------------------------
 * After a successful RESERVE the node is dialable at
 * <relay-multiaddr>/p2p-circuit — Identify must advertise it or peers never
 * learn the relayed path (go-libp2p autorelay advertises the same form).
 * Built from the DIALED relay multiaddr (a known-good string) rather than
 * the reservation's addr list (binary multiaddrs on the wire — decoding
 * them buys nothing here). */
#define RELAY_CIRCUIT_MAX 8
static char g_circuit_addrs[RELAY_CIRCUIT_MAX][512];
static int g_circuit_count = 0;
static pthread_mutex_t g_circuit_lock = PTHREAD_MUTEX_INITIALIZER;

static void ipfs_relay_client_note_circuit_addr(const char *relay_multiaddr) {
    char addr[512];
    int n = snprintf(addr, sizeof(addr), "%s/p2p-circuit", relay_multiaddr);
    if (n <= 0 || n >= (int)sizeof(addr))
        return;
    pthread_mutex_lock(&g_circuit_lock);
    int found = 0;
    for (int i = 0; i < g_circuit_count; i++)
        if (strcmp(g_circuit_addrs[i], addr) == 0) { found = 1; break; }
    if (!found && g_circuit_count < RELAY_CIRCUIT_MAX)
        snprintf(g_circuit_addrs[g_circuit_count++], 512, "%s", addr);
    pthread_mutex_unlock(&g_circuit_lock);
}

/* Copy the active circuit addrs into out (each >=512 bytes); returns count. */
int ipfs_relay_client_circuit_addrs(char out[][512], int max) {
    int n = 0;
    pthread_mutex_lock(&g_circuit_lock);
    for (int i = 0; i < g_circuit_count && n < max; i++) {
        snprintf(out[n], 512, "%s", g_circuit_addrs[i]);
        n++;
    }
    pthread_mutex_unlock(&g_circuit_lock);
    return n;
}

/* Reserve on one relay with a few retries (the first reserve can race the fresh
 * session's Identify exchange on the relay's single-threaded accept loop; the
 * dial is cached so retries are cheap). Returns 1 on success. */
static int ipfs_relay_autorelay_reserve_one(struct IpfsNode *node, const char *relay) {
    int ok = 0;
    for (int attempt = 0; attempt < 6 && !ok; attempt++) {
        if (attempt > 0)
            sleep(1);
        libp2p_v2_logger_info("relay", "autorelay: reserving on %s (attempt %d)\n", relay, attempt + 1);
        ok = ipfs_relay_client_reserve(node, relay);
    }
    if (ok)
        ipfs_relay_client_note_circuit_addr(relay);
    else
        libp2p_v2_logger_error("relay", "autorelay: reservation on %s failed after retries\n", relay);
    return ok;
}

/* kubo's relay v2 reservation TTL is 120s; refresh at ~2/3 of that.
 * IPFS_AUTORELAY_REFRESH_SECS / IPFS_AUTORELAY_TICK_SECS override (gates). */
#define AUTORELAY_REFRESH_AFTER_SECONDS 90
#define AUTORELAY_TICK_SECONDS 30

static int autorelay_env_secs(const char *name, int fallback) {
    const char *v = getenv(name);
    if (v != NULL && v[0] != '\0') {
        int n = atoi(v);
        if (n > 0)
            return n;
    }
    return fallback;
}

struct autorelay_relay {
    char *addr;      /* owned */
    time_t last_ok;  /* 0 = never reserved */
};

static void *ipfs_relay_autorelay_thread(void *arg) {
    struct autorelay_arg *a = (struct autorelay_arg *)arg;
    if (a == NULL)
        return NULL;
    /* Give the swarm listener a moment to come up before dialing out. */
    sleep(2);

    /* Collect the relay list: Swarm.RelayClient.StaticRelays config + the
     * IPFS_RELAY_STATIC env var (comma/space separated). */
    struct autorelay_relay relays[RELAY_CIRCUIT_MAX];
    int nrelays = 0;
    if (a->node->repo && a->node->repo->config) {
        for (struct Libp2pLinkedList *cur = a->node->repo->config->relay_static_relays;
             cur != NULL && nrelays < RELAY_CIRCUIT_MAX; cur = cur->next) {
            if (cur->item != NULL) {
                relays[nrelays].addr = strdup((const char *)cur->item);
                relays[nrelays].last_ok = 0;
                nrelays++;
            }
        }
    }
    if (a->relays != NULL) {
        char *save = NULL;
        for (char *tok = strtok_r(a->relays, ", \t\n", &save);
             tok != NULL && nrelays < RELAY_CIRCUIT_MAX;
             tok = strtok_r(NULL, ", \t\n", &save)) {
            relays[nrelays].addr = strdup(tok);
            relays[nrelays].last_ok = 0;
            nrelays++;
        }
    }
    struct IpfsNode *node = a->node;
    free(a->relays);
    free(a);
    if (nrelays == 0)
        return NULL;

    /* Initial reserve pass (with retries), then a refresh loop: reservations
     * EXPIRE on the relay (kubo TTL 120s) — without renewal the circuit addr
     * silently dies and inbound relayed dials stop working (#13). */
    for (int i = 0; i < nrelays; i++) {
        if (ipfs_relay_autorelay_reserve_one(node, relays[i].addr))
            relays[i].last_ok = time(NULL);
    }
    int refresh_after = autorelay_env_secs("IPFS_AUTORELAY_REFRESH_SECS", AUTORELAY_REFRESH_AFTER_SECONDS);
    int tick = autorelay_env_secs("IPFS_AUTORELAY_TICK_SECS", AUTORELAY_TICK_SECONDS);
    for (;;) {
        sleep(tick);
        time_t now = time(NULL);
        for (int i = 0; i < nrelays; i++) {
            if (relays[i].last_ok != 0 && now - relays[i].last_ok < refresh_after)
                continue;
            /* single attempt per tick — a down relay must not stall the loop */
            if (ipfs_relay_client_reserve(node, relays[i].addr)) {
                ipfs_relay_client_note_circuit_addr(relays[i].addr);
                relays[i].last_ok = time(NULL);
                libp2p_v2_logger_info("relay", "autorelay: reservation refreshed on %s\n", relays[i].addr);
            } else {
                libp2p_v2_logger_error("relay", "autorelay: reservation refresh on %s failed; retrying next tick\n",
                                       relays[i].addr);
            }
        }
    }
    return NULL;
}

/* Start the autorelay client. Reserves on Swarm.RelayClient.StaticRelays from
 * the config and/or the IPFS_RELAY_STATIC env var (comma/space separated relay
 * multiaddrs, each ending in /p2p/<relay-peer-id>). No-op if neither is set.
 * Runs in the background. */
int ipfs_relay_autorelay_start(struct IpfsNode *node) {
    if (node == NULL)
        return 0;
    const char *relays = getenv("IPFS_RELAY_STATIC");
    int have_env = (relays != NULL && relays[0] != '\0');
    int have_cfg = (node->repo && node->repo->config &&
                    node->repo->config->relay_static_relays != NULL);
    if (!have_env && !have_cfg)
        return 0;
    struct autorelay_arg *a = (struct autorelay_arg *)calloc(1, sizeof(*a));
    if (a == NULL)
        return 0;
    a->node = node;
    if (have_env) {
        a->relays = strdup(relays);
        if (a->relays == NULL) {
            free(a);
            return 0;
        }
    }
    pthread_t tid;
    if (pthread_create(&tid, NULL, ipfs_relay_autorelay_thread, a) != 0) {
        free(a->relays);
        free(a);
        return 0;
    }
    pthread_detach(tid);
    return 1;
}
