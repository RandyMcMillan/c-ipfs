#include <stdlib.h>
#include <math.h>
#include <pthread.h>

#include "libp2p/crypto/encoding/base58.h"
/* NOTE: multiaddr/base58.h shares the include guard `base58_h` with the
 * header above, so including it here is a silent no-op. Declare the two
 * c-multiaddr functions used for peer-id distance math directly. */
extern size_t multiaddr_encoding_base58_decode_max_size(const unsigned char* base58_string);
extern int multiaddr_encoding_base58_decode(const char* base58, size_t base58_size, unsigned char** binary_data, size_t* binary_data_size);
extern int multiaddr_encoding_base58_encode(const unsigned char* binary_data, size_t binary_data_size, unsigned char** base58, size_t* base58_size);
#include "ipfs/routing/routing.h"
#include "ipfs/core/null.h"
#include "libp2p/record/message.h"
#include "libp2p/net/stream.h"
#include "libp2p/conn/session.h"
#include "libp2p/routing/dht_protocol.h"
#include "libp2p/routing/dht_utils.h"
#include "libp2p/utils/logger.h"
#include "libp2p/utils/debug.h"
#include "libp2p/conn/dialer.h"
#include "varint.h"
#include "multiaddr/multiaddr.h"
#include "ipfs/transport/swarm_dialer_v2_bridge.h"
struct IpfsNode;                                                                              /* file-scope: keeps the extern's parameter tag global (gcc-14 errors otherwise) */
extern int ipfs_v2_listen_sessions_snapshot(struct IpfsNode* node, char ids[][128], int max); /* v2_listen.h drags quic.h; hand-declared like the other v2 symbols above */
#include "ipfs/core/null.h"

/* v2 client stack, hand-declared like core/ping.c: the v2 headers redefine
 * v1 structs (MultiAddress et al.), so only the clean tcp.h is included and
 * the rest are extern'd (v2 objects precede -lp2p on the link line). */
#include "../c-libp2p/v2/include/libp2p/net/tcp.h"
struct YamuxSession;
extern struct Libp2pV2Stream* libp2p_yamux_stream_open(struct YamuxSession* session);
extern void libp2p_yamux_stream_set_read_timeout(struct Libp2pV2Stream* stream, int timeout_ms);
extern int libp2p_net_multistream_write_protocol(struct Libp2pV2Stream* stream, const char* protocol);
extern int libp2p_net_multistream_read_protocol(struct Libp2pV2Stream* stream, char* buffer, size_t max_len);
extern struct Libp2pV2Stream* libp2p_net_ws_dial_ex(const char* host, uint16_t port, int use_tls);
extern int libp2p_routing_dht_protobuf_message(struct KademliaMessage* message, unsigned char** buffer, size_t* buffer_size);

/**
 * Implements the routing interface for communicating with network clients
 */

/* Query a peer over the v2 cached-session stack: dial (or reuse) the v2
 * session, open a /ipfs/kad/1.0.0 stream for this query, msgio-frame the
 * request, read the msgio-framed reply. Unlike the legacy path below this
 * works for peers we have NEVER connected to (dial-on-demand via
 * ipfs_v2_dial_cached) — the precondition for iterative lookups that reach
 * beyond the connected set, and the same stack that works against public
 * peers where the legacy dialer fails. */
static struct KademliaMessage* dht_v2_send_receive(struct IpfsRouting* routing, struct Libp2pPeer* peer, struct KademliaMessage* message) {
	if (routing == NULL || routing->local_node == NULL || peer == NULL ||
	    peer->id == NULL || peer->id_size == 0)
		return NULL; /* addr_head may be NULL: id-only peerstore entries can
		              * still be reached through the session cache below */
	/* Walk the address list for a TCP multiaddr: public peers usually list
	 * QUIC first, and bailing on the head entry alone loses most of the
	 * public DHT (the cached-session path is TCP-only today). Fall back to
	 * a /ws or /wss address (pinning providers) via a fresh ws session. */
	/* Collect ALL dialable addrs (up to 4): the peerstore prepends learned
	 * addrs, and a bogus one (e.g. an ephemeral connection addr stored by
	 * mistake) at the head must not starve the real listen addr behind it —
	 * the fresh-dial retries walk the list. */
	const char* addrs[4];
	int n_addrs = 0;
	const char* ws_ma = NULL;
	for (struct Libp2pLinkedList* cur = peer->addr_head; cur != NULL && n_addrs < 4; cur = cur->next) {
		struct MultiAddress* ma = (struct MultiAddress*)cur->item;
		if (ma == NULL || ma->string == NULL)
			continue;
		if (strstr(ma->string, "/p2p-circuit/") != NULL)
			continue; /* relayed addr — not directly dialable */
		if (strncmp(ma->string, "/ip4/", 5) == 0 || strncmp(ma->string, "/ip6/", 5) == 0) {
			if (strstr(ma->string, "/ws") != NULL) {
				if (ws_ma == NULL)
					ws_ma = ma->string;
			} else if (strstr(ma->string, "/quic") == NULL) {
				addrs[n_addrs++] = ma->string;
			}
		} else if (strncmp(ma->string, "/dns4/", 6) == 0 || strncmp(ma->string, "/dns6/", 6) == 0 ||
		           strncmp(ma->string, "/dns/", 5) == 0) {
			if (strstr(ma->string, "/ws") != NULL && ws_ma == NULL)
				ws_ma = ma->string;
		}
	}
	if (n_addrs == 0 && ws_ma != NULL)
		addrs[n_addrs++] = ws_ma;
	const char* peer_ma = n_addrs > 0 ? addrs[0] : NULL;
	if (peer_ma == NULL) {
		/* No stored addr — but a live v2 session may exist (session-cache
		 * lookups are by peer id and never touch the multiaddr; the
		 * peerstore's id-only entries from session registration land here).
		 * A placeholder satisfies the API; only the cache can succeed. */
		DBG_SCOPE("online", "dht_v2: no addr for %s — trying the session cache\n", peer->id ? (const char*)peer->id : "?");
		peer_ma = "/ip4/0.0.0.0/tcp/1";
	}
	/* The dialer wants the base58 peer id; kad responses carry raw multihash
	 * bytes, the peerstore carries base58 text — handle both. */
	char pid[128];
	if (peer->id_size < sizeof(pid) - 1 && memchr(peer->id, 0, peer->id_size) == NULL &&
	    (peer->id[0] == 'Q' || peer->id[0] == '1')) {
		memcpy(pid, peer->id, peer->id_size);
		pid[peer->id_size] = 0;
	} else {
		size_t b58_len = sizeof(pid) - 1;
		unsigned char* b58_buf = (unsigned char*)pid;
		if (!multiaddr_encoding_base58_encode((const unsigned char*)peer->id, peer->id_size, &b58_buf, &b58_len) ||
		    b58_len == 0 || b58_len >= sizeof(pid))
			return NULL;
		pid[b58_len] = 0;
	}

