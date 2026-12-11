#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "libp2p/conn/multistream.h"
#include "libp2p/crypto/encoding/base58.h"
#include "libp2p/crypto/identity_key.h"
#include "libp2p/crypto/key.h"
#include "libp2p/conn/noise.h"
#include "libp2p/conn/yamux.h"
#include "ipfs/transport/swarm_dialer_v2_bridge.h"
#include "ipfs/core/relay.h"
#include "libp2p/identify/identify.h"
#include "libp2p/identify/identify_v2.h"
#include "libp2p/identify/identify_v2_ipfs.h"
#include "libp2p/net/protocol.h"
#include "libp2p/net/tcp.h"
#include "libp2p/peer/peerstore.h"
#include "libp2p/utils/linked_list.h"
#include "libp2p/utils/logger.h"
#include "multiaddr/multiaddr.h"
/* v2 logger lives in c-libp2p/v2 under the same relative header name; the
 * include path collides with v1, so declare it directly. */
extern void libp2p_v2_logger_info(const char *subsystem, const char *format, ...);
extern void libp2p_v2_logger_error(const char *subsystem, const char *format, ...);
#include "ipfs/core/v2_dispatch.h"
#include "ipfs/core/v2_listen.h"
#include "ipfs/pubsub/pubsub.h"
#include "ipfs/core/dcutr.h"
#include "ipfs/core/ipfs_node.h"

struct v2_listen_thread_ctx {
    struct YamuxSession *yamux_session;
    struct Libp2pPeer remote_peer;
    struct IpfsNode *local_node;
    char observed_addr[128]; /* the peer's address as we see it (for Identify observedAddr) */
    int relayed;             /* this connection arrived over a circuit relay (/p2p-circuit) */
};

/* ------------------------------------------------------------------ */
/* Peer -> session registry, so protocol handlers (circuit relay stop) */
/* can open streams back to connected peers.                          */
/* ------------------------------------------------------------------ */
struct v2_listen_session_entry {
    char *peer_id;
    struct YamuxSession *session;
    struct IpfsNode *node;  /* the node that accepted this session (#49 scoping) */
    struct v2_listen_session_entry *next;
};

static pthread_mutex_t g_v2_sessions_lock = PTHREAD_MUTEX_INITIALIZER;
static struct v2_listen_session_entry *g_v2_sessions = NULL;

static void ipfs_v2_listen_session_register(struct IpfsNode *node, const char *peer_id, struct YamuxSession *session)
{
    if (!peer_id || !session)
        return;
    struct v2_listen_session_entry *e = (struct v2_listen_session_entry *)calloc(1, sizeof(*e));
    if (!e)
        return;
    e->peer_id = strdup(peer_id);
    e->session = session;
    e->node = node;
    pthread_mutex_lock(&g_v2_sessions_lock);
    e->next = g_v2_sessions;
    g_v2_sessions = e;
    pthread_mutex_unlock(&g_v2_sessions_lock);
}

static void ipfs_v2_listen_session_unregister(const char *peer_id)
{
    if (!peer_id)
        return;
    pthread_mutex_lock(&g_v2_sessions_lock);
    struct v2_listen_session_entry **pp = &g_v2_sessions;
    while (*pp) {
        if (strcmp((*pp)->peer_id, peer_id) == 0) {
            struct v2_listen_session_entry *dead = *pp;
            *pp = dead->next;
            free(dead->peer_id);
            free(dead);
            continue;
        }
        pp = &(*pp)->next;
    }
    pthread_mutex_unlock(&g_v2_sessions_lock);
}

struct YamuxSession *ipfs_v2_listen_session_find(struct IpfsNode *node, const char *peer_id)
{
    if (!peer_id)
        return NULL;
    struct YamuxSession *session = NULL;
    pthread_mutex_lock(&g_v2_sessions_lock);
    for (struct v2_listen_session_entry *e = g_v2_sessions; e; e = e->next) {
        if (node != NULL && e->node != node)
            continue; /* sessions are per-node (#49: N in-process nodes) */
        if (strcmp(e->peer_id, peer_id) == 0) {
            session = e->session;
            break;
        }
    }
    pthread_mutex_unlock(&g_v2_sessions_lock);
    return session;
}

/* Copy live inbound session peer ids into ids (each >=128 bytes).
 * Returns the number written. Used by swarm/peers to reflect v2 state. */
int ipfs_v2_listen_sessions_snapshot(struct IpfsNode *node, char ids[][128], int max)
{
    int n = 0;
    pthread_mutex_lock(&g_v2_sessions_lock);
    struct v2_listen_session_entry **pp = &g_v2_sessions;
    while (*pp && n < max) {
        struct v2_listen_session_entry *e = *pp;
        /* evict corpses lazily (#6) — see the dial-side snapshot */
        if (libp2p_yamux_session_is_closed(e->session)) {
            *pp = e->next;
            free(e->peer_id);
            free(e);
            continue;
        }
        if (node != NULL && e->node != node) {
            pp = &e->next;
            continue;
        }
        snprintf(ids[n], 128, "%s", e->peer_id);
        n++;
        pp = &e->next;
    }
    pthread_mutex_unlock(&g_v2_sessions_lock);
    return n;
}

struct YamuxSession *ipfs_v2_listen_session_take(const char *peer_id)
{
    if (!peer_id)
        return NULL;
    struct YamuxSession *s = NULL;
    pthread_mutex_lock(&g_v2_sessions_lock);
    struct v2_listen_session_entry **pp = &g_v2_sessions;
    while (*pp) {
        if (strcmp((*pp)->peer_id, peer_id) == 0) {
            struct v2_listen_session_entry *dead = *pp;
            s = dead->session;
            *pp = dead->next;
            free(dead->peer_id);
            free(dead);
            break;
        }
        pp = &(*pp)->next;
    }
    pthread_mutex_unlock(&g_v2_sessions_lock);
    return s;
}

