/* #53b: see btc_relay.h. Codec + verification first; the daemon runtime
 * (poll/publish + subscribe/adopt threads) lives at the bottom. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>
#include <unistd.h>

#include "ipfs/bitcoin/btc_relay.h"
#include "ipfs/util/weeble.h"
#include "ipfs/core/ipfs_node.h"
#include "ipfs/pubsub/pubsub.h"
#include "libp2p/utils/logger.h"

/* the v2 logger header is shadowed by the classic one on this include
 * path; declare the CI-visible milestone logger directly (pubsub.c does
 * the same) */
extern void libp2p_v2_logger_info(const char *subsystem, const char *format, ...);

#define BTC_CADENCE_MAGIC "BTCCAD01"
#define BTC_CADENCE_HDR_SIZE (8 + 8 + 8 + 32 + 1)

static void put_u64le(unsigned char *p, uint64_t v) { memcpy(p, &v, 8); }
static uint64_t get_u64le(const unsigned char *p) { uint64_t v; memcpy(&v, p, 8); return v; }

size_t ipfs_btc_cadence_msg_build(unsigned char *out, size_t cap,
                                  uint64_t height, uint64_t ts,
                                  const unsigned char tip[32],
                                  const unsigned char *headers, size_t n_headers) {
    if (out == NULL || tip == NULL || headers == NULL)
        return 0;
    if (n_headers == 0 || n_headers > IPFS_BTC_CADENCE_MAX_HEADERS)
        return 0;
    size_t need = BTC_CADENCE_HDR_SIZE + n_headers * 80;
    if (cap < need)
        return 0;
    size_t o = 0;
    memcpy(out + o, BTC_CADENCE_MAGIC, 8); o += 8;
    put_u64le(out + o, height); o += 8;
    put_u64le(out + o, ts); o += 8;
    memcpy(out + o, tip, 32); o += 32;
    out[o++] = (unsigned char)n_headers;
    memcpy(out + o, headers, n_headers * 80); o += n_headers * 80;
    return o;
}

int ipfs_btc_cadence_msg_parse(const unsigned char *buf, size_t len, IpfsBtcCadenceMsg *out) {
    if (buf == NULL || out == NULL || len < BTC_CADENCE_HDR_SIZE)
        return 0;
    if (memcmp(buf, BTC_CADENCE_MAGIC, 8) != 0)
        return 0;
    size_t o = 8;
    out->height = get_u64le(buf + o); o += 8;
    out->ts = get_u64le(buf + o); o += 8;
    memcpy(out->tip, buf + o, 32); o += 32;
    out->n_headers = buf[o++];
    if (out->n_headers == 0 || out->n_headers > IPFS_BTC_CADENCE_MAX_HEADERS)
        return 0;
    if (len != BTC_CADENCE_HDR_SIZE + out->n_headers * 80)
        return 0; /* exact framing: no trailing garbage */
    memcpy(out->headers, buf + o, out->n_headers * 80);
    return 1;
}

int ipfs_btc_cadence_msg_verify_buf(const unsigned char *buf, size_t len, IpfsBtcCadenceMsg *out) {
    IpfsBtcCadenceMsg msg;
    if (!ipfs_btc_cadence_msg_parse(buf, len, &msg))
        return 0;
    /* height sanity: the walk starts at the hardcoded checkpoint, so a
     * verified tip can never sit below it — and the wall-clock band caps
     * how far above it a fresh claim can be (the window proves work, not
     * absolute height; the band is the height's anchor) */
    if (msg.height < (uint64_t)ipfs_btc_checkpoint_height() ||
        msg.height > (uint64_t)ipfs_btc_max_plausible_height())
        return 0;
    if (!ipfs_btc_headers_verify_window(&msg.headers[0][0], msg.n_headers, msg.tip, NULL))
        return 0;
    if (out != NULL)
        *out = msg;
    return 1;
}

/* ---- adopted-cadence state (per node; FFI hosts run N in-process) ------ */
struct cadence_state_entry {
    void *node;
    IpfsBtcCadenceState st;
    struct cadence_state_entry *next;
};
static struct cadence_state_entry *cadence_states = NULL;
static pthread_mutex_t cadence_states_lock = PTHREAD_MUTEX_INITIALIZER;
#define CADENCE_MAX_NODES 8