	/* Two attempts: the cached session may be dead (kubo idles connections
	 * out / GO_AWAYs; the cache only finds out when a read fails mid-
	 * exchange — the intermittent kad reply-leg). Attempt 0 uses the cache,
	 * attempt 1 drops it and dials fresh — the same pattern bitswap's
	 * network.c uses. */
	for (int attempt = 0; attempt <= n_addrs + 1; attempt++) {
		struct YamuxSession* session = NULL;
		if (attempt == 0) {
			if (ipfs_v2_dial_cached(peer_ma, pid, &routing->local_node->identity->private_key,
			                        routing->local_node, &session) != 0)
				session = NULL;
			if (session == NULL) {
				DBG_SCOPE("online", "dht_v2: dial_cached failed for %s (%s)\n", pid, peer_ma);
				return NULL;
			}
		} else {
			/* walk the remaining addrs with fresh dials — the head addr may be
		 * bogus (ephemeral port learned into the peerstore) */
			if (attempt > n_addrs) /* attempts: 0=cached, 1..n_addrs=fresh per addr */
				return NULL;
			const char* try_ma = attempt <= n_addrs ? addrs[attempt - 1] : NULL;
			if (try_ma == NULL)
				return NULL;
			DBG_SCOPE("online", "dht_v2: fresh dial %s at %s (attempt %d)\n", pid, try_ma, attempt);
			if (ipfs_v2_dial_fresh(try_ma, pid, &routing->local_node->identity->private_key,
			                       routing->local_node, &session) != 0)
				session = NULL;
			if (session == NULL)
				continue;
		}
		struct Libp2pV2Stream* s = libp2p_yamux_stream_open(session);
		if (s == NULL) {
			DBG_SCOPE("online", "dht_v2: stream_open failed for %s\n", pid);
			return NULL;
		}
		/* Bound multistream + reply reads: an unresponsive public DHT peer must
	 * never park yamux_stream_read forever (observed live on syd1: one dead
	 * peer blocked dht/provide -> the serial RPC accept loop indefinitely). */
		libp2p_yamux_stream_set_read_timeout(s, 10000);
		struct KademliaMessage* ret = NULL;
		char proto[256];
		if (libp2p_net_multistream_write_protocol(s, "/multistream/1.0.0\n") &&
		    libp2p_net_multistream_read_protocol(s, proto, sizeof(proto)) &&
		    strcmp(proto, "/multistream/1.0.0\n") == 0 &&
		    ({
			    /* kubo's go-kad-dht registers ONLY /ipfs/lan/kad/1.0.0 when the
	         * node's addresses are all private/loopback (the LAN DHT split);
	         * WAN nodes serve /ipfs/kad/1.0.0. multistream-select allows a
	         * second proposal on the same stream after an "na". (#11: the
	         * loopback IPNS PUT_VALUE died right here.) */
			    int kad_ok = 0;
			    if (libp2p_net_multistream_write_protocol(s, "/ipfs/kad/1.0.0\n") &&
			        libp2p_net_multistream_read_protocol(s, proto, sizeof(proto))) {
				    if (strcmp(proto, "/ipfs/kad/1.0.0\n") == 0)
					    kad_ok = 1;
				    else if (libp2p_net_multistream_write_protocol(s, "/ipfs/lan/kad/1.0.0\n") &&
				             libp2p_net_multistream_read_protocol(s, proto, sizeof(proto)) &&
				             strcmp(proto, "/ipfs/lan/kad/1.0.0\n") == 0)
					    kad_ok = 1;
			    }
			    kad_ok;
		    })) {
			unsigned char* buf = NULL;
			size_t buf_size = 0;
			if (libp2p_routing_dht_protobuf_message(message, &buf, &buf_size)) {
				{
					char hex[256] = {0};
					size_t hn = 0;
					for (size_t hi = 0; hi < buf_size && hn < sizeof(hex) - 4; hi++)
						hn += snprintf(hex + hn, sizeof(hex) - hn, "%02x ", buf[hi]);
					DBG_SCOPE("online", "dht_v2: encoded kad msg %zu bytes: %s\n", buf_size, hex);
				}
				uint8_t prefix[12];
				size_t prefix_len = 0;
				varint_encode((unsigned long long)buf_size, prefix, sizeof(prefix), &prefix_len);
				if (s->write(s, prefix, prefix_len) == (ssize_t)prefix_len &&
				    s->write(s, buf, buf_size) == (ssize_t)buf_size) {
					DBG_SCOPE("online", "dht_v2: wrote %zu-byte kad msg to %s, reading reply\n", buf_size, pid);
					uint64_t v = 0;
					int shift = 0, ok = 1;
					for (;;) {
						uint8_t b;
						if (s->read(s, &b, 1) != 1) {
							ok = 0;
							break;
						}
						v |= (uint64_t)(b & 0x7F) << shift;
						if (!(b & 0x80))
							break;
						shift += 7;
						if (shift >= 64) {
							ok = 0;
							break;
						}
					}
					DBG_SCOPE("online", "dht_v2: reply varint ok=%d len=%llu\n", ok, (unsigned long long)v);
					if (ok && v > 0 && v <= 4 * 1024 * 1024) {
						uint8_t* frame = (uint8_t*)malloc((size_t)v);
						if (frame != NULL) {
							size_t got = 0;
							while (got < (size_t)v) {
								ssize_t r = s->read(s, frame + got, (size_t)v - got);
								if (r <= 0)
									break;
								got += (size_t)r;
							}
							if (got == (size_t)v) {
								if (!libp2p_message_protobuf_decode(frame, got, &ret))
									DBG_SCOPE("online", "dht_v2: reply frame (%zu bytes) failed to decode\n", got);
							} else {
								DBG_SCOPE("online", "dht_v2: reply frame short read %zu/%llu\n", got, (unsigned long long)v);
							}
							free(frame);
						}
					}
				}
				free(buf);
			}
		}
		s->close(s);
		if (ret != NULL)
			return ret;
		DBG_SCOPE("online", "dht_v2: kad exchange with %s yielded no reply (attempt %d)\n", pid, attempt);
	} /* attempts */
	return NULL;
}

/**
 * Helper method to send and receive a kademlia message
 * @param session_context the session context
 * @param message what to send
 * @returns what was received
 */
struct KademliaMessage* ipfs_routing_online_send_receive_message(struct IpfsRouting* routing, struct Libp2pPeer* peer, struct KademliaMessage* message) {
	struct KademliaMessage* return_message = NULL;
	struct SessionContext* sessionContext = peer->sessionContext;
	if (sessionContext == NULL) {
		libp2p_logger_error("online", "send_receive: peer %s has no session context.\n",
		                    libp2p_peer_id_to_string(peer));
		return NULL;
	}

	/* Ensure the spec-framed kad stream is negotiated once per session. */
	if (sessionContext->kad_stream == NULL &&
	    !libp2p_routing_dht_upgrade_stream_with_dialer(routing->local_node->dialer, peer)) {
		libp2p_logger_error("online", "send_receive: could not negotiate kad stream with %s.\n",
		                    libp2p_peer_id_to_string(peer));
		return NULL;
	}

	// send the message, and expect the same back
	if (!libp2p_routing_dht_send_message(sessionContext, message)) {
		libp2p_logger_error("online", "Attempted to write to Kademlia stream, but could not.\n");
	} else {
		if (!libp2p_routing_dht_receive_message(sessionContext, &return_message)) {
			libp2p_logger_error("online", "Unable to receive kademlia message.\n");
		}
	}
	return return_message;
}

/* Query a peer, preferring the v2 dial-on-demand path (works for strangers)
 * and falling back to the legacy pre-connected session path. */
/* exported for the #51 topic-assoc sequential provider query (the parallel
 * find_remote_providers machinery has a latent lifetime bug — see
 * topic_assoc.c) */
struct KademliaMessage* dht_query_peer(struct IpfsRouting* routing, struct Libp2pPeer* peer, struct KademliaMessage* message) {
	struct KademliaMessage* ret = dht_v2_send_receive(routing, peer, message);
	if (ret == NULL && peer->sessionContext != NULL)
		ret = ipfs_routing_online_send_receive_message(routing, peer, message);
	return ret;
}

/* One parallel lookup query (alpha parallelism in find_remote_providers). */
struct dht_query_job {
	struct IpfsRouting* routing;
	struct Libp2pPeer* peer;
	struct KademliaMessage* message;
	struct KademliaMessage* reply;
};

static void* dht_query_thread(void* arg) {
	struct dht_query_job* j = (struct dht_query_job*)arg;
	j->reply = dht_query_peer(j->routing, j->peer, j->message);
	return NULL;
}

/* Announce a message (ADD_PROVIDER etc.) to the num nearest known peers,
 * querying each through dht_query_peer so the announce rides the v2 stack —
 * the legacy nearest-x sender cannot establish sessions anymore (its
 * join_swarm dialer fails against v2 listeners, observed as endless
 * "Unable to read from network" retries). */