void ipfs_v2_listen_goaway_all(void)
{
    /* #6 graceful shutdown: GO_AWAY every live inbound session so peers see
     * a clean close. The registry borrows the sessions — owners tear down
     * through their normal paths (goaway is the single-closer CAS; a racing
     * unregister just waits on the lock). */
    pthread_mutex_lock(&g_v2_sessions_lock);
    for (struct v2_listen_session_entry *e = g_v2_sessions; e; e = e->next)
        libp2p_yamux_session_goaway(e->session, 0);
    pthread_mutex_unlock(&g_v2_sessions_lock);
}

static int v2_read_multistream_header(struct Libp2pV2Stream *stream)
{
    char msg[256];
    if (!libp2p_net_multistream_read_protocol(stream, msg, sizeof(msg)))
        return 0;
    if (strcmp(msg, "/multistream/1.0.0\n") != 0)
        return 0;
    return libp2p_net_multistream_write_protocol(stream, "/multistream/1.0.0\n");
}

static int v2_read_proposal(struct Libp2pV2Stream *stream, char *protocol, size_t maxlen)
{
    char msg[256];
    if (!libp2p_net_multistream_read_protocol(stream, msg, sizeof(msg)))
        return 0;

    size_t len = strlen(msg);
    if (len > 0 && msg[len - 1] == '\n')
        msg[--len] = '\0';
    /* Never truncate a proposal into the prefix of a supported id. */
    if (len >= maxlen)
        return 0;
    memcpy(protocol, msg, len + 1);
    return 1;
}

int ipfs_v2_listen_read_protocol(struct Libp2pV2Stream *stream, char *protocol, size_t maxlen)
{
    if (!stream || !protocol || maxlen == 0)
        return 0;
    if (!v2_read_multistream_header(stream))
        return 0;
    return v2_read_proposal(stream, protocol, maxlen);
}

int ipfs_v2_listen_ack_protocol(struct Libp2pV2Stream *stream, const char *protocol)
{
    if (!stream || !protocol)
        return 0;
    char confirm[256];
    int n = snprintf(confirm, sizeof(confirm), "%s\n", protocol);
    if (n <= 0 || (size_t)n >= sizeof(confirm))
        return 0;
    return libp2p_net_multistream_write_protocol(stream, confirm);
}

int ipfs_v2_listen_protocol_supported(struct IpfsNode *node, const char *protocol)
{
    if (node == NULL || protocol == NULL || protocol[0] == '\0')
        return 0;
    /* Several v1 CanHandle predicates match loose prefixes (e.g. any
     * "/ipfs/kad..."); gate on the exact ids the v2 dispatcher serves. */
    static const char *served[] = {
        "/ipfs/id/1.0.0",
        "/ipfs/id/push/1.0.0",
        "/ipfs/ping/1.0.0",
        "/ipfs/kad/1.0.0",
        "/ipfs/bitswap/1.2.0",
        "/ipfs/bitswap/1.1.0",
        "/ipfs/bitswap/1.0.0",
        "/meshsub/1.1.0",
        "/nostr/1.0.0",
        "/libp2p/circuit/relay/0.2.0/hop",
        "/libp2p/circuit/relay/0.2.0/stop",
        "/libp2p/autonat/1.0.0",
        "/libp2p/dcutr",
    };
    int known = 0;
    for (size_t i = 0; i < sizeof(served) / sizeof(served[0]); i++) {
        if (strcmp(protocol, served[i]) == 0) {
            known = 1;
            break;
        }
    }
    if (!known)
        return 0;
    char line[160];
    int n = snprintf(line, sizeof(line), "%s\n", protocol);
    if (n <= 0 || (size_t)n >= sizeof(line))
        return 0;
    return libp2p_protocol_get_handler(node->protocol_handlers, line) != NULL;
}

int ipfs_v2_listen_negotiate_protocol(struct Libp2pV2Stream *stream, struct IpfsNode *node,
                                      const char *only_protocol, char *protocol, size_t maxlen)
{
    if (!stream || !protocol || maxlen == 0)
        return 0;
    if (!v2_read_multistream_header(stream))
        return 0;
    /* multistream-select 1.0.0 lets the initiator try the next candidate on
     * the same stream after "na\n" (e.g. /tls -> /noise, bitswap 1.2 -> 1.1). */
    for (int tries = 0; tries < 4; tries++) {
        if (!v2_read_proposal(stream, protocol, maxlen))
            return 0;
        int supported = only_protocol != NULL
                            ? strcmp(protocol, only_protocol) == 0
                            : ipfs_v2_listen_protocol_supported(node, protocol);
        if (supported)
            return ipfs_v2_listen_ack_protocol(stream, protocol);
        libp2p_v2_logger_info("v2-listen", "Rejecting unsupported protocol %s with na\n", protocol);
        if (!libp2p_net_multistream_write_protocol(stream, "na\n"))
            return 0;
    }
    return 0;
}

/* Sign callback for the identify signed peer record: RSA over the identity. */
static int ipfs_v2_record_sign(void* ctx, const unsigned char* data, size_t len,
                               unsigned char** sig, size_t* sig_len) {
    struct RsaPrivateKey* rsa = (struct RsaPrivateKey*)ctx;
    if (rsa == NULL)
        return 0;
    return libp2p_crypto_rsa_sign(rsa, (const char*)data, len, sig, sig_len);
}

static int ipfs_v2_record_sign_ed25519(void* ctx, const unsigned char* data, size_t len,
                                       unsigned char** sig, size_t* sig_len) {
    struct Ed25519PrivateKey* ed = (struct Ed25519PrivateKey*)ctx;
    if (ed == NULL || sig == NULL || sig_len == NULL)
        return 0;
    unsigned char* out = (unsigned char*)malloc(64);
    if (out == NULL)
        return 0;
    if (!libp2p_crypto_sign_ed25519(ed->seed, data, len, out)) {
        free(out);
        return 0;
    }
    *sig = out;
    *sig_len = 64;
    return 1;
}

