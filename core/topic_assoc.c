/* #51: topic association — see topic_assoc.h. Rendezvous key = the
 * sha2-256 multihash (0x12 0x20 || sha256(topic)) — the same shape go's
 * routing discovery uses for string namespaces; cross-impl interop is
 * verified empirically when a second implementation joins a topic. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <pthread.h>
#include <unistd.h>

#include "ipfs/core/topic_assoc.h"
#include "ipfs/core/ipfs_node.h"
#include "libp2p/utils/logger.h"
#include "ipfs/routing/routing.h"
#include "ipfs/transport/swarm_dialer_v2_bridge.h"
#include "libp2p/peer/peer.h"
#include "libp2p/peer/peerstore.h"
#include "libp2p/record/message.h"
#include "multiaddr/multiaddr.h"

extern void libp2p_v2_logger_info(const char *subsystem, const char *format, ...);
extern int libp2p_crypto_hashing_sha256(const unsigned char *data, size_t len, unsigned char *hash);
extern struct KademliaMessage *dht_query_peer(struct IpfsRouting *routing, struct Libp2pPeer *peer, struct KademliaMessage *message);

#define TOPIC_ASSOC_MAX_TOPICS 32
#define TOPIC_ASSOC_MAX_NODES 8
#define TOPIC_ASSOC_INTERVAL_SECS 60
#define TOPIC_ASSOC_MAX_PROVIDERS 32

struct topic_assoc_node {
    struct IpfsNode *node;
    char topics[TOPIC_ASSOC_MAX_TOPICS][128];
    size_t topic_count;
    pthread_mutex_t pass_lock; /* single-flight: concurrent passes race the
                                * kad lookup state (dht_alpha globals) */
};
static struct topic_assoc_node assoc_nodes[TOPIC_ASSOC_MAX_NODES];
static size_t assoc_node_count = 0;
static pthread_mutex_t assoc_lock = PTHREAD_MUTEX_INITIALIZER;
static int assoc_loop_started = 0;
/* set by leave_node BEFORE it takes any lock: in-flight passes check this
 * between network calls and abort, so they release pass_lock promptly
 * instead of stalling shutdown on a dead network (goaway'd sessions make
 * blocked recvs return EOF, and the flag makes the loop exit at the next
 * check rather than starting the next query) */
static volatile int assoc_stop = 0;

static void topic_rendezvous_key(const char *topic, unsigned char key[34]) {
    key[0] = 0x12;
    key[1] = 0x20;
    libp2p_crypto_hashing_sha256((const unsigned char *)topic, strlen(topic), key + 2);
}