int ipfs_routing_online_announce_nearest(struct IpfsRouting* routing, struct KademliaMessage* msg, int num) {
	struct Libp2pPeer** nearest = (struct Libp2pPeer**)calloc((size_t)num, sizeof(struct Libp2pPeer*));
	if (nearest == NULL)
		return 0;
	int found = libp2p_routing_dht_find_closest_peers(routing->local_node->peerstore,
	                                                  (const unsigned char*)msg->key, msg->key_size, num, nearest);
	int sent = 0;
	for (int i = 0; i < found; i++) {
		struct Libp2pPeer* remote = nearest[i];
		if (remote == NULL || remote->is_local)
			continue;
		struct KademliaMessage* reply = dht_query_peer(routing, remote, msg);
		if (reply != NULL) {
			sent++;
			libp2p_message_free(reply);
		}
	}
	free(nearest);
	return sent;
}

/***
 * Helper: check if a peer id is already in a vector of Libp2pPeer*
 */

static const unsigned char* dht_alpha_target = NULL;
static size_t dht_alpha_target_size = 0;
/* the alpha-target globals above are shared lookup state: serialize the
 * lookups that set them (kad maintenance threads, HTTP findprovs and the
 * #51 topic-assoc passes can otherwise race a freed message key into the
 * comparator — the moving daemon crash the assoc gate exposed). Intra-
 * lookup alpha parallelism is unaffected. */
static pthread_mutex_t dht_lookup_lock = PTHREAD_MUTEX_INITIALIZER;

/* kad wire keys are FULL multihashes; callers pass cid->hash, which is the
 * bare 32-byte sha256 digest for CIDv0 but the full multihash for CIDv1.
 * Normalize to the full multihash (kubo keys provider records on it). */
static size_t dht_normalize_key(const unsigned char* key, size_t key_size, unsigned char* out, size_t cap) {
	if (key == NULL || out == NULL || cap < key_size + 2)
		return 0;
	if (key_size == 32) {
		out[0] = 0x12; /* sha2-256 */
		out[1] = 0x20; /* 32 bytes */
		memcpy(out + 2, key, 32);
		return 34;
	}
	memcpy(out, key, key_size);
	return key_size;
}

/* Raw multihash bytes of a peer id for distance math. Peerstore ids are
 * base58 strings ("Qm…", "12D3…"); kad distance is computed over the raw
 * multihash bytes (kubo XORs the full multihash byte strings). Falls back
 * to the id bytes verbatim when they are not base58 text. NOTE: Libp2pPeer
 * ids are NOT NUL-terminated (peer.c mallocs exactly id_size), so the id
 * must be copied into a terminated buffer before the strlen-based base58
 * helpers touch it. */
static size_t dht_id_raw_bytes(const struct Libp2pPeer* p, unsigned char* buf, size_t cap) {
	if (p == NULL || p->id == NULL || p->id_size == 0 || cap == 0)
		return 0;
	if (p->id_size < 120 && (p->id[0] == 'Q' || p->id[0] == '1') &&
	    memchr(p->id, 0, p->id_size) == NULL) {
		char idstr[128];
		memcpy(idstr, p->id, p->id_size);
		idstr[p->id_size] = 0;
		size_t max = multiaddr_encoding_base58_decode_max_size((const unsigned char*)idstr);
		if (max > 0 && max <= cap) {
			unsigned char* tmp = buf;
			size_t len = cap;
			if (multiaddr_encoding_base58_decode(idstr, p->id_size, &tmp, &len) && len > 0)
				return len;
		}
	}
	size_t n = p->id_size < cap ? p->id_size : cap;
	memcpy(buf, p->id, n);
	return n;
}

static int dht_alpha_compare_peers(const void* a, const void* b) {
	const struct Libp2pPeer** pa = (const struct Libp2pPeer**)a;
	const struct Libp2pPeer** pb = (const struct Libp2pPeer**)b;
	if (*pa == NULL)
		return (*pb == NULL) ? 0 : 1;
	if (*pb == NULL)
		return -1;
	if (dht_alpha_target == NULL)
		return 0;

	/* XOR each candidate's raw multihash with the target and compare as
     * big-endian integers: the first differing byte decides. */
	unsigned char ra[64] = {0}, rb[64] = {0};
	size_t la = dht_id_raw_bytes(*pa, ra, sizeof(ra));
	size_t lb = dht_id_raw_bytes(*pb, rb, sizeof(rb));
	size_t n = dht_alpha_target_size < sizeof(ra) ? dht_alpha_target_size : sizeof(ra);
	for (size_t i = 0; i < n; i++) {
		unsigned char da = (unsigned char)((i < la ? ra[i] : 0) ^ dht_alpha_target[i]);
		unsigned char db = (unsigned char)((i < lb ? rb[i] : 0) ^ dht_alpha_target[i]);
		if (da != db)
			return da < db ? -1 : 1;
	}
	return 0;
}
static int peer_id_in_vector(struct Libp2pVector* vec, const unsigned char* peer_id, size_t peer_id_size) {
	if (vec == NULL)
		return 0;
	for (int i = 0; i < vec->total; i++) {
		struct Libp2pPeer* p = (struct Libp2pPeer*)libp2p_utils_vector_get(vec, i);
		if (p != NULL && p->id_size == peer_id_size && memcmp(p->id, peer_id, peer_id_size) == 0)
			return 1;
	}
	return 0;
}

/**
 * Maximum iterative lookup rounds before giving up. Kubo iterates until a
 * round returns no new closer peers; the bound only guards against pathological
 * loops (every collected candidate is filtered as already-queried).
 */
#define IPFS_DHT_MAX_LOOKUP_ROUNDS 10

/***
 * Ask the network for anyone that can provide a hash.
 * Uses iterative Kademlia-style lookup: queries connected peers,
 * accumulates providers, and follows closer peers one round.
 * @param routing the context
 * @param key the hash to look for
 * @param key_size the size of the hash
 * @param peers an array of Peer structs that can provide the hash
 * @returns true(1) on success, otherwise false(0)
 */
static int find_remote_providers_inner(struct IpfsRouting* routing, const unsigned char* key, size_t key_size, struct Libp2pVector** peers);
int ipfs_routing_online_find_remote_providers(struct IpfsRouting* routing, const unsigned char* key, size_t key_size, struct Libp2pVector** peers) {
	pthread_mutex_lock(&dht_lookup_lock);
	int r = find_remote_providers_inner(routing, key, key_size, peers);
	pthread_mutex_unlock(&dht_lookup_lock);
	return r;
}