void ipfs_v2_listen_send_identify(struct Libp2pV2Stream *stream, struct IpfsNode *local_node,
                                  const char *observed_addr)
{
    char **listen_addrs = NULL;
    size_t listen_count = 0;
    if (local_node->repo && local_node->repo->config &&
        local_node->repo->config->addresses &&
        local_node->repo->config->addresses->swarm_head) {
        struct Libp2pLinkedList *cur = local_node->repo->config->addresses->swarm_head;
        while (cur) { listen_count++; cur = cur->next; }
        listen_addrs = (char **)calloc(listen_count, sizeof(char *));
        if (listen_addrs) {
            size_t idx = 0;
            cur = local_node->repo->config->addresses->swarm_head;
            while (cur && idx < listen_count) {
                if (cur->item)
                    listen_addrs[idx++] = (char *)cur->item;
                cur = cur->next;
            }
            listen_count = idx;
        }
    }

    if (observed_addr != NULL && observed_addr[0] != '\0')
        libp2p_v2_logger_info("v2-listen", "identify: reporting observed addr %s\n", observed_addr);

    /* #13: advertise active autorelay circuit addrs (<relay>/p2p-circuit) so
     * peers learn the relayed path — go-libp2p autorelay does the same. The
     * identify encoder strdups each addr, so the stack buffer is safe. */
    char circuit_addrs[8][512];
    int n_circuit = ipfs_relay_client_circuit_addrs(circuit_addrs, 8);
    if (n_circuit > 0) {
        char **grown = (char **)realloc(listen_addrs,
                                        (listen_count + (size_t)n_circuit) * sizeof(char *));
        if (grown) {
            listen_addrs = grown;
            for (int i = 0; i < n_circuit; i++)
                listen_addrs[listen_count++] = circuit_addrs[i];
            libp2p_v2_logger_info("v2-listen", "identify: advertising %d circuit addr(s), first: %s\n",
                                  n_circuit, circuit_addrs[0]);
        }
    }

    struct Libp2pIdentityKey *idk = &local_node->identity->private_key;
    struct RsaPrivateKey *rsa = &idk->rsa;

/* Convert the observed multiaddr string to binary multiaddr bytes (field 4
     * is a bytes field). */
    unsigned char *obs_bytes = NULL;
    size_t obs_len = 0;
    struct MultiAddress *obs_ma = NULL;
    if (observed_addr != NULL && observed_addr[0] != '\0') {
        obs_ma = multiaddress_new_from_string(observed_addr);
        if (obs_ma != NULL && obs_ma->bsize > 0) {
            obs_bytes = obs_ma->bytes;
            obs_len = obs_ma->bsize;
        }
    }

    /* raw peer id bytes for the signed peer record */
    unsigned char peer_id_bytes[64];
    size_t peer_id_bytes_len = 0;
    if (local_node->identity->peer && local_node->identity->peer->id) {
        size_t cap = libp2p_crypto_encoding_base58_decode_size(strlen(local_node->identity->peer->id));
        if (cap <= sizeof(peer_id_bytes)) {
            unsigned char* p = peer_id_bytes;
            peer_id_bytes_len = cap;
            if (!libp2p_crypto_encoding_base58_decode((unsigned char*)local_node->identity->peer->id,
                                                      strlen(local_node->identity->peer->id),
                                                      &p, &peer_id_bytes_len))
                peer_id_bytes_len = 0;
        }
    }

    int is_ed = (idk->key_type == KEYTYPE_ED25519);
    const unsigned char *pub_bytes = is_ed ? idk->ed25519.pub
                                           : (const unsigned char *)rsa->public_key_der;
    size_t pub_len = is_ed ? sizeof(idk->ed25519.pub) : rsa->public_key_length;
    libp2p_identify_record_sign_fn signer = is_ed ? ipfs_v2_record_sign_ed25519
                                                  : ipfs_v2_record_sign;
    void *signer_ctx = is_ed ? (void *)&idk->ed25519 : (void *)rsa;

    libp2p_identify_send_response_ipfs_ex(
        stream,
        local_node->identity->peer ? local_node->identity->peer->id : NULL,
        idk->key_type,
        pub_bytes,
        pub_len,
        listen_addrs,
        listen_count,
        obs_bytes,
        obs_len,
        peer_id_bytes_len > 0 ? peer_id_bytes : NULL,
        peer_id_bytes_len,
        getenv("IDENTIFY_NORECORD") ? NULL : signer,
        signer_ctx);

    if (obs_ma != NULL)
        multiaddress_free(obs_ma);
    free(listen_addrs);
}

/* Deferred close for the pushed Identify stream.  Closing immediately after
 * sending our info makes the peer's confirm/echo writes race our FIN: yamux
 * rejects writes to a closed stream, and the peer's choreography (or its
 * protocol handler) fails nondeterministically — the residual flakiness in
 * the relay scripts.  The stream holds its own session reference, so a
 * detached thread can close it after a short grace period while the session
 * thread proceeds to the accept loop immediately. */
struct v2_delayed_close_arg {
    struct Libp2pV2Stream *stream;
};

static void *ipfs_v2_delayed_stream_close(void *arg)
{
    struct v2_delayed_close_arg *d = (struct v2_delayed_close_arg *)arg;
    if (d == NULL)
        return NULL;
    sleep(1);
    if (d->stream)
        d->stream->close(d->stream);
    free(d);
    return NULL;
}

static void ipfs_v2_stream_close_deferred(struct Libp2pV2Stream *stream)
{
    struct v2_delayed_close_arg *d = (struct v2_delayed_close_arg *)malloc(sizeof(*d));
    if (d == NULL) {
        stream->close(stream);
        return;
    }
    d->stream = stream;
    pthread_t tid;
    if (pthread_create(&tid, NULL, ipfs_v2_delayed_stream_close, d) != 0) {
        free(d);
        stream->close(stream);
        return;
    }
    pthread_detach(tid);
}

