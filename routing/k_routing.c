#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "ipfs/routing/routing.h"
#include "ipfs/core/null.h"
#include "libp2p/routing/kademlia.h"
#include "libp2p/routing/dht_protocol.h"
#include "libp2p/peer/providerstore.h"
#include "libp2p/utils/vector.h"
#include "ipfs/thirdparty/ipfsaddr/ipfs_addr.h"

// Forward declarations from online routing
int ipfs_routing_online_get_value(struct IpfsRouting*, const unsigned char*, size_t, void**, size_t*);
int ipfs_routing_online_find_providers(struct IpfsRouting*, const unsigned char*, size_t, struct Libp2pVector**);
int ipfs_routing_online_find_peer(struct IpfsRouting*, const unsigned char*, size_t, struct Libp2pPeer**);
int ipfs_routing_online_ping(struct IpfsRouting*, struct Libp2pPeer*);
int ipfs_routing_online_bootstrap(struct IpfsRouting*);
int ipfs_routing_online_provide(struct IpfsRouting*, const unsigned char*, size_t);
int ipfs_routing_online_announce_nearest(struct IpfsRouting*, struct KademliaMessage*, int);

/**
 * Put a value in the datastore
 */
int ipfs_routing_kademlia_put_value(struct IpfsRouting* routing, const unsigned char* key, size_t key_size, const void* value, size_t value_size) {
	return ipfs_routing_generic_put_value(routing, key, key_size, value, value_size);
}

/**
 * Get a value from the datastore
 */
int ipfs_routing_kademlia_get_value(struct IpfsRouting* routing, const unsigned char* key, size_t key_size, void** value, size_t* value_size) {
	return ipfs_routing_online_get_value(routing, key, key_size, value, value_size);
}

/**
 * Find a provider that can provide a particular key
 */
int ipfs_routing_kademlia_find_providers(struct IpfsRouting* routing, const unsigned char* key, size_t key_size, struct Libp2pVector** results) {
	return ipfs_routing_online_find_providers(routing, key, key_size, results);
}

/**
 * Find a peer
 */
int ipfs_routing_kademlia_find_peer(struct IpfsRouting* routing, const unsigned char* param1, size_t param2, struct Libp2pPeer** result) {
	return ipfs_routing_online_find_peer(routing, param1, param2, result);
}

/**
 * Calling this method notifies the network that this peer can provide this key
 */
int ipfs_routing_kademlia_reprovide(struct IpfsRouting* routing) {
	if (!routing || !routing->local_node || !routing->local_node->providerstore ||
	    !routing->local_node->identity || !routing->local_node->identity->peer ||
	    !routing->local_node->identity->peer->id || !routing->Provide)
		return 0;
	struct ProviderStore* store = routing->local_node->providerstore;
	const unsigned char* self_id = (const unsigned char*)routing->local_node->identity->peer->id;
	int self_id_size = routing->local_node->identity->peer->id_size;
	/* providerstore holds BOTH our own records and remote peers' ADD_PROVIDER
	 * announcements; re-announcing remote entries would claim we provide CIDs
	 * we do not hold (and peers now reject those as spoofed). Snapshot our own
	 * unexpired hashes under the store lock before calling Provide (which
	 * re-adds to the store). */
	unsigned char** hashes = NULL;
	int* hash_sizes = NULL;
	int count = libp2p_providerstore_own_hashes(store, self_id, self_id_size, &hashes, &hash_sizes);
	for (int i = 0; i < count; i++) {
		routing->Provide(routing, hashes[i], hash_sizes[i]);
		free(hashes[i]);
	}
	free(hashes);
	free(hash_sizes);
	return 1;
}