static int find_remote_providers_inner(struct IpfsRouting* routing, const unsigned char* key, size_t key_size, struct Libp2pVector** peers) {
	unsigned char norm_key[64];
	size_t norm_len = dht_normalize_key(key, key_size, norm_key, sizeof(norm_key));
	if (norm_len == 0)
		return 0;
	int found = 0;
	struct Libp2pVector* result_peers = libp2p_utils_vector_new(1);
	struct Libp2pVector* queried = libp2p_utils_vector_new(1);
	struct Libp2pVector* candidates = libp2p_utils_vector_new(1);

	// build the message to be transmitted
	struct KademliaMessage* message = libp2p_message_new();
	message->message_type = MESSAGE_TYPE_GET_PROVIDERS;
	message->key_size = norm_len;
	message->key = malloc(message->key_size);
	if (message->key == NULL) {
		libp2p_message_free(message);
		libp2p_utils_vector_free(result_peers);
		libp2p_utils_vector_free(queried);
		libp2p_utils_vector_free(candidates);
		return 0;
	}
	memcpy(message->key, norm_key, message->key_size);
	dht_alpha_target = (const unsigned char*)message->key;
	dht_alpha_target_size = message->key_size;

	// Seed candidates: every non-local peer we can dial. dht_query_peer
	// dials on demand over the v2 stack, so a peer with an address is as
	// good as a connected one — and connection_type flaps (a failed legacy
	// fallback dial marks peers NOT_CONNECTED even while a live v2 session
	// exists), so filtering on CONNECTED alone starves the lookup.
	struct Libp2pLinkedList* current_entry = routing->local_node->peerstore->head_entry;
	while (current_entry != NULL) {
		struct PeerEntry* entry = (struct PeerEntry*)current_entry->item;
		if (entry != NULL && entry->peer != NULL && !entry->peer->is_local &&
		    (entry->peer->connection_type == CONNECTION_TYPE_CONNECTED ||
		     (entry->peer->addr_head != NULL && entry->peer->addr_head->item != NULL))) {
			libp2p_utils_vector_add(candidates, entry->peer);
		}
		current_entry = current_entry->next;
	}
	DBG_SCOPE("dht_lookup", "find_remote_providers: %d seed candidates (key %zu bytes) peerstore=%p head=%p\n",
	          candidates->total, norm_len, (void*)routing->local_node->peerstore,
	          (void*)routing->local_node->peerstore->head_entry);

	int rounds = 0;
	while (candidates->total > 0 && rounds < IPFS_DHT_MAX_LOOKUP_ROUNDS) {
		struct Libp2pVector* next_candidates = libp2p_utils_vector_new(1);
		/* Select this round's query set, then ask them IN PARALLEL (kubo's
		 * alpha parallelism): sequential dials to dead public peers used to
		 * dominate the lookup wall-clock. Replies are processed
		 * single-threaded below (peerstore/vector mutation). */
		struct Libp2pVector* to_query = libp2p_utils_vector_new(1);
		for (int i = 0; i < candidates->total; i++) {
			struct Libp2pPeer* peer = (struct Libp2pPeer*)libp2p_utils_vector_get(candidates, i);
			if (peer == NULL || peer_id_in_vector(queried, (unsigned char*)peer->id, peer->id_size))
				continue;
			libp2p_utils_vector_add(queried, peer);
			libp2p_utils_vector_add(to_query, peer);
		}
		int nq = to_query->total;
		struct dht_query_job* jobs = (struct dht_query_job*)calloc((size_t)(nq > 0 ? nq : 1), sizeof(struct dht_query_job));
		pthread_t* qthreads = (pthread_t*)calloc((size_t)(nq > 0 ? nq : 1), sizeof(pthread_t));
		int* qstarted = (int*)calloc((size_t)(nq > 0 ? nq : 1), sizeof(int));
		if (jobs != NULL && qthreads != NULL && qstarted != NULL) {
			for (int i = 0; i < nq; i++) {
				jobs[i].routing = routing;
				jobs[i].peer = (struct Libp2pPeer*)libp2p_utils_vector_get(to_query, i);
				jobs[i].message = message;
				jobs[i].reply = NULL;
				if (pthread_create(&qthreads[i], NULL, dht_query_thread, &jobs[i]) == 0)
					qstarted[i] = 1;
				else
					dht_query_thread(&jobs[i]); /* fall back inline */
			}
			for (int i = 0; i < nq; i++)
				if (qstarted[i])
					pthread_join(qthreads[i], NULL);
		}
		free(qthreads);
		free(qstarted);
		libp2p_utils_vector_free(to_query);

		for (int i = 0; i < nq; i++) {
			struct Libp2pPeer* peer = jobs[i].peer;
			struct KademliaMessage* return_message = jobs[i].reply;
			if (return_message != NULL) {
				int nprov = 0, ncloser = 0;
				for (struct Libp2pLinkedList* p = return_message->provider_peer_head; p != NULL; p = p->next)
					nprov++;
				for (struct Libp2pLinkedList* p = return_message->closer_peer_head; p != NULL; p = p->next)
					ncloser++;
				DBG_SCOPE("dht_lookup", "find_remote_providers: queried %s -> reply (providers=%d closer=%d)\n",
				          libp2p_peer_id_to_string(peer), nprov, ncloser);
			} else {
				DBG_SCOPE("dht_lookup", "find_remote_providers: queried %s -> no reply\n",
				          libp2p_peer_id_to_string(peer));
			}
			if (return_message == NULL)
				continue;

			// Collect providers
			struct Libp2pLinkedList* prov = return_message->provider_peer_head;
			while (prov != NULL) {
				struct Libp2pPeer* current_peer = (struct Libp2pPeer*)prov->item;
				if (current_peer != NULL) {
					int naddrs = 0;
					for (struct Libp2pLinkedList* a = current_peer->addr_head; a != NULL; a = a->next)
						naddrs++;
					DBG_SCOPE("dht_lookup", "provider record %s: %d addr(s)%s\n",
					          libp2p_peer_id_to_string(current_peer), naddrs,
					          (naddrs > 0 && ((struct MultiAddress*)current_peer->addr_head->item) != NULL &&
					           ((struct MultiAddress*)current_peer->addr_head->item)->string != NULL) ?
					                  ((struct MultiAddress*)current_peer->addr_head->item)->string :
					                  "");
				}
				if (current_peer != NULL && !peer_id_in_vector(result_peers, (unsigned char*)current_peer->id, current_peer->id_size)) {
					struct Libp2pPeer* peerstorePeer = libp2p_peerstore_get_peer(routing->local_node->peerstore, (unsigned char*)current_peer->id, current_peer->id_size);
					if (peerstorePeer == NULL) {
						libp2p_peerstore_add_peer(routing->local_node->peerstore, current_peer);
						peerstorePeer = libp2p_peerstore_get_peer(routing->local_node->peerstore, (unsigned char*)current_peer->id, current_peer->id_size);
					}
					if (peerstorePeer != NULL) {
						libp2p_utils_vector_add(result_peers, peerstorePeer);
						found = 1;
					}
				}
				prov = prov->next;
			}

			// Collect closer peers for next round
			struct Libp2pLinkedList* closer = return_message->closer_peer_head;
			while (closer != NULL) {
				struct Libp2pPeer* closer_peer = (struct Libp2pPeer*)closer->item;
				if (closer_peer != NULL && !peer_id_in_vector(queried, (unsigned char*)closer_peer->id, closer_peer->id_size)) {
					libp2p_peerstore_add_peer(routing->local_node->peerstore, closer_peer);
					struct Libp2pPeer* stored = libp2p_peerstore_get_peer(routing->local_node->peerstore, (unsigned char*)closer_peer->id, closer_peer->id_size);
					if (stored != NULL)
						libp2p_utils_vector_add(next_candidates, stored);
				}
				closer = closer->next;
			}
			libp2p_message_free(return_message);
		}
		free(jobs);
		/* Providers found: stop asking (kubo returns as soon as it has
		 * providers) — but only once at least one provider has a dialable
		 * address; the first record found may be wss/dns-only (observed:
		 * a Pinata dev-pin endpoint) which we cannot dial yet. */
		if (found) {
			int dialable = 0;
			for (int pi = 0; pi < result_peers->total && !dialable; pi++) {
				struct Libp2pPeer* pp = (struct Libp2pPeer*)libp2p_utils_vector_get(result_peers, pi);
				for (struct Libp2pLinkedList* a = pp != NULL ? pp->addr_head : NULL; a != NULL; a = a->next) {
					struct MultiAddress* ma = (struct MultiAddress*)a->item;
					if (ma != NULL && ma->string != NULL &&
					    (strncmp(ma->string, "/ip4/", 5) == 0 || strncmp(ma->string, "/ip6/", 5) == 0 ||
					     strncmp(ma->string, "/dns4/", 6) == 0 || strncmp(ma->string, "/dns/", 5) == 0 ||
					     strstr(ma->string, "/quic") != NULL || strstr(ma->string, "/ws") != NULL)) {
						dialable = 1;
						break;
					}
				}
			}
			if (dialable) {
				libp2p_utils_vector_free(next_candidates);
				break;
			}
		}
		/* Keep only the alpha=3 closest candidates for the next round. */
		{
			int total = next_candidates->total;
			struct Libp2pPeer** ranked = (total > 0) ? calloc((size_t)total, sizeof(*ranked)) : NULL;
			if (ranked) {
				for (int ci = 0; ci < total; ci++)
					ranked[ci] = (struct Libp2pPeer*)libp2p_utils_vector_get(next_candidates, ci);
				qsort(ranked, (size_t)total, sizeof(*ranked), dht_alpha_compare_peers);
				libp2p_utils_vector_free(next_candidates);
				next_candidates = libp2p_utils_vector_new(1);
				for (int ci = 0; ci < total && ci < 3; ci++)
					if (ranked[ci] != NULL)
						libp2p_utils_vector_add(next_candidates, ranked[ci]);
				free(ranked);
			}
		}
		libp2p_utils_vector_free(candidates);
		candidates = next_candidates;
		rounds++;
	}

	libp2p_message_free(message);
	libp2p_utils_vector_free(candidates);
	libp2p_utils_vector_free(queried);

	if (found) {
		*peers = result_peers;
	} else {
		libp2p_utils_vector_free(result_peers);
		*peers = NULL;
	}
	return found;
}