/* The Identify push negotiates multistream on the pushed stream, which means
 * a BLOCKING read of the peer's header echo. A peer that never services
 * inbound streams (our own `ipfs pubsub pub` client, any minimal dialer)
 * never echoes — and the session thread parked here forever, so its accept
 * loop never ran and the peer's own streams were never answered: mutual
 * deadlock (observed: CLI pub -> own daemon hangs). Run the whole
 * negotiate/send/close in a detached thread; the stream holds its own
 * session reference, so the session outlives the session thread if needed. */
struct v2_push_identify_arg {
    struct Libp2pV2Stream *outbound;
    struct IpfsNode *local_node;
    char observed[128];
    int has_observed;
};

static void *ipfs_v2_push_identify_thread(void *arg)
{
    struct v2_push_identify_arg *p = (struct v2_push_identify_arg *)arg;
    if (p == NULL)
        return NULL;
    char protocol[128];
    if (libp2p_net_multistream_write_protocol(p->outbound, "/multistream/1.0.0\n") &&
        libp2p_net_multistream_read_protocol(p->outbound, protocol, sizeof(protocol)) &&
        strcmp(protocol, "/multistream/1.0.0\n") == 0 &&
        libp2p_net_multistream_write_protocol(p->outbound, "/ipfs/id/1.0.0\n")) {
        ipfs_v2_listen_send_identify(p->outbound, p->local_node,
                                     p->has_observed ? p->observed : NULL);
        libp2p_v2_logger_info("v2-listen", "Pushed outbound Identify on stream %p\n", (void*)p->outbound);
    } else {
        libp2p_v2_logger_error("v2-listen", "Outbound Identify negotiation failed on stream %p\n", (void*)p->outbound);
    }
    ipfs_v2_stream_close_deferred(p->outbound);
    free(p);
    return NULL;
}

/* Handle an inbound /ipfs/id/push/1.0.0 stream: the initiator sends its
 * Identify message; field 4 (observedAddr) is OUR address as the peer sees
 * it — on a NAT that is our public mapping, which the DCUtR CONNECT payload
 * needs. Read one varint-framed message, record it, close. Used by both the
 * listener accept loop and the outbound-session (bridge) accept loop — the
 * relay that observes our NAT address reaches us on the OUTBOUND session we
 * dialed to it. Takes ownership of (closes) the stream. */
void ipfs_v2_listen_handle_identify_push(struct Libp2pV2Stream *stream)
{
    unsigned char frame[8192];
    uint64_t v = 0;
    int shift = 0, ok = 1;
    for (;;) {
        unsigned char b;
        if (stream->read(stream, &b, 1) != 1) { ok = 0; break; }
        v |= (uint64_t)(b & 0x7F) << shift;
        if (!(b & 0x80)) break;
        shift += 7;
        if (shift >= 64 || v > sizeof(frame)) { ok = 0; break; }
    }
    if (ok && v > 0 && v <= sizeof(frame)) {
        size_t got = 0;
        while (got < (size_t)v) {
            ssize_t r = stream->read(stream, frame + got, (size_t)v - got);
            if (r <= 0) break;
            got += (size_t)r;
        }
        if (got == (size_t)v) {
            Identify *idmsg = NULL;
            if (libp2p_identify_protobuf_decode(frame, got, &idmsg) && idmsg != NULL) {
                /* The struct keeps no length for ObservedAddr; strlen
                 * truncates addrs containing 0x00 octets — those fail
                 * multiaddr parse below and are skipped harmlessly. */
                if (idmsg->ObservedAddr != NULL && idmsg->ObservedAddr[0] != 0) {
                    struct MultiAddress *oma =
                        multiaddress_new_from_bytes((const uint8_t*)idmsg->ObservedAddr,
                                                    (int)strlen(idmsg->ObservedAddr));
                    if (oma != NULL && oma->string != NULL) {
                        libp2p_v2_logger_info("v2-listen", "identify push: peer observes us at %s\n",
                                              oma->string);
                        ipfs_dcutr_note_observed_addr(oma->string);
                    }
                    if (oma != NULL)
                        multiaddress_free(oma);
                }
                libp2p_identify_free(idmsg);
            }
        }
    }
    stream->close(stream);
}

/* Auto-trigger DCUtR on a relayed connection: open /libp2p/dcutr on the
 * (relayed) session and run the initiator handshake + simultaneous direct dial.
 * Best-effort — if the peer doesn't speak DCUtR the negotiation fails and the
 * connection simply stays relayed. Runs in its own thread so it never blocks
 * the session's accept loop. */
struct dcutr_autotrigger_arg {
    struct YamuxSession *session;
    struct IpfsNode *node;
    char peer_id[128];
};

static void *ipfs_v2_dcutr_autotrigger_thread(void *arg)
{
    struct dcutr_autotrigger_arg *a = (struct dcutr_autotrigger_arg *)arg;
    if (a == NULL)
        return NULL;
    /* Let the connection + identify settle before punching. */
    usleep(300000);
    struct Libp2pV2Stream *s = libp2p_yamux_stream_open(a->session);
    if (s != NULL) {
        libp2p_v2_logger_info("dcutr", "auto-trigger: initiating DCUtR to %s over relayed connection\n",
                              a->peer_id[0] ? a->peer_id : "?");
        if (!ipfs_dcutr_initiate(a->node, s, a->peer_id[0] ? a->peer_id : NULL))
            libp2p_v2_logger_info("dcutr", "auto-trigger: DCUtR to %s did not complete (staying relayed)\n",
                                  a->peer_id[0] ? a->peer_id : "?");
        s->close(s);
    }
    free(a);
    return NULL;
}

/* Spawn the DCUtR auto-trigger for a relayed session (inbound via the
 * /p2p-circuit listener, or outbound via a circuit relay dial). Best-effort;
 * runs in its own detached thread. */
