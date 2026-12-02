/* Gossipsub (/meshsub/1.1.0) daemon handler + pub/sub clients.
 *
 * Handler: receives RPCs on inbound meshsub streams (registered like the
 * ping handler) and logs publishes; this is what makes `ipfs pubsub pub`
 * from a peer show up in the daemon log.
 *
 * Clients: ipfs_pubsub_pub / ipfs_pubsub_sub drive the CLI
 * (`ipfs pubsub pub|sub <multiaddr> <topic> ...`) — each dials the peer
 * itself (same shape as core/ping.c's client) and speaks msgio-framed
 * gossipsub RPC. Publishes are SIGNED (kubo runs strict signature policy):
 * SignableMessage{from,data,seqno,topic} RSA-signed, with the libp2p
 * public-key protobuf in the Message key field.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include <pthread.h>
#include <unistd.h>
#include <arpa/inet.h>

#include "ipfs/core/ipfs_node.h"
#include "ipfs/core/v2_listen.h"
#include "ipfs/repo/fsrepo/fs_repo.h"
#include "libp2p/conn/multistream.h"
#include "libp2p/conn/yamux.h"
#include "libp2p/crypto/rsa.h"
#include "libp2p/crypto/key.h"
#include "libp2p/net/protocol.h"
#include "libp2p/net/connectionstream.h"
#include "libp2p/utils/logger.h"
#include "libp2p/utils/debug.h"
#include "multiaddr/base58.h"

extern void libp2p_v2_logger_info(const char *subsystem, const char *format, ...);
extern void libp2p_v2_logger_error(const char *subsystem, const char *format, ...);
extern int libp2p_net_multistream_write_protocol(struct Libp2pV2Stream *stream, const char *protocol);
extern int libp2p_net_multistream_read_protocol(struct Libp2pV2Stream *stream, char *buffer, size_t max_len);
extern int libp2p_v2_net_multistream_connect(struct Libp2pV2Stream *stream);
extern void *ipfs_noise_rsa_callbacks(void);
extern struct YamuxSession *libp2p_yamux_session_new(struct Libp2pV2Stream *stream, int is_server);
extern struct Libp2pV2Stream *libp2p_yamux_stream_open(struct YamuxSession *session);
extern struct Libp2pV2Stream *libp2p_yamux_stream_accept(struct YamuxSession *session);
extern void libp2p_yamux_session_free(struct YamuxSession *session);
extern struct Libp2pV2Stream *libp2p_net_tcp_dial(const char *ip_address, uint16_t port);
extern int ipfs_v2_listen_read_protocol(struct Libp2pV2Stream *stream, char *protocol, size_t max_len);

/* gossipsub.c codec */
int gossipsub_encode_signable(const uint8_t *from, size_t from_len, const uint8_t *data, size_t data_len,
                              const uint8_t seqno[8], const char *topic, uint8_t *out, size_t cap);
int gossipsub_encode_message(const uint8_t *from, size_t from_len, const uint8_t *data, size_t data_len,
                             const uint8_t seqno[8], const char *topic, const uint8_t *sig, size_t sig_len,
                             const uint8_t *key, size_t key_len, uint8_t *out, size_t cap);
int gossipsub_encode_rpc_publish(const uint8_t *msg, size_t msg_len, uint8_t *out, size_t cap);
int gossipsub_verify_message_bytes(const uint8_t *m, size_t mlen);
int gossipsub_parse_rpc_first_message(const uint8_t *buf, size_t len, const uint8_t **msg, size_t *msg_len);
int gossipsub_encode_rpc_subscribe(const char *topic, uint8_t *out, size_t cap);
int gossipsub_parse_rpc(const uint8_t *buf, size_t len, const uint8_t **topic, size_t *topic_len,
                        const uint8_t **data, size_t *data_len, const uint8_t **from, size_t *from_len);

#define MESHSUB_ID "/meshsub/1.1.0"

/* msgio: one varint-framed message */
static int pubsub_write_frame(struct Libp2pV2Stream *s, const uint8_t *msg, size_t len) {
    uint8_t hdr[10];
    size_t h = 0;
    uint64_t v = len;
    while (v >= 0x80) { hdr[h++] = (uint8_t)(v | 0x80); v >>= 7; }
    hdr[h++] = (uint8_t)v;
    return s->write(s, hdr, h) == (ssize_t)h && s->write(s, msg, len) == (ssize_t)len;
}