/**
 * Looking for a provider of a hash. This first looks locally, then asks the network
 * @param routing the context
 * @param key the hash to look for
 * @param key_size the size of the hash
 * @param peers the results
 * @returns true(1) on success, otherwise false(0)
 */
int ipfs_routing_online_find_providers(struct IpfsRouting* routing, const unsigned char* key, size_t key_size, struct Libp2pVector** peers) {
	unsigned char* peer_id;
	int peer_id_size;
	struct Libp2pPeer* peer;

	// see if we can find the key, and retrieve the peer who has it
	if (!libp2p_providerstore_get(routing->local_node->providerstore, key, key_size, &peer_id, &peer_id_size)) {
		libp2p_logger_debug("online", "%s: Unable to find provider locally... Asking network\n", libp2p_peer_id_to_string(routing->local_node->identity->peer));
		// we need to look remotely
		return ipfs_routing_online_find_remote_providers(routing, key, key_size, peers);
	}

	libp2p_logger_debug("online", "%s: Found provider locally. Searching for peer.\n", libp2p_peer_id_to_string(routing->local_node->identity->peer));
	// now translate the peer id into a peer to get the multiaddresses
	peer = libp2p_peerstore_get_peer(routing->local_node->peerstore, peer_id, peer_id_size);
	free(peer_id);
	if (peer == NULL) {
		libp2p_logger_error("online", "find_providers: We said we had the peer, but then we couldn't find it.\n");
		return 0;
	}

	libp2p_logger_debug("online", "%s: Found peer %s.\n", libp2p_peer_id_to_string(routing->local_node->identity->peer), libp2p_peer_id_to_string(peer));

	*peers = libp2p_utils_vector_new(1);
	libp2p_utils_vector_add(*peers, peer);
	return 1;
}

/***
 * helper method. Connect to a peer and ask it for information
 * about another peer
 */
int ipfs_routing_online_ask_peer_for_peer(struct IpfsRouting* routing, struct Libp2pPeer* whoToAsk, const unsigned char* peer_id, size_t peer_id_size, struct Libp2pPeer** result) {
	int retVal = 0;
	struct KademliaMessage *message = NULL, *return_message = NULL;

	if (whoToAsk->connection_type == CONNECTION_TYPE_CONNECTED) {
		message = libp2p_message_new();
		if (message == NULL)
			goto exit;
		message->message_type = MESSAGE_TYPE_FIND_NODE;
		message->key_size = peer_id_size;
		message->key = malloc(peer_id_size);
		if (message->key == NULL)
			goto exit;
		memcpy(message->key, peer_id, peer_id_size);

		return_message = ipfs_routing_online_send_receive_message(routing, whoToAsk, message);
		if (return_message == NULL) {
			// some kind of network error
			whoToAsk->connection_type = CONNECTION_TYPE_NOT_CONNECTED;
			char* id[whoToAsk->id_size + 1];
			memcpy(id, whoToAsk->id, whoToAsk->id_size);
			id[whoToAsk->id_size] = 0;
			libp2p_logger_error("online", "Connection to %s is broken\n", id);
			goto exit;
		}
		if (return_message->provider_peer_head == NULL || return_message->provider_peer_head->item == NULL)
			goto exit;

		*result = libp2p_peer_copy(return_message->provider_peer_head->item);

	} else {
		goto exit;
	}

	retVal = 1;
exit:
	if (return_message != NULL)
		libp2p_message_free(return_message);
	if (message != NULL)
		libp2p_message_free(message);

	return retVal;
}

/**
 * Find a peer using iterative Kademlia-style lookup.
 * @param routing the context
 * @param peer_id the id to look for
 * @param peer_id_size the size of the id
 * @param peer the result of the search
 * @returns true(1) on success, otherwise false(0)
 */
static int find_peer_inner(struct IpfsRouting* routing, const unsigned char* peer_id, size_t peer_id_size, struct Libp2pPeer** result);
int ipfs_routing_online_find_peer(struct IpfsRouting* routing, const unsigned char* peer_id, size_t peer_id_size, struct Libp2pPeer** result) {
	pthread_mutex_lock(&dht_lookup_lock);
	int r = find_peer_inner(routing, peer_id, peer_id_size, result);
	pthread_mutex_unlock(&dht_lookup_lock);
	return r;
}

static int find_peer_inner(struct IpfsRouting* routing, const unsigned char* peer_id, size_t peer_id_size, struct Libp2pPeer** result) {
	/* The wire key and distance math need the RAW multihash; callers pass
	 * the base58 peer id string (peerstore convention). */
	unsigned char raw_id[64];
	struct Libp2pPeer id_view;
	memset(&id_view, 0, sizeof(id_view));
	id_view.id = (char*)peer_id;
	id_view.id_size = peer_id_size;
	size_t raw_len = dht_id_raw_bytes(&id_view, raw_id, sizeof(raw_id));
	const unsigned char* wire_key = raw_len > 0 ? raw_id : peer_id;
	size_t wire_key_size = raw_len > 0 ? raw_len : peer_id_size;
	dht_alpha_target = wire_key;
	dht_alpha_target_size = wire_key_size;
	// first look to see if we have it in the local peerstore
	struct Peerstore* peerstore = routing->local_node->peerstore;
	*result = libp2p_peerstore_get_peer(peerstore, (unsigned char*)peer_id, peer_id_size);
	if (*result != NULL) {
		return 1;
	}

	struct Libp2pVector* queried = libp2p_utils_vector_new(1);
	struct Libp2pVector* candidates = libp2p_utils_vector_new(1);

	// Seed candidates: any dialable non-local peer (see find_remote_providers)
	struct Libp2pLinkedList* current = peerstore->head_entry;
	while (current != NULL) {
		struct PeerEntry* entry = (struct PeerEntry*)current->item;
		if (entry != NULL && entry->peer != NULL && !entry->peer->is_local &&
		    (entry->peer->connection_type == CONNECTION_TYPE_CONNECTED ||
		     (entry->peer->addr_head != NULL && entry->peer->addr_head->item != NULL))) {
			libp2p_utils_vector_add(candidates, entry->peer);
		}
		current = current->next;
	}

	struct KademliaMessage* message = libp2p_message_new();
	message->message_type = MESSAGE_TYPE_FIND_NODE;
	message->key_size = wire_key_size;
	message->key = malloc(peer_id_size > wire_key_size ? peer_id_size : wire_key_size);
	if (message->key == NULL) {
		libp2p_message_free(message);
		libp2p_utils_vector_free(queried);
		libp2p_utils_vector_free(candidates);
		return 0;
	}
	memcpy(message->key, wire_key, message->key_size);
	dht_alpha_target = (const unsigned char*)message->key;
	dht_alpha_target_size = message->key_size;

	int rounds = 0;
	while (candidates->total > 0 && rounds < IPFS_DHT_MAX_LOOKUP_ROUNDS) {
		struct Libp2pVector* next_candidates = libp2p_utils_vector_new(1);
		for (int i = 0; i < candidates->total; i++) {
			struct Libp2pPeer* peer = (struct Libp2pPeer*)libp2p_utils_vector_get(candidates, i);
			if (peer == NULL || peer_id_in_vector(queried, (unsigned char*)peer->id, peer->id_size))
				continue;
			libp2p_utils_vector_add(queried, peer);

			/* No connection gate: dht_query_peer dials strangers on demand. */
			struct KademliaMessage* ret = dht_query_peer(routing, peer, message);
			if (ret == NULL)
				continue;

			// Check if this peer knows the target directly
			if (ret->provider_peer_head != NULL && ret->provider_peer_head->item != NULL) {
				struct Libp2pPeer* found_peer = (struct Libp2pPeer*)ret->provider_peer_head->item;
				if (found_peer->id_size == peer_id_size && memcmp(found_peer->id, peer_id, peer_id_size) == 0) {
					*result = libp2p_peer_copy(found_peer);
					libp2p_message_free(ret);
					libp2p_utils_vector_free(next_candidates);
					libp2p_utils_vector_free(candidates);
					libp2p_utils_vector_free(queried);
					libp2p_message_free(message);
					return 1;
				}
			}

			// Collect closer peers for next round
			struct Libp2pLinkedList* closer = ret->closer_peer_head;
			while (closer != NULL) {
				struct Libp2pPeer* closer_peer = (struct Libp2pPeer*)closer->item;
				if (closer_peer != NULL && !peer_id_in_vector(queried, (unsigned char*)closer_peer->id, closer_peer->id_size)) {
					libp2p_peerstore_add_peer(routing->local_node->peerstore, closer_peer);
					struct Libp2pPeer* stored = libp2p_peerstore_get_peer(routing->local_node->peerstore, (unsigned char*)closer_peer->id, closer_peer->id_size);
					if (stored != NULL)
						libp2p_utils_vector_add(next_candidates, stored);
				}
				closer = closer->next;
			}
			libp2p_message_free(ret);
		}
		/* Keep only the alpha=3 closest candidates for the next round. */
		{
			int total = next_candidates->total;
			struct Libp2pPeer** ranked = (total > 0) ? calloc((size_t)total, sizeof(*ranked)) : NULL;
			if (ranked) {
				for (int ci = 0; ci < total; ci++)
					ranked[ci] = (struct Libp2pPeer*)libp2p_utils_vector_get(next_candidates, ci);
				qsort(ranked, (size_t)total, sizeof(*ranked), dht_alpha_compare_peers);
				libp2p_utils_vector_free(next_candidates);
				next_candidates = libp2p_utils_vector_new(1);
				for (int ci = 0; ci < total && ci < 3; ci++)
					if (ranked[ci] != NULL)
						libp2p_utils_vector_add(next_candidates, ranked[ci]);
				free(ranked);
			}
		}
		libp2p_utils_vector_free(candidates);
		candidates = next_candidates;
		rounds++;
	}

	libp2p_utils_vector_free(candidates);
	libp2p_utils_vector_free(queried);
	libp2p_message_free(message);
	return 0;
}

