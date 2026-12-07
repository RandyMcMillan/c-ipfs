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
#include <sys/time.h>
#include <unistd.h>
#include <arpa/inet.h>

#include "ipfs/core/ipfs_node.h"
#include "ipfs/pubsub/pubsub.h"
#include "ipfs/core/nostr_relay.h"
#include "ipfs/core/v2_listen.h"
#include "ipfs/transport/swarm_dialer_v2_bridge.h"
#include "ipfs/nostr/store.h"
#include "ipfs/repo/fsrepo/fs_repo.h"
#include "ipfs/repo/config/identity.h"
#include "libp2p/conn/multistream.h"
#include "libp2p/conn/yamux.h"
#include "libp2p/crypto/rsa.h"
#include "libp2p/crypto/key.h"
#include "libp2p/net/protocol.h"
#include "libp2p/net/connectionstream.h"
#include "libp2p/peer/peerstore.h"
#include "libp2p/peer/peer.h"
#include "multiaddr/multiaddr.h"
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
int gossipsub_parse_ihave(const uint8_t *buf, size_t len, const uint8_t **topic, size_t *topic_len,
                          const uint8_t **ids, size_t *id_lens, size_t max_ids, size_t *id_count);
int gossipsub_encode_rpc_iwant(const uint8_t **ids, const size_t *id_lens, size_t id_count,
                               uint8_t *out, size_t cap);
typedef struct { char topic_id[128]; } gossip_graft_t;
int gossipsub_encode_graft(const gossip_graft_t *graft, uint8_t *out_buf, size_t max_len);
int gossipsub_parse_rpc_subopts(const uint8_t *buf, size_t len,
                                const uint8_t **topic, size_t *topic_len, int *subscribe);
int gossipsub_encode_rpc_subscribe(const char *topic, uint8_t *out, size_t cap);
int gossipsub_encode_rpc_unsubscribe(const char *topic, uint8_t *out, size_t cap);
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

/* ---- in-process subscriptions (#49 phase 1) -----------------------------
 * Local consumers (the FFI, the HTTP sub endpoint) register a bounded queue
 * per topic; verified inbound mesh publishes AND local hub publishes are
 * delivered here. Mirrors kubo's pubsub subscribe/next/unsubscribe model. */
#define PUBSUB_LOCAL_QUEUE_MAX 256

struct pubsub_local_msg {
    uint8_t *data;
    size_t data_len;
    char from[128];
    uint8_t seqno[8];   /* the envelope's ORIGINAL seqno (has_seqno != 0) */
    int has_seqno;
    struct pubsub_local_msg *next;
};

struct pubsub_local_sub {
    uint64_t id;
    struct IpfsNode *node;
    char topic[128];
    struct pubsub_local_msg *head, *tail;
    size_t count;
    int closed;
    int refs;   /* threads inside local_next; guarded by pubsub_local_lock */
    pthread_mutex_t lock;
    pthread_cond_t cond;
    struct pubsub_local_sub *next;
};

static struct pubsub_local_sub *pubsub_local_subs = NULL;
static pthread_mutex_t pubsub_local_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t pubsub_local_next_id = 1;

/* deliver a message to every local subscriber OF THIS NODE on the topic.
 * `from` is the ORIGINATOR's peer id (never the transport peer — a relay
 * hop must not rewrite attribution), seqno the envelope's original seqno
 * (NULL = none). Node-scoped (#49 wire-routing): in the embedder model N
 * nodes share the process — delivery to another node's subscribers must go
 * over the WIRE, never through this process-global list. */
static void pubsub_local_deliver(struct IpfsNode *node, const uint8_t *topic, size_t topic_len,
                                 const uint8_t *data, size_t data_len, const char *from,
                                 const uint8_t *seqno) {
    if (node == NULL || topic == NULL || topic_len == 0 || data == NULL)
        return;
    pthread_mutex_lock(&pubsub_local_lock);
    for (struct pubsub_local_sub *s = pubsub_local_subs; s != NULL; s = s->next) {
        if (s->node != node)
            continue;
        if (s->closed || strlen(s->topic) != topic_len || memcmp(s->topic, topic, topic_len) != 0)
            continue;
        struct pubsub_local_msg *m = (struct pubsub_local_msg *)calloc(1, sizeof(*m));
        if (m == NULL)
            continue;
        m->data = (uint8_t *)malloc(data_len > 0 ? data_len : 1);
        if (m->data == NULL) {
            free(m);
            continue;
        }
        memcpy(m->data, data, data_len);
        m->data_len = data_len;
        if (from != NULL)
            snprintf(m->from, sizeof(m->from), "%s", from);
        if (seqno != NULL) {
            memcpy(m->seqno, seqno, 8);
            m->has_seqno = 1;
        }
        pthread_mutex_lock(&s->lock);
        /* bounded: drop the oldest when full */
        while (s->count >= PUBSUB_LOCAL_QUEUE_MAX && s->head != NULL) {
            struct pubsub_local_msg *old = s->head;
            s->head = old->next;
            free(old->data);
            free(old);
            s->count--;
        }
        if (s->tail != NULL)
            s->tail->next = m;
        else
            s->head = m;
        s->tail = m;
        s->count++;
        pthread_cond_signal(&s->cond);
        pthread_mutex_unlock(&s->lock);
    }
    pthread_mutex_unlock(&pubsub_local_lock);
}

void ipfs_pubsub_announce_kick(struct IpfsNode *node); /* exported: session-up hook (#49 finding g) */
static void pubsub_announce_unsubscribe(struct IpfsNode *node, const char *topic);

/* ---- #49 phase 3 slice 2a: (from, seqno) seen-cache ----------------------
 * go-pubsub dedups messages by (from, seqno) before forwarding/delivery;
 * without it a mesh echo or replay is delivered (and re-forwarded) every
 * time — for consumers like the pool's BFT clock a replayed message is a
 * double-counted sample. Key = SHA256(from || seqno); fixed table, 2-minute
 * TTL (go-pubsub's TimeCacheDuration), probe-8 with expire/oldest eviction. */
#define PUBSUB_SEEN_SLOTS 4096
#define PUBSUB_SEEN_PROBE 8
#define PUBSUB_SEEN_TTL_SECS 120

struct pubsub_seen_slot {
    uint8_t digest[32];
    time_t expires; /* 0 = empty */
};
static struct pubsub_seen_slot pubsub_seen[PUBSUB_SEEN_SLOTS];
static pthread_mutex_t pubsub_seen_lock = PTHREAD_MUTEX_INITIALIZER;

int gossipsub_parse_message_seqno(const uint8_t *m, size_t mlen, uint8_t seqno_out[8]);
extern int libp2p_crypto_hashing_sha256(const unsigned char *data, size_t len, unsigned char *hash);

/* returns 1 when the message was already seen (duplicate), 0 when fresh
 * (and records it). Messages without a parseable seqno are never deduped.
 * Per-node state (#49 wire-routing): the key includes OUR peer id — a
 * publish seeded by node A must not dedup the wire copy arriving at node B
 * in the same process. */
static int pubsub_seen_check_add(struct IpfsNode *node, const uint8_t *from, size_t from_len,
                                 const uint8_t *mbytes, size_t mlen) {
    uint8_t seqno[8];
    if (from == NULL || from_len == 0 ||
        !gossipsub_parse_message_seqno(mbytes, mlen, seqno))
        return 0;
    const char *self = (node != NULL && node->identity != NULL &&
                        node->identity->peer != NULL && node->identity->peer->id != NULL)
                           ? node->identity->peer->id : "";
    size_t self_len = strlen(self);
    uint8_t key_material[128 + 128 + 8];
    if (from_len > 128 || self_len > 128)
        return 0;
    memcpy(key_material, self, self_len);
    memcpy(key_material + self_len, from, from_len);
    memcpy(key_material + self_len + from_len, seqno, 8);
    uint8_t digest[32];
    libp2p_crypto_hashing_sha256(key_material, self_len + from_len + 8, digest);
    size_t base = ((size_t)digest[0] << 24 | (size_t)digest[1] << 16 |
                   (size_t)digest[2] << 8 | (size_t)digest[3]) % PUBSUB_SEEN_SLOTS;
    time_t now = time(NULL);
    int dup = 0;
    pthread_mutex_lock(&pubsub_seen_lock);
    size_t insert_at = PUBSUB_SEEN_SLOTS; /* sentinel: none found yet */
    time_t oldest_expiry = 0;
    size_t oldest_at = base;
    for (size_t i = 0; i < PUBSUB_SEEN_PROBE; i++) {
        size_t idx = (base + i) % PUBSUB_SEEN_SLOTS;
        struct pubsub_seen_slot *s = &pubsub_seen[idx];
        if (s->expires != 0 && memcmp(s->digest, digest, 32) == 0) {
            if (s->expires > now) {
                dup = 1;
                s->expires = now + PUBSUB_SEEN_TTL_SECS; /* refresh */
            } else {
                s->expires = now + PUBSUB_SEEN_TTL_SECS; /* re-add in place */
            }
            insert_at = PUBSUB_SEEN_SLOTS; /* handled */
            break;
        }
        if (s->expires <= now && insert_at == PUBSUB_SEEN_SLOTS)
            insert_at = idx; /* empty or expired: reusable */
        if (s->expires != 0 && (oldest_expiry == 0 || s->expires < oldest_expiry)) {
            oldest_expiry = s->expires;
            oldest_at = idx;
        }
    }
    if (!dup && insert_at != PUBSUB_SEEN_SLOTS) {
        /* not a dup: insert into the reusable slot, else evict the
         * soonest-expiring probed slot */
        if (insert_at == PUBSUB_SEEN_SLOTS || pubsub_seen[insert_at].expires > now)
            insert_at = (oldest_expiry != 0) ? oldest_at : insert_at;
        if (insert_at != PUBSUB_SEEN_SLOTS) {
            memcpy(pubsub_seen[insert_at].digest, digest, 32);
            pubsub_seen[insert_at].expires = now + PUBSUB_SEEN_TTL_SECS;
        }
    }
    pthread_mutex_unlock(&pubsub_seen_lock);
    return dup;
}