static int pubsub_read_frame(struct Libp2pV2Stream *s, uint8_t *buf, size_t cap, size_t *out_len) {
    uint64_t v = 0;
    int shift = 0;
    for (;;) {
        uint8_t b;
        if (s->read(s, &b, 1) != 1)
            return 0;
        v |= (uint64_t)(b & 0x7F) << shift;
        if (!(b & 0x80))
            break;
        shift += 7;
        if (shift >= 64)
            return 0;
    }
    if (v == 0 || v > cap)
        return 0;
    size_t got = 0;
    while (got < v) {
        ssize_t r = s->read(s, buf + got, v - got);
        if (r <= 0)
            return 0;
        got += (size_t)r;
    }
    *out_len = (size_t)v;
    return 1;
}

/* ---- daemon-side handler ---- */

int ipfs_pubsub_can_handle(const struct StreamMessage *msg) {
    if (msg == NULL || msg->data == NULL)
        return 0;
    return strstr((char *)msg->data, MESHSUB_ID) != NULL;
}

int ipfs_pubsub_shutdown_handler(void *context) {
    (void)context;
    return 1;
}

int ipfs_pubsub_handle_message(const struct StreamMessage *msg, struct Stream *stream, void *protocol_context) {
    (void)protocol_context;
    if (stream == NULL)
        return -1;
    struct SessionContext *sc = libp2p_net_connection_get_session_context(stream);
    const char *peer = (sc && sc->remote_peer_id) ? sc->remote_peer_id : "?";

    const struct StreamMessage *cur = msg;
    struct StreamMessage *owned = NULL;
    int first = 1;
    for (;;) {
        if (cur != NULL && cur->data != NULL && cur->data_size > 0 && !(first && cur->data[0] == '/')) {
            const uint8_t *topic = NULL, *data = NULL, *from = NULL;
            size_t tl = 0, dl = 0, fl = 0;
            int kind = gossipsub_parse_rpc(cur->data, cur->data_size, &topic, &tl, &data, &dl, &from, &fl);
            if (libp2p_debug_scope_enabled("pubsub")) {
                char hex[97]; size_t hn = cur->data_size > 48 ? 48 : cur->data_size;
                for (size_t i = 0; i < hn; i++) snprintf(hex + 2*i, 3, "%02x", cur->data[i]);
                libp2p_v2_logger_info("pubsub", "frame %zu bytes kind=%d tl=%zu dl=%zu fl=%zu hex=%s\n",
                                      cur->data_size, kind, tl, dl, fl, hex);
            }
            if (kind == 1) {
                /* strict signature policy (#17): drop unverifiable publishes */
                const uint8_t *mbytes = NULL;
                size_t mlen = 0;
                if (!gossipsub_parse_rpc_first_message(cur->data, cur->data_size, &mbytes, &mlen) ||
                    !gossipsub_verify_message_bytes(mbytes, mlen)) {
                    libp2p_v2_logger_info("pubsub", "DROPPED message on %.*s via %s: signature invalid\n",
                                          (int)tl, topic, peer);
                } else {
                    libp2p_v2_logger_info("pubsub", "message on %.*s (%zu bytes) via %s: %.*s\n",
                                          (int)tl, topic, dl, peer, (int)(dl > 120 ? 120 : dl), data);
                }
            }
            else if (kind == 2)
                libp2p_v2_logger_info("pubsub", "subscription update from %s\n", peer);
        }
        first = 0;
        if (owned != NULL) {
            libp2p_stream_message_free(owned);
            owned = NULL;
        }
        cur = NULL;
        if (!stream->read(stream->stream_context, &owned, 5) || owned == NULL)
            break;
        cur = owned;
    }
    if (owned != NULL)
        libp2p_stream_message_free(owned);
    return 1;
}

struct Libp2pProtocolHandler *ipfs_pubsub_build_protocol_handler(void) {
    struct Libp2pProtocolHandler *handler = (struct Libp2pProtocolHandler *)malloc(sizeof(struct Libp2pProtocolHandler));
    if (handler != NULL) {
        handler->context = NULL;
        handler->CanHandle = ipfs_pubsub_can_handle;
        handler->HandleMessage = ipfs_pubsub_handle_message;
        handler->Shutdown = ipfs_pubsub_shutdown_handler;
    }
    return handler;
}

/* ---- clients ---- */

/* Connect + negotiate meshsub; returns the session and the negotiated
 * stream (caller closes both). */