struct Libp2pPeer* ipfs_routing_online_build_local_peer(struct IpfsRouting* routing) {
	// create the local_peer to be attached to the message
	struct Libp2pPeer* local_peer = libp2p_peer_copy(routing->local_node->identity->peer);
	local_peer->connection_type = CONNECTION_TYPE_CONNECTED;
	/* libp2p_peer_copy SHALLOW-copies sessionContext (peer.c), and
	 * libp2p_peer_free FREES it — when the provide message is freed, the
	 * shared sessionContext would be freed out from under the identity
	 * peer, corrupting the heap (the daemon-crash-on-add bug: layout-
	 * dependent, masked under lldb). The copy never owns it. */
	local_peer->sessionContext = NULL;
	/* the copy deep-copied the identity's addrs; we advertise fresh ones
	 * below, so drop the copies (they leaked here) */
	while (local_peer->addr_head != NULL) {
		struct Libp2pLinkedList* dead = local_peer->addr_head;
		local_peer->addr_head = dead->next;
		multiaddress_free((struct MultiAddress*)dead->item);
		free(dead);
	}
	local_peer->addr_head = NULL;

	/* Advertise the configured swarm addresses (with the peer id appended)
	 * instead of a hardcoded loopback address. Unspecified binds are
	 * substituted with loopback and warned about: the correct fix is
	 * observed-address tracking via Identify (see P1 #14). */
	struct Libp2pLinkedList* cur = routing->local_node->repo->config->addresses->swarm_head;
	while (cur != NULL) {
		if (cur->item == NULL) {
			cur = cur->next;
			continue;
		}
		const char* base = (const char*)cur->item;
		char addr[512];
		if (strstr(base, "0.0.0.0") != NULL || strstr(base, "/::/") != NULL || strcmp(base, "/ip6/::") == 0) {
			libp2p_logger_debug("online",
			                    "build_local_peer: swarm addr %s is an unspecified bind; advertising loopback. "
			                    "Observed-address tracking not yet implemented (P1 #14).\n",
			                    base);
			char substituted[512];
			snprintf(substituted, sizeof(substituted), "%s", base);
			char* p = strstr(substituted, "0.0.0.0");
			if (p != NULL) {
				size_t off = (size_t)(p - substituted);
				memmove(substituted + off + strlen("127.0.0.1") + 1, p + strlen("0.0.0.0"),
				        strlen(p + strlen("0.0.0.0")) + 1);
				memcpy(substituted + off, "127.0.0.1", strlen("127.0.0.1"));
			}
			snprintf(addr, sizeof(addr), "%s/ipfs/%s/", substituted, routing->local_node->identity->peer->id);
		} else {
			snprintf(addr, sizeof(addr), "%s/ipfs/%s/", base, routing->local_node->identity->peer->id);
		}
		struct MultiAddress* ma = multiaddress_new_from_string((char*)addr);
		if (ma == NULL) {
			libp2p_logger_error("online", "build_local_peer: could not parse addr %s\n", addr);
			cur = cur->next;
			continue;
		}
		struct Libp2pLinkedList* node = libp2p_utils_linked_list_new();
		if (node == NULL) {
			multiaddress_free(ma);
			cur = cur->next;
			continue;
		}
		node->item = ma;
		if (local_peer->addr_head == NULL) {
			local_peer->addr_head = node;
		} else {
			struct Libp2pLinkedList* tail = local_peer->addr_head;
			while (tail->next != NULL)
				tail = tail->next;
			tail->next = node;
		}
		libp2p_logger_debug("online", "Adding local MultiAddress %s to peer.\n", ma->string);
		cur = cur->next;
	}
	if (local_peer->addr_head == NULL) {
		/* fall back to loopback on the first configured port, if any */
		struct MultiAddress* temp_ma = multiaddress_new_from_string(
		        (char*)routing->local_node->repo->config->addresses->swarm_head->item);
		int port = multiaddress_get_ip_port(temp_ma);
		multiaddress_free(temp_ma);
		char str[255];
		sprintf(str, "/ip4/127.0.0.1/tcp/%d/ipfs/%s/", port, routing->local_node->identity->peer->id);
		struct MultiAddress* ma = multiaddress_new_from_string(str);
		local_peer->addr_head = libp2p_utils_linked_list_new();
		local_peer->addr_head->item = ma;
	}
	return local_peer;
}

/**
 * Notify the network that this host can provide this key
 * @param routing information about this host
 * @param key the key (hash) of the data
 * @param key_size the length of the key
 * @returns true(1) on success, otherwise false
 */
int ipfs_routing_online_provide(struct IpfsRouting* routing, const unsigned char* key, size_t key_size) {
	// build a Libp2pPeer that represents this peer
	struct Libp2pPeer* local_peer = ipfs_routing_online_build_local_peer(routing);

	// create the message (wire key = full multihash, see dht_normalize_key)
	unsigned char norm_key[64];
	size_t norm_len = dht_normalize_key(key, key_size, norm_key, sizeof(norm_key));
	if (norm_len == 0) {
		libp2p_peer_free(local_peer);
		return 0;
	}
	struct KademliaMessage* msg = libp2p_message_new();
	msg->key_size = norm_len;
	msg->key = malloc(msg->key_size);
	if (msg->key == NULL) {
		libp2p_message_free(msg);
		return 0;
	}
	memcpy(msg->key, norm_key, msg->key_size);
	msg->message_type = MESSAGE_TYPE_ADD_PROVIDER;
	msg->provider_peer_head = libp2p_utils_linked_list_new();
	msg->provider_peer_head->item = local_peer;

	/* Send ADD_PROVIDER to the K closest peers to the key (Kubo's behavior),
	 * announcing over the v2 stack (dial-on-demand). */
	int sent = ipfs_routing_online_announce_nearest(routing, msg, 20) > 0;

	// this will take care of freeing local_peer too
	libp2p_message_free(msg);

	return sent;
}

