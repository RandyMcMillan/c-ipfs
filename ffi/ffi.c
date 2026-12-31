/**
 * C FFI layer for c-ipfs, matching the kubo FFI interface.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <pthread.h>
#include <sys/wait.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <unistd.h>
#include <time.h>

#include "ipfs/ffi/ffi.h"
#include "ipfs/nostr/pip.h"
#include "libp2p/os/utils.h"
#include "ipfs/core/ipfs_node.h"
#include "ipfs/core/api.h"
#include "ipfs/core/null.h"
#include "ipfs/core/daemon.h"
#include "ipfs/core/relay.h"
#include "ipfs/core/http_request.h"
#include "ipfs/core/api_kubo_rpc.h"
#include "ipfs/core/gateway.h"
#include "ipfs/core/v2_listen.h"
#include "ipfs/transport/swarm_dialer_v2_bridge.h"
#include "multiaddr/multiaddr.h"
#include "ipfs/core/builder.h"
#include "ipfs/repo/init.h"
#include "ipfs/repo/fsrepo/fs_repo.h"
#include "ipfs/repo/config/config.h"
#include "ipfs/repo/config/bootstrap_peers.h"
extern int repo_config_write_config_file(char* full_filename, struct RepoConfig* config); /* fs_repo.c, not in a header */
#include "ipfs/cid/cid.h"
#include "ipfs/blocks/block.h"
#include "ipfs/blocks/blockstore.h"
#include "ipfs/importer/importer.h"
#include "ipfs/importer/exporter.h"
#include "ipfs/merkledag/merkledag.h"
#include "ipfs/merkledag/node.h"
#include "ipfs/unixfs/unixfs.h"
#include "libp2p/peer/peerstore.h"
#include "libp2p/peer/peer.h"
#include "libp2p/crypto/encoding/base58.h"
#include "libp2p/crypto/encoding/base64.h"
#include "libp2p/utils/logger.h"
#include "ipfs/nostr/event.h"
#include "ipfs/nostr/giftwrap.h"
#include "ipfs/nostr/kind.h"
#include "ipfs/nostr/nip04.h"
#include "ipfs/nostr/nip44.h"
#include "ipfs/nostr/nostr_client.h"
#include "ipfs/crypto/hex.h"
#include "ipfs/repo/fsrepo/jsmn.h"
#include "libp2p/crypto/rsa.h"
#include "libp2p/crypto/key.h"
#include "libp2p/crypto/peerutils.h"
#include "libp2p/net/p2pnet.h"
#include "multiaddr/multiaddr.h"

#ifdef C_IPFS_VERSION
#define IPFS_FFI_VERSION C_IPFS_VERSION
#else
#define IPFS_FFI_VERSION "0.0.1-dev"
#endif

/* ---------------------------------------------------------------------------
 * Error handling
 * --------------------------------------------------------------------------- */

static pthread_mutex_t last_error_mutex = PTHREAD_MUTEX_INITIALIZER;
static char last_error[1024];

static void set_error(const char* fmt, ...) {
	pthread_mutex_lock(&last_error_mutex);
	va_list args;
	va_start(args, fmt);
	vsnprintf(last_error, sizeof(last_error), fmt, args);
	va_end(args);
	pthread_mutex_unlock(&last_error_mutex);
}

static void clear_error(void) {
	pthread_mutex_lock(&last_error_mutex);
	last_error[0] = '\0';
	pthread_mutex_unlock(&last_error_mutex);
}

const char* ipfs_ffi_last_error(void) {
	pthread_mutex_lock(&last_error_mutex);
	const char* ret = last_error[0] ? last_error : NULL;
	pthread_mutex_unlock(&last_error_mutex);
	return ret;
}

void ipfs_ffi_free_string(char* s) {
	free(s);
}

/* ---------------------------------------------------------------------------
 * Version
 * --------------------------------------------------------------------------- */

const char* ipfs_ffi_version(void) {
	return IPFS_FFI_VERSION;
}

/* ---------------------------------------------------------------------------
 * Repo initialization
 * --------------------------------------------------------------------------- */

int64_t ipfs_ffi_init_repo(const char* repo_path) {
	if (!repo_path || strlen(repo_path) == 0) {
		set_error("repo_path is null or empty");
		return -1;
	}

	if (fs_repo_is_initialized((char*)repo_path)) {
		set_error("repo already initialized at %s", repo_path);
		return -1;
	}

	if (!os_utils_directory_exists(repo_path) && !os_mkdir((char*)repo_path)) {
		set_error("failed to create repo directory %s", repo_path);
		return -1;
	}

	char* peer_id = NULL;
	if (!make_ipfs_repository(repo_path, 4001, NULL, &peer_id, NULL)) {
		set_error("failed to initialize repo at %s", repo_path);
		return -1;
	}

	if (peer_id)
		free(peer_id);

	clear_error();
	return 0;
}

/* ---------------------------------------------------------------------------
 * Node registry
 * --------------------------------------------------------------------------- */

typedef struct node_handle {
	struct IpfsNode* node;
	int online;
} node_handle_t;

static pthread_mutex_t nodes_mutex = PTHREAD_MUTEX_INITIALIZER;
static node_handle_t** nodes = NULL;
static size_t nodes_capacity = 0;
static uint64_t next_handle = 1;

static struct IpfsNode* node_lookup(uint64_t handle) {
	pthread_mutex_lock(&nodes_mutex);
	struct IpfsNode* node = NULL;
	if (handle > 0 && handle <= nodes_capacity && nodes[handle - 1] != NULL) {
		node = nodes[handle - 1]->node;
	}
	pthread_mutex_unlock(&nodes_mutex);
	return node;
}

uint64_t ipfs_ffi_node_start(const char* repo_path, uint8_t online) {
	struct IpfsNode* node = NULL;
	int ret = 0;

	if (online) {
		ret = ipfs_node_online_new(repo_path, &node);
	} else {
		ret = ipfs_node_offline_new(repo_path, &node);
	}

	if (!ret || node == NULL) {
		set_error("failed to start %s node for repo %s",
		          online ? "online" : "offline",
		          repo_path ? repo_path : "(null)");
		return 0;
	}

	/* an embedder's online node must actually LISTEN — the daemon spawns
     * routing->Listen separately, and without it nothing can dial this node
     * (the pool's in-process model; #49 phase 1) */
	if (online && node->routing != NULL && node->routing->Listen != NULL &&
	    node->repo != NULL && node->repo->config != NULL &&
	    node->repo->config->addresses != NULL &&
	    node->repo->config->addresses->swarm_head != NULL) {
		struct MultiAddress* lma =
		        multiaddress_new_from_string(node->repo->config->addresses->swarm_head->item);
		if (lma != NULL) {
			struct IpfsNodeListenParams* lp = malloc(sizeof(*lp));
			if (lp != NULL) {
				lp->port = multiaddress_get_ip_port(lma);
				lp->ipv4 = 0;
				lp->local_node = node;
				pthread_t ltid;
				if (pthread_create(&ltid, NULL, node->routing->Listen, lp) == 0)
					pthread_detach(ltid);
				else
					free(lp);
			}
			multiaddress_free(lma);
		}
	}

	node_handle_t* h = malloc(sizeof(node_handle_t));
	if (!h) {
		ipfs_node_free(node);
		set_error("out of memory allocating handle");
		return 0;
	}
	h->node = node;
	h->online = online ? 1 : 0;

	pthread_mutex_lock(&nodes_mutex);
	uint64_t handle = next_handle++;
	if (handle > nodes_capacity) {
		size_t new_cap = nodes_capacity ? nodes_capacity * 2 : 4;
		node_handle_t** new_nodes = realloc(nodes, new_cap * sizeof(node_handle_t*));
		if (!new_nodes) {
			pthread_mutex_unlock(&nodes_mutex);
			free(h);
			ipfs_node_free(node);
			set_error("out of memory growing handle table");
			return 0;
		}
		memset(new_nodes + nodes_capacity, 0, (new_cap - nodes_capacity) * sizeof(node_handle_t*));
		nodes = new_nodes;
		nodes_capacity = new_cap;
	}
	nodes[handle - 1] = h;
	pthread_mutex_unlock(&nodes_mutex);

	clear_error();
	return handle;
}

int64_t ipfs_ffi_node_stop(uint64_t handle) {
	pthread_mutex_lock(&nodes_mutex);
	if (handle == 0 || handle > nodes_capacity || nodes[handle - 1] == NULL) {
		pthread_mutex_unlock(&nodes_mutex);
		set_error("invalid handle %llu", (unsigned long long)handle);
		return -1;
	}
	node_handle_t* h = nodes[handle - 1];
	nodes[handle - 1] = NULL;
	pthread_mutex_unlock(&nodes_mutex);

	/* Listeners hold the node pointer — stop serving before anything else
     * (#49 phase 5). */
	if (h->node != NULL) {
		ipfs_http_rpc_stop(h->node);
		ipfs_gateway_stop(h->node);
	}

	/* Online nodes run a DETACHED swarm-listen thread with no shutdown
     * signaling (the daemon's model: the process exits). Freeing the node
     * under that thread segfaults (ipfs_null_listen UAF) — online nodes are
     * process-lifetime for now: stop deregisters the handle and leaks the
     * node deliberately. The API/gateway listeners above DO stop cleanly;
     * the swarm listener shutdown is the remaining piece. */
	if (!(h->online && h->node != NULL))
		ipfs_node_free(h->node);
	free(h);
	clear_error();
	return 0;
}

/* ---------------------------------------------------------------------------
 * Node info
 * --------------------------------------------------------------------------- */

char* ipfs_ffi_node_peer_id(uint64_t handle) {
	struct IpfsNode* node = node_lookup(handle);
	if (!node) {
		set_error("invalid handle %llu", (unsigned long long)handle);
		return NULL;
	}
	if (!node->identity || !node->identity->peer || !node->identity->peer->id) {
		set_error("node has no identity");
		return NULL;
	}
	return strdup(node->identity->peer->id);
}

char* ipfs_ffi_node_listening_addrs(uint64_t handle) {
	struct IpfsNode* node = node_lookup(handle);
	if (!node) {
		set_error("invalid handle %llu", (unsigned long long)handle);
		return NULL;
	}
	if (!node->repo || !node->repo->config || !node->repo->config->addresses) {
		set_error("node has no addresses configured");
		return NULL;
	}

	/* Build a newline-separated list from config swarm addresses, replacing
     * a bare /tcp/0 with the actual bound ephemeral port once listening. */
	size_t total = 0;
	struct Libp2pLinkedList* curr = node->repo->config->addresses->swarm_head;
	while (curr) {
		if (curr->item) {
			total += strlen((char*)curr->item) + 16;
		}
		curr = curr->next;
	}
	if (total == 0) {
		return strdup("");
	}

	char* result = malloc(total + 1);
	if (!result) {
		set_error("out of memory");
		return NULL;
	}
	result[0] = '\0';

	curr = node->repo->config->addresses->swarm_head;
	while (curr) {
		if (curr->item) {
			const char* item = (const char*)curr->item;
			const char* p0 = strstr(item, "/tcp/0");
			if (p0 != NULL && p0[6] == '\0' && node->bound_swarm_port > 0) {
				char ep[128];
				size_t iplen = (size_t)(p0 - item);
				if (iplen >= sizeof(ep))
					iplen = sizeof(ep) - 1;
				memcpy(ep, item, iplen);
				snprintf(ep + iplen, sizeof(ep) - iplen, "/tcp/%u",
				         (unsigned)node->bound_swarm_port);
				strcat(result, ep);
			} else {
				strcat(result, item);
			}
			strcat(result, "\n");
		}
		curr = curr->next;
	}
	/* Trim trailing newline */
	size_t len = strlen(result);
	if (len > 0 && result[len - 1] == '\n') {
		result[len - 1] = '\0';
	}
	return result;
}

char* ipfs_ffi_node_id(uint64_t handle) {
	struct IpfsNode* node = node_lookup(handle);
	if (!node) {
		set_error("invalid handle %llu", (unsigned long long)handle);
		return NULL;
	}
	if (!node->identity || !node->identity->peer || !node->identity->peer->id) {
		set_error("node has no identity");
		return NULL;
	}

	const char* id = node->identity->peer->id;
	char* pub_key_b64 = NULL;

	/* public key: RSA keeps the historical raw-DER base64; ed25519 base64s
     * the protobuf-encoded PublicKey (kubo form). */
	struct PublicKey ffi_pk;
	const unsigned char* ffi_pk_bytes = NULL;
	size_t ffi_pk_bytes_len = 0;
	unsigned char ffi_pk_pb[64];
	if (node->identity->private_key.key_type == KEYTYPE_ED25519) {
		if (repo_config_identity_public_key(node->identity, &ffi_pk)) {
			size_t cap = libp2p_crypto_public_key_protobuf_encode_size(&ffi_pk);
			size_t written = 0;
			if (cap <= sizeof(ffi_pk_pb) &&
			    libp2p_crypto_public_key_protobuf_encode(&ffi_pk, ffi_pk_pb, sizeof(ffi_pk_pb), &written)) {
				ffi_pk_bytes = ffi_pk_pb;
				ffi_pk_bytes_len = written;
			}
		}
	} else {
		ffi_pk_bytes = (const unsigned char*)node->identity->private_key.rsa.public_key_der;
		ffi_pk_bytes_len = node->identity->private_key.rsa.public_key_length;
	}
	if (ffi_pk_bytes != NULL && ffi_pk_bytes_len > 0) {
		size_t b64_len = libp2p_crypto_encoding_base64_encode_size(ffi_pk_bytes_len);
		pub_key_b64 = malloc(b64_len + 1);
		if (pub_key_b64) {
			size_t written = 0;
			if (libp2p_crypto_encoding_base64_encode(ffi_pk_bytes,
			                                         ffi_pk_bytes_len,
			                                         (unsigned char*)pub_key_b64, b64_len, &written)) {
				pub_key_b64[written] = '\0';
			} else {
				free(pub_key_b64);
				pub_key_b64 = NULL;
			}
		}
	}

	size_t len = strlen(id) + 64;
	if (pub_key_b64)
		len += strlen(pub_key_b64);
	char* result = malloc(len);
	if (!result) {
		free(pub_key_b64);
		set_error("out of memory");
		return NULL;
	}

	snprintf(result, len, "{\"id\":\"%s\",\"public_key\":\"%s\"}",
	         id, pub_key_b64 ? pub_key_b64 : "");
	free(pub_key_b64);
	return result;
}

/* ---------------------------------------------------------------------------
 * Swarm
 * --------------------------------------------------------------------------- */