void ipfs_v2_dcutr_autotrigger_start(struct YamuxSession *session, struct IpfsNode *node,
                                     const char *peer_id)
{
    if (session == NULL || node == NULL)
        return;
    struct dcutr_autotrigger_arg *da = (struct dcutr_autotrigger_arg *)calloc(1, sizeof(*da));
    if (da == NULL)
        return;
    da->session = session;
    da->node = node;
    if (peer_id != NULL)
        snprintf(da->peer_id, sizeof(da->peer_id), "%s", peer_id);
    pthread_t dtid;
    if (pthread_create(&dtid, NULL, ipfs_v2_dcutr_autotrigger_thread, da) == 0)
        pthread_detach(dtid);
    else
        free(da);
}

static void *ipfs_v2_listen_session_thread(void *arg)
{
    struct v2_listen_thread_ctx *ctx = (struct v2_listen_thread_ctx *)arg;
    struct YamuxSession *session = ctx->yamux_session;
    struct IpfsNode *local_node = ctx->local_node;
    struct Libp2pPeer remote_peer = ctx->remote_peer;
    int relayed = ctx->relayed;
    char observed_addr[128];
    snprintf(observed_addr, sizeof(observed_addr), "%s", ctx->observed_addr);
    const char *observed = observed_addr[0] ? observed_addr : NULL;
    free(ctx);

    /* go-libp2p PUSHES its identify as soon as the connection is established
     * (its identify service dials /ipfs/id/1.0.0 proactively), BEFORE reading
     * anything from the peer.  Mirror that: clients that expect the push (our
     * own v2 bridge among them) block in yamux_stream_accept waiting for it.
     * The negotiate/send runs in a detached thread — its header-echo read
     * blocks forever against peers that never service inbound streams, and
     * parking the session thread here deadlocks the accept loop below. */
    {
        struct Libp2pV2Stream *outbound = libp2p_yamux_stream_open(session);
        if (outbound) {
            libp2p_v2_logger_info("v2-listen", "push: stream opened on session %p\n", (void*)session);
            struct v2_push_identify_arg *p = (struct v2_push_identify_arg *)calloc(1, sizeof(*p));
            pthread_t push_tid;
            if (p != NULL &&
                (p->outbound = outbound, p->local_node = local_node,
                 p->has_observed = observed != NULL,
                 snprintf(p->observed, sizeof(p->observed), "%s", observed != NULL ? observed : ""),
                 pthread_create(&push_tid, NULL, ipfs_v2_push_identify_thread, p) == 0)) {
                pthread_detach(push_tid);
            } else {
                free(p);
                ipfs_v2_stream_close_deferred(outbound);
            }
        } else {
            /* Previously silent: when stream_open fails we skip the push
             * entirely and the session still serves the accept loop — a
             * trace then shows the push header with no completion and no
             * error, which reads as a hang.  Log it. */
            libp2p_v2_logger_error("v2-listen", "Outbound Identify push skipped on session %p: stream_open failed\n", (void*)session);
        }
    }

    /* DCUtR auto-trigger: this connection arrived over a circuit relay, so try
     * to upgrade it to a direct connection by punching to the peer. */
    if (relayed && session != NULL) {
        char trig_peer[128] = {0};
        if (remote_peer.id != NULL) {
            size_t n = remote_peer.id_size > 0 ? remote_peer.id_size : strlen(remote_peer.id);
            if (n >= sizeof(trig_peer)) n = sizeof(trig_peer) - 1;
            memcpy(trig_peer, remote_peer.id, n);
        }
        ipfs_v2_dcutr_autotrigger_start(session, local_node, trig_peer);
    }

    /* Register this session under the remote peer ID so protocol handlers
     * (circuit relay stop) can open streams back to connected peers. */
    if (remote_peer.id != NULL) {
        size_t pid_len = remote_peer.id_size > 0 ? remote_peer.id_size : strlen(remote_peer.id);
        if (pid_len > 0 && pid_len < 96) {
            char peer_id_str[96];
            memcpy(peer_id_str, remote_peer.id, pid_len);
            peer_id_str[pid_len] = 0;
            ipfs_v2_listen_session_register(local_node, peer_id_str, session);
            /* session-up: announce our subscriptions to the (re)connected
             * peer now, not at the next 60s pass (#49 finding g) */
            ipfs_pubsub_announce_kick(local_node);
            libp2p_v2_logger_info("v2-listen", "session thread started: session=%p peer=%s\n",
                                  (void*)session, peer_id_str);

            /* Also put the inbound peer in the peerstore: engines that walk
             * it (the bitswap peer-request processor, DHT candidate seeding)
             * otherwise never see peers that only dialed IN, so a provider
             * could not answer a requester that connected to it (observed:
             * C held A's want with no peerstore entry for A, want never
             * served). The listener session registry is the way back; the
             * observed addr is informational. */
            if (local_node->peerstore != NULL) {
                struct Libp2pPeer* inbound_peer = libp2p_peer_new();
                if (inbound_peer != NULL) {
                    inbound_peer->id = malloc(pid_len);
                    if (inbound_peer->id != NULL) {
                        memcpy(inbound_peer->id, peer_id_str, pid_len);
                        inbound_peer->id_size = pid_len;
                        inbound_peer->connection_type = CONNECTION_TYPE_CONNECTED;
                        if (observed_addr[0] != 0) {
                            struct MultiAddress* obs = multiaddress_new_from_string(observed_addr);
                            if (obs != NULL) {
                                struct Libp2pLinkedList* node = libp2p_utils_linked_list_new();
                                if (node != NULL) {
                                    node->item = obs;
                                    inbound_peer->addr_head = node;
                                } else {
                                    multiaddress_free(obs);
                                }
                            }
                        }
                        libp2p_peerstore_add_peer(local_node->peerstore, inbound_peer);
                        libp2p_peer_free(inbound_peer);
                    } else {
                        free(inbound_peer);
                    }
                }
            }
        }
    } else {
        libp2p_v2_logger_info("v2-listen", "session thread started: session=%p peer=(unknown)\n",
                              (void*)session);
    }

    for (;;) {
        struct Libp2pV2Stream *stream = libp2p_yamux_stream_accept(session);
        if (!stream)
            break;

        char protocol[128];
        if (!ipfs_v2_listen_negotiate_protocol(stream, local_node, NULL, protocol, sizeof(protocol))) {
            libp2p_logger_error("v2_listen", "Failed to negotiate protocol on new stream\n");
            stream->close(stream);
            continue;
        }

        if (strcmp(protocol, "/ipfs/id/1.0.0") == 0) {
            /* go-libp2p identify is a push protocol: the initiator opens a
             * stream and the responder sends its Identify info immediately. */
            ipfs_v2_listen_send_identify(stream, local_node, observed);
            stream->close(stream);
        } else if (strcmp(protocol, "/ipfs/id/push/1.0.0") == 0) {
            ipfs_v2_listen_handle_identify_push(stream);
        } else {
            /* Dispatch takes ownership of the stream and closes it in all
             * paths (handler thread on success, immediately on failure). */
            ipfs_v2_dispatch_stream(stream, protocol, local_node, &remote_peer);
        }
    }

    libp2p_yamux_session_free(session);
    if (remote_peer.id != NULL) {
        ipfs_v2_listen_session_unregister(remote_peer.id);
        free(remote_peer.id);
    }

    libp2p_logger_info("v2_listen", "v2 session handler exiting\n");
    return NULL;
}