/* ---- #49 phase 3 slice 2d: invalid-signature strike/ban ------------------
 * Every inbound publish costs an RSA verify; a flood of invalid signatures
 * is a CPU DoS while failures carry no penalty (kubo's answer is gossipsub
 * scoring — our mini-hub answer is a hard bound, same philosophy as 2b's
 * caps). Per-peer strike counter: PUBSUB_SIG_STRIKE_MAX invalid signatures
 * inside the window bans the peer for PUBSUB_SIG_BAN_SEC. The read path
 * checks the ban BEFORE the verify — the verify is the cost, so a ban that
 * still verifies is no fix. A valid publish resets the peer. The banned
 * peer's stream is left open (yamux close hazards, slice-1 notes); its
 * publishes are dropped pre-verify at ~zero cost. Fixed table, bounded like
 * the seen-cache so the ban list itself cannot be flooded. */
#define PUBSUB_SIG_STRIKE_MAX 10
#define PUBSUB_SIG_STRIKE_WINDOW_SECS 60
#define PUBSUB_SIG_BAN_SECS 600
#define PUBSUB_SIG_PEER_MAX 256

struct pubsub_sig_peer {
    struct IpfsNode *node;  /* bans are per (node, peer) — embedder model */
    char peer[128];
    int strikes;
    time_t window_start;
    time_t banned_until;
    int used;
};
static struct pubsub_sig_peer pubsub_sig_peers[PUBSUB_SIG_PEER_MAX];
static pthread_mutex_t pubsub_sig_lock = PTHREAD_MUTEX_INITIALIZER;

static struct pubsub_sig_peer* pubsub_sig_find_locked(struct IpfsNode *node, const char *peer, time_t now) {
    struct pubsub_sig_peer *free_slot = NULL;
    for (int i = 0; i < PUBSUB_SIG_PEER_MAX; i++) {
        struct pubsub_sig_peer *e = &pubsub_sig_peers[i];
        if (e->used && e->node == node && strcmp(e->peer, peer) == 0)
            return e;
        if (!free_slot && (!e->used || (e->banned_until <= now && e->window_start + PUBSUB_SIG_STRIKE_WINDOW_SECS <= now)))
            free_slot = e; /* empty, or expired ban + stale window: reusable */
    }
    if (free_slot != NULL) {
        memset(free_slot, 0, sizeof(*free_slot));
        free_slot->node = node;
        snprintf(free_slot->peer, sizeof(free_slot->peer), "%s", peer);
        free_slot->used = 1;
        return free_slot;
    }
    return NULL; /* table full of live entries: peer untracked (logged by caller) */
}

/* cheap pre-verify check: 1 = peer is banned (on this node), drop without
 * verifying */
int ipfs_pubsub_sig_banned(struct IpfsNode *node, const char *peer) {
    if (peer == NULL)
        return 0;
    time_t now = time(NULL);
    int banned = 0;
    pthread_mutex_lock(&pubsub_sig_lock);
    for (int i = 0; i < PUBSUB_SIG_PEER_MAX; i++) {
        struct pubsub_sig_peer *e = &pubsub_sig_peers[i];
        if (e->used && e->node == node && e->banned_until > now && strcmp(e->peer, peer) == 0) {
            banned = 1;
            break;
        }
    }
    pthread_mutex_unlock(&pubsub_sig_lock);
    return banned;
}

/* record an invalid signature; returns 1 when this strike bans the peer */
int ipfs_pubsub_sig_strike(struct IpfsNode *node, const char *peer) {
    if (peer == NULL)
        return 0;
    time_t now = time(NULL);
    int banned_now = 0;
    pthread_mutex_lock(&pubsub_sig_lock);
    struct pubsub_sig_peer *e = pubsub_sig_find_locked(node, peer, now);
    if (e != NULL) {
        if (e->window_start + PUBSUB_SIG_STRIKE_WINDOW_SECS <= now) {
            e->window_start = now;
            e->strikes = 0;
        }
        e->strikes++;
        if (e->strikes >= PUBSUB_SIG_STRIKE_MAX && e->banned_until <= now) {
            e->banned_until = now + PUBSUB_SIG_BAN_SECS;
            banned_now = 1;
        }
    }
    pthread_mutex_unlock(&pubsub_sig_lock);
    return banned_now;
}

/* a valid publish clears the peer's slate */
void ipfs_pubsub_sig_reset(struct IpfsNode *node, const char *peer) {
    if (peer == NULL)
        return;
    pthread_mutex_lock(&pubsub_sig_lock);
    for (int i = 0; i < PUBSUB_SIG_PEER_MAX; i++) {
        struct pubsub_sig_peer *e = &pubsub_sig_peers[i];
        if (e->used && e->node == node && strcmp(e->peer, peer) == 0) {
            e->strikes = 0;
            e->window_start = 0;
            break;
        }
    }
    pthread_mutex_unlock(&pubsub_sig_lock);
}

uint64_t ipfs_pubsub_local_subscribe(struct IpfsNode *node, const char *topic) {
    if (topic == NULL || topic[0] == 0 || strlen(topic) >= 128)
        return 0;
    struct pubsub_local_sub *s = (struct pubsub_local_sub *)calloc(1, sizeof(*s));
    if (s == NULL)
        return 0;
    s->node = node;
    snprintf(s->topic, sizeof(s->topic), "%s", topic);
    pthread_mutex_init(&s->lock, NULL);
    pthread_cond_init(&s->cond, NULL);
    pthread_mutex_lock(&pubsub_local_lock);
    /* sweep unsubscribe tombstones whose readers have drained */
    struct pubsub_local_sub **pp = &pubsub_local_subs;
    while (*pp != NULL) {
        struct pubsub_local_sub *e = *pp;
        if (e->closed && e->refs == 0) {
            *pp = e->next;
            pthread_mutex_destroy(&e->lock);
            pthread_cond_destroy(&e->cond);
            free(e);
            continue;
        }
        pp = &e->next;
    }
    s->id = pubsub_local_next_id++;
    s->next = pubsub_local_subs;
    pubsub_local_subs = s;
    pthread_mutex_unlock(&pubsub_local_lock);
    libp2p_v2_logger_info("pubsub", "local subscriber %llu on %s\n",
                          (unsigned long long)s->id, s->topic);
    /* #49 phase 3: make the subscription visible to the mesh */
    ipfs_pubsub_announce_kick(node);
    return s->id;
}

/* blocking dequeue with timeout; returns 1 + malloc'd out/from, 0 on
 * timeout, -1 on bad handle. seqno_out (8 bytes) + has_seqno_out are
 * optional: the envelope's ORIGINAL seqno when the publisher supplied one. */
int64_t ipfs_pubsub_local_next(uint64_t sub_id, int64_t timeout_ms,
                               uint8_t **out, size_t *out_len, char **from_out,
                               uint8_t *seqno_out, int *has_seqno_out) {
    if (out == NULL || out_len == NULL)
        return -1;
    *out = NULL;
    *out_len = 0;
    if (from_out != NULL)
        *from_out = NULL;
    if (has_seqno_out != NULL)
        *has_seqno_out = 0;
    pthread_mutex_lock(&pubsub_local_lock);
    struct pubsub_local_sub *s = NULL;
    for (struct pubsub_local_sub *e = pubsub_local_subs; e != NULL; e = e->next)
        if (e->id == sub_id) { s = e; break; }
    if (s != NULL)
        s->refs++; /* hold across the wait — unsubscribe defers the free */
    pthread_mutex_unlock(&pubsub_local_lock);
    if (s == NULL)
        return -1; /* unknown handle (never existed or already reaped) */
    int rc;
    pthread_mutex_lock(&s->lock);
    while (s->head == NULL && !s->closed) {
        if (timeout_ms < 0) {
            pthread_cond_wait(&s->cond, &s->lock);
        } else {
            struct timespec ts;
            struct timeval tv;
            gettimeofday(&tv, NULL);
            ts.tv_sec = tv.tv_sec + timeout_ms / 1000;
            ts.tv_nsec = (tv.tv_usec + (timeout_ms % 1000) * 1000) * 1000;
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
            if (pthread_cond_timedwait(&s->cond, &s->lock, &ts) != 0) {
                break; /* timeout */
            }
        }
    }
    if (s->head == NULL) {
        /* kubo semantics (#49 re-eval): an unsubscribed sub answers next()
         * like a timeout (0), not an error (-1) — consumers loop on 0 */
        rc = 0;
    } else {
        struct pubsub_local_msg *m = s->head;
        s->head = m->next;
        if (s->head == NULL)
            s->tail = NULL;
        s->count--;
        *out = m->data;
        *out_len = m->data_len;
        if (from_out != NULL) {
            *from_out = (char *)malloc(strlen(m->from) + 1);
            if (*from_out != NULL)
                strcpy(*from_out, m->from);
        }
        if (m->has_seqno) {
            if (seqno_out != NULL)
                memcpy(seqno_out, m->seqno, 8);
            if (has_seqno_out != NULL)
                *has_seqno_out = 1;
        }
        free(m);
        rc = 1;
    }
    pthread_mutex_unlock(&s->lock);
    pthread_mutex_lock(&pubsub_local_lock);
    s->refs--;
    pthread_mutex_unlock(&pubsub_local_lock);
    return rc;
}