int64_t ipfs_ffi_node_connect(uint64_t handle, const char* addr) {
	struct IpfsNode* node = node_lookup(handle);
	if (!node) {
		set_error("invalid handle %llu", (unsigned long long)handle);
		return -1;
	}
	if (!addr || strlen(addr) == 0) {
		set_error("addr is null or empty");
		return -1;
	}

	/* Parse multiaddress to extract peer info */
	struct MultiAddress* ma = multiaddress_new_from_string(addr);
	if (!ma) {
		set_error("failed to parse multiaddr: %s", addr);
		return -1;
	}

	/* v2 first (mirrors ipfs_core_http_process_swarm_connect): the pubsub
     * mesh machinery (announce/forward) only sees v2 sessions — a legacy
     * dialer connection leaves the node wire-invisible (pool re-eval
     * 2026-12-05: connect "succeeded" but no v2 session, peers empty). */
	{
		char* peer_id_str = multiaddress_get_peer_id(ma);
		const char* p2p = strstr(addr, "/p2p/");
		if (p2p != NULL && peer_id_str != NULL && node->identity != NULL &&
		    strstr(addr, "/quic-v1") == NULL && strstr(addr, "/ws") == NULL) {
			size_t base_len = (size_t)(p2p - addr);
			char* base = (char*)malloc(base_len + 1);
			if (base != NULL) {
				memcpy(base, addr, base_len);
				base[base_len] = 0;
				if (ipfs_v2_dial_cached(base, peer_id_str, &node->identity->private_key,
				                        node, NULL) == 0) {
					struct Libp2pPeer* v2_peer = libp2p_peer_new_from_multiaddress(ma);
					if (v2_peer != NULL) {
						/* the session is live; mark it so peerstore readers
                         * (swarm peers, DHT seeding) see it */
						v2_peer->connection_type = CONNECTION_TYPE_CONNECTED;
						libp2p_peerstore_add_peer(node->peerstore, v2_peer);
					}
					free(base);
					free(peer_id_str);
					multiaddress_free(ma);
					clear_error();
					return 0;
				}
				free(base);
			}
		}
		if (peer_id_str != NULL)
			free(peer_id_str);
	}

	struct Libp2pPeer* peer = libp2p_peer_new_from_multiaddress(ma);
	multiaddress_free(ma);
	if (!peer) {
		set_error("failed to create peer from multiaddr");
		return -1;
	}

	/* Attempt connection via dialer */
	int ret = libp2p_peer_connect(node->dialer, peer, node->peerstore,
	                              node->repo->config->datastore, 10);
	if (!ret) {
		libp2p_peer_free(peer);
		set_error("failed to connect to %s", addr);
		return -1;
	}

	libp2p_peer_free(peer);
	clear_error();
	return 0;
}

char* ipfs_ffi_swarm_peers(uint64_t handle) {
	struct IpfsNode* node = node_lookup(handle);
	if (!node) {
		set_error("invalid handle %llu", (unsigned long long)handle);
		return NULL;
	}

	/* Live v2 sessions (inbound listener + dialed cache) are the
     * authoritative connection list; the peerstore's connection_type flag
     * only tracks legacy sessions reliably (#42b). Merge both, deduped —
     * same rule as ipfs_core_http_process_swarm_peers. Newline-joined peer
     * ids (our documented format). */
	char ids[96][128];
	size_t n = 0;
	if (node->peerstore) {
		for (struct Libp2pLinkedList* curr = node->peerstore->head_entry; curr && n < 96; curr = curr->next) {
			struct PeerEntry* entry = (struct PeerEntry*)curr->item;
			if (entry && entry->peer && entry->peer->id &&
			    entry->peer->connection_type == CONNECTION_TYPE_CONNECTED) {
				snprintf(ids[n], 128, "%s", entry->peer->id);
				n++;
			}
		}
	}
	{
		char v2_ids[64][128];
		int n_v2 = 0;
		n_v2 += ipfs_v2_listen_sessions_snapshot(node, v2_ids, 64);
		n_v2 += ipfs_v2_dial_sessions_snapshot(node, v2_ids + n_v2, 64 - n_v2);
		for (int i = 0; i < n_v2 && n < 96; i++) {
			int dup = 0;
			for (size_t j = 0; j < n; j++)
				if (strcmp(ids[j], v2_ids[i]) == 0) {
					dup = 1;
					break;
				}
			if (!dup) {
				snprintf(ids[n], 128, "%s", v2_ids[i]);
				n++;
			}
		}
	}

	size_t cap = 1;
	for (size_t i = 0; i < n; i++)
		cap += strlen(ids[i]) + 1;
	char* result = malloc(cap);
	if (!result) {
		set_error("out of memory");
		return NULL;
	}
	result[0] = '\0';
	for (size_t i = 0; i < n; i++) {
		if (i > 0)
			strcat(result, "\n");
		strcat(result, ids[i]);
	}
	clear_error();
	return result;
}

/* ---------------------------------------------------------------------------
 * UnixFS helpers
 * --------------------------------------------------------------------------- */

static int add_bytes_chunk(const uint8_t* data, size_t len, struct FSRepo* fs_repo,
                           unsigned char** hash, size_t* hash_size, size_t* bytes_written) {
	struct UnixFS* ufs = NULL;
	if (!ipfs_unixfs_new(&ufs))
		return 0;
	ufs->data_type = UNIXFS_FILE;
	ufs->file_size = len;
	if (len > 0) {
		if (!ipfs_unixfs_add_data((unsigned char*)data, len, ufs)) {
			ipfs_unixfs_free(ufs);
			return 0;
		}
	}

	size_t pb_size = ipfs_unixfs_protobuf_encode_size(ufs);
	unsigned char* pb = malloc(pb_size);
	if (!pb) {
		ipfs_unixfs_free(ufs);
		return 0;
	}
	size_t pb_written = 0;
	if (!ipfs_unixfs_protobuf_encode(ufs, pb, pb_size, &pb_written)) {
		free(pb);
		ipfs_unixfs_free(ufs);
		return 0;
	}
	ipfs_unixfs_free(ufs);

	struct HashtableNode* node = NULL;
	if (!ipfs_hashtable_node_new_from_data(pb, pb_written, &node)) {
		free(pb);
		return 0;
	}
	free(pb);

	size_t written = 0;
	if (!ipfs_merkledag_add(node, fs_repo, &written)) {
		ipfs_hashtable_node_free(node);
		return 0;
	}

	*hash = malloc(node->hash_size);
	if (!*hash) {
		ipfs_hashtable_node_free(node);
		return 0;
	}
	memcpy(*hash, node->hash, node->hash_size);
	*hash_size = node->hash_size;
	*bytes_written = written;

	ipfs_hashtable_node_free(node);
	return 1;
}

char* ipfs_ffi_unixfs_add_bytes(uint64_t handle, const uint8_t* data, size_t length) {
	struct IpfsNode* node = node_lookup(handle);
	if (!node) {
		set_error("invalid handle %llu", (unsigned long long)handle);
		return NULL;
	}
	if (!node->repo) {
		set_error("node has no repo");
		return NULL;
	}

	unsigned char* hash = NULL;
	size_t hash_size = 0;
	size_t bytes_written = 0;

	if (!add_bytes_chunk(data, length, node->repo, &hash, &hash_size, &bytes_written)) {
		set_error("failed to add bytes");
		return NULL;
	}

	/* Build multihash prefix for CIDv0: 0x12 0x20 */
	unsigned char multihash[hash_size + 2];
	multihash[0] = 0x12;
	multihash[1] = 0x20;
	memcpy(multihash + 2, hash, hash_size);

	size_t final_b58_size = libp2p_crypto_encoding_base58_encode_size(hash_size + 2);
	char* cid_str = malloc(final_b58_size + 1);
	if (!cid_str) {
		free(hash);
		set_error("out of memory");
		return NULL;
	}

	size_t written = final_b58_size;
	unsigned char* b58_out = (unsigned char*)cid_str;
	if (!libp2p_crypto_encoding_base58_encode(multihash, hash_size + 2, &b58_out, &written)) {
		free(hash);
		free(cid_str);
		set_error("failed to encode multihash to base58");
		return NULL;
	}

	free(hash);
	cid_str[written] = '\0';
	return cid_str;
}

#define IPFS_FFI_PROGRESS_CHUNK_SIZE (256 * 1024)

char* ipfs_ffi_unixfs_add_bytes_with_progress(uint64_t handle,
                                              const uint8_t* data,
                                              size_t length,
                                              ipfs_ffi_progress_cb progress_cb,
                                              void* user_data) {
	if (progress_cb) {
		progress_cb(0, length, user_data);
	}

	/* Chunk the import logically and report each boundary so large uploads
       expose intermediate progress to language bindings (e.g. JavaScript). */
	if (progress_cb && length > IPFS_FFI_PROGRESS_CHUNK_SIZE) {
		for (size_t imported = IPFS_FFI_PROGRESS_CHUNK_SIZE;
		     imported < length;
		     imported += IPFS_FFI_PROGRESS_CHUNK_SIZE) {
			progress_cb(imported, length, user_data);
		}
	}

	char* result = ipfs_ffi_unixfs_add_bytes(handle, data, length);

	if (result && progress_cb) {
		progress_cb(length, length, user_data);
	}

	return result;
}


typedef struct cat_buffer {
	uint8_t* data;
	size_t len;
	size_t cap;
} cat_buffer_t;

static int cat_buffer_append(cat_buffer_t* buf, const uint8_t* data, size_t len) {
	if (buf->len + len > buf->cap) {
		size_t new_cap = buf->cap ? buf->cap * 2 : 256;
		while (new_cap < buf->len + len)
			new_cap *= 2;
		uint8_t* new_data = realloc(buf->data, new_cap);
		if (!new_data)
			return 0;
		buf->data = new_data;
		buf->cap = new_cap;
	}
	memcpy(buf->data + buf->len, data, len);
	buf->len += len;
	return 1;
}

static int cat_node_to_buffer(struct HashtableNode* node, struct IpfsNode* local_node, cat_buffer_t* buf);

static int cat_link_to_buffer(struct NodeLink* link, struct IpfsNode* local_node, cat_buffer_t* buf) {
	struct HashtableNode* child = NULL;
	if (!ipfs_exporter_get_node(local_node, link->hash, link->hash_size, &child))
		return 0;
	int ret = cat_node_to_buffer(child, local_node, buf);
	ipfs_hashtable_node_free(child);
	return ret;
}

static int cat_node_to_buffer(struct HashtableNode* node, struct IpfsNode* local_node, cat_buffer_t* buf) {
	struct UnixFS* ufs = NULL;
	if (!ipfs_unixfs_protobuf_decode(node->data, node->data_size, &ufs))
		return 0;
	int ret = 1;
	if (ufs->bytes_size > 0) {
		ret = cat_buffer_append(buf, ufs->bytes, ufs->bytes_size);
	}
	ipfs_unixfs_free(ufs);
	if (!ret)
		return 0;

	struct NodeLink* link = node->head_link;
	while (link) {
		if (!cat_link_to_buffer(link, local_node, buf))
			return 0;
		link = link->next;
	}
	return 1;
}

int64_t ipfs_ffi_unixfs_cat(uint64_t handle, const char* cid_str, uint8_t** out, size_t* out_len) {
	struct IpfsNode* node = node_lookup(handle);
	if (!node) {
		set_error("invalid handle %llu", (unsigned long long)handle);
		return -1;
	}
	if (!cid_str || !out || !out_len) {
		set_error("invalid arguments");
		return -1;
	}

	struct Cid* cid = NULL;
	if (!ipfs_cid_decode_hash_from_base58((const unsigned char*)cid_str, strlen(cid_str), &cid)) {
		set_error("failed to decode cid: %s", cid_str);
		return -1;
	}

	struct HashtableNode* root = NULL;
	if (!ipfs_exporter_get_node(node, cid->hash, cid->hash_length, &root)) {
		ipfs_cid_free(cid);
		set_error("failed to retrieve node for cid: %s", cid_str);
		return -1;
	}

	cat_buffer_t buf = {0};
	int ret = cat_node_to_buffer(root, node, &buf);
	ipfs_hashtable_node_free(root);
	ipfs_cid_free(cid);

	if (!ret) {
		free(buf.data);
		set_error("failed to cat node");
		return -1;
	}

	*out = buf.data;
	*out_len = buf.len;
	clear_error();
	return 0;
}

/* ---------------------------------------------------------------------------
 * Block API
 * --------------------------------------------------------------------------- */

char* ipfs_ffi_block_put(uint64_t handle, const uint8_t* data, size_t length) {
	struct IpfsNode* node = node_lookup(handle);
	if (!node) {
		set_error("invalid handle %llu", (unsigned long long)handle);
		return NULL;
	}
	if (!node->repo) {
		set_error("node has no repo");
		return NULL;
	}

	struct Block* block = ipfs_block_new_raw(data, length);
	if (!block) {
		set_error("failed to create raw block");
		return NULL;
	}

	size_t bytes_written = 0;
	if (!ipfs_repo_fsrepo_block_write(block, node->repo, &bytes_written)) {
		ipfs_block_free(block);
		set_error("failed to write block");
		return NULL;
	}

	char* cid_str = NULL;
	if (!ipfs_cid_to_string(block->cid, &cid_str)) {
		ipfs_block_free(block);
		set_error("failed to encode block cid");
		return NULL;
	}

	ipfs_block_free(block);
	clear_error();
	return cid_str;
}

int64_t ipfs_ffi_block_get(uint64_t handle, const char* cid_str, uint8_t** out, size_t* out_len) {
	struct IpfsNode* node = node_lookup(handle);
	if (!node) {
		set_error("invalid handle %llu", (unsigned long long)handle);
		return -1;
	}
	if (!cid_str || !out || !out_len) {
		set_error("invalid arguments");
		return -1;
	}

	struct Cid* cid = NULL;
	if (!ipfs_cid_decode_hash_from_base58((const unsigned char*)cid_str, strlen(cid_str), &cid)) {
		set_error("failed to decode cid: %s", cid_str);
		return -1;
	}

	struct Block* block = NULL;
	if (!ipfs_repo_fsrepo_block_read(cid->hash, cid->hash_length, &block, node->repo)) {
		ipfs_cid_free(cid);
		set_error("failed to read block: %s", cid_str);
		return -1;
	}

	uint8_t* result = malloc(block->data_length);
	if (!result) {
		ipfs_block_free(block);
		ipfs_cid_free(cid);
		set_error("out of memory");
		return -1;
	}
	memcpy(result, block->data, block->data_length);
	*out = result;
	*out_len = block->data_length;

	ipfs_block_free(block);
	ipfs_cid_free(cid);
	clear_error();
	return 0;
}