/* one rendezvous pass for a node: announce + discover + dial */
static void topic_assoc_pass_node(struct IpfsNode *node) {
    if (node == NULL || assoc_stop)
        return;
    /* liveness recheck: leave_node (from ipfs_node_free) may have detached
     * this node between the loop's snapshot and now. The pass holds
     * pass_lock for its whole body, so a concurrent leave blocks until we
     * finish — by which point the node is still fully alive because
     * leave runs BEFORE any teardown in ipfs_node_free. */
    struct topic_assoc_node *tn = NULL;
    pthread_mutex_lock(&assoc_lock);
    for (size_t i = 0; i < assoc_node_count; i++)
        if (assoc_nodes[i].node == node) { tn = &assoc_nodes[i]; break; }
    if (tn == NULL) {
        pthread_mutex_unlock(&assoc_lock);
        return;
    }
    if (node->routing == NULL || node->routing->Provide == NULL ||
        node->routing->FindProviders == NULL) {
        pthread_mutex_unlock(&assoc_lock);
        return;
    }
    pthread_mutex_lock(&tn->pass_lock);
    const char *self = (node->identity && node->identity->peer) ? node->identity->peer->id : NULL;

    char topics[TOPIC_ASSOC_MAX_TOPICS][128];
    size_t nt;
    nt = tn->topic_count;
    memcpy(topics, tn->topics, sizeof(topics));
    pthread_mutex_unlock(&assoc_lock);

    /* collect dial targets under pass_lock (kad lookup state is not
     * thread-safe), then RELEASE and dial: a blocking dial must never
     * stall leave_node's pass_lock acquisition — that turned shutdown
     * into a hang. Liveness is re-checked before each dial. */
    char (*dial)[512] = NULL;
    size_t ndial = 0, dial_cap = 0;
    for (size_t t = 0; t < nt; t++) {
        if (assoc_stop)
            break;
        unsigned char key[34];
        topic_rendezvous_key(topics[t], key);

        /* announce ourselves (best effort — no DHT peers means no-op) */
        node->routing->Provide(node->routing, key, 34);

        /* discover + dial: a SEQUENTIAL GET_PROVIDERS to each connected
         * peer (the bootstrap IS the DHT in the rendezvous topology).
         * Deliberately not routing->FindProviders: its parallel query
         * machinery has a latent lifetime bug the assoc loop exposed
         * (daemons died about one loop pass in; ASan and lldb both mask
         * it — tracked for the #52 deterministic harness). */
        struct Libp2pLinkedList *cur = node->peerstore ? node->peerstore->head_entry : NULL;
        while (cur != NULL) {
            if (assoc_stop)
                break;
            struct PeerEntry *entry = (struct PeerEntry *)cur->item;
            cur = cur->next;
            if (entry == NULL || entry->peer == NULL || entry->peer->is_local)
                continue;
            /* connection_type flaps (see find_remote_providers): a peer
             * with an address is as good as a connected one — dht_query_peer
             * dials on demand over the v2 stack */
            if (entry->peer->connection_type != CONNECTION_TYPE_CONNECTED &&
                (entry->peer->addr_head == NULL || entry->peer->addr_head->item == NULL))
                continue;
            struct KademliaMessage *msg = libp2p_message_new();
            if (msg == NULL)
                continue;
            msg->message_type = MESSAGE_TYPE_GET_PROVIDERS;
            msg->key = (unsigned char *)malloc(34);
            if (msg->key == NULL) {
                libp2p_message_free(msg);
                continue;
            }
            memcpy(msg->key, key, 34);
            msg->key_size = 34;
            struct KademliaMessage *reply = dht_query_peer(node->routing, entry->peer, msg);
            libp2p_message_free(msg);
            size_t nprov = 0;
            if (reply != NULL)
                for (struct Libp2pLinkedList *pl = reply->provider_peer_head; pl != NULL; pl = pl->next)
                    nprov++;
            libp2p_v2_logger_info("topic-assoc", "topic %s: queried %s -> %s (%zu providers)\n",
                                  topics[t], entry->peer->id ? entry->peer->id : "?",
                                  reply ? "reply" : "NO REPLY", nprov);
            if (reply == NULL)
                continue;
            for (struct Libp2pLinkedList *pl = reply->provider_peer_head; pl != NULL; pl = pl->next) {
                struct Libp2pPeer *p = (struct Libp2pPeer *)pl->item;
                if (p == NULL || p->id == NULL || p->id[0] == 0) {
                    libp2p_v2_logger_info("topic-assoc", "topic %s: provider skipped (empty id)\n", topics[t]);
                    continue;
                }
                if (self != NULL && strcmp(p->id, self) == 0)
                    continue; /* our own record */
                /* simultaneous mutual dial (both sides discovering each
                 * other on the same loop tick) races the v2 session
                 * supersede path and killed BOTH daemons — deterministic
                 * tie-break: the lexicographically larger id dials */
                if (self != NULL && strcmp(self, p->id) < 0) {
                    libp2p_v2_logger_info("topic-assoc", "topic %s: provider %s skipped (tie-break: they dial us)\n",
                                          topics[t], p->id);
                    continue;
                }
                struct Libp2pPeer *known = libp2p_peerstore_get_peer(node->peerstore,
                        (const unsigned char *)p->id, strlen(p->id));
                if (known != NULL && known->sessionContext != NULL)
                    continue; /* already connected */
                struct Libp2pLinkedList *al = p->addr_head;
                if (al == NULL || al->item == NULL) {
                    libp2p_v2_logger_info("topic-assoc", "topic %s: provider %s skipped (no addrs)\n",
                                          topics[t], p->id);
                    continue;
                }
                const char *base = ((struct MultiAddress *)al->item)->string;
                if (base == NULL)
                    continue;
                if (ndial == dial_cap) {
                    size_t ncap = dial_cap ? dial_cap * 2 : 8;
                    char (*nb)[512] = realloc(dial, ncap * sizeof(*nb));
                    if (nb == NULL)
                        continue;
                    dial = nb;
                    dial_cap = ncap;
                }
                snprintf(dial[ndial++], 512, "%s/p2p/%s", base, p->id);
                libp2p_v2_logger_info("topic-assoc", "topic %s: queued discovered provider %s\n",
                                      topics[t], p->id);
            }
            libp2p_message_free(reply);
        }
    }
    pthread_mutex_unlock(&tn->pass_lock);

    for (size_t i = 0; i < ndial; i++) {
        /* liveness: leave_node (shutdown) may have detached this node
         * while we were collecting — never dial on a freed node */
        int live = 0;
        pthread_mutex_lock(&assoc_lock);
        for (size_t j = 0; j < assoc_node_count; j++)
            if (assoc_nodes[j].node == node) { live = 1; break; }
        pthread_mutex_unlock(&assoc_lock);
        if (!live)
            break;
        char pid[128];
        const char *pp = strstr(dial[i], "/p2p/");
        if (pp != NULL) {
            snprintf(pid, sizeof(pid), "%s", pp + 5);
            if (ipfs_v2_dial_cached(dial[i], pid, &node->identity->private_key, node, NULL) == 0)
                libp2p_v2_logger_info("topic-assoc", "connected to %s\n", pid);
        }
    }
    free(dial);
}