/**
 * Ping a remote
 * @param routing the context
 * @param message the message that we want to send
 * @returns true(1) on success, otherwise false(0)
 */
int ipfs_routing_online_ping(struct IpfsRouting* routing, struct Libp2pPeer* peer) {
	struct KademliaMessage *outMsg = NULL, *inMsg = NULL;
	int retVal = 0;

	if (peer->connection_type != CONNECTION_TYPE_CONNECTED) {
		if (!libp2p_peer_connect(routing->local_node->dialer, peer, routing->local_node->peerstore, routing->local_node->repo->config->datastore, 5))
			goto exit;
	}
	if (peer->connection_type == CONNECTION_TYPE_CONNECTED) {
		// build the message
		outMsg = libp2p_message_new();
		if (outMsg == NULL)
			goto exit;
		outMsg->message_type = MESSAGE_TYPE_PING;
		// send the message
		inMsg = ipfs_routing_online_send_receive_message(routing, peer, outMsg);

		if (inMsg == NULL) {
			goto exit;
		}

		if (inMsg == NULL || inMsg->message_type != MESSAGE_TYPE_PING)
			goto exit;
	}

	retVal = 1;
exit:
	if (inMsg != NULL)
		libp2p_message_free(inMsg);
	if (outMsg != NULL)
		libp2p_message_free(outMsg);

	return retVal;
}

/***
 * Ask a peer for a value
 * @param routing the context
 * @param peer the peer to ask
 * @param key the key to ask for
 * @param key_size the size of the key
 * @param buffer where to put the results
 * @param buffer_length the size of the buffer
 * @returns true(1) on success
 */
int ipfs_routing_online_get_peer_value(ipfs_routing* routing, const struct Libp2pPeer* peer, const unsigned char* key, size_t key_size, void** buffer, size_t* buffer_size) {
	// build message
	struct KademliaMessage* msg = libp2p_message_new();
	msg->key_size = key_size;
	msg->key = malloc(msg->key_size);
	if (msg->key == NULL) {
		libp2p_message_free(msg);
		return 0;
	}
	memcpy(msg->key, key, msg->key_size);
	msg->message_type = MESSAGE_TYPE_GET_VALUE;

	// send message and receive results — v2-first (dht_query_peer): the
	// legacy-only path needs a pre-negotiated sessionContext that v2-session
	// peers (kubo) never have, which silently killed every raw GET_VALUE
	// (the IPNS resolver's lookups)
	struct KademliaMessage* ret_msg = dht_query_peer(routing, (struct Libp2pPeer*)peer, msg);
	libp2p_message_free(msg);

	if (ret_msg == NULL) {
		DBG_SCOPE("online", "get_peer_value: no reply from %s\n", peer->id ? (const char*)peer->id : "?");
		return 0;
	}
	if (ret_msg->record == NULL || ret_msg->record->value_size <= 0) {
		DBG_SCOPE("online", "get_peer_value: reply from %s carried no record\n", peer->id ? (const char*)peer->id : "?");
		libp2p_message_free(ret_msg);
		return 0;
	}
	DBG_SCOPE("online", "get_peer_value: got %zu bytes from %s\n", ret_msg->record->value_size, peer->id ? (const char*)peer->id : "?");
	// put message results into buffer
	*buffer_size = ret_msg->record->value_size;
	*buffer = malloc(*buffer_size);
	if (*buffer == NULL) {
		*buffer_size = 0;
		libp2p_message_free(ret_msg);
		return 0;
	}
	memcpy(*buffer, ret_msg->record->value, *buffer_size);
	libp2p_message_free(ret_msg);
	return 1;
}

/**
 * Retrieve a value from the dht
 * @param routing the context
 * @param key the key
 * @param key_size the size of the key
 * @param buffer where to put the results
 * @param buffer_size the length of the buffer
 * @returns true(1) on success, false(0) otherwise
 */
int ipfs_routing_online_get_value(ipfs_routing* routing, const unsigned char* key, size_t key_size, void** buffer, size_t* buffer_size) {
	struct Libp2pVector* peers = NULL;
	int retVal = 0;

	// just to be sure
	*buffer_size = 0;

	// find a provider
	routing->FindProviders(routing, key, key_size, &peers);
	if (peers == NULL || peers->total == 0) {
		libp2p_logger_debug("online", "online_get_value returned no providers\n");
		/* IPNS records (and other raw DHT values) have no PROVIDERS — kubo
		 * answers GET_VALUE for keys it holds directly. Ask every connected
		 * peer before giving up (#48.1: the resolver's /ipns/ lookups died
		 * here without a single query reaching the wire). */
		int asked = 0;
		char asked_ids[10][128];
		for (struct Libp2pLinkedList* e = routing->local_node->peerstore->head_entry;
		     e != NULL && asked < 10; e = e->next) {
			struct PeerEntry* pe = (struct PeerEntry*)e->item;
			if (pe == NULL || pe->peer == NULL || pe->peer->id == NULL)
				continue;
			/* skip ourselves and all-'1' placeholder ids (base58 of
			 * zero-filled ids from session registration) — they crowd the
			 * ask budget out and dialing self loops the query back.
			 * peer->id is id_size bytes, NOT NUL-terminated: never strcmp. */
			if (routing->local_node->identity != NULL && routing->local_node->identity->peer != NULL &&
			    routing->local_node->identity->peer->id != NULL) {
				const char* self_id = routing->local_node->identity->peer->id;
				size_t self_len = strlen(self_id);
				if (pe->peer->id_size == self_len && memcmp(pe->peer->id, self_id, self_len) == 0)
					continue;
			}
			{
				size_t ones = 0;
				while (ones < pe->peer->id_size && pe->peer->id[ones] == '1')
					ones++;
				if (ones > 20)
					continue;
			}
			/* no is_connected filter: v2-session peers don't always carry the
			 * legacy connection_type flag (#42); get_peer_value fails fast on
			 * genuinely unreachable peers */
			snprintf(asked_ids[asked], 128, "%s", pe->peer->id);
			asked++;
			DBG_SCOPE("online", "get_value: asking peer %s for a raw DHT value\n", pe->peer->id);
			if (ipfs_routing_online_get_peer_value(routing, pe->peer, key, key_size, buffer, buffer_size)) {
				if (peers != NULL)
					libp2p_utils_vector_free(peers);
				return 1;
			}
		}
		/* v2-session peers may not be in the peerstore at all (#42 pattern):
		 * ask them too, via stack-built peers */
		{
			char v2_ids[10][128];
			int n_v2 = ipfs_v2_listen_sessions_snapshot(routing->local_node, v2_ids, 10);
			n_v2 += ipfs_v2_dial_sessions_snapshot(routing->local_node, v2_ids + n_v2, 10 - n_v2);
			DBG_SCOPE("online", "get_value: fallback asked=%d v2_sessions=%d\n", asked, n_v2);
			for (int i = 0; i < n_v2 && asked < 20; i++) {
				int dup = 0;
				for (int j = 0; j < asked && j < 10; j++)
					if (strcmp(asked_ids[j], v2_ids[i]) == 0) {
						dup = 1;
						break;
					}
				if (dup)
					continue;
				struct Libp2pPeer vp;
				memset(&vp, 0, sizeof(vp));
				vp.id = v2_ids[i];
				vp.id_size = strlen(v2_ids[i]);
				DBG_SCOPE("online", "get_value: asking v2 peer %s for a raw DHT value\n", v2_ids[i]);
				if (ipfs_routing_online_get_peer_value(routing, &vp, key, key_size, buffer, buffer_size)) {
					if (peers != NULL)
						libp2p_utils_vector_free(peers);
					return 1;
				}
			}
		}
		goto exit;
	}

	libp2p_logger_debug("online", "FindProviders returned %d providers\n", peers->total);

	for (int i = 0; i < peers->total; i++) {
		struct Libp2pPeer* current_peer = libp2p_peerstore_get_or_add_peer(routing->local_node->peerstore, libp2p_utils_vector_get(peers, i));
		if (current_peer->is_local) {
			// it's a local fetch. Retrieve it
			libp2p_logger_debug("online", "It is a local fetch. Attempting get_value locally.\n");
			if (ipfs_routing_generic_get_value(routing, key, key_size, buffer, buffer_size)) {
				retVal = 1;
				break;
			}
		} else if (libp2p_peer_is_connected(current_peer)) {
			libp2p_logger_debug("online", "It is a remote fetch to a peer that is already connected. Attemping get_peer_value for peer %s.\n", libp2p_peer_id_to_string(current_peer));
			// ask a connected peer for the file. If unsuccessful, continue in the loop.
			if (ipfs_routing_online_get_peer_value(routing, current_peer, key, key_size, buffer, buffer_size)) {
				retVal = 1;
				goto exit;
			}
		}
	}
	if (!retVal) {
		// we didn't get the file. Try to connect to the peers we're not connected to, and ask for the file
		for (int i = 0; i < peers->total; i++) {
			struct Libp2pPeer* current_peer = (struct Libp2pPeer*)libp2p_utils_vector_get(peers, i);
			if (current_peer->is_local) {
				// we tried this once, it didn't work. Skip it.
				continue;
			}
			if (!libp2p_peer_is_connected(current_peer)) {
				// attempt to connect. If unsuccessful, continue in the loop.
				libp2p_logger_debug("online", "Attempting to connect to peer to retrieve file\n");
				if (libp2p_peer_connect(routing->local_node->dialer, current_peer, routing->local_node->peerstore, routing->local_node->repo->config->datastore, 5)) {
					libp2p_logger_debug("online", "Peer connected\n");
					if (ipfs_routing_online_get_peer_value(routing, current_peer, key, key_size, buffer, buffer_size)) {
						libp2p_logger_debug("online", "Retrieved a value\n");
						retVal = 1;
						goto exit;
					} else {
						libp2p_logger_debug("online", "Did not retrieve a value\n");
					}
				}
			}
		}
		if (buffer_size == 0)
			goto exit;
	}

	retVal = 1;
exit:
	if (peers != NULL) {
		/* Free the vector, not the items
		for (int i = 0; i < peers->total; i++) {
			struct Libp2pPeer* current = libp2p_utils_vector_get(peers, i);
			libp2p_peer_free(current);
		}
		*/
		libp2p_utils_vector_free(peers);
	}
	return retVal;
}


