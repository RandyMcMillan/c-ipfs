#pragma once

#include <pthread.h>
#include <stdint.h>
#include "libp2p/net/protocol.h"
#include "libp2p/peer/peerstore.h"
#include "libp2p/peer/providerstore.h"
#include "libp2p/swarm/swarm.h"
#include "ipfs/blocks/blockstore.h"
#include "ipfs/exchange/exchange.h"
#include "ipfs/repo/config/identity.h"
#include "ipfs/repo/fsrepo/fs_repo.h"
#include "ipfs/routing/routing.h"
#include "ipfs/transport/registry.h"

struct Libp2pDiscovery;
struct NostrStore;

/***
 * Holds information about the local node
 */

/***
 * Modes:
 * MODE_OFFLINE: Do everything yourself
 * MODE_API_AVAILABLE: If you want to, the API is running
 * MODE_ONLINE: You are the API
 */
enum NodeMode { MODE_OFFLINE,
                MODE_API_AVAILABLE,
                MODE_ONLINE };

struct IpfsNode {
	/***
	 * Modes:
	 * MODE_OFFLINE: Do everything yourself
	 * MODE_API_AVAILABLE: If you want to, the API is running
	 * MODE_ONLINE: You are the API
	 */
	enum NodeMode mode;
	struct Identity* identity;
	struct FSRepo* repo;
	struct Peerstore* peerstore;
	struct ProviderStore* providerstore;
	struct IpfsRouting* routing;
	struct Blockstore* blockstore;
	struct Exchange* exchange;
	struct Libp2pVector* protocol_handlers;
	struct ApiContext* api_context;
	/* actual TCP port bound by ipfs_null_listen (set when config uses /tcp/0) */
	uint16_t bound_swarm_port;
	struct Dialer* dialer;
	struct SwarmContext* swarm;
	struct Libp2pDiscovery* discovery;
	/* v2 mDNS service handle (libp2p_v2_mdns_t*). Started by
	 * ipfs_mdns_discovery_start; owned here so ipfs_node_free can stop
	 * and join the service before freeing node memory the mDNS callback
	 * (mdns_peer_found -> node->identity key / peerstore) still touches
	 * (ASan heap-use-after-free, 2027-01-02). */
	void* mdns_service;
	transport_registry_t transport_registry;
	/* shared nostr event store (#37/#38/#39); opened lazily via
	 * ipfs_node_nostr_store() — never touch these directly */
	struct NostrStore* nostr_store;
	pthread_mutex_t nostr_store_lock;
	//struct Pinner pinning; // an interface
	//struct Mount** mounts;
	// Additional fields (routing, exchange, blockstore) are attached at runtime
};

/***
 * build an online IpfsNode
 * @param repo_path where the IPFS repository directory is
 * @param node the completed IpfsNode struct
 * @returns true(1) on success
 */
int ipfs_node_online_new(const char* repo_path, struct IpfsNode** node);

/** Build the /ipfs/ping/1.0.0 responder handler. */
struct Libp2pProtocolHandler* ipfs_ping_build_protocol_handler(void);
struct Libp2pProtocolHandler* ipfs_pubsub_build_protocol_handler(struct IpfsNode* node);
int ipfs_pubsub_pub(struct IpfsNode* node, const char* multiaddr, const char* topic, const char* message);
/* binary-safe publish (IPNS records etc. contain NULs) */
int ipfs_pubsub_pub_data(struct IpfsNode* node, const char* multiaddr, const char* topic,
                         const uint8_t* message, size_t message_len);
int ipfs_pubsub_sub(struct IpfsNode* node, const char* multiaddr, const char* topic, int seconds);
/* subscribe and deliver verified payloads to cb until cb returns nonzero or
 * the deadline passes (no process exit — unlike the CLI sub) */
int ipfs_pubsub_listen(struct IpfsNode* node, const char* multiaddr, const char* topic, int seconds,
                       int (*cb)(const uint8_t* data, size_t data_len, void* ctx), void* ctx);

/** Build the /ipfs/id/push/1.0.0 receiver handler. */
struct Libp2pProtocolHandler* ipfs_identify_push_build_protocol_handler(void);

/***
 * build an offline IpfsNode
 * @param repo_path where the IPFS repository directory is
 * @param node the completed IpfsNode struct
 * @returns true(1) on success
 */
int ipfs_node_offline_new(const char* repo_path, struct IpfsNode** node);

/***
 * Free resources from the creation of an IpfsNode
 * @param node the node to free
 * @returns true(1)
 */
int ipfs_node_free(struct IpfsNode* node);