int64_t ipfs_pubsub_local_unsubscribe(uint64_t sub_id) {
    char dead_topic[128];
    struct IpfsNode *dead_node = NULL;
    int last_for_topic = 0;
    pthread_mutex_lock(&pubsub_local_lock);
    struct pubsub_local_sub **pp = &pubsub_local_subs;
    while (*pp != NULL) {
        if ((*pp)->id == sub_id) {
            struct pubsub_local_sub *dead = *pp;
            /* tombstone (#49 re-eval): keep the closed sub in the list so a
             * post-unsubscribe next() still resolves and answers 0 (kubo's
             * timeout semantics), and a blocked next() never loses its
             * struct mid-wait (the old unlink+free was a UAF). Reaped by
             * the sweep on the next subscribe once refs drain. */
            snprintf(dead_topic, sizeof(dead_topic), "%s", dead->topic);
            dead_node = dead->node;
            /* last local sub for this (node, topic)? then the mesh should
             * hear an unsubscribe (#49 slice 2c) */
            last_for_topic = 1;
            for (struct pubsub_local_sub *s = pubsub_local_subs; s != NULL; s = s->next)
                if (!s->closed && s->node == dead_node && strcmp(s->topic, dead_topic) == 0) {
                    last_for_topic = 0;
                    break;
                }
            pthread_mutex_lock(&dead->lock);
            dead->closed = 1;
            pthread_cond_broadcast(&dead->cond);
            /* drain remaining messages under the sub lock */
            struct pubsub_local_msg *m = dead->head;
            while (m != NULL) {
                struct pubsub_local_msg *n = m->next;
                free(m->data);
                free(m);
                m = n;
            }
            dead->head = dead->tail = NULL;
            dead->count = 0;
            pthread_mutex_unlock(&dead->lock);
            pthread_mutex_unlock(&pubsub_local_lock);
            if (last_for_topic)
                pubsub_announce_unsubscribe(dead_node, dead_topic);
            return 1;
        }
        pp = &(*pp)->next;
    }
    pthread_mutex_unlock(&pubsub_local_lock);
    return 0;
}

/* ---- #49 phase 3 slice 1: outbound meshsub streams + local-sub announce ----
 * go-pubsub's wire convention (comm.go): each side opens ONE outbound
 * /meshsub/1.1.0 stream per peer and only WRITES to it; RPCs arrive on the
 * PEER's outbound stream (our inbound). go-pubsub even declares a peer dead
 * when data arrives on its own outbound stream (handlePeerDead's probe
 * read). So: subscriptions we receive are recorded against the PEER, and
 * everything we send — local-sub announces (SUBSCRIBE+GRAFT) and hub
 * forwards of publishes — goes on OUR outbound stream to that peer, opened
 * on demand and reused. Forwarding back on the inbound stream is what made
 * kubo drop us ("unexpected message from peer", peer declared dead). */

struct pubsub_outbound_entry {
    struct IpfsNode *node;
    char peer[128];
    struct YamuxSession *session;   /* borrowed from the session registries */
    struct Libp2pV2Stream *stream;  /* owned; closed on drop */
    pthread_mutex_t write_lock;
    struct pubsub_outbound_entry *next;
};
static struct pubsub_outbound_entry *pubsub_outbound = NULL;
static pthread_mutex_t pubsub_outbound_lock = PTHREAD_MUTEX_INITIALIZER;

static void pubsub_outbound_drop(struct pubsub_outbound_entry *e) {
    pthread_mutex_lock(&pubsub_outbound_lock);
    struct pubsub_outbound_entry **pp = &pubsub_outbound;
    while (*pp != NULL && *pp != e)
        pp = &(*pp)->next;
    if (*pp != NULL)
        *pp = e->next;
    pthread_mutex_unlock(&pubsub_outbound_lock);
    libp2p_v2_logger_info("pubsub", "outbound: stream to %s closed\n", e->peer);
    e->stream->close(e->stream);
    pthread_mutex_destroy(&e->write_lock);
    free(e);
}

/* re-dial a peer whose session died (idle timeout, restart, partition):
 * the peerstore holds the address from the original connect/discovery.
 * Returns the fresh session (borrowed) or NULL. (#49 — the mesh must heal
 * itself; before this, a dead session silently ended pubsub with that peer
 * until something else re-dialed.) NOTE: blocks for the dial timeout on
 * the caller's thread (announce loop or inbound handler) — acceptable for
 * the mini-hub; async re-dial is #17b-proper territory. */
static pthread_mutex_t pubsub_redial_lock = PTHREAD_MUTEX_INITIALIZER;

static struct YamuxSession *pubsub_redial(struct IpfsNode *node, const char *peer) {
    if (node == NULL || node->peerstore == NULL || node->identity == NULL)
        return NULL;
    /* borrowed internal peer — never free (see swarm_connect's note) */
    struct Libp2pPeer *p = libp2p_peerstore_get_peer(node->peerstore, (const unsigned char *)peer, strlen(peer));
    if (p == NULL || p->addr_head == NULL || p->addr_head->item == NULL)
        return NULL;
    struct MultiAddress *ma = (struct MultiAddress *)p->addr_head->item;
    if (ma == NULL || ma->string == NULL)
        return NULL;
    /* dial_cached wants the base address without the /p2p/<id> suffix */
    char base[256];
    snprintf(base, sizeof(base), "%s", ma->string);
    char *p2p = strstr(base, "/p2p/");
    if (p2p != NULL)
        *p2p = 0;
    /* Serialize + re-check (#49 heal gate): concurrent announce passes
     * (loop + session-up kick) double-dialed, and two same-direction
     * sessions get superseded to death — both readers exited the same
     * second and the heal never converged. dial_cached's own cache check
     * races the same way, so the re-check must happen under our lock. */
    struct YamuxSession *session = NULL;
    pthread_mutex_lock(&pubsub_redial_lock);
    session = ipfs_v2_listen_session_find(node, peer);
    if (session == NULL)
        session = ipfs_v2_dial_session_find(node, peer);
    if (session == NULL &&
        ipfs_v2_dial_cached(base, peer, &node->identity->private_key, node, &session) != 0)
        session = NULL;
    pthread_mutex_unlock(&pubsub_redial_lock);
    if (session != NULL)
        libp2p_v2_logger_info("pubsub", "re-dialed %s on demand (session was gone)\n", peer);
    return session;
}

/* get-or-open the outbound meshsub stream to a peer. NULL when the peer has
 * no live v2 session or the negotiation fails. allow_redial != 0 permits a
 * BLOCKING re-dial from the peerstore address — announce-path only (the
 * kick/loop threads); the forward path runs on the inbound handler / HTTP
 * thread, where a dial timeout would stall message processing (observed as
 * moving mesh-gate failures 2026-12-05). */