static struct Libp2pV2Stream *pubsub_connect(struct IpfsNode *node, const char *ip, uint16_t port,
                                             struct YamuxSession **out_session) {
    struct Libp2pV2Stream *tcp = libp2p_net_tcp_dial(ip, port);
    if (tcp == NULL)
        return NULL;
    if (!libp2p_v2_net_multistream_connect(tcp) ||
        !libp2p_net_multistream_negotiate_protocol(tcp, "/noise")) {
        tcp->close(tcp);
        return NULL;
    }
    struct Libp2pV2Stream *noise = libp2p_noise_handshake_raw(tcp, &node->identity->private_key, NULL,
                                                              ipfs_noise_rsa_callbacks());
    if (noise == NULL) {
        tcp->close(tcp);
        return NULL;
    }
    if (!libp2p_v2_net_multistream_connect(noise) ||
        !libp2p_net_multistream_negotiate_protocol(noise, "/yamux/1.0.0")) {
        noise->close(noise);
        return NULL;
    }
    struct YamuxSession *session = libp2p_yamux_session_new(noise, 0);
    if (session == NULL) {
        noise->close(noise);
        return NULL;
    }
    struct Libp2pV2Stream *s = libp2p_yamux_stream_open(session);
    if (s == NULL) {
        libp2p_yamux_session_free(session);
        return NULL;
    }
    char proto[128];
    if (!libp2p_net_multistream_write_protocol(s, "/multistream/1.0.0\n") ||
        !libp2p_net_multistream_read_protocol(s, proto, sizeof(proto)) ||
        !libp2p_net_multistream_write_protocol(s, MESHSUB_ID "\n") ||
        !libp2p_net_multistream_read_protocol(s, proto, sizeof(proto)) ||
        strcmp(proto, MESHSUB_ID "\n") != 0) {
        libp2p_v2_logger_error("pubsub", "meshsub negotiation failed (got '%s')\n", proto);
        s->close(s);
        libp2p_yamux_session_free(session);
        return NULL;
    }
    *out_session = session;
    return s;
}

static int pubsub_parse_target(const char *multiaddr, char *ip, size_t ip_cap, uint16_t *port) {
    unsigned int p = 0;
    if (sscanf(multiaddr, "/ip4/%63[^/]/tcp/%u", ip, &p) != 2)
        return 0;
    *port = (uint16_t)p;
    (void)ip_cap;
    return 1;
}

int ipfs_pubsub_pub(struct IpfsNode *node, const char *multiaddr, const char *topic, const char *message) {
    char ip[64];
    uint16_t port;
    if (!pubsub_parse_target(multiaddr, ip, sizeof(ip), &port)) {
        fprintf(stderr, "bad peer multiaddr: %s\n", multiaddr);
        return 0;
    }
    struct YamuxSession *session = NULL;
    struct Libp2pV2Stream *s = pubsub_connect(node, ip, port, &session);
    if (s == NULL)
        return 0;

    /* from = our raw peer id (base58 -> multihash bytes) */
    size_t from_cap = multiaddr_encoding_base58_decode_max_size((const unsigned char *)node->identity->peer->id);
    unsigned char *from = (unsigned char *)malloc(from_cap);
    size_t from_len = from_cap;
    if (from == NULL ||
        !multiaddr_encoding_base58_decode(node->identity->peer->id, strlen(node->identity->peer->id), &from, &from_len)) {
        free(from);
        s->close(s);
        libp2p_yamux_session_free(session);
        return 0;
    }

    /* seqno: 8-byte big-endian, time-seeded */
    uint64_t sq = ((uint64_t)time(NULL) << 16) ^ (uint64_t)rand();
    uint8_t seqno[8];
    for (int i = 0; i < 8; i++)
        seqno[i] = (uint8_t)(sq >> (56 - 8 * i));

    /* SignableMessage -> RSA signature (kubo enforces strict signing) */
    static uint8_t signable[8192];
    int sl = gossipsub_encode_signable(from, from_len, (const uint8_t *)message, strlen(message),
                                       seqno, topic, signable, sizeof(signable));
    unsigned char *sig = NULL;
    size_t sig_len = 0;
    if (sl <= 0 ||
        !libp2p_crypto_rsa_sign(&node->identity->private_key, (const char *)signable, (size_t)sl, &sig, &sig_len)) {
        libp2p_v2_logger_error("pubsub", "signing failed\n");
        free(from);
        s->close(s);
        libp2p_yamux_session_free(session);
        return 0;
    }
    if (getenv("PUBSUB_DUMP")) { /* interop debug: verify the signature out of band */
        FILE *f = fopen("/tmp/pubsub-signable.bin", "wb"); if (f) { fwrite(signable, 1, (size_t)sl, f); fclose(f); }
        f = fopen("/tmp/pubsub-sig.bin", "wb"); if (f) { fwrite(sig, 1, sig_len, f); fclose(f); }
        f = fopen("/tmp/pubsub-pub.der", "wb");
        if (f) { fwrite(node->identity->private_key.public_key_der, 1, node->identity->private_key.public_key_length, f); fclose(f); }
    }

    /* key = libp2p public key protobuf */
    struct PublicKey pubkey;
    memset(&pubkey, 0, sizeof(pubkey));
    pubkey.type = KEYTYPE_RSA;
    pubkey.data = (unsigned char *)node->identity->private_key.public_key_der;
    pubkey.data_size = node->identity->private_key.public_key_length;
    size_t key_cap = libp2p_crypto_public_key_protobuf_encode_size(&pubkey);
    unsigned char *key_pb = (unsigned char *)malloc(key_cap);
    size_t key_len = 0;
    if (key_pb == NULL ||
        !libp2p_crypto_public_key_protobuf_encode(&pubkey, key_pb, key_cap, &key_len)) {
        free(key_pb);
        free(sig);
        free(from);
        s->close(s);
        libp2p_yamux_session_free(session);
        return 0;
    }

    static uint8_t msgbuf[16384], rpcbuf[20480];
    int ml = gossipsub_encode_message(from, from_len, (const uint8_t *)message, strlen(message),
                                      seqno, topic, sig, sig_len, key_pb, key_len, msgbuf, sizeof(msgbuf));
    int rl = ml > 0 ? gossipsub_encode_rpc_publish(msgbuf, (size_t)ml, rpcbuf, sizeof(rpcbuf)) : -1;

    /* subscribe first so the peer meshes us, then publish */
    static uint8_t subbuf[512];
    int subl = gossipsub_encode_rpc_subscribe(topic, subbuf, sizeof(subbuf));
    int ok = subl > 0 && pubsub_write_frame(s, subbuf, (size_t)subl) &&
             rl > 0 && pubsub_write_frame(s, rpcbuf, (size_t)rl);
    if (ok) {
        libp2p_v2_logger_info("pubsub", "published %zu bytes on %s\n", strlen(message), topic);
        sleep(1); /* let the frames flush before the session tears down */
    } else {
        libp2p_v2_logger_error("pubsub", "publish write failed\n");
    }

    free(key_pb);
    free(sig);
    free(from);
    s->close(s);
    libp2p_yamux_session_free(session);
    return ok;
}