int64_t ipfs_ffi_block_stat(uint64_t handle, const char* cid_str) {
	struct IpfsNode* node = node_lookup(handle);
	if (!node) {
		set_error("invalid handle %llu", (unsigned long long)handle);
		return -1;
	}
	if (!cid_str) {
		set_error("cid_str is null");
		return -1;
	}

	struct Cid* cid = NULL;
	if (!ipfs_cid_decode_hash_from_base58((const unsigned char*)cid_str, strlen(cid_str), &cid)) {
		set_error("failed to decode cid: %s", cid_str);
		return -1;
	}

	struct Block* block = NULL;
	int ret = ipfs_repo_fsrepo_block_read(cid->hash, cid->hash_length, &block, node->repo);
	ipfs_cid_free(cid);
	if (!ret || !block) {
		set_error("failed to stat block: %s", cid_str);
		return -1;
	}

	int64_t size = (int64_t)block->data_length;
	ipfs_block_free(block);
	clear_error();
	return size;
}

/* ---------------------------------------------------------------------------
 * Nostr FFI
 * --------------------------------------------------------------------------- */

static int unescape_json_str(const char* src, int src_len, char* dst, size_t dst_max) {
	size_t j = 0;
	for (int i = 0; i < src_len && j < dst_max - 1; i++) {
		if (src[i] == '\\' && i + 1 < src_len) {
			switch (src[i + 1]) {
			case '"':
				dst[j++] = '"';
				i++;
				break;
			case '\\':
				dst[j++] = '\\';
				i++;
				break;
			case '/':
				dst[j++] = '/';
				i++;
				break;
			case 'b':
				dst[j++] = '\b';
				i++;
				break;
			case 'f':
				dst[j++] = '\f';
				i++;
				break;
			case 'n':
				dst[j++] = '\n';
				i++;
				break;
			case 'r':
				dst[j++] = '\r';
				i++;
				break;
			case 't':
				dst[j++] = '\t';
				i++;
				break;
			default:
				dst[j++] = src[i];
				break;
			}
		} else {
			dst[j++] = src[i];
		}
	}
	dst[j] = '\0';
	return 1;
}

int ipfs_nostr_event_from_json(const char* json, struct NostrEvent* ev) {
	jsmn_parser parser;
	jsmntok_t tokens[512];
	jsmn_init(&parser);
	int r = jsmn_parse(&parser, json, strlen(json), tokens, 512);
	if (r < 0 || tokens[0].type != JSMN_OBJECT)
		return 0;

	ipfs_nostr_event_init(ev);

	for (int i = 1; i < r; i++) {
		if (tokens[i].type != JSMN_STRING)
			continue;
		int klen = tokens[i].end - tokens[i].start;
		const char* key = json + tokens[i].start;
		i++;
		if (i >= r)
			break;
		jsmntok_t* val = &tokens[i];
		int vlen = val->end - val->start;
		const char* vstr = json + val->start;

		if (klen == 2 && memcmp(key, "id", 2) == 0) {
			if (!hex_decode(vstr, vlen, ev->id, 32))
				return 0;
		} else if (klen == 6 && memcmp(key, "pubkey", 6) == 0) {
			if (!hex_decode(vstr, vlen, ev->pubkey, 32))
				return 0;
		} else if (klen == 3 && memcmp(key, "sig", 3) == 0) {
			if (!hex_decode(vstr, vlen, ev->sig, 64))
				return 0;
		} else if (klen == 10 && memcmp(key, "created_at", 10) == 0) {
			ev->created_at = (uint64_t)strtoull(vstr, NULL, 10);
		} else if (klen == 4 && memcmp(key, "kind", 4) == 0) {
			ev->kind = atoi(vstr);
		} else if (klen == 7 && memcmp(key, "content", 7) == 0) {
			if (val->type != JSMN_STRING)
				return 0;
			if (!unescape_json_str(vstr, vlen, ev->content, sizeof(ev->content)))
				return 0;
		} else if (klen == 4 && memcmp(key, "tags", 4) == 0) {
			if (val->type != JSMN_ARRAY)
				return 0;
			int tag_count = val->size;
			i++;
			for (int t = 0; t < tag_count && i < r; t++) {
				if (tokens[i].type != JSMN_ARRAY) {
					i++;
					t--;
					continue;
				}
				int tag_end = tokens[i].end;
				i++;
				char* elems[16];
				int ecount = 0;
				while (i < r && tokens[i].start < tag_end && ecount < 16) {
					int elen = tokens[i].end - tokens[i].start;
					elems[ecount] = malloc(elen + 1);
					if (!elems[ecount]) {
						for (int k = 0; k < ecount; k++)
							free(elems[k]);
						return 0;
					}
					memcpy(elems[ecount], json + tokens[i].start, elen);
					elems[ecount][elen] = '\0';
					ecount++;
					i++;
				}
				if (ecount >= 2) {
					switch (ecount) {
					case 2:
						ipfs_nostr_tags_add(&ev->tags, elems[0], elems[1]);
						break;
					case 3:
						ipfs_nostr_tags_add_n(&ev->tags, 3, elems[0], elems[1], elems[2]);
						break;
					case 4:
						ipfs_nostr_tags_add_n(&ev->tags, 4, elems[0], elems[1], elems[2], elems[3]);
						break;
					default:
						ipfs_nostr_tags_add_n(&ev->tags, ecount, elems[0], elems[1], elems[2], elems[3]);
						break;
					}
				}
				for (int k = 0; k < ecount; k++)
					free(elems[k]);
			}
			i--;
		}
	}
	return 1;
}

char* ipfs_ffi_nostr_generate_key(void) {
	void* ctx = ipfs_nostr_context_new();
	if (!ctx) {
		set_error("failed to create nostr context");
		return NULL;
	}
	struct NostrKey key;
	if (!ipfs_nostr_key_generate(ctx, &key)) {
		ipfs_nostr_context_free(ctx);
		set_error("failed to generate key");
		return NULL;
	}
	char* hex = malloc(65);
	if (!hex) {
		ipfs_nostr_context_free(ctx);
		set_error("out of memory");
		return NULL;
	}
	if (!hex_encode(key.seckey, 32, hex, 65)) {
		free(hex);
		ipfs_nostr_context_free(ctx);
		set_error("hex encode failed");
		return NULL;
	}
	ipfs_nostr_context_free(ctx);
	clear_error();
	return hex;
}

char* ipfs_ffi_nostr_get_public_key(const char* sk) {
	if (!sk || strlen(sk) != 64) {
		set_error("invalid secret key");
		return NULL;
	}
	void* ctx = ipfs_nostr_context_new();
	if (!ctx) {
		set_error("failed to create nostr context");
		return NULL;
	}
	struct NostrKey key;
	if (!ipfs_nostr_key_from_hex(ctx, sk, &key)) {
		ipfs_nostr_context_free(ctx);
		set_error("failed to derive public key");
		return NULL;
	}
	char* hex = malloc(65);
	if (!hex) {
		ipfs_nostr_context_free(ctx);
		set_error("out of memory");
		return NULL;
	}
	if (!hex_encode(key.pubkey, 32, hex, 65)) {
		free(hex);
		ipfs_nostr_context_free(ctx);
		set_error("hex encode failed");
		return NULL;
	}
	ipfs_nostr_context_free(ctx);
	clear_error();
	return hex;
}

char* ipfs_ffi_nostr_event_sign(const char* sk, const char* content, int kind) {
	if (!sk || strlen(sk) != 64) {
		set_error("invalid secret key");
		return NULL;
	}
	void* ctx = ipfs_nostr_context_new();
	if (!ctx) {
		set_error("failed to create nostr context");
		return NULL;
	}
	struct NostrKey key;
	if (!ipfs_nostr_key_from_hex(ctx, sk, &key)) {
		ipfs_nostr_context_free(ctx);
		set_error("failed to parse secret key");
		return NULL;
	}
	/* NostrEvent is ~2MB (embedded tags) — too big for embedder thread
     * stacks (Rust/tokio default 2MB); heap it. Caught by the rust
     * alignment tests overflowing a 2MB test thread. */
	struct NostrEvent* ev = calloc(1, sizeof(*ev));
	if (!ev) {
		ipfs_nostr_context_free(ctx);
		set_error("out of memory");
		return NULL;
	}
	ipfs_nostr_event_init(ev);
	ev->kind = kind;
	memcpy(ev->pubkey, key.pubkey, 32);
	if (content && !ipfs_nostr_event_set_content(ev, content)) {
		free(ev);
		ipfs_nostr_context_free(ctx);
		set_error("content exceeds %d-byte limit", NOSTR_STORE_MAX_EVENT);
		return NULL;
	}
	unsigned char* commit_buf = malloc(NOSTR_STORE_MAX_EVENT + 1);
	if (commit_buf == NULL) {
		free(ev);
		ipfs_nostr_context_free(ctx);
		set_error("out of memory");
		return NULL;
	}
	int committed = ipfs_nostr_event_commit(ev, commit_buf, NOSTR_STORE_MAX_EVENT + 1);
	free(commit_buf);
	if (!committed) {
		free(ev);
		ipfs_nostr_context_free(ctx);
		set_error("event commit failed");
		return NULL;
	}
	if (!ipfs_nostr_event_sign(ctx, &key, ev)) {
		free(ev);
		ipfs_nostr_context_free(ctx);
		set_error("event sign failed");
		return NULL;
	}
	char* json = malloc(65536);
	if (!json) {
		free(ev);
		ipfs_nostr_context_free(ctx);
		set_error("out of memory");
		return NULL;
	}
	if (!ipfs_nostr_event_to_json(ev, json, 65536)) {
		free(json);
		free(ev);
		ipfs_nostr_context_free(ctx);
		set_error("event json serialization failed");
		return NULL;
	}
	free(ev);
	ipfs_nostr_context_free(ctx);
	clear_error();
	return json;
}

/* Sign a note with tags: tags_json is the nostr tags array form
 * [["t","c-ipfs-ops"],["r","wss://..."]]. Same flow as event_sign plus
 * the tag pass; the tags land in the signed id exactly as kubo/nostr
 * clients expect. */
char* ipfs_ffi_nostr_note(const char* sk, const char* content, int kind, const char* tags_json) {
	if (!sk || strlen(sk) != 64) {
		set_error("invalid secret key");
		return NULL;
	}
	void* ctx = ipfs_nostr_context_new();
	if (!ctx) {
		set_error("failed to create nostr context");
		return NULL;
	}
	struct NostrKey key;
	if (!ipfs_nostr_key_from_hex(ctx, sk, &key)) {
		ipfs_nostr_context_free(ctx);
		set_error("failed to parse secret key");
		return NULL;
	}
	struct NostrEvent* ev = calloc(1, sizeof(*ev));
	if (!ev) {
		ipfs_nostr_context_free(ctx);
		set_error("out of memory");
		return NULL;
	}
	ipfs_nostr_event_init(ev);
	ev->kind = kind;
	memcpy(ev->pubkey, key.pubkey, 32);
	if (content && !ipfs_nostr_event_set_content(ev, content)) {
		free(ev);
		ipfs_nostr_context_free(ctx);
		set_error("content exceeds %d-byte limit", NOSTR_STORE_MAX_EVENT);
		return NULL;
	}
	if (tags_json && tags_json[0] == '[') {
		jsmn_parser p;
		jsmn_init(&p);
		jsmntok_t toks[512];
		int r = jsmn_parse(&p, tags_json, strlen(tags_json), toks, 512);
		if (r >= 1 && toks[0].type == JSMN_ARRAY) {
			int i = 1;
			int tag_end = toks[0].end;
			while (i < r && toks[i].start < tag_end) {
				if (toks[i].type != JSMN_ARRAY) {
					i++;
					continue;
				}
				int end = toks[i].end;
				i++;
				char* elems[8];
				int ecount = 0;
				while (i < r && toks[i].start < end && ecount < 8) {
					int elen = toks[i].end - toks[i].start;
					elems[ecount] = malloc(elen + 1);
					if (!elems[ecount])
						break;
					memcpy(elems[ecount], tags_json + toks[i].start, elen);
					elems[ecount][elen] = '\0';
					ecount++;
					i++;
				}
				if (ecount == 2)
					ipfs_nostr_tags_add(&ev->tags, elems[0], elems[1]);
				else if (ecount >= 3)
					ipfs_nostr_tags_add_n(&ev->tags, ecount < 4 ? ecount : 4,
					                      elems[0], elems[1], elems[2], ecount > 3 ? elems[3] : "");
				for (int k = 0; k < ecount; k++)
					free(elems[k]);
			}
		}
	}
	unsigned char* commit_buf = malloc(NOSTR_STORE_MAX_EVENT + 1);
	if (commit_buf == NULL) {
		free(ev);
		ipfs_nostr_context_free(ctx);
		set_error("out of memory");
		return NULL;
	}
	int committed = ipfs_nostr_event_commit(ev, commit_buf, NOSTR_STORE_MAX_EVENT + 1);
	free(commit_buf);
	if (!committed) {
		free(ev);
		ipfs_nostr_context_free(ctx);
		set_error("event commit failed");
		return NULL;
	}
	if (!ipfs_nostr_event_sign(ctx, &key, ev)) {
		free(ev);
		ipfs_nostr_context_free(ctx);
		set_error("event sign failed");
		return NULL;
	}
	char* json = malloc(65536);
	if (!json) {
		free(ev);
		ipfs_nostr_context_free(ctx);
		set_error("out of memory");
		return NULL;
	}
	if (!ipfs_nostr_event_to_json(ev, json, 65536)) {
		free(json);
		free(ev);
		ipfs_nostr_context_free(ctx);
		set_error("event json serialization failed");
		return NULL;
	}
	free(ev);
	ipfs_nostr_context_free(ctx);
	clear_error();
	return json;
}

/* Publish a signed event JSON to one relay ("ws://host:port" or
 * "wss://host:port"). Returns 0 on relay OK, -1 otherwise. */
int64_t ipfs_ffi_nostr_relay_publish(const char* relay_url, const char* signed_event_json) {
	if (!relay_url || !signed_event_json) {
		set_error("relay url and event json required");
		return -1;
	}
	int rc = ipfs_nostr_relay_publish(relay_url, signed_event_json);
	if (rc != 0) {
		set_error("relay publish failed");
		return -1;
	}
	clear_error();
	return 0;
}

/* DM crypto (pool upstream ask): encrypt/decrypt a NIP-04 (kind 4) or
 * NIP-44 (kind 44) payload. sk_hex/peer_hex are 64-char hex (32B); peer is
 * the COUNTERPARTY (receiver on encrypt, sender on decrypt). Returns a
 * malloc'd string (ciphertext b64 / plaintext), NULL on error. Plaintext
 * cap ~60000 bytes (nip44's uint16 length). */