static struct pubsub_outbound_entry *pubsub_outbound_get(struct IpfsNode *node, const char *peer, int allow_redial) {
    if (node == NULL || peer == NULL || peer[0] == 0 || strcmp(peer, "?") == 0)
        return NULL;
    pthread_mutex_lock(&pubsub_outbound_lock);
    for (struct pubsub_outbound_entry *e = pubsub_outbound; e != NULL; e = e->next) {
        if (e->node == node && strcmp(e->peer, peer) == 0) {
            pthread_mutex_unlock(&pubsub_outbound_lock);
            return e;
        }
    }
    pthread_mutex_unlock(&pubsub_outbound_lock);
    struct YamuxSession *session = ipfs_v2_listen_session_find(node, peer);
    if (session == NULL)
        session = ipfs_v2_dial_session_find(node, peer);
    if (session == NULL && allow_redial)
        session = pubsub_redial(node, peer);
    if (session == NULL)
        return NULL;
    struct Libp2pV2Stream *s = libp2p_yamux_stream_open(session);
    if (s == NULL)
        return NULL;
    char proto[128];
    proto[0] = 0;
    if (!libp2p_net_multistream_write_protocol(s, "/multistream/1.0.0\n") ||
        !libp2p_net_multistream_read_protocol(s, proto, sizeof(proto)) ||
        !libp2p_net_multistream_write_protocol(s, MESHSUB_ID "\n") ||
        !libp2p_net_multistream_read_protocol(s, proto, sizeof(proto)) ||
        strcmp(proto, MESHSUB_ID "\n") != 0) {
        s->close(s);
        return NULL;
    }
    struct pubsub_outbound_entry *e = (struct pubsub_outbound_entry *)calloc(1, sizeof(*e));
    if (e == NULL) {
        s->close(s);
        return NULL;
    }
    e->node = node;
    e->session = session;
    e->stream = s;
    snprintf(e->peer, sizeof(e->peer), "%s", peer);
    pthread_mutex_init(&e->write_lock, NULL);
    pthread_mutex_lock(&pubsub_outbound_lock);
    e->next = pubsub_outbound;
    pubsub_outbound = e;
    pthread_mutex_unlock(&pubsub_outbound_lock);
    libp2p_v2_logger_info("pubsub", "outbound: meshsub stream to %s open\n", peer);
    return e;
}

/* write one varint-framed RPC on the outbound stream; drops the entry on
 * failure so the next use reopens */
static int pubsub_outbound_write(struct pubsub_outbound_entry *e, const uint8_t *rpc, size_t rpc_len) {
    pthread_mutex_lock(&e->write_lock);
    int ok = pubsub_write_frame(e->stream, rpc, rpc_len);
    pthread_mutex_unlock(&e->write_lock);
    if (!ok)
        pubsub_outbound_drop(e);
    return ok;
}

/* per-(node, peer, topic) record of announced local subscriptions, for
 * re-announce dedup; the actual stream lives in pubsub_outbound */
struct pubsub_announce_entry {
    struct IpfsNode *node;
    char peer[128];
    char topic[128];
    struct pubsub_announce_entry *next;
};
static struct pubsub_announce_entry *pubsub_announce = NULL;
static pthread_mutex_t pubsub_announce_lock = PTHREAD_MUTEX_INITIALIZER;
#define PUBSUB_ANNOUNCE_MAX_NODES 8
static struct IpfsNode *pubsub_announce_nodes[PUBSUB_ANNOUNCE_MAX_NODES];
static size_t pubsub_announce_node_count = 0;
static int pubsub_announce_loop_started = 0;

static int pubsub_announce_send(struct IpfsNode *node, const char *peer, const char *topic) {
    struct pubsub_outbound_entry *o = pubsub_outbound_get(node, peer, 1); /* announce may re-dial */
    if (o == NULL)
        return 0;
    uint8_t buf[512];
    int l = gossipsub_encode_rpc_subscribe(topic, buf, sizeof(buf));
    if (l <= 0 || !pubsub_outbound_write(o, buf, (size_t)l))
        return 0;
    gossip_graft_t graft;
    memset(&graft, 0, sizeof(graft));
    snprintf(graft.topic_id, sizeof(graft.topic_id), "%s", topic);
    uint8_t gbuf[256];
    int gl = gossipsub_encode_graft(&graft, gbuf, sizeof(gbuf));
    if (gl > 0)
        pubsub_outbound_write(o, gbuf, (size_t)gl);
    return 1;
}

/* one announce pass for a node: re-send SUBSCRIBE for live (peer, topic)
 * records, create records + send for missing pairs */
static void pubsub_announce_pass(struct IpfsNode *node) {
    char ids[64][128];
    int n = ipfs_v2_listen_sessions_snapshot(node, ids, 64);
    n += ipfs_v2_dial_sessions_snapshot(node, ids + n, 64 - n);
    /* peers we have announced to before count even when their session is
     * GONE — sending to them re-dials on demand (#49 self-heal: after a
     * restart/partition the peer vanishes from the live snapshots, so a
     * live-sessions-only pass would never heal it). */
    pthread_mutex_lock(&pubsub_announce_lock);
    for (struct pubsub_announce_entry *e = pubsub_announce; e != NULL && n < 64; e = e->next) {
        if (e->node != node)
            continue;
        int known = 0;
        for (int i = 0; i < n; i++)
            if (strcmp(ids[i], e->peer) == 0) { known = 1; break; }
        if (!known) {
            snprintf(ids[n], 128, "%s", e->peer);
            n++;
        }
    }
    pthread_mutex_unlock(&pubsub_announce_lock);
    if (n == 0)
        return;
    /* this node's live local-sub topics */
    char topics[64][128];
    size_t nt = 0;
    pthread_mutex_lock(&pubsub_local_lock);
    for (struct pubsub_local_sub *s = pubsub_local_subs; s != NULL && nt < 64; s = s->next) {
        if (s->closed || s->node != node)
            continue;
        int seen = 0;
        for (size_t i = 0; i < nt; i++)
            if (strcmp(topics[i], s->topic) == 0) { seen = 1; break; }
        if (!seen) {
            snprintf(topics[nt], 128, "%s", s->topic);
            nt++;
        }
    }
    pthread_mutex_unlock(&pubsub_local_lock);
    if (nt == 0)
        return;
    for (int i = 0; i < n; i++) {
        for (size_t t = 0; t < nt; t++) {
            int have = 0;
            pthread_mutex_lock(&pubsub_announce_lock);
            for (struct pubsub_announce_entry *e = pubsub_announce; e != NULL; e = e->next) {
                if (e->node == node && strcmp(e->peer, ids[i]) == 0 && strcmp(e->topic, topics[t]) == 0) {
                    have = 1;
                    break;
                }
            }
            pthread_mutex_unlock(&pubsub_announce_lock);
            /* (re)send either way: remote state can be wiped, the same
             * reason the CLI sub re-announces */
            if (!pubsub_announce_send(node, ids[i], topics[t]))
                continue;
            if (!have) {
                struct pubsub_announce_entry *e = (struct pubsub_announce_entry *)calloc(1, sizeof(*e));
                if (e == NULL)
                    continue;
                e->node = node;
                snprintf(e->peer, sizeof(e->peer), "%s", ids[i]);
                snprintf(e->topic, sizeof(e->topic), "%s", topics[t]);
                pthread_mutex_lock(&pubsub_announce_lock);
                e->next = pubsub_announce;
                pubsub_announce = e;
                pthread_mutex_unlock(&pubsub_announce_lock);
                libp2p_v2_logger_info("pubsub", "announce: subscribed to %s on mesh peer %s\n",
                                      topics[t], ids[i]);
            }
        }
    }
}

static void *pubsub_announce_loop(void *arg) {
    (void)arg;
    for (;;) {
        sleep(60);
        pthread_mutex_lock(&pubsub_announce_lock);
        size_t nc = pubsub_announce_node_count;
        struct IpfsNode *nodes[PUBSUB_ANNOUNCE_MAX_NODES];
        memcpy(nodes, pubsub_announce_nodes, sizeof(nodes));
        pthread_mutex_unlock(&pubsub_announce_lock);
        for (size_t i = 0; i < nc; i++)
            pubsub_announce_pass(nodes[i]);
    }
    return NULL;
}

struct pubsub_announce_kick_arg { struct IpfsNode *node; };
static void *pubsub_announce_kick_thread(void *arg) {
    pubsub_announce_pass(((struct pubsub_announce_kick_arg *)arg)->node);
    free(arg);
    return NULL;
}

/* last local sub for (node, topic) went away: tell every announced peer
 * (unsubscribe RPC on our outbound stream) and drop the announce records
 * so the periodic pass stops re-announcing (#49 slice 2c). */
static void pubsub_announce_unsubscribe(struct IpfsNode *node, const char *topic) {
    if (node == NULL || topic == NULL)
        return;
    uint8_t buf[512];
    int l = gossipsub_encode_rpc_unsubscribe(topic, buf, sizeof(buf));
    for (;;) {
        struct pubsub_announce_entry *hit = NULL;
        pthread_mutex_lock(&pubsub_announce_lock);
        struct pubsub_announce_entry **pp = &pubsub_announce;
        while (*pp != NULL) {
            if ((*pp)->node == node && strcmp((*pp)->topic, topic) == 0) {
                hit = *pp;
                *pp = hit->next;
                break;
            }
            pp = &(*pp)->next;
        }
        pthread_mutex_unlock(&pubsub_announce_lock);
        if (hit == NULL)
            break;
        if (l > 0) {
            struct pubsub_outbound_entry *o = pubsub_outbound_get(node, hit->peer, 0);
            if (o != NULL)
                pubsub_outbound_write(o, buf, (size_t)l);
        }
        libp2p_v2_logger_info("pubsub", "announce: unsubscribed from %s on mesh peer %s\n",
                              topic, hit->peer);
        free(hit);
    }
}

/* kick the announce machinery for a node's local subscriptions: register the
 * node for the periodic pass (started lazily) and run one pass now, off the
 * caller's thread (stream opens block on handshakes). Offline nodes have no
 * sessions; the pass is a cheap no-op for them. */