int ipfs_routing_kademlia_provide(struct IpfsRouting* routing, const unsigned char* key, size_t key_size) {
	// Store locally
	libp2p_providerstore_add(routing->local_node->providerstore, (unsigned char*)key, key_size,
	                         (unsigned char*)routing->local_node->identity->peer->id, routing->local_node->identity->peer->id_size);

	/* The wire key must be the FULL multihash (kubo keys provider records on
	 * it); callers pass cid->hash, a bare 32-byte digest for CIDv0. Lookups
	 * normalize the same way (dht_normalize_key in online.c), so the
	 * providerstore on the receiving side matches the query key. */
	unsigned char norm_key[64];
	size_t norm_len = key_size;
	if (key_size == 32 && sizeof(norm_key) >= 34) {
		norm_key[0] = 0x12;
		norm_key[1] = 0x20;
		memcpy(norm_key + 2, key, 32);
		norm_len = 34;
	} else if (key_size <= sizeof(norm_key)) {
		memcpy(norm_key, key, key_size);
	} else {
		return 0;
	}

	// Announce to nearest peers via DHT protocol
	struct KademliaMessage* msg = libp2p_message_new();
	msg->message_type = MESSAGE_TYPE_ADD_PROVIDER;
	msg->key_size = norm_len;
	msg->key = malloc(msg->key_size);
	if (msg->key != NULL) {
		memcpy(msg->key, norm_key, msg->key_size);
		struct Libp2pPeer* local_peer = libp2p_peer_copy(routing->local_node->identity->peer);
		if (local_peer != NULL) {
			local_peer->connection_type = CONNECTION_TYPE_CONNECTED;
			msg->provider_peer_head = libp2p_utils_linked_list_new();
			if (msg->provider_peer_head != NULL)
				msg->provider_peer_head->item = local_peer;
		}
		ipfs_routing_online_announce_nearest(routing, msg, 20);
		libp2p_message_free(msg);
	} else {
		libp2p_message_free(msg);
	}
	return 1;
}

/**
 * Ping this instance
 */
int ipfs_routing_kademlia_ping(struct IpfsRouting* routing, struct Libp2pPeer* peer) {
	return ipfs_routing_online_ping(routing, peer);
}

int ipfs_routing_kademlia_bootstrap(struct IpfsRouting* routing) {
	/* online_bootstrap already copies bootstrap peer IDs + multiaddrs into
	 * the peerstore and dials over v2; the old second loop deref'd an
	 * unchecked multiaddr and stored a borrowed /ipfs/ substring in peer->id. */
	return ipfs_routing_online_bootstrap(routing);
}

int ipfs_routing_kademlia_free(struct IpfsRouting* incoming) {
	stop_kademlia();
	free(incoming);
	return 1;
}

struct IpfsRouting* ipfs_routing_new_kademlia(struct IpfsNode* local_node, struct RsaPrivateKey* private_key) {
	char kademlia_id[21];
	// generate kademlia compatible id by getting first 20 chars of peer id
	if (local_node->identity->peer->id == NULL || local_node->identity->peer->id_size < 20) {
		return NULL;
	}
	strncpy(kademlia_id, local_node->identity->peer->id, 20);
	kademlia_id[20] = 0;
	struct IpfsRouting* routing = (struct IpfsRouting*)malloc(sizeof(struct IpfsRouting));
	if (routing != NULL) {
		routing->local_node = local_node;
		routing->sk = private_key;
		routing->PutValue = ipfs_routing_kademlia_put_value;
		routing->GetValue = ipfs_routing_kademlia_get_value;
		routing->FindProviders = ipfs_routing_kademlia_find_providers;
		routing->FindPeer = ipfs_routing_kademlia_find_peer;
		routing->Provide = ipfs_routing_kademlia_provide;
		routing->Reprovide = ipfs_routing_kademlia_reprovide;
		routing->Ping = ipfs_routing_kademlia_ping;
		routing->Bootstrap = ipfs_routing_kademlia_bootstrap;
		routing->Listen = ipfs_null_listen;
		routing->Shutdown = ipfs_null_shutdown;
	}
	// connect to nodes and listen for connections
	struct MultiAddress* address = NULL;
	if (local_node->repo->config->addresses->api != NULL)
		address = multiaddress_new_from_string(local_node->repo->config->addresses->api);
	if (address != NULL && multiaddress_is_ip(address)) {
		start_kademlia_multiaddress(address, kademlia_id, 10, local_node->repo->config->bootstrap_peers);
	}
	local_node->routing = routing;
	return routing;
}