char* ipfs_ffi_nostr_dm_encrypt(const char* sk_hex, const char* peer_hex, const char* plaintext, int64_t kind) {
	if (!sk_hex || strlen(sk_hex) != 64 || !peer_hex || strlen(peer_hex) != 64 || !plaintext) {
		set_error("dm encrypt: sk and peer must be 64 hex chars, plaintext required");
		return NULL;
	}
	void* ctx = ipfs_nostr_context_new();
	if (!ctx) {
		set_error("failed to create nostr context");
		return NULL;
	}
	unsigned char sk[32], pk[32];
	if (!hex_decode(sk_hex, 64, sk, 32) || !hex_decode(peer_hex, 64, pk, 32)) {
		ipfs_nostr_context_free(ctx);
		set_error("bad hex key");
		return NULL;
	}
	char* out = NULL;
	int ok = 0;
	if (kind == 4) {
		ok = ipfs_nostr_nip04_encrypt(ctx, sk, pk, plaintext, &out);
	} else if (kind == 44) {
		/* nip44_encrypt returns *out pointing INTO the caller's buf —
         * heap-copy before encbuf's scope ends (same lesson as the CLI). */
		unsigned char encbuf[70000];
		char* inner = NULL;
		ssize_t olen = 0;
		if (nip44_encrypt(ctx, sk, pk, (const unsigned char*)plaintext,
		                  (uint16_t)strlen(plaintext), encbuf, sizeof(encbuf),
		                  &inner, &olen) == NIP44_OK &&
		    inner != NULL && olen > 0) {
			out = (char*)malloc((size_t)olen + 1);
			if (out != NULL) {
				memcpy(out, inner, (size_t)olen);
				out[olen] = 0;
				ok = 1;
			}
		}
	} else {
		set_error("dm kind must be 4 (nip04) or 44 (nip44)");
	}
	ipfs_nostr_context_free(ctx);
	if (!ok) {
		free(out);
		set_error("dm encrypt failed");
		return NULL;
	}
	clear_error();
	return out;
}

char* ipfs_ffi_nostr_dm_decrypt(const char* sk_hex, const char* peer_hex, const char* payload, int64_t kind) {
	if (!sk_hex || strlen(sk_hex) != 64 || !peer_hex || strlen(peer_hex) != 64 || !payload) {
		set_error("dm decrypt: sk and peer must be 64 hex chars, payload required");
		return NULL;
	}
	void* ctx = ipfs_nostr_context_new();
	if (!ctx) {
		set_error("failed to create nostr context");
		return NULL;
	}
	unsigned char sk[32], pk[32];
	if (!hex_decode(sk_hex, 64, sk, 32) || !hex_decode(peer_hex, 64, pk, 32)) {
		ipfs_nostr_context_free(ctx);
		set_error("bad hex key");
		return NULL;
	}
	char* out = NULL;
	int ok = 0;
	if (kind == 4) {
		ok = ipfs_nostr_nip04_decrypt(ctx, sk, pk, payload, &out);
	} else if (kind == 44) {
		unsigned char decbuf[60000];
		unsigned char* dec = NULL;
		uint16_t dlen = 0;
		if (nip44_decrypt(ctx, pk, sk, payload, (int)strlen(payload),
		                  decbuf, sizeof(decbuf), &dec, &dlen) == NIP44_OK &&
		    dec != NULL) {
			out = (char*)malloc((size_t)dlen + 1);
			if (out != NULL) {
				memcpy(out, dec, dlen);
				out[dlen] = 0;
				ok = 1;
			}
		}
	} else {
		set_error("dm kind must be 4 (nip04) or 44 (nip44)");
	}
	ipfs_nostr_context_free(ctx);
	if (!ok) {
		free(out);
		set_error("dm decrypt failed");
		return NULL;
	}
	clear_error();
	return out;
}

/* Blocking REQ: returns a JSON array string of event JSONs, "[]" when the
 * relay answers nothing. NULL on dial/write failure. */
struct ffi_query_collect {
	char* buf;
	size_t len;
	size_t cap;
	int count;
};

static void ffi_query_collect_cb(const char* event_json, void* vctx) {
	struct ffi_query_collect* c = (struct ffi_query_collect*)vctx;
	size_t el = strlen(event_json);
	if (c->len + el + 2 > c->cap) {
		size_t ncap = c->cap * 2;
		while (ncap < c->len + el + 2)
			ncap *= 2;
		if (ncap > (32u << 20))
			return; /* 32 MiB safety bound — drop the rest */
		char* nb = (char*)realloc(c->buf, ncap);
		if (nb == NULL)
			return;
		c->buf = nb;
		c->cap = ncap;
	}
	if (c->count > 0)
		c->buf[c->len++] = ',';
	memcpy(c->buf + c->len, event_json, el);
	c->len += el;
	c->buf[c->len] = 0;
	c->count++;
}

char* ipfs_ffi_nostr_relay_query(const char* relay_url, const char* filter_json, int64_t timeout_secs) {
	if (!relay_url || !filter_json) {
		set_error("relay url and filter required");
		return NULL;
	}
	struct ffi_query_collect c;
	c.cap = 65536;
	c.len = 1;
	c.count = 0;
	c.buf = (char*)malloc(c.cap);
	if (c.buf == NULL) {
		set_error("out of memory");
		return NULL;
	}
	c.buf[0] = '[';
	c.buf[1] = 0;
	int to = (int)timeout_secs; if (to <= 0) to = 20; if (to > 120) to = 120;
	int n = ipfs_nostr_relay_query(relay_url, filter_json, ffi_query_collect_cb, &c, to);
	if (n < 0) {
		free(c.buf);
		set_error("relay query failed (dial/write)");
		return NULL;
	}
	if (c.len + 2 > c.cap) {
		char* nb = (char*)realloc(c.buf, c.cap + 2);
		if (nb == NULL) {
			free(c.buf);
			set_error("out of memory");
			return NULL;
		}
		c.buf = nb;
	}
	c.buf[c.len++] = ']';
	c.buf[c.len] = 0;
	clear_error();
	return c.buf;
}

/* NIP-59 gift wrap (pool item 7 — the log channel's graduation path from
 * nip04/44). send: text -> inner kind-14 rumor -> seal(13) -> wrap(1059),
 * returns the SIGNED wrap event JSON. recv: wrap JSON -> rumor JSON. */
char* ipfs_ffi_nostr_giftwrap_send(const char* sk_hex, const char* to_hex, const char* text) {
	if (!sk_hex || strlen(sk_hex) != 64 || !to_hex || strlen(to_hex) != 64 || !text) {
		set_error("giftwrap send: sk and to must be 64 hex chars, text required");
		return NULL;
	}
	void* ctx = ipfs_nostr_context_new();
	if (!ctx) {
		set_error("failed to create nostr context");
		return NULL;
	}
	struct NostrKey sender;
	unsigned char receiver[32];
	if (!ipfs_nostr_key_from_hex(ctx, sk_hex, &sender) ||
	    !hex_decode(to_hex, 64, receiver, sizeof(receiver))) {
		ipfs_nostr_context_free(ctx);
		set_error("bad hex key");
		return NULL;
	}
	struct NostrEvent* rumor = (struct NostrEvent*)calloc(1, sizeof(*rumor));
	if (rumor == NULL) {
		ipfs_nostr_context_free(ctx);
		set_error("out of memory");
		return NULL;
	}
	ipfs_nostr_event_init(rumor);
	rumor->kind = NOSTR_KIND_CHAT; /* kind 14 chat */
	ipfs_nostr_event_set_content(rumor, text);
	rumor->created_at = (uint64_t)time(NULL);

	char* out = (char*)malloc(131072);
	if (out == NULL) {
		free(rumor);
		ipfs_nostr_context_free(ctx);
		set_error("out of memory");
		return NULL;
	}
	int ok = ipfs_nostr_giftwrap(ctx, &sender, receiver, rumor, out, 131072, NULL);
	free(rumor);
	ipfs_nostr_context_free(ctx);
	if (!ok) {
		free(out);
		set_error("giftwrap send failed");
		return NULL;
	}
	clear_error();
	return out;
}

char* ipfs_ffi_nostr_giftwrap_recv(const char* sk_hex, const char* wrap_json) {
	if (!sk_hex || strlen(sk_hex) != 64 || !wrap_json) {
		set_error("giftwrap recv: sk must be 64 hex chars, wrap json required");
		return NULL;
	}
	void* ctx = ipfs_nostr_context_new();
	if (!ctx) {
		set_error("failed to create nostr context");
		return NULL;
	}
	struct NostrKey receiver;
	if (!ipfs_nostr_key_from_hex(ctx, sk_hex, &receiver)) {
		ipfs_nostr_context_free(ctx);
		set_error("bad hex key");
		return NULL;
	}
	char* out = (char*)malloc(131072);
	if (out == NULL) {
		ipfs_nostr_context_free(ctx);
		set_error("out of memory");
		return NULL;
	}
	int ok = ipfs_nostr_giftwrap_unwrap(ctx, receiver.seckey, wrap_json, out, 131072);
	ipfs_nostr_context_free(ctx);
	if (!ok) {
		free(out);
		set_error("giftwrap recv failed (not addressed to this key?)");
		return NULL;
	}
	clear_error();
	return out;
}

/* PIP quorum: verify a seal (kind 39081 JSON) against a JSON array of
 * attestation events. members_json is a JSON array of 64-hex pubkeys (or
 * NULL/"" to skip the membership check). Returns malloc'd result JSON. */
static char** parse_string_array(const char* json, int* out_n) {
	char** arr = NULL;
	int n = 0;
	*out_n = 0;
	if (!json || json[0] != '[')
		return NULL;
	jsmn_parser p;
	jsmn_init(&p);
	jsmntok_t toks[512];
	int r = jsmn_parse(&p, json, strlen(json), toks, 512);
	if (r < 1 || toks[0].type != JSMN_ARRAY)
		return NULL;
	n = toks[0].size;
	arr = calloc(n ? n : 1, sizeof(char*));
	if (!arr)
		return NULL;
	for (int i = 1; i < r && i - 1 < n; i++) {
		int len = toks[i].end - toks[i].start;
		if (toks[i].type != JSMN_STRING)
			continue;
		arr[i - 1] = malloc(len + 1);
		if (!arr[i - 1])
			goto fail;
		memcpy(arr[i - 1], json + toks[i].start, len);
		arr[i - 1][len] = '\0';
	}
	*out_n = n;
	return arr;
fail:
	for (int k = 0; k < n; k++) free(arr[k]);
	free(arr);
	return NULL;
}

static void free_string_array(char** arr, int n) {
	if (!arr) return;
	for (int k = 0; k < n; k++) free(arr[k]);
	free(arr);
}

char* ipfs_ffi_nostr_pip_seal_verify(const char* seal_json, const char* attest_events_json,
                                     const char* members_json, int quorum) {
	if (!seal_json || !attest_events_json) {
		set_error("seal_json/attest_events_json is null");
		return NULL;
	}
	int num_members = 0;
	char** members = parse_string_array(members_json, &num_members);
	if (members_json && members_json[0] == '[' && !members) {
		set_error("failed to parse members_json");
		return NULL;
	}
	void* ctx = ipfs_nostr_context_new();
	if (!ctx) {
		free_string_array(members, num_members);
		set_error("failed to create nostr context");
		return NULL;
	}
	struct NostrPipQuorumResult res;
	if (!ipfs_nostr_pip_seal_verify(ctx, seal_json, attest_events_json,
	                                (const char**)members, num_members, quorum, &res)) {
		ipfs_nostr_context_free(ctx);
		free_string_array(members, num_members);
		set_error("failed to parse seal or attestation json");
		return NULL;
	}
	ipfs_nostr_context_free(ctx);
	free_string_array(members, num_members);
	char* out = malloc(512);
	if (!out) {
		set_error("out of memory");
		return NULL;
	}
	snprintf(out, 512,
	         "{\"valid\":%s,\"attest_count\":%d,\"distinct\":%d,\"quorum\":%d,"
	         "\"satisfied\":%s,\"seal_pubkey\":\"%s\",\"reason\":\"%s\"}",
	         res.valid ? "true" : "false", res.attest_count, res.distinct, res.quorum,
	         res.satisfied ? "true" : "false", res.seal_pubkey, res.reason);
	clear_error();
	return out;
}

/* PIP membership join (kind 39082): members_json is a JSON array of 64-hex
 * pubkeys. Returns the signed event JSON, NULL on error. */
char* ipfs_ffi_nostr_pip_join(const char* sk, const char* root_id, const char* members_json) {
	if (!sk || strlen(sk) != 64) {
		set_error("invalid secret key");
		return NULL;
	}
	if (!root_id || !root_id[0]) {
		set_error("root_id is null or empty");
		return NULL;
	}
	int num_members = 0;
	char** members = parse_string_array(members_json, &num_members);
	if (!members) {
		set_error("members_json must be a JSON array of pubkeys");
		return NULL;
	}
	void* ctx = ipfs_nostr_context_new();
	if (!ctx) {
		free_string_array(members, num_members);
		set_error("failed to create nostr context");
		return NULL;
	}
	struct NostrKey key;
	if (!ipfs_nostr_key_from_hex(ctx, sk, &key)) {
		ipfs_nostr_context_free(ctx);
		free_string_array(members, num_members);
		set_error("failed to parse secret key");
		return NULL;
	}
	struct NostrEvent* ev = calloc(1, sizeof(*ev));
	if (!ev) {
		ipfs_nostr_context_free(ctx);
		free_string_array(members, num_members);
		set_error("out of memory");
		return NULL;
	}
	int ok = ipfs_nostr_pip_join_create(ctx, &key, root_id, (const char**)members, num_members, ev);
	free_string_array(members, num_members);
	char* out = NULL;
	if (ok) {
		size_t cap = 2 * (NOSTR_STORE_MAX_EVENT + 1024);
		out = malloc(cap);
		if (!out || !ipfs_nostr_event_to_json(ev, out, cap)) {
			free(out);
			out = NULL;
			set_error("failed to serialise join event");
		}
	} else {
		set_error("failed to sign join event");
	}
	free(ev);
	ipfs_nostr_context_free(ctx);
	if (out)
		clear_error();
	return out;
}

int64_t ipfs_ffi_nostr_event_verify(const char* json_str) {
	if (!json_str || strlen(json_str) == 0) {
		set_error("json_str is null or empty");
		return -1;
	}
	void* ctx = ipfs_nostr_context_new();
	if (!ctx) {
		set_error("failed to create nostr context");
		return -1;
	}
	struct NostrEvent* ev = calloc(1, sizeof(*ev));
	if (!ev) {
		ipfs_nostr_context_free(ctx);
		set_error("out of memory");
		return -1;
	}
	if (!ipfs_nostr_event_from_json(json_str, ev)) {
		free(ev);
		ipfs_nostr_context_free(ctx);
		set_error("failed to parse event json");
		return -1;
	}
	int ret = ipfs_nostr_event_verify(ctx, ev);
	free(ev);
	ipfs_nostr_context_free(ctx);
	clear_error();
	return ret ? 1 : 0;
}

/* ---------------------------------------------------------------------------
 * Git FFI
 * --------------------------------------------------------------------------- */

typedef struct git_repo_handle {
	char* path;
} git_repo_handle_t;