#ifdef HAS_LSQUIC

#include "libp2p/net/quic.h"
#include "libp2p/identify/identify.h"
#include "libp2p/crypto/key.h"
#include "varint.h"

/* Derive the peer ID from a raw /ipfs/id/1.0.0 Identify message (as read on
 * our outbound QUIC identify stream) and remember it on the QUIC connection,
 * so protocol streams dispatched later (bitswap) can be attributed to a peer.
 * Without this, ipfs_v2_dispatch_stream() receives a NULL peer and the
 * bitswap handler silently drops wants (network.c drops wantlists when the
 * session has no remote_peer_id). */
static void v2_quic_remember_peer_from_identify(struct Libp2pV2Stream *conn_stream,
                                                const unsigned char *buf, size_t len)
{
    if (!conn_stream || !buf || len == 0)
        return;
    Identify *identify = NULL;
    if (!libp2p_identify_protobuf_decode(buf, len, &identify)) {
        libp2p_v2_logger_error("v2-quic-listen",
                               "peer-id: identify protobuf decode failed (%zu bytes, first=%02x)\n",
                               len, buf[0]);
        return;
    }
    if (!identify->PublicKey || identify->PublicKeyLength <= 0) {
        libp2p_v2_logger_error("v2-quic-listen", "peer-id: identify has no public key\n");
        libp2p_identify_free(identify);
        return;
    }
    struct PublicKey *pub_key = NULL;
    if (!libp2p_crypto_public_key_protobuf_decode(
            (unsigned char *)identify->PublicKey, (size_t)identify->PublicKeyLength, &pub_key)) {
        libp2p_v2_logger_error("v2-quic-listen", "peer-id: public key protobuf decode failed\n");
        libp2p_identify_free(identify);
        return;
    }
    char *peer_id = NULL;
    if (libp2p_crypto_public_key_to_peer_id(pub_key, &peer_id)) {
        libp2p_net_quic_conn_set_peer_id(conn_stream, peer_id);
        free(peer_id);
    } else {
        libp2p_v2_logger_error("v2-quic-listen", "peer-id: public key to peer id failed\n");
    }
    libp2p_crypto_public_key_free(pub_key);
    libp2p_identify_free(identify);
}

static int v2_quic_negotiate_outbound_identify(struct Libp2pV2Stream *stream)
{
    if (!stream)
        return 0;
    if (!libp2p_net_multistream_write_protocol(stream, "/multistream/1.0.0\n"))
        return 0;
    if (!libp2p_net_multistream_write_protocol(stream, "/ipfs/id/1.0.0\n"))
        return 0;
    /* multistream-select handshake: the peer echoes each proposal.  First
     * read must consume the /multistream/1.0.0 echo, the second the
     * /ipfs/id/1.0.0 echo.  Reading only once compares the multistream echo
     * against the protocol string and always fails. */
    char msg[256];
    if (!libp2p_net_multistream_read_protocol(stream, msg, sizeof(msg)))
        return 0;
    if (strcmp(msg, "/multistream/1.0.0\n") != 0)
        return 0;
    if (!libp2p_net_multistream_read_protocol(stream, msg, sizeof(msg)))
        return 0;
    if (strcmp(msg, "/ipfs/id/1.0.0\n") != 0)
        return 0;
    return 1;
}

static int v2_quic_read_identify_response(struct Libp2pV2Stream *stream, unsigned char *buf, size_t buf_size, size_t *out_len)
{
    if (!stream || !buf || !out_len)
        return 0;

    unsigned char prefix_buf[16];
    size_t prefix_len = 0;
    size_t payload_len = 0;
    size_t prefix_consumed = 0;
    while (prefix_len < sizeof(prefix_buf)) {
        ssize_t n = stream->read(stream, prefix_buf + prefix_len, sizeof(prefix_buf) - prefix_len);
        if (n <= 0)
            break;
        prefix_len += (size_t)n;
        size_t decoded_bytes = 0;
        unsigned long long v = varint_decode(prefix_buf, (int)prefix_len, &decoded_bytes);
        if (decoded_bytes > 0 && decoded_bytes <= prefix_len) {
            payload_len = (size_t)v;
            prefix_consumed = decoded_bytes;
            break;
        }
    }

    size_t payload_in_prefix = 0;
    if (prefix_consumed > 0 && prefix_len > prefix_consumed) {
        payload_in_prefix = prefix_len - prefix_consumed;
        if (payload_in_prefix > buf_size)
            payload_in_prefix = buf_size;
        memcpy(buf, prefix_buf + prefix_consumed, payload_in_prefix);
    }

    size_t total = payload_in_prefix;
    while (payload_len > 0 && total < payload_len && total < buf_size) {
        ssize_t n = stream->read(stream, buf + total, buf_size - total);
        if (n <= 0)
            break;
        total += (size_t)n;
    }
    *out_len = total;
    return 1;
}