static struct cadence_state_entry *cadence_state_for(void *node, int create) {
    struct cadence_state_entry *e;
    for (e = cadence_states; e != NULL; e = e->next)
        if (e->node == node)
            return e;
    if (!create)
        return NULL;
    int n = 0;
    for (e = cadence_states; e != NULL; e = e->next)
        n++;
    if (n >= CADENCE_MAX_NODES)
        return NULL;
    e = (struct cadence_state_entry *)calloc(1, sizeof(*e));
    if (e == NULL)
        return NULL;
    e->node = node;
    e->next = cadence_states;
    cadence_states = e;
    return e;
}

/* adopt a verified message when strictly fresher (monotone height; equal
 * height with the same tip is idempotent). Returns 1 when adopted. */
static int cadence_adopt(void *node, const IpfsBtcCadenceMsg *msg, const char *source) {
    int adopted = 0;
    pthread_mutex_lock(&cadence_states_lock);
    struct cadence_state_entry *e = cadence_state_for(node, 1);
    if (e != NULL && (!e->st.have || msg->height > e->st.height ||
                      (msg->height == e->st.height && memcmp(e->st.tip, msg->tip, 32) == 0))) {
        e->st.have = 1;
        e->st.height = msg->height;
        memcpy(e->st.tip, msg->tip, 32);
        e->st.updated = (uint64_t)time(NULL);
        snprintf(e->st.source, sizeof(e->st.source), "%s", source);
        adopted = 1;
    }
    pthread_mutex_unlock(&cadence_states_lock);
    return adopted;
}

int ipfs_btc_cadence_state_get(void *node, IpfsBtcCadenceState *out) {
    if (node == NULL || out == NULL)
        return 0;
    int have = 0;
    pthread_mutex_lock(&cadence_states_lock);
    struct cadence_state_entry *e = cadence_state_for(node, 0);
    if (e != NULL && e->st.have) {
        *out = e->st;
        have = 1;
    }
    pthread_mutex_unlock(&cadence_states_lock);
    return have;
}

int ipfs_btc_cadence_state_json(void *node, char *out, size_t cap) {
    if (out == NULL || cap == 0)
        return 0;
    IpfsBtcCadenceState st;
    if (!ipfs_btc_cadence_state_get(node, &st)) {
        return snprintf(out, cap, "{\"Height\":0,\"TipHash\":\"\",\"Source\":\"none\",\"Updated\":0,\"Weeble\":0,\"Wobble\":0}") > 0;
    }
    char hex[65];
    for (int i = 0; i < 32; i++)
        snprintf(hex + i * 2, 3, "%02x", st.tip[31 - i]); /* display order */
    double now = (double)time(NULL);
    int n = snprintf(out, cap,
                     "{\"Height\":%llu,\"TipHash\":\"%s\",\"Source\":\"%s\",\"Updated\":%llu,\"Weeble\":%.0f,\"Wobble\":%.0f}",
                     (unsigned long long)st.height, hex, st.source,
                     (unsigned long long)st.updated,
                     ipfs_weeble(now, st.height), ipfs_wobble(now, st.height));
    return n > 0 && (size_t)n < cap;
}

/* ---- runtime: publisher + subscriber threads ---------------------------
 * Both take struct IpfsNode* (typed void* in the header to keep this
 * module's include surface small; daemon.c passes its node). */
#define BTC_CADENCE_DEFAULT_POLL_SECS 600