static void *topic_assoc_loop(void *arg) {
    (void)arg;
    for (;;) {
        sleep(TOPIC_ASSOC_INTERVAL_SECS);
        /* snapshot the live node POINTERS, not slot addresses: leave_node
         * NULLS slots in place while this thread runs, and a slot pointer
         * held across that can go stale. A node in the batch is re-checked
         * under assoc_lock inside pass_node before any dereference. */
        struct IpfsNode *batch[TOPIC_ASSOC_MAX_NODES];
        size_t n = 0;
        pthread_mutex_lock(&assoc_lock);
        if (assoc_node_count > TOPIC_ASSOC_MAX_NODES) {
            libp2p_logger_error("topic-assoc", "assoc_node_count %zu exceeds max %d — resetting\n",
                                assoc_node_count, TOPIC_ASSOC_MAX_NODES);
            assoc_node_count = TOPIC_ASSOC_MAX_NODES;
        }
        for (size_t i = 0; i < assoc_node_count; i++)
            if (assoc_nodes[i].node != NULL)
                batch[n++] = assoc_nodes[i].node;
        pthread_mutex_unlock(&assoc_lock);
        for (size_t i = 0; i < n; i++)
            topic_assoc_pass_node(batch[i]);
    }
    return NULL;
}

struct topic_assoc_kick { struct topic_assoc_node *tn; };
static void *topic_assoc_kick_thread(void *arg) {
    struct topic_assoc_kick *k = (struct topic_assoc_kick *)arg;
    struct topic_assoc_node *tn = k->tn;
    free(k);
    /* read the node once; each pass_node re-validates liveness under
     * assoc_lock, so a leave_node'd node is never dereferenced */
    struct IpfsNode *node = NULL;
    pthread_mutex_lock(&assoc_lock);
    if (tn >= assoc_nodes && tn < assoc_nodes + TOPIC_ASSOC_MAX_NODES)
        node = tn->node;
    pthread_mutex_unlock(&assoc_lock);
    if (node == NULL)
        return NULL;
    topic_assoc_pass_node(node);
    /* early retries: under load a peer's join-time provide can land AFTER
     * our first query, and the first connection's identify may not have
     * settled (the gate flaked 1-in-3 exactly this way) — the 60s loop is
     * the backstop, these make association feel immediate */
    sleep(10);
    topic_assoc_pass_node(node);
    sleep(20);
    topic_assoc_pass_node(node);
    return NULL;
}