void ipfs_v2_quic_listen_handler(struct Libp2pQuicListener *listener, struct IpfsNode *local_node)
{
    if (!listener || !local_node)
        return;

    libp2p_v2_logger_info("v2-quic-listen", "QUIC listener handler started\n");

    for (;;) {
        struct Libp2pV2Stream *inbound = libp2p_net_quic_listener_accept(listener);
        if (!inbound) {
            libp2p_v2_logger_info("v2-quic-listen", "No inbound QUIC stream, retrying\n");
            continue;
        }

        char protocol[128];
        if (!ipfs_v2_listen_negotiate_protocol(inbound, local_node, NULL, protocol, sizeof(protocol))) {
            libp2p_v2_logger_error("v2-quic-listen", "Failed to negotiate inbound protocol\n");
            inbound->close(inbound);
            continue;
        }

        libp2p_v2_logger_info("v2-quic-listen", "inbound QUIC stream negotiated protocol: %s\n", protocol);
        if (strcmp(protocol, "/ipfs/id/1.0.0") != 0) {
            /* Attribute the stream to the peer identified during the QUIC
             * Identify exchange, if it already happened; NULL is safe (the
             * bitswap handler will drop wants until the peer is known, and
             * kubo retries).  Also attach the connection's remote multiaddr
             * to the peerstore entry so the bitswap engine can send blocks
             * back (its send path needs peer addresses).  Dispatch takes
             * ownership of the stream. */
            struct Libp2pPeer quic_peer = {0};
            const char *quic_peer_id = libp2p_net_quic_conn_peer_id(inbound);
            if (quic_peer_id != NULL) {
                quic_peer.id = (char *)quic_peer_id;
                quic_peer.id_size = strlen(quic_peer_id);
                struct Libp2pPeer *store_peer = libp2p_peerstore_get_or_add_peer_by_id(
                    local_node->peerstore,
                    (unsigned char *)quic_peer_id, strlen(quic_peer_id));
                if (store_peer != NULL && store_peer->addr_head == NULL) {
                    char ma_buf[128];
                    if (libp2p_net_quic_conn_remote_multiaddr(inbound, ma_buf, sizeof(ma_buf)) > 0) {
                        struct MultiAddress *ma = multiaddress_new_from_string(ma_buf);
                        if (ma != NULL) {
                            store_peer->addr_head = libp2p_utils_linked_list_new();
                            if (store_peer->addr_head != NULL)
                                store_peer->addr_head->item = ma;
                            else
                                multiaddress_free(ma);
                        }
                        libp2p_v2_logger_info("v2-quic-listen",
                                              "peerstore: attached %s to %s\n", ma_buf, quic_peer_id);
                    }
                }
            }
            ipfs_v2_dispatch_stream(inbound, protocol, local_node,
                                    quic_peer.id != NULL ? &quic_peer : NULL);
            continue;
        }

        /* Inbound stream: Kubo initiated it as an Identify request.  Send our
         * Identify response and close it so Kubo sees EOF.  Open our outbound
         * Identify stream BEFORE closing the accepted stream: close frees the
         * accepted stream's context, and quic_conn_open_stream needs it to
         * locate the QUIC connection (use-after-free otherwise). */
        ipfs_v2_listen_send_identify(inbound, local_node, NULL);
        libp2p_v2_logger_info("v2-quic-listen", "Sent QUIC Identify response on inbound stream; closing it\n");

        /* Open our outbound Identify stream before doing anything else;
         * the accepted stream context is needed to locate the QUIC connection. */
        struct Libp2pV2Stream *outbound = libp2p_net_quic_conn_open_stream(inbound);
        inbound->close(inbound);
        if (!outbound) {
            libp2p_v2_logger_error("v2-quic-listen", "Failed to open outbound QUIC Identify stream\n");
            continue;
        }

        if (!v2_quic_negotiate_outbound_identify(outbound)) {
            libp2p_v2_logger_error("v2-quic-listen", "Outbound QUIC Identify negotiation failed\n");
            outbound->close(outbound);
            continue;
        }

        unsigned char identify_buf[4096];
        size_t identify_len = 0;
        if (!v2_quic_read_identify_response(outbound, identify_buf, sizeof(identify_buf), &identify_len)) {
            libp2p_v2_logger_error("v2-quic-listen", "Failed to read outbound QUIC Identify response\n");
        } else {
            libp2p_v2_logger_info("v2-quic-listen", "Read %zu bytes of peer QUIC Identify response\n", identify_len);
            v2_quic_remember_peer_from_identify(outbound, identify_buf, identify_len);
        }
        outbound->close(outbound);
    }
}

#endif /* HAS_LSQUIC */

