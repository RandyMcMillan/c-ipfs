#pragma once
/* #49 phase 1: in-process pubsub subscriptions (kubo pubsub subscribe/next
 * model) on the mini-hub. */
#include <stdint.h>
#include <stddef.h>

struct IpfsNode;

uint64_t ipfs_pubsub_local_subscribe(struct IpfsNode *node, const char *topic);
/* blocking dequeue: 1 = message (malloc'd *out + optional *from_out, caller
 * frees), 0 = timeout, -1 = bad/closed handle. seqno_out (8 bytes) +
 * has_seqno_out optionally receive the envelope's ORIGINAL seqno. */
int64_t ipfs_pubsub_local_next(uint64_t sub_id, int64_t timeout_ms,
                               uint8_t **out, size_t *out_len, char **from_out,
                               uint8_t *seqno_out, int *has_seqno_out);
int64_t ipfs_pubsub_local_unsubscribe(uint64_t sub_id);

/* kubo-shaped JSON snapshots: {"Strings":[...]}. node != NULL scopes the
 * listing to that node's mesh + subscriptions (#49 wire-routing — the FFI
 * serves N nodes from one process); NULL = process-wide (legacy). */
int ipfs_pubsub_hub_topics_strings_json(struct IpfsNode *node, char *out, size_t cap);
int ipfs_pubsub_hub_peers_strings_json(struct IpfsNode *node, const char *topic, char *out, size_t cap);

/* collect the node's subscription topics (hub + local subs, deduped);
 * topics is an array of max 128-byte slots; returns the count.
 * node != NULL scopes to that node. */
size_t ipfs_pubsub_topics_collect(struct IpfsNode *node, char (*topics)[128], size_t max);

/* publish into the hub (forwards to mesh subscribers + local subs).
 * Kubo-style return: 0 on success, -1 on failure (e.g. signing). */
struct IpfsNode;
int ipfs_pubsub_hub_publish(struct IpfsNode *node, const char *topic, const uint8_t *data, size_t data_len);

/* Kick an immediate announce pass for the node (subscriptions re-sent to
 * every live + known mesh peer). Called on local subscribe and on v2
 * session establish (#49 re-eval finding g: without the session-up kick,
 * first propagation to a (re)connected peer waited for the 60s cadence). */
void ipfs_pubsub_announce_kick(struct IpfsNode *node);

/* invalid-signature strike/ban (#49 phase 3 slice 2d) — internal, exposed
 * for tests. Per-(node, peer) state. banned: cheap pre-verify check;
 * strike: record an invalid signature (1 = this strike banned the peer);
 * reset: valid publish clears the peer's strikes (an active ban stands). */
int ipfs_pubsub_sig_banned(struct IpfsNode *node, const char *peer);
int ipfs_pubsub_sig_strike(struct IpfsNode *node, const char *peer);
void ipfs_pubsub_sig_reset(struct IpfsNode *node, const char *peer);