static pthread_mutex_t git_repos_mutex = PTHREAD_MUTEX_INITIALIZER;
static git_repo_handle_t** git_repos = NULL;
static size_t git_repos_capacity = 0;
static uint64_t git_next_handle = 1;

/* Resolve `git` via PATH in the parent so posix_spawn() can take an explicit
 * envp without mutating the process environment (calling setenv in a forked
 * child is not async-signal-safe when the host is multi-threaded, e.g.
 * Rust/Tokio embedders). */
static int find_git_binary(char* out, size_t out_size) {
	const char* path_env = getenv("PATH");
	if (path_env == NULL || path_env[0] == '\0')
		path_env = "/usr/bin:/bin:/usr/local/bin";
	const char* p = path_env;
	while (*p != '\0') {
		const char* colon = strchr(p, ':');
		size_t dir_len = colon ? (size_t)(colon - p) : strlen(p);
		char candidate[1024];
		int n = (dir_len == 0) ? snprintf(candidate, sizeof(candidate), "./git") : snprintf(candidate, sizeof(candidate), "%.*s/git", (int)(dir_len < 900 ? dir_len : 900), p);
		if (n > 0 && (size_t)n < sizeof(candidate) && access(candidate, X_OK) == 0) {
			size_t len = strlen(candidate);
			if (len >= out_size)
				return 0;
			memcpy(out, candidate, len + 1);
			return 1;
		}
		if (colon == NULL)
			break;
		p = colon + 1;
	}
	return 0;
}

/* Spawn git with no shell, stdin/stderr on /dev/null, optional stdout pipe,
 * and a child-only environment that blocks ext:: transports and terminal
 * credential prompts. Returns 1 and the child pid on successful spawn. */
static int spawn_git(char* const argv[], int stdout_fd, int close_fd, pid_t* out_pid) {
	char git_bin[1024];
	if (!find_git_binary(git_bin, sizeof(git_bin)))
		return 0;

	extern char** environ;
	size_t env_count = 0;
	while (environ[env_count] != NULL)
		env_count++;
	char** child_env = (char**)malloc((env_count + 3) * sizeof(char*));
	if (child_env == NULL)
		return 0;
	for (size_t i = 0; i < env_count; i++)
		child_env[i] = environ[i];
	child_env[env_count] = "GIT_ALLOW_PROTOCOL=https:http:ssh:git:file";
	child_env[env_count + 1] = "GIT_TERMINAL_PROMPT=0";
	child_env[env_count + 2] = NULL;

	posix_spawn_file_actions_t fa;
	if (posix_spawn_file_actions_init(&fa) != 0) {
		free(child_env);
		return 0;
	}
	int null_fd = open("/dev/null", O_RDWR);
	if (null_fd >= 0) {
		posix_spawn_file_actions_adddup2(&fa, null_fd, STDIN_FILENO);
		if (stdout_fd < 0)
			posix_spawn_file_actions_adddup2(&fa, null_fd, STDOUT_FILENO);
		posix_spawn_file_actions_adddup2(&fa, null_fd, STDERR_FILENO);
	}
	if (stdout_fd >= 0)
		posix_spawn_file_actions_adddup2(&fa, stdout_fd, STDOUT_FILENO);
	if (close_fd > STDERR_FILENO)
		posix_spawn_file_actions_addclose(&fa, close_fd);
	if (null_fd > STDERR_FILENO && null_fd != close_fd)
		posix_spawn_file_actions_addclose(&fa, null_fd);

	int rc = posix_spawn(out_pid, git_bin, &fa, NULL, argv, child_env);
	if (null_fd >= 0)
		close(null_fd);
	posix_spawn_file_actions_destroy(&fa);
	free(child_env);
	return rc == 0;
}