void ipfs_pubsub_announce_kick(struct IpfsNode *node) {
    if (node == NULL)
        return;
    pthread_mutex_lock(&pubsub_announce_lock);
    int known = 0;
    for (size_t i = 0; i < pubsub_announce_node_count; i++)
        if (pubsub_announce_nodes[i] == node) { known = 1; break; }
    if (!known && pubsub_announce_node_count < PUBSUB_ANNOUNCE_MAX_NODES)
        pubsub_announce_nodes[pubsub_announce_node_count++] = node;
    int start_loop = !pubsub_announce_loop_started;
    if (start_loop)
        pubsub_announce_loop_started = 1;
    pthread_mutex_unlock(&pubsub_announce_lock);
    if (start_loop) {
        pthread_t tid;
        if (pthread_create(&tid, NULL, pubsub_announce_loop, NULL) == 0)
            pthread_detach(tid);
    }
    struct pubsub_announce_kick_arg *a = (struct pubsub_announce_kick_arg *)malloc(sizeof(*a));
    if (a != NULL) {
        a->node = node;
        pthread_t tid;
        if (pthread_create(&tid, NULL, pubsub_announce_kick_thread, a) == 0)
            pthread_detach(tid);
        else
            free(a);
    }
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


/* ---- mini-hub: topic subscription registry for inbound meshsub streams --
 * Lets a c-ipfs daemon relay publishes between its direct gossipsub
 * clients (subscribe on the daemon, publish to the daemon, the daemon
 * forwards verified publishes to every other subscriber of the topic).
 * Full mesh management (heartbeat/scoring) is #17b; this is the
 * forwarding core. */
struct pubsub_hub_entry {
    struct IpfsNode *node;  /* the node whose inbound stream registered this */
    struct Stream *stream;
    char topic[128];
    char peer[128];
    struct pubsub_hub_entry *next;
};
static struct pubsub_hub_entry *pubsub_hub = NULL;
static pthread_mutex_t pubsub_hub_lock = PTHREAD_MUTEX_INITIALIZER;

static void pubsub_hub_subscribe(struct IpfsNode *node, struct Stream *stream, const uint8_t *topic, size_t topic_len, const char *peer) {
    if (topic == NULL || topic_len == 0 || topic_len >= 128)
        return;
    pthread_mutex_lock(&pubsub_hub_lock);
    /* bounds (#49 slice 2b): a malicious peer subscribing to endless
     * topics must not grow our memory without limit — per-node cap plus a
     * per-(node,peer) cap; over-cap subscribes are ignored (kubo
     * scores/bans; our slice-2 answer is a hard bound). */
    size_t total = 0, for_peer = 0;
    for (struct pubsub_hub_entry *e = pubsub_hub; e != NULL; e = e->next) {
        if (e->node != node)
            continue;
        total++;
        if (peer != NULL && strcmp(e->peer, peer) == 0)
            for_peer++;
    }
    if (total >= 4096 || for_peer >= 64) {
        pthread_mutex_unlock(&pubsub_hub_lock);
        libp2p_v2_logger_info("pubsub", "hub: subscription from %s IGNORED (caps: total=%zu peer=%zu)\n",
                              peer ? peer : "?", total, for_peer);
        return;
    }
    for (struct pubsub_hub_entry *e = pubsub_hub; e != NULL; e = e->next) {
        if (e->node == node && e->stream == stream && strlen(e->topic) == topic_len &&
            memcmp(e->topic, topic, topic_len) == 0) {
            pthread_mutex_unlock(&pubsub_hub_lock);
            return; /* already registered */
        }
    }
    struct pubsub_hub_entry *e = (struct pubsub_hub_entry *)calloc(1, sizeof(*e));
    if (e != NULL) {
        e->node = node;
        e->stream = stream;
        memcpy(e->topic, topic, topic_len);
        if (peer != NULL)
            snprintf(e->peer, sizeof(e->peer), "%s", peer);
        e->next = pubsub_hub;
        pubsub_hub = e;
        libp2p_v2_logger_info("pubsub", "hub: subscriber registered for %s\n", e->topic);
    }
    pthread_mutex_unlock(&pubsub_hub_lock);
}

static void pubsub_hub_drop_stream(struct Stream *stream) {
    pthread_mutex_lock(&pubsub_hub_lock);
    struct pubsub_hub_entry **pp = &pubsub_hub;
    while (*pp != NULL) {
        if ((*pp)->stream == stream) {
            struct pubsub_hub_entry *dead = *pp;
            *pp = dead->next;
            free(dead);
        } else {
            pp = &(*pp)->next;
        }    }
    pthread_mutex_unlock(&pubsub_hub_lock);
}

/* a peer sent SubOpts{subscribe:false} for a topic: drop the matching hub
 * entries so we stop forwarding to it (#49 slice 2c) */
static void pubsub_hub_unsubscribe(struct Stream *stream, const uint8_t *topic, size_t topic_len) {
    if (topic == NULL || topic_len == 0)
        return;
    pthread_mutex_lock(&pubsub_hub_lock);
    struct pubsub_hub_entry **pp = &pubsub_hub;
    while (*pp != NULL) {
        struct pubsub_hub_entry *e = *pp;
        if (e->stream == stream && strlen(e->topic) == topic_len &&
            memcmp(e->topic, topic, topic_len) == 0) {
            *pp = e->next;
            free(e);
        } else {
            pp = &e->next;
        }
    }
    pthread_mutex_unlock(&pubsub_hub_lock);
}

/* forward a verified publish RPC verbatim to every DISTINCT peer subscribed
 * to the topic (except exclude_peer), on OUR outbound meshsub stream to that
 * peer. go-pubsub reads RPCs only from the peer's outbound stream — writing
 * back on the inbound stream the subscription arrived on gets the peer
 * declared dead ("unexpected message from peer", comm.go handlePeerDead).
 * Failed writes drop the outbound entry; the next use reopens it. */
static void pubsub_hub_forward_peers(struct IpfsNode *node, const char *exclude_peer,
                                     const uint8_t *rpc, size_t rpc_len,
                                     const uint8_t *topic, size_t topic_len) {
    if (node == NULL || topic == NULL || topic_len == 0)
        return;
    char peers[64][128];
    size_t np = 0;
    pthread_mutex_lock(&pubsub_hub_lock);
    for (struct pubsub_hub_entry *e = pubsub_hub; e != NULL && np < 64; e = e->next) {
        if (e->node != node)
            continue; /* forward only within the receiving node's mesh */
        if (strlen(e->topic) != topic_len || memcmp(e->topic, topic, topic_len) != 0)
            continue;
        if (exclude_peer != NULL && strcmp(e->peer, exclude_peer) == 0)
            continue;
        int seen = 0;
        for (size_t i = 0; i < np; i++)
            if (strcmp(peers[i], e->peer) == 0) { seen = 1; break; }
        if (!seen) {
            snprintf(peers[np], 128, "%s", e->peer);
            np++;
        }
    }
    pthread_mutex_unlock(&pubsub_hub_lock);
    for (size_t i = 0; i < np; i++) {
        struct pubsub_outbound_entry *o = pubsub_outbound_get(node, peers[i], 0);
        if (o == NULL)
            continue;
        if (pubsub_outbound_write(o, rpc, rpc_len))
            libp2p_v2_logger_info("pubsub", "hub: forwarded %zu bytes on %.*s to %s\n",
                                  rpc_len, (int)topic_len, topic, peers[i]);
    }
}

int ipfs_pubsub_handle_message(const struct StreamMessage *msg, struct Stream *stream, void *protocol_context) {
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
                if (ipfs_pubsub_sig_banned((struct IpfsNode *)protocol_context, peer)) {
                    /* slice 2d: banned peer — drop BEFORE the RSA verify;
                     * the verify is the CPU cost the ban exists to avoid */
                    libp2p_v2_logger_info("pubsub", "DROPPED publish on %.*s via %s: peer banned (invalid-sig flood)\n",
                                          (int)tl, topic, peer);
                } else if (!gossipsub_parse_rpc_first_message(cur->data, cur->data_size, &mbytes, &mlen) ||
                    !gossipsub_verify_message_bytes(mbytes, mlen)) {
                    if (ipfs_pubsub_sig_strike((struct IpfsNode *)protocol_context, peer))
                        libp2p_v2_logger_info("pubsub", "peer %s BANNED for %ds after %d invalid signatures in %ds\n",
                                              peer, PUBSUB_SIG_BAN_SECS, PUBSUB_SIG_STRIKE_MAX, PUBSUB_SIG_STRIKE_WINDOW_SECS);
                    libp2p_v2_logger_info("pubsub", "DROPPED message on %.*s via %s: signature invalid\n",
                                          (int)tl, topic, peer);
                } else {
                    ipfs_pubsub_sig_reset((struct IpfsNode *)protocol_context, peer);
                    libp2p_v2_logger_info("pubsub", "message on %.*s (%zu bytes) via %s: %.*s\n",
                                          (int)tl, topic, dl, peer, (int)(dl > 120 ? 120 : dl), data);
                    if (pubsub_seen_check_add((struct IpfsNode *)protocol_context, from, fl, mbytes, mlen)) {
                        libp2p_v2_logger_info("pubsub", "duplicate (from,seqno) on %.*s via %s — not forwarded/delivered\n",
                                              (int)tl, topic, peer);
                    } else {
                    pubsub_hub_forward_peers((struct IpfsNode *)protocol_context, peer,
                                             cur->data, cur->data_size, topic, tl);
                    /* Local delivery carries the ORIGINATOR (envelope from,
                     * base58) and the envelope's original seqno — delivering
                     * with the transport peer rewrote attribution at every
                     * relay hop (hop-2 finding, #49 phase 3). */
                    {
                        char origin[128];
                        const char *originator = peer;
                        unsigned char b58_buf[96];
                        unsigned char *b58_ptr = b58_buf;
                        size_t b58_len = sizeof(b58_buf);
                        if (from != NULL && fl > 0 &&
                            multiaddr_encoding_base58_encode(from, fl, &b58_ptr, &b58_len) &&
                            b58_len > 0 && b58_len < sizeof(origin)) {
                            memcpy(origin, b58_buf, b58_len);
                            origin[b58_len] = 0;
                            originator = origin;
                        }
                        uint8_t oseq[8];
                        int ohas = gossipsub_parse_message_seqno(mbytes, mlen, oseq);
                        pubsub_local_deliver((struct IpfsNode *)protocol_context, topic, tl, data, dl, originator, ohas ? oseq : NULL);
                    }
                    /* #37b bridge: nostr event JSON published on the "nostr"
                     * topic feeds the node's event store. Inbound only — the
                     * store never re-originates to gossipsub, so no loops;
                     * hub forwarding above already relays to subscribers.
                     * store_put validates (id + schnorr); invalid drops. */
                    if (tl == 5 && memcmp(topic, "nostr", 5) == 0 &&
                        protocol_context != NULL && dl > 0 && dl <= NOSTR_STORE_MAX_EVENT) {
                        struct NostrStore *store =
                            ipfs_node_nostr_store((struct IpfsNode *)protocol_context);
                        if (store != NULL) {
                            char *ev = (char *)malloc(dl + 1);
                            if (ev != NULL) {
                                memcpy(ev, data, dl);
                                ev[dl] = '\0';
                                if (ipfs_nostr_store_put(store, ev) == 1)
                                    libp2p_v2_logger_info("pubsub", "nostr bridge: stored event from %s\n", peer);
                                free(ev);
                            }
                        }
                    }
                    }
                }
            }
            else if (kind == 2) {
                /* control-size bound (#49 slice 2b; kubo
                 * WithMaxControlMessageSize = 64KiB): an oversized
                 * subscription RPC is dropped, not parsed into the hub */
                if (cur->data_size > 65536) {
                    libp2p_v2_logger_info("pubsub", "DROPPED oversize control RPC (%zu bytes) from %s\n",
                                          cur->data_size, peer);
                } else {
                const uint8_t *stopic = NULL;
                size_t stopic_len = 0;
                int sub_flag = 0;
                if (gossipsub_parse_rpc_subopts(cur->data, cur->data_size, &stopic, &stopic_len, &sub_flag)) {
                    if (sub_flag) {
                        pubsub_hub_subscribe((struct IpfsNode *)protocol_context, stream, stopic, stopic_len, peer);
                        libp2p_v2_logger_info("pubsub", "subscription update from %s\n", peer);
                    } else {
                        /* subscribe:false — drop the hub entries for this
                         * (stream, topic) so we stop forwarding (#49 2c) */
                        pubsub_hub_unsubscribe(stream, stopic, stopic_len);
                        libp2p_v2_logger_info("pubsub", "unsubscribe from %s\n", peer);
                    }
                }
                }
            }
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
    pubsub_hub_drop_stream(stream);
    return 1;
}