/* Accept loop for the sub client: kubo delivers mesh traffic on ITS OWN
 * outbound streams, so we must accept and read them (the yamux layer
 * already SYN-ACKs; without a reader the delivery never lands). */
struct pubsub_accept_arg {
    struct YamuxSession *session;
    struct IpfsNode *node;
};

static void *pubsub_accept_thread(void *arg) {
    struct pubsub_accept_arg *pa = (struct pubsub_accept_arg *)arg;
    struct YamuxSession *session = pa->session;
    struct IpfsNode *node = pa->node;
    for (;;) {
        struct Libp2pV2Stream *st = libp2p_yamux_stream_accept(session);
        if (st == NULL)
            return NULL;
        /* Server-side multistream: echo the /multistream/1.0.0 header, then
         * read and echo the actual protocol proposal. */
        char proto[128];
        proto[0] = 0;
        if (!libp2p_net_multistream_read_protocol(st, proto, sizeof(proto)) ||
            !libp2p_net_multistream_write_protocol(st, "/multistream/1.0.0\n")) {
            st->close(st);
            continue;
        }
        proto[0] = 0;
        if (!libp2p_net_multistream_read_protocol(st, proto, sizeof(proto))) {
            st->close(st);
            continue;
        }
        /* Identify pull: go-pubsub only treats a peer as pubsub-capable once
         * identify COMPLETES with /meshsub/1.1.0 in the protocol list, so
         * answering this is what makes kubo mesh with us at all. */
        if (strstr(proto, "/ipfs/id/1.0.0") != NULL) {
            if (libp2p_net_multistream_write_protocol(st, proto))
                ipfs_v2_listen_send_identify(st, node, NULL);
            st->close(st);
            continue;
        }
        if (strstr(proto, "meshsub") == NULL ||
            !libp2p_net_multistream_write_protocol(st, proto)) {
            st->close(st);
            continue;
        }
        /* detached per-stream reader */
        static uint8_t fbuf[8][65536];
        static int fslot = 0;
        uint8_t *frame = fbuf[(fslot++) % 8];
        size_t fl = 0;
        while (pubsub_read_frame(st, frame, 65536, &fl)) {
            const uint8_t *t = NULL, *d = NULL, *f = NULL;
            size_t tl = 0, dl = 0, fx = 0;
            if (gossipsub_parse_rpc(frame, fl, &t, &tl, &d, &dl, &f, &fx) == 1) {
                /* strict signature policy: print verified publishes only */
                const uint8_t *mbytes = NULL;
                size_t mlen = 0;
                if (gossipsub_parse_rpc_first_message(frame, fl, &mbytes, &mlen) &&
                    gossipsub_verify_message_bytes(mbytes, mlen)) {
                    printf("%.*s\n", (int)dl, d);
                    fflush(stdout);
                } else {
                    libp2p_v2_logger_info("pubsub", "sub: dropped message with invalid signature\n");
                }
            }
        }
        st->close(st);
    }
}