int ipfs_v2_handle_inbound_stream(struct Libp2pV2Stream *conn_stream, struct IpfsNode *local_node,
                                  const char *observed_addr, int relayed)
{
    if (!conn_stream || !local_node) {
        if (conn_stream)
            conn_stream->close(conn_stream);
        return 0;
    }

    /* 1. Security negotiation. go-libp2p dialers (Kubo) propose /tls/1.0.0
     * first and only fall back to /noise after a "na". Reject unknown
     * proposals with "na" and keep reading instead of closing. */
    {
        int secured = 0;
        int saw_header = 0;
        for (int tries = 0; tries < 4 && !secured; tries++) {
            char proposal[128];
            if (!libp2p_net_multistream_read_protocol(conn_stream, proposal, sizeof(proposal)))
                break;
            if (!saw_header) {
                if (strcmp(proposal, "/multistream/1.0.0\n") != 0)
                    break;
                if (!libp2p_net_multistream_write_protocol(conn_stream, "/multistream/1.0.0\n"))
                    break;
                saw_header = 1;
                continue;
            }
            size_t plen = strlen(proposal);
            if (plen > 0 && proposal[plen - 1] == '\n')
                proposal[plen - 1] = '\0';
            if (strcmp(proposal, "/noise") == 0) {
                if (!libp2p_net_multistream_write_protocol(conn_stream, "/noise\n"))
                    break;
                secured = 1;
            } else {
                libp2p_logger_info("v2_listen", "Rejecting security proposal %s with na\n", proposal);
                if (!libp2p_net_multistream_write_protocol(conn_stream, "na\n"))
                    break;
            }
        }
        if (!secured) {
            libp2p_logger_error("v2_listen", "Security negotiation failed on inbound stream\n");
            conn_stream->close(conn_stream);
            return 0;
        }
    }
    libp2p_logger_info("v2_listen", "Multistream accepted /noise on inbound stream\n");

    /* 2. Noise responder handshake */
    noise_identity_callbacks_t noise_cbs;
    libp2p_noise_identity_callbacks_init(&noise_cbs);

    struct Libp2pPeer remote_peer;
    memset(&remote_peer, 0, sizeof(remote_peer));

    struct Libp2pV2Stream *noise_stream = libp2p_noise_handshake_responder_raw(
        conn_stream, &local_node->identity->private_key, &remote_peer, &noise_cbs);
    if (!noise_stream) {
        libp2p_logger_error("v2_listen", "Noise responder handshake failed on inbound stream\n");
        conn_stream->close(conn_stream);
        return 0;
    }
    libp2p_logger_info("v2_listen", "Noise handshake completed on inbound stream\n");

    /* 2b. Muxer negotiation over the secure channel: multistream-select
     * (header, then proposals; unsupported muxers get "na\n" so the dialer
     * can fall back to /yamux/1.0.0 on the same secure stream). */
    char muxer_protocol[128] = {0};
    if (!ipfs_v2_listen_negotiate_protocol(noise_stream, NULL, "/yamux/1.0.0",
                                           muxer_protocol, sizeof(muxer_protocol))) {
        libp2p_logger_error("v2_listen", "Muxer negotiation failed on inbound stream (got %s)\n",
                            muxer_protocol);
        noise_stream->close(noise_stream);
        return 0;
    }
    libp2p_logger_info("v2_listen", "Muxer /yamux/1.0.0 negotiated on inbound stream\n");

    /* 3. Yamux server session */
    struct YamuxSession *yamux_sess = libp2p_yamux_session_new(noise_stream, 1);
    if (!yamux_sess) {
        libp2p_logger_error("v2_listen", "Yamux session creation failed on inbound stream\n");
        noise_stream->close(noise_stream);
        return 0;
    }
    ipfs_v2_yamux_keepalive_default(yamux_sess);

    /* 4. Hand the session off to a background thread so the caller can accept
     *    more connections. The thread keeps the Yamux session alive and
     *    dispatches incoming streams. */
    struct v2_listen_thread_ctx *ctx = (struct v2_listen_thread_ctx *)malloc(sizeof(*ctx));
    if (!ctx) {
        libp2p_yamux_session_free(yamux_sess);
        return 0;
    }

    ctx->yamux_session = yamux_sess;
    ctx->remote_peer = remote_peer;
    ctx->local_node = local_node;
    ctx->relayed = relayed;
    if (observed_addr != NULL)
        snprintf(ctx->observed_addr, sizeof(ctx->observed_addr), "%s", observed_addr);

    pthread_t tid;
    if (pthread_create(&tid, NULL, ipfs_v2_listen_session_thread, ctx) != 0) {
        free(ctx);
        libp2p_yamux_session_free(yamux_sess);
        return 0;
    }
    pthread_detach(tid);

    return 1;
}

int ipfs_v2_listen_handler(int fd, struct IpfsNode *local_node)
{
    if (fd < 0 || !local_node) {
        if (fd >= 0)
            close(fd);
        return 0;
    }

    /* Capture the peer's address as we see it (for Identify observedAddr). */
    char observed_addr[128];
    observed_addr[0] = '\0';
    {
        struct sockaddr_storage ss;
        socklen_t slen = sizeof(ss);
        if (getpeername(fd, (struct sockaddr *)&ss, &slen) == 0) {
            char ip[INET6_ADDRSTRLEN];
            ip[0] = '\0';
            unsigned port = 0;
            const char *proto = NULL;
            if (ss.ss_family == AF_INET) {
                struct sockaddr_in *a = (struct sockaddr_in *)&ss;
                if (inet_ntop(AF_INET, &a->sin_addr, ip, sizeof(ip)))
                    proto = "ip4";
                port = ntohs(a->sin_port);
            } else if (ss.ss_family == AF_INET6) {
                struct sockaddr_in6 *a = (struct sockaddr_in6 *)&ss;
                if (inet_ntop(AF_INET6, &a->sin6_addr, ip, sizeof(ip)))
                    proto = "ip6";
                port = ntohs(a->sin6_port);
            }
            if (proto != NULL && ip[0] != '\0')
                snprintf(observed_addr, sizeof(observed_addr), "/%s/%s/tcp/%u", proto, ip, port);
        }
    }

    struct Libp2pV2Stream *tcp_stream = libp2p_net_tcp_wrap_fd(fd);
    if (!tcp_stream) {
        close(fd);
        return 0;
    }

    libp2p_logger_info("v2_listen", "New connection on fd %d (peer %s)\n", fd,
                       observed_addr[0] ? observed_addr : "?");

    /* The fd is now owned by tcp_stream; the inbound handler closes it on all
     * paths (via conn_stream->close). */
    return ipfs_v2_handle_inbound_stream(tcp_stream, local_node,
                                         observed_addr[0] ? observed_addr : NULL, 0);
}