/* ---- daemon-side pubsub API support (#27 pubsub routes) ---------------- */

/* Build a signed gossipsub publish RPC without sending it anywhere. */
int ipfs_pubsub_build_signed_rpc(struct IpfsNode *node, const char *topic,
                                 const uint8_t *data, size_t data_len,
                                 uint8_t **out_rpc, size_t *out_rpc_len) {
    size_t from_cap = multiaddr_encoding_base58_decode_max_size((const unsigned char *)node->identity->peer->id);
    unsigned char *from = (unsigned char *)malloc(from_cap);
    size_t from_len = from_cap;
    if (from == NULL ||
        !multiaddr_encoding_base58_decode(node->identity->peer->id, strlen(node->identity->peer->id), &from, &from_len)) {
        free(from);
        return 0;
    }
    uint64_t sq = ((uint64_t)time(NULL) << 16) ^ (uint64_t)rand();
    uint8_t seqno[8];
    for (int i = 0; i < 8; i++)
        seqno[i] = (uint8_t)(sq >> (56 - 8 * i));
    uint8_t *signable = (uint8_t *)malloc(data_len + strlen(topic) + from_len + 96);
    int sl = gossipsub_encode_signable(from, from_len, data, data_len, seqno, topic,
                                       signable, data_len + strlen(topic) + from_len + 96);
    unsigned char *sig = NULL;
    size_t sig_len = 0;
    if (sl <= 0 ||
        !repo_config_identity_sign(node->identity, signable, (size_t)sl, &sig, &sig_len)) {
        free(signable);
        free(from);
        return 0;
    }
    free(signable);
    /* TEST HOOK (#49 slice 2d gate): IPFS_PUBSUB_CORRUPT_SIG=1 flips one
     * signature byte so the mesh gate can drive the invalid-signature
     * strike/ban path with real wire traffic. Never set in production. */
    {
        const char *corrupt = getenv("IPFS_PUBSUB_CORRUPT_SIG");
        if (corrupt != NULL && corrupt[0] == '1' && sig_len > 0)
            sig[sig_len / 2] ^= 0xff;
    }
    struct PublicKey pubkey;
    if (!repo_config_identity_public_key(node->identity, &pubkey)) {
        free(sig); free(from);
        return 0;
    }
    size_t key_cap = libp2p_crypto_public_key_protobuf_encode_size(&pubkey);
    unsigned char *key_pb = (unsigned char *)malloc(key_cap);
    size_t key_len = 0;
    if (key_pb == NULL ||
        !libp2p_crypto_public_key_protobuf_encode(&pubkey, key_pb, key_cap, &key_len)) {
        free(key_pb); free(sig); free(from);
        return 0;
    }
    size_t msg_cap = from_len + data_len + strlen(topic) + sig_len + key_len + 96;
    uint8_t *msg = (uint8_t *)malloc(msg_cap);
    int ml = gossipsub_encode_message(from, from_len, data, data_len, seqno, topic,
                                      sig, sig_len, key_pb, key_len, msg, msg_cap);
    size_t rpc_cap = (size_t)ml + 64;
    uint8_t *rpc = (uint8_t *)malloc(rpc_cap);
    int rl = ml > 0 ? gossipsub_encode_rpc_publish(msg, (size_t)ml, rpc, rpc_cap) : -1;
    free(msg); free(key_pb); free(sig); free(from);
    if (rl <= 0) {
        free(rpc);
        return 0;
    }
    *out_rpc = rpc;
    *out_rpc_len = (size_t)rl;
    return 1;
}

/* Publish into the daemon's hub: every subscriber of the topic receives it.
 * Returns the number of subscribers reached. */
int ipfs_pubsub_hub_publish(struct IpfsNode *node, const char *topic, const uint8_t *data, size_t data_len) {
    uint8_t *rpc = NULL;
    size_t rpc_len = 0;
    if (!ipfs_pubsub_build_signed_rpc(node, topic, data, data_len, &rpc, &rpc_len))
        return -1;
    /* mark our own publish seen so a mesh echo of it is deduped */
    {
        const uint8_t *t = NULL, *d = NULL, *f = NULL, *mb = NULL;
        size_t tl = 0, dl = 0, fx = 0, ml = 0;
        if (gossipsub_parse_rpc(rpc, rpc_len, &t, &tl, &d, &dl, &f, &fx) == 1 &&
            gossipsub_parse_rpc_first_message(rpc, rpc_len, &mb, &ml))
            pubsub_seen_check_add(node, f, fx, mb, ml);
    }
    pubsub_hub_forward_peers(node, NULL, rpc, rpc_len, (const uint8_t *)topic, strlen(topic));
    /* local subscribers hear local publishes too (kubo semantics); from =
     * our own peer id, seqno = the one build_signed_rpc just generated */
    {
        const char *self = (node != NULL && node->identity != NULL && node->identity->peer != NULL)
                               ? node->identity->peer->id : "?";
        uint8_t sq[8];
        int has = 0;
        const uint8_t *mb2 = NULL;
        size_t ml2 = 0;
        if (gossipsub_parse_rpc_first_message(rpc, rpc_len, &mb2, &ml2) &&
            gossipsub_parse_message_seqno(mb2, ml2, sq))
            has = 1;
        pubsub_local_deliver(node, (const uint8_t *)topic, strlen(topic), data, data_len, self,
                             has ? sq : NULL);
    }
    free(rpc);
    return 0;
}