/* Periodic subscription re-announce for the sub client (see the call site
 * for why). Exits when the deadline passes; writes race-free with the read
 * loop (yamux serializes whole frames). */
struct pubsub_resend_arg {
    struct Libp2pV2Stream *s;
    const uint8_t *buf;
    int len;
    int secs;
};

static void *ipfs_pubsub_resend_thread(void *arg) {
    struct pubsub_resend_arg *ra = (struct pubsub_resend_arg *)arg;
    for (int waited = 0; waited < ra->secs; waited += 3) {
        sleep(3);
        if (!pubsub_write_frame(ra->s, ra->buf, (size_t)ra->len))
            return NULL;
    }
    return NULL;
}

int ipfs_pubsub_sub(struct IpfsNode *node, const char *multiaddr, const char *topic, int seconds) {
    char ip[64];
    uint16_t port;
    if (!pubsub_parse_target(multiaddr, ip, sizeof(ip), &port)) {
        fprintf(stderr, "bad peer multiaddr: %s\n", multiaddr);
        return 0;
    }
    struct YamuxSession *session = NULL;
    struct Libp2pV2Stream *s = pubsub_connect(node, ip, port, &session);
    if (s == NULL)
        return 0;

    static uint8_t subbuf[512];
    int subl = gossipsub_encode_rpc_subscribe(topic, subbuf, sizeof(subbuf));
    if (subl <= 0 || !pubsub_write_frame(s, subbuf, (size_t)subl)) {
        s->close(s);
        libp2p_yamux_session_free(session);
        return 0;
    }
    libp2p_v2_logger_info("pubsub", "subscribed to %s via %s (listening %ds)\n", topic, multiaddr, seconds);

    /* Re-announce periodically, mirroring go-pubsub's resend-on-reconnect:
     * when successive clients reuse one peer identity, the peer's OLD
     * connection teardown can wipe the fresh subscription on the remote
     * (observed: kubo clearPeerFromTopicsState fired 1ms after our
     * subscribe, and the publish then found an empty topic map). */
    static struct pubsub_resend_arg ra;
    ra.s = s; ra.buf = subbuf; ra.len = subl; ra.secs = seconds;
    pthread_t rtid;
    if (pthread_create(&rtid, NULL, ipfs_pubsub_resend_thread, &ra) == 0)
        pthread_detach(rtid);

    pthread_t atid;
    struct pubsub_accept_arg pa = { session, node };
    if (pthread_create(&atid, NULL, pubsub_accept_thread, &pa) == 0)
        pthread_detach(atid);

    /* Also read RPCs that arrive on our own stream, until the deadline. */
    time_t deadline = time(NULL) + seconds;
    static uint8_t frame[65536];
    while (time(NULL) < deadline) {
        size_t fl = 0;
        if (pubsub_read_frame(s, frame, sizeof(frame), &fl)) {
            const uint8_t *t = NULL, *d = NULL, *f = NULL;
            size_t tl = 0, dl = 0, fx = 0;
            if (gossipsub_parse_rpc(frame, fl, &t, &tl, &d, &dl, &f, &fx) == 1) {
                /* strict signature policy: print verified publishes only */
                const uint8_t *mbytes = NULL;
                size_t mlen = 0;
                if (gossipsub_parse_rpc_first_message(frame, fl, &mbytes, &mlen) &&
                    gossipsub_verify_message_bytes(mbytes, mlen)) {
                    printf("%.*s\n", (int)dl, d);
                    fflush(stdout);
                } else {
                    libp2p_v2_logger_info("pubsub", "sub: dropped message with invalid signature\n");
                }
            }
        } else {
            break;
        }
    }
    /* Hard exit: session teardown races the reader threads at process exit. */
    fflush(stdout);
    fflush(stderr);
    _exit(0);
}