/**
 * Connects to swarm
 * @param routing the routing struct
 * @returns 0 on success, otherwise error code
 */
int ipfs_routing_online_bootstrap(struct IpfsRouting* routing) {
	char* peer_id = NULL;
	int peer_id_size = 0;
	struct MultiAddress* address = NULL;
	struct Libp2pPeer* peer = NULL;

	// for each address in our bootstrap list, add info into the peerstore
	struct Libp2pVector* bootstrap_peers = routing->local_node->repo->config->bootstrap_peers;
	for (int i = 0; i < bootstrap_peers->total; i++) {
		address = (struct MultiAddress*)libp2p_utils_vector_get(bootstrap_peers, i);
		// attempt to get the peer ID
		peer_id = multiaddress_get_peer_id(address);
		if (peer_id != NULL) {
			peer_id_size = strlen(peer_id);
			// Check if peer already exists to prevent duplicates
			peer = libp2p_peerstore_get_peer(routing->local_node->peerstore, (const unsigned char*)peer_id, peer_id_size);
			if (peer == NULL) {
				peer = libp2p_peer_new();
				peer->id_size = peer_id_size;
				peer->id = malloc(peer->id_size + 1);
				if (peer->id == NULL) { // out of memory?
					libp2p_peer_free(peer);
					free(peer_id);
					return -1;
				}
				memcpy(peer->id, peer_id, peer->id_size);
				peer->id[peer->id_size] = 0;
				peer->addr_head = libp2p_utils_linked_list_new();
				if (peer->addr_head == NULL) { // out of memory?
					libp2p_peer_free(peer);
					free(peer_id);
					return -1;
				}
				peer->addr_head->item = multiaddress_copy(address);
				libp2p_peerstore_add_peer(routing->local_node->peerstore, peer);
				libp2p_peer_free(peer);
				// now find it and attempt to connect
				peer = libp2p_peerstore_get_peer(routing->local_node->peerstore, (const unsigned char*)peer_id, peer_id_size);
			}
			free(peer_id);
			if (peer == NULL) {
				return -1; // this should never happen
			}
			if (peer->sessionContext == NULL) {
				/* Dial via the v2 stack ONLY: the legacy join_swarm dialer
				 * fails against public peers AND leaves half-broken sessions
				 * whose teardown crashes unrelated threads (observed:
				 * multistream_peek NULL-deref). Unresolvable entries are
				 * skipped; the dnsaddr resolver materializes /dns4 at
				 * config load, so healthy configs are all /ip4 literals. */
				char* boot_ip = NULL;
				int boot_port = multiaddress_get_ip_port(address);
				if (boot_port > 0 && multiaddress_get_ip_address(address, &boot_ip) && boot_ip != NULL) {
					char ma_buf[160];
					snprintf(ma_buf, sizeof(ma_buf),
					         strncmp(address->string, "/ip6/", 5) == 0 ? "/ip6/%s/tcp/%d" : "/ip4/%s/tcp/%d",
					         boot_ip, boot_port);
					char pidbuf[128];
					size_t pid_len = peer->id_size < sizeof(pidbuf) - 1 ? peer->id_size : sizeof(pidbuf) - 1;
					memcpy(pidbuf, peer->id, pid_len);
					pidbuf[pid_len] = 0;
					struct YamuxSession* vs = NULL;
					if (ipfs_v2_dial_cached(ma_buf, pidbuf,
					                        &routing->local_node->identity->private_key,
					                        routing->local_node, &vs) == 0 &&
					    vs != NULL) {
						peer->connection_type = CONNECTION_TYPE_CONNECTED;
						DBG_SCOPE("dht_lookup", "bootstrap: v2 connected to %s (%s)\n", pidbuf, ma_buf);
					} else {
						libp2p_logger_debug("online", "bootstrap: v2 dial to %s failed; skipping.\n", pidbuf);
					}
					free(boot_ip);
				}
			}
		}
	}

	return 0;
}

/**
 * Create a new ipfs_routing struct for online clients
 * @param fs_repo the repo
 * @param private_key the local private key
 * @reurns the ipfs_routing struct that handles messages
 */
ipfs_routing* ipfs_routing_new_online(struct IpfsNode* local_node, struct RsaPrivateKey* private_key) {
	ipfs_routing* onlineRouting = malloc(sizeof(ipfs_routing));

	if (onlineRouting) {
		onlineRouting->local_node = local_node;
		onlineRouting->sk = private_key;

		onlineRouting->PutValue = ipfs_routing_generic_put_value;
		onlineRouting->GetValue = ipfs_routing_online_get_value;
		onlineRouting->FindProviders = ipfs_routing_online_find_providers;
		onlineRouting->FindPeer = ipfs_routing_online_find_peer;
		onlineRouting->Provide = ipfs_routing_online_provide;
		onlineRouting->Ping = ipfs_routing_online_ping;
		onlineRouting->Bootstrap = ipfs_routing_online_bootstrap;
		onlineRouting->Listen = ipfs_null_listen;
		onlineRouting->Shutdown = ipfs_null_shutdown;
	}

	onlineRouting->local_node->mode = MODE_ONLINE;

	onlineRouting->Bootstrap(onlineRouting);

	return onlineRouting;
}

int ipfs_routing_online_free(ipfs_routing* incoming) {
	free(incoming);
	return 1;
}