/* kubo-shaped snapshots (#49): {"Strings":[...]} like kubo's pubsub ls/peers */
/* node != NULL scopes both listings to that node's mesh + subscriptions
 * (#49 wire-routing: the FFI serves N nodes from one process). */
int ipfs_pubsub_hub_topics_strings_json(struct IpfsNode *node, char *out, size_t cap) {
    size_t o = 0;
    o += snprintf(out + o, cap - o, "{\"Strings\":[");
    pthread_mutex_lock(&pubsub_hub_lock);
    int first = 1;
    for (struct pubsub_hub_entry *e = pubsub_hub; e != NULL; e = e->next) {
        if (node != NULL && e->node != node)
            continue;
        /* unique topics only */
        int dup = 0;
        for (struct pubsub_hub_entry *p = pubsub_hub; p != e; p = p->next)
            if ((node == NULL || p->node == node) && strcmp(p->topic, e->topic) == 0) { dup = 1; break; }
        if (dup)
            continue;
        o += snprintf(out + o, cap - o, "%s\"%s\"", first ? "" : ",", e->topic);
        first = 0;
    }
    pthread_mutex_unlock(&pubsub_hub_lock);
    /* local subscriptions are topics too */
    pthread_mutex_lock(&pubsub_local_lock);
    for (struct pubsub_local_sub *s = pubsub_local_subs; s != NULL; s = s->next) {
        if (node != NULL && s->node != node)
            continue;
        int dup = 0;
        for (struct pubsub_hub_entry *p = pubsub_hub; p != NULL; p = p->next)
            if ((node == NULL || p->node == node) && strcmp(p->topic, s->topic) == 0) { dup = 1; break; }
        for (struct pubsub_local_sub *p = pubsub_local_subs; !dup && p != s; p = p->next)
            if ((node == NULL || p->node == node) && strcmp(p->topic, s->topic) == 0) { dup = 1; break; }
        if (dup)
            continue;
        o += snprintf(out + o, cap - o, "%s\"%s\"", first ? "" : ",", s->topic);
        first = 0;
    }
    pthread_mutex_unlock(&pubsub_local_lock);
    snprintf(out + o, cap - o, "]}");
    return 1;
}

int ipfs_pubsub_hub_peers_strings_json(struct IpfsNode *node, const char *topic, char *out, size_t cap) {
    size_t o = 0;
    o += snprintf(out + o, cap - o, "{\"Strings\":[");
    pthread_mutex_lock(&pubsub_hub_lock);
    int first = 1;
    for (struct pubsub_hub_entry *e = pubsub_hub; e != NULL; e = e->next) {
        if (node != NULL && e->node != node)
            continue;
        if (topic != NULL && strcmp(e->topic, topic) != 0)
            continue;
        if (e->peer[0] == 0 || strcmp(e->peer, "?") == 0)
            continue;
        o += snprintf(out + o, cap - o, "%s\"%s\"", first ? "" : ",", e->peer);
        first = 0;
    }
    pthread_mutex_unlock(&pubsub_hub_lock);
    snprintf(out + o, cap - o, "]}");
    return 1;
}

/* collect the node's subscription topics (hub-registered + local subs,
 * deduped) into topics[][128]; returns the count. */
size_t ipfs_pubsub_topics_collect(struct IpfsNode *node, char (*topics)[128], size_t max) {
    size_t n = 0;
    pthread_mutex_lock(&pubsub_hub_lock);
    for (struct pubsub_hub_entry *e = pubsub_hub; e != NULL && n < max; e = e->next) {
        if (node != NULL && e->node != node)
            continue;
        int seen = 0;
        for (size_t i = 0; i < n; i++)
            if (strcmp(topics[i], e->topic) == 0) { seen = 1; break; }
        if (!seen) {
            snprintf(topics[n], 128, "%s", e->topic);
            n++;
        }
    }
    pthread_mutex_unlock(&pubsub_hub_lock);
    pthread_mutex_lock(&pubsub_local_lock);
    for (struct pubsub_local_sub *s = pubsub_local_subs; s != NULL && n < max; s = s->next) {
        if (node != NULL && s->node != node)
            continue;
        if (s->closed)
            continue;
        int seen = 0;
        for (size_t i = 0; i < n; i++)
            if (strcmp(topics[i], s->topic) == 0) { seen = 1; break; }
        if (!seen) {
            snprintf(topics[n], 128, "%s", s->topic);
            n++;
        }
    }
    pthread_mutex_unlock(&pubsub_local_lock);
    return n;
}

/* JSON snapshots for the API: {"Topics":[...]} and {"Peers":{topic:[ids]}} */
int ipfs_pubsub_hub_topics_json(struct IpfsNode *node, char *out, size_t cap) {
    char topics[64][128];
    size_t n = ipfs_pubsub_topics_collect(node, topics, 64);
    size_t o = 0;
    o += snprintf(out + o, cap - o, "{\"Topics\":[");
    for (size_t i = 0; i < n && o < cap; i++)
        o += snprintf(out + o, cap - o, "%s\"%s\"", i ? "," : "", topics[i]);
    if (o < cap)
        snprintf(out + o, cap - o, "]}");
    return 1;
}

int ipfs_pubsub_hub_peers_json(struct IpfsNode *node, char *out, size_t cap) {
    size_t o = 0;
    o += snprintf(out + o, cap - o, "{\"Peers\":{");
    pthread_mutex_lock(&pubsub_hub_lock);
    int firstt = 1;
    for (struct pubsub_hub_entry *e = pubsub_hub; e != NULL; e = e->next) {
        if (node != NULL && e->node != node)
            continue;
        int seen = 0;
        for (struct pubsub_hub_entry *p = pubsub_hub; p != e; p = p->next)
            if ((node == NULL || p->node == node) && strcmp(p->topic, e->topic) == 0) { seen = 1; break; }
        if (seen)
            continue;
        o += snprintf(out + o, cap - o, "%s\"%s\":[", firstt ? "" : ",", e->topic);
        firstt = 0;
        int firstp = 1;
        for (struct pubsub_hub_entry *p = pubsub_hub; p != NULL; p = p->next)
            if ((node == NULL || p->node == node) && strcmp(p->topic, e->topic) == 0 && p->peer[0] != '\0')
                o += snprintf(out + o, cap - o, "%s\"%s\"", firstp ? "" : ",", p->peer), firstp = 0;
        o += snprintf(out + o, cap - o, "]");
    }
    pthread_mutex_unlock(&pubsub_hub_lock);
    snprintf(out + o, cap - o, "}}");
    return 1;
}