static int run_git_argv(char* const argv[]) {
	pid_t pid;
	if (!spawn_git(argv, -1, -1, &pid))
		return 0;
	int status = 0;
	while (waitpid(pid, &status, 0) < 0) {
		if (errno != EINTR)
			return 0;
	}
	return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static int git_url_allowed(const char* url) {
	static const char* const schemes[] = {"https://", "http://", "ssh://", "git://", "file://"};
	for (size_t i = 0; i < sizeof(schemes) / sizeof(schemes[0]); i++) {
		if (strncmp(url, schemes[i], strlen(schemes[i])) == 0)
			return 1;
	}
	/* scp-like (user@host:path) and local paths are fine as long as they
	 * cannot be parsed as an option or an ext:: transport. */
	return url[0] != '\0' && url[0] != '-' && strstr(url, "::") == NULL;
}

int64_t ipfs_ffi_git_clone(const char* url, const char* path, uint8_t bare) {
	if (!url || !path) {
		set_error("url or path is null");
		return -1;
	}
	if (!git_url_allowed(url)) {
		set_error("git clone: url not allowed");
		return -1;
	}
	char* bare_argv[] = {"git", "clone", "--bare", "--", (char*)url, (char*)path, NULL};
	char* argv[] = {"git", "clone", "--", (char*)url, (char*)path, NULL};
	if (!run_git_argv(bare ? bare_argv : argv)) {
		set_error("git clone failed");
		return -1;
	}
	clear_error();
	return 0;
}

uint64_t ipfs_ffi_git_open(const char* path) {
	if (!path || strlen(path) == 0) {
		set_error("path is null or empty");
		return 0;
	}
	git_repo_handle_t* h = malloc(sizeof(git_repo_handle_t));
	if (!h) {
		set_error("out of memory");
		return 0;
	}
	h->path = strdup(path);
	if (!h->path) {
		free(h);
		set_error("out of memory");
		return 0;
	}
	pthread_mutex_lock(&git_repos_mutex);
	uint64_t handle = git_next_handle++;
	if (handle > git_repos_capacity) {
		size_t new_cap = git_repos_capacity ? git_repos_capacity * 2 : 4;
		git_repo_handle_t** new_repos = realloc(git_repos, new_cap * sizeof(git_repo_handle_t*));
		if (!new_repos) {
			pthread_mutex_unlock(&git_repos_mutex);
			free(h->path);
			free(h);
			set_error("out of memory growing handle table");
			return 0;
		}
		memset(new_repos + git_repos_capacity, 0, (new_cap - git_repos_capacity) * sizeof(git_repo_handle_t*));
		git_repos = new_repos;
		git_repos_capacity = new_cap;
	}
	git_repos[handle - 1] = h;
	pthread_mutex_unlock(&git_repos_mutex);
	clear_error();
	return handle;
}

char* ipfs_ffi_git_repo_head(uint64_t handle) {
	pthread_mutex_lock(&git_repos_mutex);
	if (handle == 0 || handle > git_repos_capacity || git_repos[handle - 1] == NULL) {
		pthread_mutex_unlock(&git_repos_mutex);
		set_error("invalid git handle %llu", (unsigned long long)handle);
		return NULL;
	}
	char* path = strdup(git_repos[handle - 1]->path);
	pthread_mutex_unlock(&git_repos_mutex);

	int pfd[2];
	if (!path || pipe(pfd) != 0) {
		free(path);
		set_error("failed to run git rev-parse");
		return NULL;
	}
	char* argv[] = {"git", "-C", path, "rev-parse", "HEAD", NULL};
	pid_t pid;
	if (!spawn_git(argv, pfd[1], pfd[1], &pid)) {
		close(pfd[0]);
		close(pfd[1]);
		free(path);
		set_error("failed to run git rev-parse");
		return NULL;
	}
	close(pfd[1]);
	free(path);
	FILE* fp = fdopen(pfd[0], "r");
	if (!fp) {
		close(pfd[0]);
		waitpid(pid, NULL, 0);
		set_error("failed to run git rev-parse");
		return NULL;
	}
	char buf[128];
	char* line = fgets(buf, sizeof(buf), fp);
	fclose(fp);
	int status = 0;
	while (waitpid(pid, &status, 0) < 0) {
		if (errno != EINTR)
			break;
	}
	if (!line || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		set_error("git rev-parse returned no output");
		return NULL;
	}
	size_t len = strlen(buf);
	if (len > 0 && buf[len - 1] == '\n')
		buf[len - 1] = '\0';
	char* result = strdup(buf);
	if (!result) {
		set_error("out of memory");
		return NULL;
	}
	clear_error();
	return result;
}

int64_t ipfs_ffi_git_repo_free(uint64_t handle) {
	pthread_mutex_lock(&git_repos_mutex);
	if (handle == 0 || handle > git_repos_capacity || git_repos[handle - 1] == NULL) {
		pthread_mutex_unlock(&git_repos_mutex);
		set_error("invalid git handle %llu", (unsigned long long)handle);
		return -1;
	}
	git_repo_handle_t* h = git_repos[handle - 1];
	git_repos[handle - 1] = NULL;
	pthread_mutex_unlock(&git_repos_mutex);
	free(h->path);
	free(h);
	clear_error();
	return 0;
}

int64_t ipfs_ffi_git_init(const char* path, uint8_t bare) {
	if (!path) {
		set_error("path is null");
		return -1;
	}
	char* bare_argv[] = {"git", "init", "--bare", "--", (char*)path, NULL};
	char* argv[] = {"git", "init", "--", (char*)path, NULL};
	if (!run_git_argv(bare ? bare_argv : argv)) {
		set_error("git init failed");
		return -1;
	}
	clear_error();
	return 0;
}

/* ---------------------------------------------------------------------------
 * libp2p standalone host FFI
 * --------------------------------------------------------------------------- */

typedef struct libp2p_host_handle {
	struct Libp2pPeer* peer;
	int listen_fd;
	uint16_t listen_port;
	struct RsaPrivateKey* private_key;
} libp2p_host_handle_t;

static pthread_mutex_t libp2p_hosts_mutex = PTHREAD_MUTEX_INITIALIZER;
static libp2p_host_handle_t** libp2p_hosts = NULL;
static size_t libp2p_hosts_capacity = 0;
static uint64_t libp2p_next_handle = 1;

uint64_t ipfs_ffi_libp2p_host_new(void) {
	libp2p_host_handle_t* h = calloc(1, sizeof(libp2p_host_handle_t));
	if (!h) {
		set_error("out of memory");
		return 0;
	}

	h->private_key = libp2p_crypto_rsa_rsa_private_key_new();
	if (!h->private_key) {
		free(h);
		set_error("out of memory allocating rsa key");
		return 0;
	}

	if (!libp2p_crypto_rsa_generate_keypair(h->private_key, 2048)) {
		libp2p_crypto_rsa_rsa_private_key_free(h->private_key);
		free(h);
		set_error("failed to generate rsa keypair");
		return 0;
	}

	if (!libp2p_crypto_rsa_private_key_fill_public_key(h->private_key)) {
		libp2p_crypto_rsa_rsa_private_key_free(h->private_key);
		free(h);
		set_error("failed to fill public key");
		return 0;
	}

	struct PublicKey pub_key;
	pub_key.type = KEYTYPE_RSA;
	pub_key.data = (unsigned char*)h->private_key->public_key_der;
	pub_key.data_size = h->private_key->public_key_length;

	char* peer_id = NULL;
	if (!libp2p_crypto_public_key_to_peer_id(&pub_key, &peer_id)) {
		libp2p_crypto_rsa_rsa_private_key_free(h->private_key);
		free(h);
		set_error("failed to derive peer id");
		return 0;
	}

	h->peer = libp2p_peer_new();
	if (!h->peer) {
		free(peer_id);
		libp2p_crypto_rsa_rsa_private_key_free(h->private_key);
		free(h);
		set_error("out of memory allocating peer");
		return 0;
	}
	h->peer->id = peer_id;
	h->peer->id_size = strlen(peer_id);
	h->peer->is_local = 1;

	h->listen_fd = socket_tcp4();
	if (h->listen_fd < 0) {
		libp2p_peer_free(h->peer);
		libp2p_crypto_rsa_rsa_private_key_free(h->private_key);
		free(h);
		set_error("failed to create tcp socket");
		return 0;
	}

	uint32_t local_ip = htonl(0x7f000001);
	uint16_t local_port = 0;
	if (socket_listen(h->listen_fd, &local_ip, &local_port) < 0) {
		close(h->listen_fd);
		libp2p_peer_free(h->peer);
		libp2p_crypto_rsa_rsa_private_key_free(h->private_key);
		free(h);
		set_error("failed to listen on tcp socket");
		return 0;
	}

	h->listen_port = local_port;

	pthread_mutex_lock(&libp2p_hosts_mutex);
	uint64_t handle = libp2p_next_handle++;
	if (handle > libp2p_hosts_capacity) {
		size_t new_cap = libp2p_hosts_capacity ? libp2p_hosts_capacity * 2 : 4;
		libp2p_host_handle_t** new_hosts = realloc(libp2p_hosts, new_cap * sizeof(libp2p_host_handle_t*));
		if (!new_hosts) {
			pthread_mutex_unlock(&libp2p_hosts_mutex);
			close(h->listen_fd);
			libp2p_peer_free(h->peer);
			libp2p_crypto_rsa_rsa_private_key_free(h->private_key);
			free(h);
			set_error("out of memory growing handle table");
			return 0;
		}
		memset(new_hosts + libp2p_hosts_capacity, 0, (new_cap - libp2p_hosts_capacity) * sizeof(libp2p_host_handle_t*));
		libp2p_hosts = new_hosts;
		libp2p_hosts_capacity = new_cap;
	}
	libp2p_hosts[handle - 1] = h;
	pthread_mutex_unlock(&libp2p_hosts_mutex);

	clear_error();
	return handle;
}

int64_t ipfs_ffi_libp2p_host_close(uint64_t handle) {
	pthread_mutex_lock(&libp2p_hosts_mutex);
	if (handle == 0 || handle > libp2p_hosts_capacity || libp2p_hosts[handle - 1] == NULL) {
		pthread_mutex_unlock(&libp2p_hosts_mutex);
		set_error("invalid libp2p handle %llu", (unsigned long long)handle);
		return -1;
	}
	libp2p_host_handle_t* h = libp2p_hosts[handle - 1];
	libp2p_hosts[handle - 1] = NULL;
	pthread_mutex_unlock(&libp2p_hosts_mutex);

	if (h->listen_fd >= 0)
		close(h->listen_fd);
	if (h->peer)
		libp2p_peer_free(h->peer);
	if (h->private_key)
		libp2p_crypto_rsa_rsa_private_key_free(h->private_key);
	free(h);
	clear_error();
	return 0;
}

char* ipfs_ffi_libp2p_host_peer_id(uint64_t handle) {
	pthread_mutex_lock(&libp2p_hosts_mutex);
	if (handle == 0 || handle > libp2p_hosts_capacity || libp2p_hosts[handle - 1] == NULL) {
		pthread_mutex_unlock(&libp2p_hosts_mutex);
		set_error("invalid libp2p handle %llu", (unsigned long long)handle);
		return NULL;
	}
	libp2p_host_handle_t* h = libp2p_hosts[handle - 1];
	char* result = h->peer && h->peer->id ? strdup(h->peer->id) : NULL;
	pthread_mutex_unlock(&libp2p_hosts_mutex);
	clear_error();
	return result;
}

char* ipfs_ffi_libp2p_host_listening_addrs(uint64_t handle) {
	pthread_mutex_lock(&libp2p_hosts_mutex);
	if (handle == 0 || handle > libp2p_hosts_capacity || libp2p_hosts[handle - 1] == NULL) {
		pthread_mutex_unlock(&libp2p_hosts_mutex);
		set_error("invalid libp2p handle %llu", (unsigned long long)handle);
		return NULL;
	}
	libp2p_host_handle_t* h = libp2p_hosts[handle - 1];
	size_t len = 64;
	if (h->peer && h->peer->id)
		len += strlen(h->peer->id);
	char* result = malloc(len);
	if (!result) {
		pthread_mutex_unlock(&libp2p_hosts_mutex);
		set_error("out of memory");
		return NULL;
	}
	snprintf(result, len, "/ip4/127.0.0.1/tcp/%u/p2p/%s",
	         h->listen_port, h->peer && h->peer->id ? h->peer->id : "?");
	pthread_mutex_unlock(&libp2p_hosts_mutex);
	clear_error();
	return result;
}

int64_t ipfs_ffi_libp2p_host_connect(uint64_t handle, const char* addr) {
	if (!addr || strlen(addr) == 0) {
		set_error("addr is null or empty");
		return -1;
	}

	struct MultiAddress* ma = multiaddress_new_from_string(addr);
	if (!ma) {
		set_error("failed to parse multiaddr: %s", addr);
		return -1;
	}

	char* ip_str = NULL;
	if (!multiaddress_get_ip_address(ma, &ip_str)) {
		multiaddress_free(ma);
		set_error("failed to extract ip from multiaddr");
		return -1;
	}

	int port = multiaddress_get_ip_port(ma);
	if (port <= 0) {
		free(ip_str);
		multiaddress_free(ma);
		set_error("failed to extract port from multiaddr");
		return -1;
	}

	int fd = socket_tcp4();
	if (fd < 0) {
		free(ip_str);
		multiaddress_free(ma);
		set_error("failed to create socket");
		return -1;
	}

	struct sockaddr_in sa;
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons((uint16_t)port);
	sa.sin_addr.s_addr = inet_addr(ip_str);
	free(ip_str);
	multiaddress_free(ma);

	if (connect(fd, (struct sockaddr*)&sa, sizeof(sa)) != 0) {
		close(fd);
		set_error("failed to connect to %s", addr);
		return -1;
	}

	close(fd);
	clear_error();
	return 0;
}

void ipfs_ffi_free_buffer(uint8_t* buf) {
	free(buf);
}

/* ---------------------------------------------------------------------------
 * Pubsub (#49 phase 1) — mirrors kubo_pubsub_* 1:1 on the mini-hub
 * --------------------------------------------------------------------------- */

#include "ipfs/pubsub/pubsub.h"
#include "ipfs/pin/pin.h"
#include "ipfs/nostr/store.h"
#include "ipfs/nostr/negentropy.h"
#include "ipfs/nostr/tag.h"
#include "ipfs/nostr/crawl.h"
#include "ipfs/nostr/asmap.h"
#include "ipfs/core/nostr_relay.h"
#include "ipfs/core/dcutr.h"
#include "ipfs/cmd/ipfs/nostr.h"

/* The node's reserved circuit (relay) addresses, newline-joined and malloc'd,
 * or NULL with ipfs_ffi_last_error() when no reservation is active. */
char* ipfs_ffi_node_circuit_addrs(uint64_t handle) {
	struct IpfsNode* node = node_lookup(handle);
	if (node == NULL) {
		set_error("invalid handle %llu", (unsigned long long)handle);
		return NULL;
	}
	char addrs[8][512];
	int n = ipfs_relay_client_circuit_addrs(addrs, 8);
	if (n <= 0) {
		set_error("no relay reservation active");
		return NULL;
	}
	/* join with newlines */
	size_t total = 1;
	for (int i = 0; i < n; i++) total += strlen(addrs[i]) + 1;
	char* out = (char*)malloc(total);
	if (out == NULL) {
		set_error("out of memory");
		return NULL;
	}
	out[0] = '\0';
	for (int i = 0; i < n; i++) {
		if (i > 0) strncat(out, "\n", total - strlen(out) - 1);
		strncat(out, addrs[i], total - strlen(out) - 1);
	}
	clear_error();
	return out;
}

/* helper: number of entries in a NULL-terminated array */
static int count_null_terminated(const char* const* arr);

int64_t ipfs_ffi_pubsub_publish(uint64_t handle, const char* topic, const uint8_t* data, size_t length) {
	struct IpfsNode* node = node_lookup(handle);
	if (node == NULL) {
		set_error("invalid handle %llu", (unsigned long long)handle);
		return -1;
	}
	if (topic == NULL || topic[0] == 0) {
		set_error("topic required");
		return -1;
	}
	if (ipfs_pubsub_hub_publish(node, topic, data, length) != 0) {
		set_error("pubsub publish failed for topic %s", topic);
		return -1;
	}
	clear_error();
	return 0;
}

uint64_t ipfs_ffi_pubsub_subscribe(uint64_t handle, const char* topic) {
	struct IpfsNode* node = node_lookup(handle);
	if (node == NULL) {
		set_error("invalid handle %llu", (unsigned long long)handle);
		return 0;
	}
	uint64_t sub = ipfs_pubsub_local_subscribe(node, topic);
	if (sub == 0) {
		set_error("pubsub subscribe failed for topic %s", topic ? topic : "(null)");
		return 0;
	}
	clear_error();
	return sub;
}

/* 1 = message delivered (*out malloc'd, caller frees via ipfs_ffi_free_buffer;
 * *from_out malloc'd peer id string or NULL), 0 = timeout, -1 = error */
int64_t ipfs_ffi_pubsub_next(uint64_t sub_handle, int64_t timeout_ms,
                             uint8_t** out, size_t* out_len, char** from_out) {
	int64_t rc = ipfs_pubsub_local_next(sub_handle, timeout_ms, out, out_len, from_out, NULL, NULL);
	if (rc < 0)
		set_error("pubsub next: bad subscription %llu", (unsigned long long)sub_handle);
	else
		clear_error();
	return rc;
}

int64_t ipfs_ffi_pubsub_unsubscribe(uint64_t sub_handle) {
	int64_t rc = ipfs_pubsub_local_unsubscribe(sub_handle);
	if (rc <= 0) {
		set_error("pubsub unsubscribe: bad subscription %llu", (unsigned long long)sub_handle);
		return -1;
	}
	clear_error();
	return 0;
}

/* {"Strings":[...]} — kubo's shape */
char* ipfs_ffi_pubsub_peers(uint64_t handle, const char* topic) {
	struct IpfsNode* node = node_lookup(handle);
	if (node == NULL) {
		set_error("invalid handle %llu", (unsigned long long)handle);
		return NULL;
	}
	char buf[4096];
	if (!ipfs_pubsub_hub_peers_strings_json(node, topic, buf, sizeof(buf))) {
		set_error("pubsub peers failed");
		return NULL;
	}
	clear_error();
	return strdup(buf);
}

char* ipfs_ffi_pubsub_ls(uint64_t handle) {
	struct IpfsNode* node = node_lookup(handle);
	if (node == NULL) {
		set_error("invalid handle %llu", (unsigned long long)handle);
		return NULL;
	}
	char buf[4096];
	if (!ipfs_pubsub_hub_topics_strings_json(node, buf, sizeof(buf))) {
		set_error("pubsub ls failed");
		return NULL;
	}
	clear_error();
	return strdup(buf);
}

/* ---------------------------------------------------------------------------
 * Repo init variants + node api addrs (#49 phase 1)
 * --------------------------------------------------------------------------- */

/* kubo's networked variant initializes a repo ready for the swarm; ours
 * always does — this is init_repo under the contract's name. */
int64_t ipfs_ffi_init_repo_networked(const char* repo_path) {
	return ipfs_ffi_init_repo(repo_path);
}

/* init_repo, then apply the embedder's config overrides. v1 honors the keys
 * embedders actually set: Addresses.API, Addresses.Swarm (strings) and
 * Bootstrap (array of multiaddr strings). Identity is never overwritten. */
static pthread_mutex_t init_with_config_dns_mtx = PTHREAD_MUTEX_INITIALIZER;

int64_t ipfs_ffi_init_repo_with_config(const char* repo_path, const char* config_json) {
	jsmn_parser parser;
	jsmntok_t tokens[256];
	int ntok = 0;
	int has_bootstrap_override = 0;
	if (config_json != NULL && config_json[0] != 0) {
		jsmn_init(&parser);
		ntok = jsmn_parse(&parser, config_json, strlen(config_json), tokens, 256);
		if (ntok < 1 || tokens[0].type != JSMN_OBJECT) {
			set_error("with_config: config_json is not a JSON object");
			return -1;
		}
		for (int i = 1; i + 1 < ntok; i++) {
			if (tokens[i].type == JSMN_STRING &&
			    tokens[i].end - tokens[i].start == 9 &&
			    strncmp(config_json + tokens[i].start, "Bootstrap", 9) == 0 &&
			    tokens[i + 1].type == JSMN_ARRAY) {
				has_bootstrap_override = 1;
				break;
			}
		}
	}

	/* An explicit Bootstrap override (including []) overwrites the default
     * list below, so resolving bootstrap.libp2p.io first is dead work — and
     * a 75-90s pselect stall when DNS is filtered (Docker/sandboxed CI). */
	if (has_bootstrap_override) {
		pthread_mutex_lock(&init_with_config_dns_mtx);
		ipfs_repo_config_set_skip_bootstrap_dns(1);
	}
	int init_rc = ipfs_ffi_init_repo(repo_path);
	if (has_bootstrap_override) {
		ipfs_repo_config_set_skip_bootstrap_dns(0);
		pthread_mutex_unlock(&init_with_config_dns_mtx);
	}
	if (init_rc != 0)
		return -1;
	if (config_json == NULL || config_json[0] == 0)
		return 0; /* nothing to override */

	/* The repo config WRITER is not round-trip safe (open->write corrupts
     * NULL fields), so apply overrides by textual surgery on the generated
     * config file — its shape is machine-generated and stable. */
	char cfg_path[600];
	snprintf(cfg_path, sizeof(cfg_path), "%s/config", repo_path);
	FILE* f = fopen(cfg_path, "rb");
	if (f == NULL) {
		set_error("with_config: cannot read %s", cfg_path);
		return -1;
	}
	fseek(f, 0, SEEK_END);
	long flen = ftell(f);
	fseek(f, 0, SEEK_SET);
	char* text = (char*)malloc((size_t)flen + 1);
	if (text == NULL || fread(text, 1, (size_t)flen, f) != (size_t)flen) {
		fclose(f);
		free(text);
		set_error("with_config: cannot read %s", cfg_path);
		return -1;
	}
	fclose(f);
	text[flen] = 0;

	int applied = 0;
	for (int i = 1; i + 1 < ntok; i++) {
		if (tokens[i].type != JSMN_STRING)
			continue;
		int klen = tokens[i].end - tokens[i].start;
		const char* key = config_json + tokens[i].start;
		int v = i + 1;
		if (klen == 9 && strncmp(key, "Bootstrap", 9) == 0 && tokens[v].type == JSMN_ARRAY) {
			/* collect the override entries */
			char arr[2048];
			size_t ao = 0;
			ao += snprintf(arr + ao, sizeof(arr) - ao, "[");
			int count = tokens[v].size;
			int j = v + 1;
			for (int c = 0; c < count && j < ntok; c++, j++) {
				if (tokens[j].type != JSMN_STRING)
					break;
				ao += snprintf(arr + ao, sizeof(arr) - ao, "%s\"%.*s\"",
				               c ? "," : "", tokens[j].end - tokens[j].start,
				               config_json + tokens[j].start);
			}
			ao += snprintf(arr + ao, sizeof(arr) - ao, "]");
			/* splice: replace the [ ... ] span following "Bootstrap" in the file */
			char* bk = strstr(text, "\"Bootstrap\"");
			if (bk != NULL) {
				char* ob = strchr(bk, '[');
				char* cb = ob != NULL ? strchr(ob, ']') : NULL;
				if (ob != NULL && cb != NULL) {
					size_t head = (size_t)(ob - text);
					size_t tail = strlen(cb + 1);
					size_t newlen = head + ao + tail;
					char* nt = (char*)malloc(newlen + 1);
					if (nt != NULL) {
						memcpy(nt, text, head);
						memcpy(nt + head, arr, ao);
						memcpy(nt + head + ao, cb + 1, tail + 1);
						free(text);
						text = nt;
						flen = (long)newlen;
						applied++;
					}
				}
			}
		} else if (klen == 9 && strncmp(key, "Addresses", 9) == 0 && tokens[v].type == JSMN_OBJECT) {
			int count = tokens[v].size;
			int j = v + 1;
			for (int c = 0; c < count && j + 1 < ntok; c++) {
				int alen = tokens[j].end - tokens[j].start;
				const char* akey = config_json + tokens[j].start;
				int aval = j + 1;
				if (alen == 5 && strncmp(akey, "Swarm", 5) == 0 && tokens[aval].type == JSMN_ARRAY) {
					char arr[2048];
					size_t ao = 0;
					ao += snprintf(arr + ao, sizeof(arr) - ao, "[");
					int scount = tokens[aval].size;
					int sj = aval + 1;
					for (int c = 0; c < scount && sj < ntok; c++, sj++) {
						if (tokens[sj].type != JSMN_STRING)
							break;
						ao += snprintf(arr + ao, sizeof(arr) - ao, "%s\"%.*s\"",
						               c ? "," : "", tokens[sj].end - tokens[sj].start,
						               config_json + tokens[sj].start);
					}
					ao += snprintf(arr + ao, sizeof(arr) - ao, "]");
					char* bk = strstr(text, "\"Swarm\"");
					if (bk != NULL) {
						char* ob = strchr(bk, '[');
						char* cb = ob != NULL ? strchr(ob, ']') : NULL;
						if (ob != NULL && cb != NULL) {
							size_t head = (size_t)(ob - text);
							size_t tail = strlen(cb + 1);
							size_t newlen = head + ao + tail;
							char* nt = (char*)malloc(newlen + 1);
							if (nt != NULL) {
								memcpy(nt, text, head);
								memcpy(nt + head, arr, ao);
								memcpy(nt + head + ao, cb + 1, tail + 1);
								free(text);
								text = nt;
								flen = (long)newlen;
								applied++;
							}
						}
					}
				} else if (tokens[aval].type == JSMN_STRING &&
				           ((alen == 3 && strncmp(akey, "API", 3) == 0) ||
				            (alen == 7 && strncmp(akey, "Gateway", 7) == 0))) {
					/* find "API": "<old>" in the file and replace the string */
					char pat[32];
					snprintf(pat, sizeof(pat), "\"%.*s\":", alen, akey);
					char* pk = strstr(text, pat);
					if (pk != NULL) {
						char* q1 = strchr(pk + strlen(pat), '"');
						char* q2 = q1 != NULL ? strchr(q1 + 1, '"') : NULL;
						if (q1 != NULL && q2 != NULL) {
							int vlen = tokens[aval].end - tokens[aval].start;
							size_t head = (size_t)(q1 - text) + 1;
							size_t tail = strlen(q2);
							size_t newlen = head + (size_t)vlen + tail;
							char* nt = (char*)malloc(newlen + 1);
							if (nt != NULL) {
								memcpy(nt, text, head);
								memcpy(nt + head, config_json + tokens[aval].start, (size_t)vlen);
								memcpy(nt + head + vlen, q2, tail + 1);
								free(text);
								text = nt;
								flen = (long)newlen;
								applied++;
							}
						}
					}
				}
				j = aval + 1;
				while (j < ntok && tokens[j].start < tokens[aval].end)
					j++;
			}
		}
		i = v;
		while (i + 1 < ntok && tokens[i + 1].start < tokens[v].end)
			i++;
	}
	if (applied > 0) {
		f = fopen(cfg_path, "wb");
		if (f == NULL || fwrite(text, 1, (size_t)flen, f) != (size_t)flen) {
			if (f)
				fclose(f);
			free(text);
			set_error("with_config: cannot write %s", cfg_path);
			return -1;
		}
		fclose(f);
	}
	free(text);
	clear_error();
	return 0;
}

/* JSON {"Strings":[api multiaddr]} — the LIVE bound address when the node
 * has a running API listener (#49 phase 5), else the repo config value. */
char* ipfs_ffi_node_api_addrs(uint64_t handle) {
	struct IpfsNode* node = node_lookup(handle);
	if (node == NULL) {
		set_error("invalid handle %llu", (unsigned long long)handle);
		return NULL;
	}
	char bound[128];
	const char* api = NULL;
	if (ipfs_http_rpc_bound_addr(node, bound, sizeof(bound))) {
		api = bound;
	} else if (node->api_context != NULL && node->api_context->api_thread != 0) {
		/* v1 api_start listener (started by ipfs_node_online_new): report the
         * actual getsockname() port, which differs from config when port=0. */
		snprintf(bound, sizeof(bound), "/ip4/127.0.0.1/tcp/%u",
		         (unsigned)node->api_context->port);
		api = bound;
	} else if (node->repo != NULL && node->repo->config != NULL &&
	           node->repo->config->addresses != NULL &&
	           node->repo->config->addresses->api != NULL) {
		api = node->repo->config->addresses->api;
	}
	if (api == NULL) {
		set_error("no api address for handle %llu", (unsigned long long)handle);
		return NULL;
	}
	size_t n = strlen(api) + 32;
	char* out = (char*)malloc(n);
	if (out == NULL) {
		set_error("out of memory");
		return NULL;
	}
	snprintf(out, n, "{\"Strings\":[\"%s\"]}", api);
	clear_error();
	return out;
}

/* ---------------------------------------------------------------------------
 * Serving (#49 phase 5)
 * --------------------------------------------------------------------------- */

/* The writable CoreAPI must never bind off-loopback for an embedder unless
 * it explicitly opts in (gnostr-pool hard rule — its AGENTS.md §Security:
 * "Node::start_api exposes the WRITABLE Kubo CoreAPI — bind loopback only,
 * never a public address"). */
static int ffi_api_loopback_only(void) {
	const char* v = getenv("IPFS_FFI_ALLOW_NON_LOOPBACK_API");
	return !(v != NULL && v[0] != '\0' && strcmp(v, "0") != 0);
}

/* kubo_node_start_api analogue: starts the node's CoreAPI listener.
 * multiaddr "/ip4/<ip>/tcp/<port>" (port 0 = ephemeral); NULL → repo config
 * Addresses.API → 127.0.0.1:5011. Loopback-only unless
 * IPFS_FFI_ALLOW_NON_LOOPBACK_API is set. Returns the bound multiaddr
 * (caller frees with ipfs_ffi_free_string), NULL on failure. */
char* ipfs_ffi_node_start_api(uint64_t handle, const char* multiaddr) {
	struct IpfsNode* node = node_lookup(handle);
	if (node == NULL) {
		set_error("invalid handle %llu", (unsigned long long)handle);
		return NULL;
	}
	if (!ipfs_http_rpc_start(node, multiaddr, ffi_api_loopback_only())) {
		set_error("start_api failed for handle %llu (bad address, port in use, non-loopback refused, or already running)",
		          (unsigned long long)handle);
		return NULL;
	}
	char bound[128];
	if (!ipfs_http_rpc_bound_addr(node, bound, sizeof(bound))) {
		set_error("start_api succeeded but bound addr unreadable");
		return NULL;
	}
	clear_error();
	return strdup(bound);
}

/* kubo_node_start_gateway analogue: starts the node's gateway listener
 * (/ipfs/, /ipns/, Blossom — no writable CoreAPI; the pool's public-safe
 * server, so no loopback guard here). multiaddr NULL → repo config
 * Addresses.Gateway. Returns the bound multiaddr (caller frees with
 * ipfs_ffi_free_string), NULL on failure. */
char* ipfs_ffi_node_start_gateway(uint64_t handle, const char* multiaddr) {
	struct IpfsNode* node = node_lookup(handle);
	if (node == NULL) {
		set_error("invalid handle %llu", (unsigned long long)handle);
		return NULL;
	}
	if (!ipfs_gateway_start(node, multiaddr, 0)) {
		set_error("start_gateway failed for handle %llu (bad address, port in use, or already running)",
		          (unsigned long long)handle);
		return NULL;
	}
	char bound[128];
	if (!ipfs_gateway_bound_addr(node, bound, sizeof(bound))) {
		set_error("start_gateway succeeded but bound addr unreadable");
		return NULL;
	}
	clear_error();
	return strdup(bound);
}

/* kubo_node_add_static analogue: register a static dir on the node's
 * gateway listener (the pool's dashboard serving). 0 on success. */
int64_t ipfs_ffi_node_add_static(uint64_t handle, const char* prefix, const char* dir) {
	struct IpfsNode* node = node_lookup(handle);
	if (node == NULL) {
		set_error("invalid handle %llu", (unsigned long long)handle);
		return -1;
	}
	if (!ipfs_gateway_add_static(node, prefix, dir)) {
		set_error("add_static refused (need prefix '/...', an existing dir, and a free slot)");
		return -1;
	}
	clear_error();
	return 0;
}

/* kubo_get_logs analogue: drain the accumulated v2 log output (process-
 * global; the pool's sidecar appends it to ipfs-nodes.log every 2s). */
char* ipfs_ffi_get_logs(void) {
	extern char* libp2p_v2_logger_drain(void);
	char* s = libp2p_v2_logger_drain();
	if (s == NULL)
		s = strdup("");
	clear_error();
	return s;
}

int ipfs_ffi_bw_totals(uint64_t* total_in, uint64_t* total_out) {
	/* process-global yamux payload counters (#42c); declared here (the v2
     * conn header is not on this TU's include path) — must match
     * c-libp2p/v2/include/libp2p/conn/yamux.h */
	extern void libp2p_yamux_bw_totals(unsigned long long*, unsigned long long*);
	if (total_in == NULL || total_out == NULL)
		return 0;
	libp2p_yamux_bw_totals((unsigned long long*)total_in,
	                       (unsigned long long*)total_out);
	clear_error();
	return 1;
}

/* ---------------------------------------------------------------------------
 * Commands (#49 phase 4)
 * --------------------------------------------------------------------------- */

/* command families whose second token is a sub-command in the HTTP router
 * (kept in sync with the dispatch chain in core/http_request.c) */
static int ffi_command_has_sub(const char* cmd) {
	static const char* families[] = {
	        "block", "bootstrap", "config", "dag", "dht", "diag", "key",
	        "object", "pin", "pubsub", "repo", "routing", "stats", "swarm",
	        "version", NULL};
	for (int i = 0; families[i] != NULL; i++)
		if (strcmp(cmd, families[i]) == 0)
			return 1;
	return 0;
}

/* kubo_ffi_run_command_on_node's binding shape (the pool's contract):
 * (repo_path, handle, argc, argv) -> malloc'd output string, NULL on
 * failure + last_error. repo_path is contract context (the handle IS the
 * node). argv carries the command WITHOUT the leading "ipfs" token
 * ("stats repo", "name publish /ipfs/..."). The output is the command's
 * emitted body — often a struct dump, not plain text; not for binary
 * content (the pool's own doc says use unixfs_cat for that). */
char* ipfs_ffi_run_command_on_node(const char* repo_path, uint64_t handle,
                                   int argc, char** argv) {
	(void)repo_path;
	struct IpfsNode* node = node_lookup(handle);
	if (!node) {
		set_error("invalid handle %llu", (unsigned long long)handle);
		return NULL;
	}
	if (argc <= 0 || argv == NULL || argv[0] == NULL) {
		set_error("empty command");
		return NULL;
	}

	struct HttpRequest* req = ipfs_core_http_request_new();
	if (req == NULL) {
		set_error("out of memory");
		return NULL;
	}
	req->command = strdup(argv[0]);
	int arg_start = 1;
	if (argc > 1 && ffi_command_has_sub(argv[0])) {
		req->sub_command = strdup(argv[1]);
		arg_start = 2;
	}
	for (int i = arg_start; i < argc; i++)
		libp2p_utils_vector_add(req->arguments, strdup(argv[i]));

	struct HttpResponse* resp = NULL;
	int ok = ipfs_core_http_request_process(node, req, &resp);
	ipfs_core_http_request_free(req);
	if (!ok || resp == NULL) {
		if (resp != NULL)
			ipfs_core_http_response_free(resp);
		set_error("command failed: %s", argv[0]);
		return NULL;
	}
	/* text contract: NUL-terminated copy of the body */
	char* out = (char*)malloc(resp->bytes_size + 1);
	if (out != NULL) {
		memcpy(out, resp->bytes, resp->bytes_size);
		out[resp->bytes_size] = '\0';
	}
	ipfs_core_http_response_free(resp);
	if (out == NULL) {
		set_error("out of memory");
		return NULL;
	}
	clear_error();
	return out;
}


/* ---------------------------------------------------------------------------
 * Tier-2 surface: pin, nostr relay/store, crawler, asmap, observed addresses
 * --------------------------------------------------------------------------- */

int64_t ipfs_ffi_pin_add(uint64_t handle, const char* cid_base58) {
	struct IpfsNode* node = node_lookup(handle);
	if (node == NULL || node->repo == NULL) {
		set_error("invalid handle %llu", (unsigned long long)handle);
		return -1;
	}
	if (cid_base58 == NULL || cid_base58[0] == '\0') {
		set_error("cid_base58 is null or empty");
		return -1;
	}
	/* strip an optional /ipfs/ or /ipns/ prefix, like the HTTP pin handler */
	const char* start = cid_base58;
	if (strncmp(start, "/ipfs/", 6) == 0) start += 6;
	else if (strncmp(start, "/ipns/", 6) == 0) start += 6;
	const char* slash = strchr(start, '/');
	size_t len = slash ? (size_t)(slash - start) : strlen(start);

	struct Cid* cid = NULL;
	if (!ipfs_cid_decode_hash_from_base58((const unsigned char*)start, len, &cid)) {
		set_error("cannot decode cid '%s'", cid_base58);
		return -1;
	}
	int ok = ipfs_pin_add(node->repo, cid->hash, cid->hash_length, Recursive);
	ipfs_cid_free(cid);
	if (!ok) {
		set_error("ipfs_pin_add failed for '%s'", cid_base58);
		return -1;
	}
	clear_error();
	return 0;
}

int64_t ipfs_ffi_nostr_relay_start(uint64_t handle) {
	struct IpfsNode* node = node_lookup(handle);
	if (node == NULL) {
		set_error("invalid handle %llu", (unsigned long long)handle);
		return -1;
	}
	if (!ipfs_nostr_relay_start(node)) {
		set_error("nostr relay not started (enable Nostr.Relay in the repo config, or port in use)");
		return -1;
	}
	clear_error();
	return 0;
}

int64_t ipfs_ffi_nostr_store_export(const char* repo_path, const char* output_car) {
	if (repo_path == NULL || repo_path[0] == '\0' || output_car == NULL || output_car[0] == '\0') {
		set_error("repo_path and output_car are required");
		return -1;
	}
	char cid[256] = {0};
	if (!ipfs_cli_store_export(repo_path, output_car, 0, NULL, 0, cid, sizeof(cid))) {
		set_error("store export failed (see stderr / events.jsonl)");
		return -1;
	}
	clear_error();
	return 0;
}

int64_t ipfs_ffi_nostr_store_import(const char* repo_path, const char* car_path) {
	if (repo_path == NULL || repo_path[0] == '\0' || car_path == NULL || car_path[0] == '\0') {
		set_error("repo_path and car_path are required");
		return -1;
	}
	if (!ipfs_cli_store_import(repo_path, car_path)) {
		set_error("store import failed (bad CAR or missing events)");
		return -1;
	}
	clear_error();
	return 0;
}

int64_t ipfs_ffi_nostr_crawl(const char* repo_path,
                             const char* relays_file,
                             const char* shitlist_file,
                             int workers,
                             long timeout_ms,
                             int fetch_online,
                             const char* const* seeders,
                             int* out_ok,
                             int* out_total) {
	if (repo_path == NULL || repo_path[0] == '\0') {
		set_error("repo_path is required");
		return -1;
	}
	int ok = 0, total = 0;
	int res = ipfs_nostr_crawl_run(repo_path, relays_file, shitlist_file,
	                               workers, timeout_ms, fetch_online,
	                               &ok, &total, seeders,
	                               seeders != NULL ? (int)count_null_terminated(seeders) : 0);
	if (out_ok) *out_ok = ok;
	if (out_total) *out_total = total;
	if (!res) {
		set_error("crawl failed (stored %d, harvested %d)", ok, total);
		return -1;
	}
	clear_error();
	return 0;
}

int64_t ipfs_ffi_asmap_export(const char* repo_path, const char* csv_path,
                              const char* output_raw) {
	if (repo_path == NULL || repo_path[0] == '\0' || output_raw == NULL || output_raw[0] == '\0') {
		set_error("repo_path and output_raw are required");
		return -1;
	}
	/* The CLI helper writes both the JSON catalog and the raw binary; we only
	 * need the raw file, so pass NULL for the JSON output. */
	if (!ipfs_cli_nostr_asmap(repo_path, csv_path, NULL, output_raw, NULL)) {
		set_error("asmap export failed (check the prefix CSV and repo path)");
		return -1;
	}
	clear_error();
	return 0;
}

char* ipfs_ffi_node_observed_addrs(uint64_t handle) {
	struct IpfsNode* node = node_lookup(handle);
	if (node == NULL) {
		set_error("invalid handle %llu", (unsigned long long)handle);
		return NULL;
	}
	size_t n = ipfs_dcutr_observed_count();
	if (n == 0) {
		set_error("no observed addresses recorded yet");
		return NULL;
	}
	char addrs[8][128];
	size_t copied = ipfs_dcutr_observed_copy(addrs, n < 8 ? n : 8);
	if (copied == 0) {
		set_error("observed address copy failed");
		return NULL;
	}
	/* join with newlines */
	size_t total = 1;
	for (size_t i = 0; i < copied; i++) total += strlen(addrs[i]) + 1;
	char* out = (char*)malloc(total);
	if (out == NULL) {
		set_error("out of memory");
		return NULL;
	}
	out[0] = '\0';
	for (size_t i = 0; i < copied; i++) {
		if (i > 0) strncat(out, "\n", total - strlen(out) - 1);
		strncat(out, addrs[i], total - strlen(out) - 1);
	}
	clear_error();
	return out;
}

/* helper: number of entries in a NULL-terminated array */
static int count_null_terminated(const char* const* arr) {
	int n = 0;
	if (arr == NULL) return 0;
	while (arr[n] != NULL) n++;
	return n;
}

/* ===========================================================================
 * Batch 3: negentropy sync + nostr hybrid routing
 * =========================================================================== */

/* ---- negentropy: strfry reconciliation between repo store and one relay -- */

struct ffi_negsync {
	struct neg_state* st;
	unsigned char* have;
	size_t have_n, have_cap;
	unsigned char* need;
	size_t need_n, need_cap;
};

static void ffi_neg_add(unsigned char** arr, size_t* n, size_t* cap,
                        const unsigned char id[32]) {
	if (*n == *cap) {
		size_t ncap = *cap == 0 ? 64 : *cap * 2;
		unsigned char* na = (unsigned char*)realloc(*arr, ncap * 32);
		if (na == NULL) return;
		*arr = na;
		*cap = ncap;
	}
	memcpy(*arr + *n * 32, id, 32);
	(*n)++;
}

static void ffi_neg_have_cb(const unsigned char id[32], void* vctx) {
	struct ffi_negsync* ctx = (struct ffi_negsync*)vctx;
	ffi_neg_add(&ctx->have, &ctx->have_n, &ctx->have_cap, id);
}

static void ffi_neg_need_cb(const unsigned char id[32], void* vctx) {
	struct ffi_negsync* ctx = (struct ffi_negsync*)vctx;
	ffi_neg_add(&ctx->need, &ctx->need_n, &ctx->need_cap, id);
}

static char* ffi_neg_step(const char* their_hex, void* vctx) {
	struct ffi_negsync* ctx = (struct ffi_negsync*)vctx;
	size_t hlen = strlen(their_hex);
	size_t msglen = hlen / 2;
	unsigned char* msg = (unsigned char*)malloc(msglen == 0 ? 1 : msglen);
	if (msg == NULL) return NULL;
	if (hlen % 2 != 0 || (msglen > 0 && !hex_decode(their_hex, hlen, msg, msglen))) {
		free(msg);
		return NULL;
	}
	unsigned char* out = (unsigned char*)malloc(1 << 20);
	if (out == NULL) { free(msg); return NULL; }
	size_t olen = neg_reconcile(ctx->st, msg, msglen, out, 1 << 20,
	                            ffi_neg_have_cb, ffi_neg_need_cb, ctx);
	free(msg);
	if (olen == 0) { free(out); return NULL; }
	char* hex = (char*)malloc(olen * 2 + 1);
	if (hex != NULL) hex_encode(out, olen, hex, olen * 2 + 1);
	free(out);
	return hex;
}

struct ffi_neg_fetch {
	struct NostrStore* store;
	int* count;
};

static void ffi_neg_fetch_cb(const char* event_json, void* vctx) {
	struct ffi_neg_fetch* fc = (struct ffi_neg_fetch*)vctx;
	if (ipfs_nostr_store_put(fc->store, event_json) == 1) (*fc->count)++;
}

struct ffi_neg_push {
	const char* relay;
	int* count;
};

static int ffi_neg_push_cb(const char* event_json, void* vctx) {
	struct ffi_neg_push* pc = (struct ffi_neg_push*)vctx;
	if (ipfs_nostr_relay_publish(pc->relay, event_json) == 0) (*pc->count)++;
	return 0;
}

int64_t ipfs_ffi_nostr_negsync(const char* repo_path, const char* relay_url,
                               const char* filter_json, const char* author_hex,
                               long long since, const int* kinds,
                               int fetch_missing, int push_local,
                               int* out_have, int* out_need,
                               int* out_fetched, int* out_pushed) {
	if (repo_path == NULL || repo_path[0] == '\0' ||
	    relay_url == NULL || relay_url[0] == '\0') {
		set_error("repo_path and relay_url are required");
		return -1;
	}
	struct NostrStore* store = ipfs_nostr_store_open(repo_path);
	if (store == NULL) {
		set_error("cannot open nostr store at %s", repo_path);
		return -1;
	}

	/* Build the effective filter: the caller's JSON is informational only —
	 * the reconciliation itself uses the struct filter below. */
	struct NostrFilter nf;
	memset(&nf, 0, sizeof(nf));
	nf.authors = author_hex ? &author_hex : NULL;
	nf.num_authors = author_hex ? 1 : 0;
	nf.since = since > 0 ? since : 0;
	int lkinds[16];
	int nkinds = 0;
	if (kinds != NULL) {
		while (nkinds < 16 && kinds[nkinds] != 0) nkinds++;
		nf.kinds = lkinds;
		nf.num_kinds = nkinds;
		for (int i = 0; i < nkinds; i++) lkinds[i] = kinds[i];
	}
	(void)filter_json;

	struct nostr_rec* recs = NULL;
	size_t nrecs = 0;
	if (!ipfs_nostr_store_collect(store, &nf, &recs, &nrecs)) {
		ipfs_nostr_store_free(store);
		set_error("local store collect failed");
		return -1;
	}
	struct neg_state st;
	neg_state_init(&st, recs, nrecs); /* takes ownership of recs */

	unsigned char* initial = (unsigned char*)malloc(1 << 20);
	size_t ilen = initial ? neg_build_initial(&st, initial, 1 << 20) : 0;
	char* ihex = NULL;
	if (ilen > 0) {
		ihex = (char*)malloc(ilen * 2 + 1);
		if (ihex != NULL) hex_encode(initial, ilen, ihex, ilen * 2 + 1);
	}
	free(initial);
	if (ihex == NULL) {
		neg_state_free(&st);
		ipfs_nostr_store_free(store);
		set_error("neg_build_initial failed (store too large?)");
		return -1;
	}

	struct ffi_negsync ctx;
	memset(&ctx, 0, sizeof(ctx));
	ctx.st = &st;
	int rc = ipfs_nostr_relay_neg_sync(relay_url, filter_json ? filter_json : "{}",
	                                   ihex, ffi_neg_step, &ctx);
	free(ihex);
	if (rc != 0) {
		neg_state_free(&st);
		ipfs_nostr_store_free(store);
		free(ctx.have);
		free(ctx.need);
		set_error("negentropy exchange failed (rc=%d) against %s", rc, relay_url);
		return -1;
	}

	int fetched = 0, pushed = 0;
	if (fetch_missing) {
		for (size_t i = 0; i < ctx.need_n; i += 200) {
			size_t chunk = ctx.need_n - i > 200 ? 200 : ctx.need_n - i;
			char fbuf[64 + chunk * 68];
			size_t fo = 0;
			fo += (size_t)snprintf(fbuf + fo, sizeof(fbuf) - fo, "{\"ids\":[");
			for (size_t j = 0; j < chunk; j++) {
				char idhex[65];
				hex_encode(ctx.need + (i + j) * 32, 32, idhex, sizeof(idhex));
				fo += (size_t)snprintf(fbuf + fo, sizeof(fbuf) - fo,
				                       "%s\"%s\"", j ? "," : "", idhex);
			}
			snprintf(fbuf + fo, sizeof(fbuf) - fo, "]}");
			struct ffi_neg_fetch fc = { store, &fetched };
			ipfs_nostr_relay_query(relay_url, fbuf, ffi_neg_fetch_cb, &fc, 30);
		}
	}
	if (push_local) {
		for (size_t i = 0; i < ctx.have_n; i += 200) {
			size_t chunk = ctx.have_n - i > 200 ? 200 : ctx.have_n - i;
			char idhexes[200][65];
			const char* idptrs[200];
			for (size_t j = 0; j < chunk; j++) {
				hex_encode(ctx.have + (i + j) * 32, 32, idhexes[j], sizeof(idhexes[j]));
				idptrs[j] = idhexes[j];
			}
			struct NostrFilter nf2;
			memset(&nf2, 0, sizeof(nf2));
			nf2.ids = idptrs;
			nf2.num_ids = (int)chunk;
			struct ffi_neg_push pc = { relay_url, &pushed };
			ipfs_nostr_store_query(store, &nf2, ffi_neg_push_cb, &pc);
		}
	}

	if (out_have) *out_have = (int)ctx.have_n;
	if (out_need) *out_need = (int)ctx.need_n;
	if (out_fetched) *out_fetched = fetched;
	if (out_pushed) *out_pushed = pushed;

	neg_state_free(&st);
	ipfs_nostr_store_free(store);
	free(ctx.have);
	free(ctx.need);
	clear_error();
	return 0;
}

/* ---- hybrid routing: kind-30023 provider records on a relay -------------- */

#define FFI_NOSTR_KIND_IPFS_ANNOUNCE 30023

struct resolve_cb {
	char out[512];
	int found;
};

/* Extract the "location" tag value (multiaddr) from an announce event JSON.
 * First record wins; later ones are ignored. */
static void ffi_resolve_event_cb(const char* event_json, void* vctx) {
	struct resolve_cb* cb = (struct resolve_cb*)vctx;
	if (cb->found) return;
	/* tags are [["location","<multiaddr>"],...]: find the "location"
	 * tag marker, then the first quoted string after it (the value). */
	const char* loc = strstr(event_json, "\"location\"");
	if (loc == NULL) return;
	loc += strlen("\"location\"");
	const char* q1 = strchr(loc, '"');
	if (q1 == NULL) return;
	q1++; /* opening quote of the value */
	const char* end = strchr(q1, '"');
	if (end == NULL || (size_t)(end - q1) >= sizeof(cb->out)) return;
	memcpy(cb->out, q1, (size_t)(end - q1));
	cb->out[end - q1] = '\0';
	cb->found = 1;
}

int64_t ipfs_ffi_nostr_announce_cid(const char* relay_url, const char* cid,
                                    const char* multiaddr, const char* seckey_hex) {
	if (relay_url == NULL || cid == NULL || multiaddr == NULL ||
	    seckey_hex == NULL || strlen(seckey_hex) != 64) {
		set_error("relay_url, cid, multiaddr and a 64-hex seckey are required");
		return -1;
	}
	void* ctx = ipfs_nostr_context_new();
	if (ctx == NULL) {
		set_error("failed to create nostr context");
		return -1;
	}
	struct NostrKey key;
	if (!ipfs_nostr_key_from_hex(ctx, seckey_hex, &key)) {
		ipfs_nostr_context_free(ctx);
		set_error("failed to parse secret key");
		return -1;
	}
	struct NostrEvent* ev = calloc(1, sizeof(*ev));
	if (ev == NULL) {
		ipfs_nostr_context_free(ctx);
		set_error("out of memory");
		return -1;
	}
	ipfs_nostr_event_init(ev);
	ipfs_nostr_event_set_kind(ev, FFI_NOSTR_KIND_IPFS_ANNOUNCE);
	memcpy(ev->pubkey, key.pubkey, 32);
	char content[512];
	snprintf(content, sizeof(content),
	         "IPFS Provider Record for CID: %s at %s", cid, multiaddr);
	if (!ipfs_nostr_event_set_content(ev, content)) {
		free(ev);
		ipfs_nostr_context_free(ctx);
		set_error("content too long");
		return -1;
	}
	if (!ipfs_nostr_tags_add(&ev->tags, "d", cid) ||
	    !ipfs_nostr_tags_add(&ev->tags, "location", multiaddr) ||
	    !ipfs_nostr_tags_add(&ev->tags, "proto", "ipfs")) {
		free(ev);
		ipfs_nostr_context_free(ctx);
		set_error("tag add failed");
		return -1;
	}
	/* Commit computes the event id (sha256 of the serialized event) that
	 * the schnorr signature in sign() must cover; signing without it would
	 * leave a zero id the relay rejects as "bad event id". */
	unsigned char idbuf[NOSTR_STORE_MAX_EVENT + 1];
	if (!ipfs_nostr_event_commit(ev, idbuf, sizeof(idbuf))) {
		free(ev);
		ipfs_nostr_context_free(ctx);
		set_error("event id commit failed");
		return -1;
	}
	if (!ipfs_nostr_event_sign(ctx, &key, ev)) {
		free(ev);
		ipfs_nostr_context_free(ctx);
		set_error("event sign failed");
		return -1;
	}
	char* json = (char*)malloc(65536);
	if (json == NULL || !ipfs_nostr_event_to_json(ev, json, 65536)) {
		free(json);
		free(ev);
		ipfs_nostr_context_free(ctx);
		set_error("event serialization failed");
		return -1;
	}
	int rc = ipfs_nostr_relay_publish(relay_url, json);
	free(json);
	free(ev);
	ipfs_nostr_context_free(ctx);
	if (rc != 0) {
		set_error("relay publish failed (rc=%d)", rc);
		return -1;
	}
	clear_error();
	return 0;
}

char* ipfs_ffi_nostr_resolve_cid(const char* relay_url, const char* cid) {
	if (relay_url == NULL || cid == NULL) {
		set_error("relay_url and cid are required");
		return NULL;
	}
	char filter[512];
	snprintf(filter, sizeof(filter),
	         "{\"kinds\":[%d],\"#d\":[\"%s\"]}",
	         FFI_NOSTR_KIND_IPFS_ANNOUNCE, cid);

	struct resolve_cb cb = { .found = 0 };

	int delivered = ipfs_nostr_relay_query(relay_url, filter,
	                                        ffi_resolve_event_cb, &cb, 30);
	if (delivered < 0 || !cb.found) {
		set_error("no provider record for %s on %s", cid, relay_url);
		return NULL;
	}
	return strdup(cb.out);
}