static void *btc_relay_poll_thread(void *arg) {
    struct IpfsNode *node = (struct IpfsNode *)arg;
    long poll_secs = BTC_CADENCE_DEFAULT_POLL_SECS;
    const char *env = getenv("IPFS_BTC_POLL_SECS");
    if (env != NULL && atol(env) > 0)
        poll_secs = atol(env);
    /* handshake identity knobs (designer ask): IPFS_BTC_USERAGENT is a
     * full /name:version/ override, IPFS_BTC_UA_COMMENT appends (comment) */
    if (getenv("IPFS_BTC_USERAGENT") != NULL)
        ipfs_btc_cadence_set_user_agent(getenv("IPFS_BTC_USERAGENT"));
    if (getenv("IPFS_BTC_UA_COMMENT") != NULL)
        ipfs_btc_cadence_set_ua_comment(getenv("IPFS_BTC_UA_COMMENT"));
    {
        char ua[256];
        ipfs_btc_cadence_user_agent(ua, sizeof(ua));
        libp2p_v2_logger_info("btc-cadence", "relay: handshake user agent %s\n", ua);
    }
    for (;;) {
        IpfsBtcCadence c;
        int ok = ipfs_btc_cadence_query(ipfs_btc_mainnet_seeds,
                                        ipfs_btc_mainnet_seed_count, 8333,
                                        0xF9BEB4D9u, &c);
        if (ok && c.have_tip && c.n_window > 0) {
            unsigned char buf[BTC_CADENCE_HDR_SIZE + IPFS_BTC_WALK_WINDOW * 80];
            size_t len = ipfs_btc_cadence_msg_build(buf, sizeof(buf),
                                                    (uint64_t)c.tip_height,
                                                    (uint64_t)time(NULL),
                                                    c.tip_hash,
                                                    &c.window[0][0], c.n_window);
            IpfsBtcCadenceMsg msg;
            if (len > 0 && ipfs_btc_cadence_msg_verify_buf(buf, len, &msg)) {
                /* self-verify before publishing: a relay that would not
                 * pass its own check must stay silent. NOTE: hub_publish
                 * is kubo-style — 0 means success. */
                if (ipfs_pubsub_hub_publish(node, IPFS_BTC_CADENCE_TOPIC, buf, len) == 0)
                    libp2p_v2_logger_info("btc-cadence", "relay: published height %llu (%zu headers, %d PoW-verified)\n",
                                          (unsigned long long)msg.height, c.n_window, c.pow_verified);
                if (cadence_adopt(node, &msg, "poll"))
                    libp2p_v2_logger_info("btc-cadence", "poll: adopted height %llu\n",
                                          (unsigned long long)msg.height);
            }
        } else {
            libp2p_v2_logger_info("btc-cadence", "poll: no verified tip (offline?); keeping last cadence\n");
        }
        sleep((unsigned int)poll_secs);
    }
    return NULL;
}

static void *btc_cadence_sub_thread(void *arg) {
    struct IpfsNode *node = (struct IpfsNode *)arg;
    uint64_t sub = ipfs_pubsub_local_subscribe(node, IPFS_BTC_CADENCE_TOPIC);
    if (sub == 0) {
        libp2p_v2_logger_info("btc-cadence", "subscribe: failed to join %s\n", IPFS_BTC_CADENCE_TOPIC);
        return NULL;
    }
    libp2p_v2_logger_info("btc-cadence", "subscribe: listening on %s\n", IPFS_BTC_CADENCE_TOPIC);
    for (;;) {
        uint8_t *data = NULL;
        size_t data_len = 0;
        char *from = NULL;
        int64_t rc = ipfs_pubsub_local_next(sub, 30000, &data, &data_len, &from, NULL, NULL);
        if (rc == -1) { /* dead handle: back off rather than spin */
            libp2p_v2_logger_info("btc-cadence", "subscribe: handle lost; re-subscribing\n");
            sleep(5);
            sub = ipfs_pubsub_local_subscribe(node, IPFS_BTC_CADENCE_TOPIC);
            if (sub == 0)
                sleep(25);
            continue;
        }
        if (rc == 0)
            continue; /* timeout: loop */
        IpfsBtcCadenceMsg msg;
        if (ipfs_btc_cadence_msg_verify_buf(data, data_len, &msg)) {
            if (cadence_adopt(node, &msg, "mesh"))
                libp2p_v2_logger_info("btc-cadence", "mesh: adopted height %llu from %s\n",
                                      (unsigned long long)msg.height, from != NULL ? from : "?");
        } else {
            libp2p_v2_logger_info("btc-cadence", "mesh: dropped a cadence message that failed PoW verification\n");
        }
        free(data);
        free(from);
    }
    return NULL;
}

int ipfs_btc_relay_start(void *node) {
    if (node == NULL || getenv("IPFS_BTC_RELAY") == NULL)
        return 0;
    pthread_t tid;
    if (pthread_create(&tid, NULL, btc_relay_poll_thread, node) != 0)
        return 0;
    pthread_detach(tid);
    libp2p_v2_logger_info("btc-cadence", "relay: polling bitcoin every %lds\n",
                          getenv("IPFS_BTC_POLL_SECS") != NULL ? atol(getenv("IPFS_BTC_POLL_SECS")) : 600L);
    return 1;
}

int ipfs_btc_cadence_subscribe_start(void *node) {
    if (node == NULL || getenv("IPFS_BTC_CADENCE") == NULL)
        return 0;
    pthread_t tid;
    if (pthread_create(&tid, NULL, btc_cadence_sub_thread, node) != 0)
        return 0;
    pthread_detach(tid);
    return 1;
}