struct Libp2pProtocolHandler *ipfs_pubsub_build_protocol_handler(struct IpfsNode *node) {
    struct Libp2pProtocolHandler *handler = (struct Libp2pProtocolHandler *)malloc(sizeof(struct Libp2pProtocolHandler));
    if (handler != NULL) {
        handler->context = node;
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
    ipfs_v2_yamux_keepalive_default(session);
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

int ipfs_pubsub_pub_data(struct IpfsNode *node, const char *multiaddr, const char *topic,
                         const uint8_t *message, size_t message_len) {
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
    int sl = gossipsub_encode_signable(from, from_len, message, message_len,
                                       seqno, topic, signable, sizeof(signable));
    unsigned char *sig = NULL;
    size_t sig_len = 0;
    if (sl <= 0 ||
        !repo_config_identity_sign(node->identity, signable, (size_t)sl, &sig, &sig_len)) {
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
        if (f) {
            if (node->identity->private_key.key_type == KEYTYPE_ED25519)
                fwrite(node->identity->private_key.ed25519.pub, 1, 32, f);
            else
                fwrite(node->identity->private_key.rsa.public_key_der, 1, node->identity->private_key.rsa.public_key_length, f);
            fclose(f);
        }
    }

    /* key = libp2p public key protobuf */
    struct PublicKey pubkey;
    if (!repo_config_identity_public_key(node->identity, &pubkey)) {
        free(sig);
        free(from);
        s->close(s);
        libp2p_yamux_session_free(session);
        return 0;
    }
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
    int ml = gossipsub_encode_message(from, from_len, message, message_len,
                                      seqno, topic, sig, sig_len, key_pb, key_len, msgbuf, sizeof(msgbuf));
    int rl = ml > 0 ? gossipsub_encode_rpc_publish(msgbuf, (size_t)ml, rpcbuf, sizeof(rpcbuf)) : -1;

    /* subscribe first so the peer meshes us, then publish */
    static uint8_t subbuf[512];
    int subl = gossipsub_encode_rpc_subscribe(topic, subbuf, sizeof(subbuf));
    int ok = subl > 0 && pubsub_write_frame(s, subbuf, (size_t)subl) &&
             rl > 0 && pubsub_write_frame(s, rpcbuf, (size_t)rl);
    if (ok) {
        libp2p_v2_logger_info("pubsub", "published %zu bytes on %s\n", message_len, topic);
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

/* verified-payload callback: return nonzero to stop listening */
typedef int (*ipfs_pubsub_payload_cb)(const uint8_t *data, size_t data_len, void *ctx);

/* Shared stop/delivery state for sub_ex: verified publishes can arrive on
 * the client's own stream (reader thread) OR on accepted inbound streams
 * (the hub's outbound-stream forwarding, #49 phase 3), so the cb runs on
 * reader threads and any thread whose cb returns nonzero signals stop. The
 * calling thread waits on the condvar with the deadline — the old design
 * ran the cb from a blocking read on the main stream, which both missed
 * accept-thread deliveries and could park past the deadline forever.
 * Heap-allocated and deliberately leaked: detached reader threads may
 * outlive sub_ex's return by a few instructions (the CLI exits right
 * after). */
struct pubsub_listen_state {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    int stop;
    ipfs_pubsub_payload_cb cb;
    void *ctx;
};

static void pubsub_listen_deliver(struct pubsub_listen_state *ls, const uint8_t *d, size_t dl) {
    if (ls == NULL || ls->cb == NULL)
        return;
    if (ls->cb(d, dl, ls->ctx)) {
        pthread_mutex_lock(&ls->lock);
        ls->stop = 1;
        pthread_cond_signal(&ls->cond);
        pthread_mutex_unlock(&ls->lock);
    }
}

/* Accept loop for the sub client: kubo delivers mesh traffic on ITS OWN
 * outbound streams, so we must accept and read them (the yamux layer
 * already SYN-ACKs; without a reader the delivery never lands). The hub's
 * outbound-stream forwarding (#49 phase 3) delivers here too, so the
 * client's callback must run on this path — printing instead of invoking it
 * is what broke `name resolve --pubsub` when the hub moved forwarding onto
 * its own outbound streams. */
struct pubsub_accept_arg {
    struct YamuxSession *session;
    struct IpfsNode *node;
    struct pubsub_listen_state *ls;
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
            int pkind = gossipsub_parse_rpc(frame, fl, &t, &tl, &d, &dl, &f, &fx);
            if (libp2p_debug_scope_enabled("pubsub"))
                libp2p_v2_logger_info("pubsub", "accept: frame %zu bytes kind=%d dl=%zu\n", fl, pkind, dl);
            if (pkind == 1) {
                /* strict signature policy: deliver verified publishes only */
                const uint8_t *mbytes = NULL;
                size_t mlen = 0;
                if (gossipsub_parse_rpc_first_message(frame, fl, &mbytes, &mlen) &&
                    gossipsub_verify_message_bytes(mbytes, mlen)) {
                    pubsub_listen_deliver(pa->ls, d, dl);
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

int ipfs_pubsub_pub(struct IpfsNode *node, const char *multiaddr, const char *topic, const char *message) {
    if (message == NULL)
        return 0;
    return ipfs_pubsub_pub_data(node, multiaddr, topic, (const uint8_t *)message, strlen(message));
}

/* reader for the client's own outbound stream: verified publishes go to the
 * shared listen state; IHAVE digests get the leaf-node IWANT pull (#17b-lite) */
struct pubsub_mainread_arg {
    struct Libp2pV2Stream *s;
    char topic[128];
    struct pubsub_listen_state *ls;
};

static void *pubsub_mainread_thread(void *arg) {
    struct pubsub_mainread_arg *ma = (struct pubsub_mainread_arg *)arg;
    uint8_t frame[65536];
    for (;;) {
        size_t fl = 0;
        if (!pubsub_read_frame(ma->s, frame, sizeof(frame), &fl))
            return NULL;
        const uint8_t *t = NULL, *d = NULL, *f = NULL;
        size_t tl = 0, dl = 0, fx = 0;
        if (gossipsub_parse_rpc(frame, fl, &t, &tl, &d, &dl, &f, &fx) == 1) {
            /* strict signature policy: deliver verified publishes only */
            const uint8_t *mbytes = NULL;
            size_t mlen = 0;
            if (gossipsub_parse_rpc_first_message(frame, fl, &mbytes, &mlen) &&
                gossipsub_verify_message_bytes(mbytes, mlen)) {
                pubsub_listen_deliver(ma->ls, d, dl);
            } else {
                libp2p_v2_logger_info("pubsub", "sub: dropped message with invalid signature\n");
            }
        } else {
            /* leaf-node gossip pull (#17b-lite): a mesh relay only sends
             * full messages to mesh members; everyone else gets IHAVE
             * digests and must ask. Answer IHAVE for our topic with
             * IWANT on the same stream. */
            const uint8_t *ih_topic = NULL;
            size_t ih_topic_len = 0;
            const uint8_t *ids[32];
            size_t id_lens[32];
            size_t id_count = 0;
            if (gossipsub_parse_ihave(frame, fl, &ih_topic, &ih_topic_len,
                                      ids, id_lens, 32, &id_count) &&
                ih_topic != NULL && ih_topic_len == strlen(ma->topic) &&
                memcmp(ih_topic, ma->topic, ih_topic_len) == 0) {
                uint8_t want[2048];
                int wl = gossipsub_encode_rpc_iwant(ids, id_lens, id_count, want, sizeof(want));
                if (wl > 0) {
                    pubsub_write_frame(ma->s, want, (size_t)wl);
                    libp2p_v2_logger_info("pubsub", "sub: IWANT %zu message(s) on %s\n",
                                          id_count, ma->topic);
                }
            }
        }
    }
}

static int ipfs_pubsub_sub_ex(struct IpfsNode *node, const char *multiaddr, const char *topic, int seconds,
                              ipfs_pubsub_payload_cb cb, void *ctx) {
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

    /* ask into the mesh: relays forward remote publishes to mesh members
     * only; a bare subscription earns IHAVE gossip at best */
    if (strlen(topic) < 128) {
        gossip_graft_t graft;
        memset(&graft, 0, sizeof(graft));
        strcpy(graft.topic_id, topic);
        uint8_t graftbuf[256];
        int gl = gossipsub_encode_graft(&graft, graftbuf, sizeof(graftbuf));
        if (gl > 0)
            pubsub_write_frame(s, graftbuf, (size_t)gl);
    }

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

    struct pubsub_listen_state *ls = (struct pubsub_listen_state *)calloc(1, sizeof(*ls));
    if (ls == NULL) {
        s->close(s);
        libp2p_yamux_session_free(session);
        return 0;
    }
    pthread_mutex_init(&ls->lock, NULL);
    pthread_cond_init(&ls->cond, NULL);
    ls->cb = cb;
    ls->ctx = ctx;

    struct pubsub_accept_arg *pa = (struct pubsub_accept_arg *)calloc(1, sizeof(*pa));
    if (pa != NULL) {
        pa->session = session;
        pa->node = node;
        pa->ls = ls;
        pthread_t atid;
        if (pthread_create(&atid, NULL, pubsub_accept_thread, pa) == 0)
            pthread_detach(atid);
        else
            free(pa);
    }

    struct pubsub_mainread_arg *ma = (struct pubsub_mainread_arg *)calloc(1, sizeof(*ma));
    if (ma != NULL) {
        ma->s = s;
        snprintf(ma->topic, sizeof(ma->topic), "%s", topic);
        ma->ls = ls;
        pthread_t mtid;
        if (pthread_create(&mtid, NULL, pubsub_mainread_thread, ma) == 0)
            pthread_detach(mtid);
        else
            free(ma);
    }

    /* wait for a reader thread's cb to say stop, or the deadline */
    time_t deadline = time(NULL) + seconds;
    pthread_mutex_lock(&ls->lock);
    while (!ls->stop) {
        time_t remain = deadline - time(NULL);
        if (remain <= 0)
            break;
        struct timespec ts;
        struct timeval tv;
        gettimeofday(&tv, NULL);
        ts.tv_sec = tv.tv_sec + (remain > 1 ? 1 : remain);
        ts.tv_nsec = tv.tv_usec * 1000L;
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        pthread_cond_timedwait(&ls->cond, &ls->lock, &ts);
    }
    int stopped = ls->stop;
    pthread_mutex_unlock(&ls->lock);
    return stopped;
}

static int ipfs_pubsub_print_cb(const uint8_t *data, size_t data_len, void *ctx) {
    (void)ctx;
    printf("%.*s\n", (int)data_len, data);
    fflush(stdout);
    return 0;
}

int ipfs_pubsub_sub(struct IpfsNode *node, const char *multiaddr, const char *topic, int seconds) {
    ipfs_pubsub_sub_ex(node, multiaddr, topic, seconds, ipfs_pubsub_print_cb, NULL);
    /* Hard exit: session teardown races the reader threads at process exit. */
    fflush(stdout);
    fflush(stderr);
    _exit(0);
}

/* First-verified-record resolve support: like ipfs_pubsub_sub but returns
 * when cb says stop (or the deadline passes) instead of exiting. */
int ipfs_pubsub_listen(struct IpfsNode *node, const char *multiaddr, const char *topic, int seconds,
                       int (*cb)(const uint8_t *data, size_t data_len, void *ctx), void *ctx) {
    return ipfs_pubsub_sub_ex(node, multiaddr, topic, seconds, cb, ctx);
}