int ipfs_topic_assoc_join(struct IpfsNode *node, const char *topic) {
    if (node == NULL || topic == NULL || topic[0] == 0 || strlen(topic) >= 128)
        return 0;
    pthread_mutex_lock(&assoc_lock);
    struct topic_assoc_node *tn = NULL;
    for (size_t i = 0; i < assoc_node_count; i++)
        if (assoc_nodes[i].node == node) { tn = &assoc_nodes[i]; break; }
    if (tn == NULL) {
        /* reuse a slot NULLED by leave_node before growing the array */
        for (size_t i = 0; i < assoc_node_count; i++)
            if (assoc_nodes[i].node == NULL) { tn = &assoc_nodes[i]; break; }
    }
    if (tn == NULL) {
        if (assoc_node_count >= TOPIC_ASSOC_MAX_NODES) {
            pthread_mutex_unlock(&assoc_lock);
            return 0;
        }
        tn = &assoc_nodes[assoc_node_count++];
        memset(tn, 0, sizeof(*tn));
        pthread_mutex_init(&tn->pass_lock, NULL);
    }
    tn->node = node;
    int known = 0;
    for (size_t i = 0; i < tn->topic_count; i++)
        if (strcmp(tn->topics[i], topic) == 0) { known = 1; break; }
    if (!known) {
        if (tn->topic_count >= TOPIC_ASSOC_MAX_TOPICS) {
            pthread_mutex_unlock(&assoc_lock);
            return 0;
        }
        snprintf(tn->topics[tn->topic_count++], 128, "%s", topic);
    }
    int start_loop = !assoc_loop_started;
    if (start_loop)
        assoc_loop_started = 1;
    pthread_mutex_unlock(&assoc_lock);

    if (start_loop) {
        pthread_t tid;
        if (pthread_create(&tid, NULL, topic_assoc_loop, NULL) == 0)
            pthread_detach(tid);
    }
    libp2p_v2_logger_info("topic-assoc", "joined topic %s (rendezvous every %ds)\n",
                          topic, TOPIC_ASSOC_INTERVAL_SECS);
    /* run one pass now, off the caller's thread (dials block) */
    struct topic_assoc_kick *k = (struct topic_assoc_kick *)malloc(sizeof(*k));
    if (k != NULL) {
        k->tn = tn;
        pthread_t tid;
        if (pthread_create(&tid, NULL, topic_assoc_kick_thread, k) == 0)
            pthread_detach(tid);
        else
            free(k);
    }
    return 1;
}

/* Remove every association registered for `node`. Called from
 * ipfs_node_free: without this the eternal assoc loop (and any in-flight
 * kick thread) dereferences the freed node on its next pass — ASan caught
 * it as a 0xbebebebe UAF read in topic_assoc_pass (daemon SEGV at
 * shutdown and after transient-node CLI/API joins). pass() holds
 * pass_lock for its whole body, so taking it here serializes against an
 * in-flight pass before the pointer is cleared.
 *
 * Slots are NULLED IN PLACE, never compacted: the kick threads and the
 * main loop borrow raw pointers into assoc_nodes and can outlive this
 * call — moving entries would dangle them (a stale tail copy crashed
 * exactly that way). Join reuses NULLED slots. */
void ipfs_topic_assoc_leave_node(struct IpfsNode *node) {
    if (node == NULL)
        return;
    assoc_stop = 1;
    pthread_mutex_lock(&assoc_lock);
    for (size_t i = 0; i < assoc_node_count; i++) {
        if (assoc_nodes[i].node != node)
            continue;
        pthread_mutex_lock(&assoc_nodes[i].pass_lock);
        assoc_nodes[i].node = NULL;
        assoc_nodes[i].topic_count = 0;
        pthread_mutex_unlock(&assoc_nodes[i].pass_lock);
    }
    pthread_mutex_unlock(&assoc_lock);
}
