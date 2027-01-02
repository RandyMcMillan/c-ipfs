#include <stdlib.h>
#include <string.h>
#include <pthread.h>

#include "libp2p/conn/dialer.h"
#include "libp2p/identify/identify.h"
#include "libp2p/net/multistream.h"
#include "libp2p/mplex/mplex.h"
#include "libp2p/discovery/discovery.h"
#include "libp2p/utils/vector.h"
#include "libp2p/secio/secio.h"
#include "libp2p/routing/dht_protocol.h"
#include "libp2p/yamux/yamux.h"
#include "libp2p/crypto/key.h"
#include "ipfs/core/api.h"
#include "ipfs/core/api_kubo_rpc.h"
#include "ipfs/core/client_api.h"
#include "ipfs/core/ipfs_node.h"
#include "ipfs/core/null.h"
#include "ipfs/core/relay.h"
#include "ipfs/core/autonat.h"
#include "ipfs/core/topic_assoc.h"
#include "ipfs/core/dcutr.h"
#include "ipfs/core/nostr_stream.h"
#include "ipfs/exchange/bitswap/bitswap.h"
#include "ipfs/journal/journal.h"
#include "ipfs/nostr/store.h"
#include "ipfs/transport/noise_v2_bridge.h"
#include "ipfs/transport/transport.h"
#include "ipfs/transport/swarm_dialer_v2_bridge.h"
#include "libp2p/v2/mdns.h"

struct IpfsNode* ipfs_node_new() {
	struct IpfsNode* node = malloc(sizeof(struct IpfsNode));
	if (node != NULL) {
		node->blockstore = NULL;
		node->exchange = NULL;
		node->identity = NULL;
		node->mode = MODE_OFFLINE;
		node->peerstore = NULL;
		node->protocol_handlers = NULL;
		node->providerstore = NULL;
		node->repo = NULL;
		node->routing = NULL;
		node->api_context = NULL;
		node->bound_swarm_port = 0;
		node->discovery = NULL;
		node->nostr_store = NULL;
		pthread_mutex_init(&node->nostr_store_lock, NULL);
		transport_registry_init(&node->transport_registry);
	}
	return node;
}

struct Libp2pVector* ipfs_node_online_build_protocol_handlers(struct IpfsNode* node) {
	struct Libp2pVector* retVal = libp2p_utils_vector_new(1);
	if (retVal != NULL) {
		// secio
		libp2p_utils_vector_add(retVal, libp2p_secio_build_protocol_handler(&node->identity->private_key.rsa, node->peerstore));
		// journal
		libp2p_utils_vector_add(retVal, ipfs_journal_build_protocol_handler(node));
		// kademlia
		libp2p_utils_vector_add(retVal, libp2p_routing_dht_build_protocol_handler(node->peerstore, node->providerstore, node->repo->config->datastore, node->repo->config->filestore));
		// bitswap
		libp2p_utils_vector_add(retVal, ipfs_bitswap_build_protocol_handler(node));
		// ping (/ipfs/ping/1.0.0)
		libp2p_utils_vector_add(retVal, ipfs_ping_build_protocol_handler());
		// gossipsub (/meshsub/1.1.0)
		libp2p_utils_vector_add(retVal, ipfs_pubsub_build_protocol_handler(node));
		// nostr NIP-01 over libp2p (/nostr/1.0.0, #37a)
		libp2p_utils_vector_add(retVal, ipfs_nostr_stream_build_protocol_handler(node));
		// identify push receiver (/ipfs/id/push/1.0.0)
		libp2p_utils_vector_add(retVal, ipfs_identify_push_build_protocol_handler());
		// circuit relay v2 hop/stop
		libp2p_utils_vector_add(retVal, ipfs_relay_build_hop_protocol_handler(node));
		libp2p_utils_vector_add(retVal, ipfs_relay_build_stop_protocol_handler(node));
		// autonat v1 dial-back service
		libp2p_utils_vector_add(retVal, ipfs_autonat_build_protocol_handler(node));
		// DCUtR hole punching
		libp2p_utils_vector_add(retVal, ipfs_dcutr_build_protocol_handler(node));
		// multistream
		libp2p_utils_vector_add(retVal, libp2p_net_multistream_build_protocol_handler(retVal));
		// yamux
		libp2p_utils_vector_add(retVal, libp2p_yamux_build_protocol_handler(retVal));
		// mplex scaffold
		libp2p_utils_vector_add(retVal, libp2p_mplex_build_protocol_handler(retVal));
		// identify: build protobuf-encoded public key and listen addrs
		struct RsaPrivateKey* rsa = &node->identity->private_key.rsa;
		char* pubkey_pb = NULL;
		int pubkey_pb_len = 0;
		if (rsa->public_key_der != NULL && rsa->public_key_length > 0) {
			struct PublicKey pubkey;
			memset(&pubkey, 0, sizeof(pubkey));
			pubkey.type = KEYTYPE_RSA;
			pubkey.data = (unsigned char*)rsa->public_key_der;
			pubkey.data_size = rsa->public_key_length;
			size_t needed = libp2p_crypto_public_key_protobuf_encode_size(&pubkey);
			unsigned char* buf = malloc(needed);
			if (buf != NULL) {
				size_t written = 0;
				if (libp2p_crypto_public_key_protobuf_encode(&pubkey, buf, needed, &written)) {
					pubkey_pb = (char*)buf;
					pubkey_pb_len = (int)written;
				} else {
					free(buf);
				}
			}
		}
		// collect listen addrs from config
		char** listen_addrs = NULL;
		size_t listen_count = 0;
		if (node->repo && node->repo->config && node->repo->config->addresses && node->repo->config->addresses->swarm_head) {
			struct Libp2pLinkedList* cur = node->repo->config->addresses->swarm_head;
			while (cur) {
				listen_count++;
				cur = cur->next;
			}
			listen_addrs = (char**)calloc(listen_count + 1, sizeof(char*));
			if (listen_addrs) {
				size_t idx = 0;
				cur = node->repo->config->addresses->swarm_head;
				while (cur && idx < listen_count) {
					if (cur->item)
						listen_addrs[idx++] = strdup((char*)cur->item);
					cur = cur->next;
				}
				listen_addrs[idx] = NULL;
			}
		}
		struct Libp2pProtocolHandler* identify_handler = libp2p_identify_build_protocol_handler(pubkey_pb, pubkey_pb_len);
		if (identify_handler != NULL && identify_handler->context != NULL) {
			Identify* identify = (Identify*)identify_handler->context;
			identify->ListenAddrs = listen_addrs;
			/* Heap copies: libp2p_identify_free frees each entry and the
			 * array. Peers (kubo's DHT) only add us to their routing table
			 * when our identify advertises /ipfs/kad/1.0.0. */
			static const char* served[] = {
			        "/ipfs/id/1.0.0",
			        "/ipfs/id/push/1.0.0",
			        "/ipfs/ping/1.0.0",
			        "/ipfs/kad/1.0.0",
			        "/ipfs/lan/kad/1.0.0",
			        "/ipfs/bitswap/1.2.0",
			        "/ipfs/bitswap/1.1.0",
			        "/ipfs/bitswap/1.0.0",
			        "/nostr/1.0.0",
			};
			identify->Protocols = (char**)calloc(sizeof(served) / sizeof(served[0]) + 1, sizeof(char*));
			if (identify->Protocols != NULL) {
				for (size_t i = 0; i < sizeof(served) / sizeof(served[0]); i++)
					identify->Protocols[i] = strdup(served[i]);
			}
		}
		libp2p_utils_vector_add(retVal, identify_handler);
	}
	return retVal;
}

int ipfs_node_online_protocol_handlers_free(struct Libp2pVector* handlers) {
	for (int i = 0; i < handlers->total; i++) {
		struct Libp2pProtocolHandler* current = (struct Libp2pProtocolHandler*)libp2p_utils_vector_get(handlers, i);
		current->Shutdown(current->context);
		free(current);
	}
	libp2p_utils_vector_free(handlers);
	return 1;
}

/***
 * build an online IpfsNode
 * @param repo_path where the IPFS repository directory is
 * @param node the completed IpfsNode struct
 * @returns true(1) on success
 */
int ipfs_node_online_new(const char* repo_path, struct IpfsNode** node) {
	struct FSRepo* fs_repo = NULL;

	*node = ipfs_node_new();
	if (*node == NULL)
		return 0;

	struct IpfsNode* local_node = *node;

	// build the struct
	if (!ipfs_repo_fsrepo_new(repo_path, NULL, &fs_repo)) {
		ipfs_node_free(local_node);
		*node = NULL;
		return 0;
	}
	// open the repo
	if (!ipfs_repo_fsrepo_open(fs_repo)) {
		ipfs_node_free(local_node);
		*node = NULL;
		return 0;
	}

	// fill in the node
	local_node->repo = fs_repo;
	local_node->identity = fs_repo->config->identity;
	local_node->peerstore = libp2p_peerstore_new(local_node->identity->peer);
	local_node->providerstore = libp2p_providerstore_new(fs_repo->config->datastore, local_node->identity->peer);
	local_node->blockstore = ipfs_blockstore_new(fs_repo);
	local_node->protocol_handlers = ipfs_node_online_build_protocol_handlers(local_node);
	local_node->mode = MODE_ONLINE;
	local_node->routing = ipfs_routing_new_kademlia(local_node, &fs_repo->config->identity->private_key.rsa);
	local_node->exchange = ipfs_bitswap_new(local_node);
	local_node->swarm = libp2p_swarm_new(local_node->protocol_handlers, local_node->repo->config->datastore, local_node->repo->config->filestore);
	/* Pass the identity-key BOX, not &box.rsa: dialer->private_key is
	 * consumed only by noise_handshake, whose callbacks dispatch on
	 * key_type. Since ed25519 became the init default, &box.rsa points at
	 * an empty RSA member — get_identity_key fails, the Noise payload goes
	 * out empty, and go-libp2p closes the connection (kubo-interop
	 * "Multistream over noise not ready"). */
	local_node->dialer = libp2p_conn_dialer_new(local_node->identity->peer, local_node->peerstore, (struct RsaPrivateKey*)&local_node->identity->private_key, local_node->swarm);
	local_node->dialer->noise_handshake = ipfs_noise_handshake_legacy_2arg;

	// populate transport registry with available transports
	libp2p_transport_t* quic = libp2p_quic_transport_create(NULL);
	if (quic != NULL) {
		transport_registry_add(&local_node->transport_registry, quic);
	}
	libp2p_transport_t* ws = libp2p_ws_transport_create();
	if (ws != NULL) {
		transport_registry_add(&local_node->transport_registry, ws);
	}

	local_node->discovery = libp2p_discovery_new();
	if (local_node->discovery != NULL) {
		const char* local_multiaddr = NULL;
		if (local_node->repo->config->addresses != NULL &&
		    local_node->repo->config->addresses->swarm_head != NULL &&
		    local_node->repo->config->addresses->swarm_head->item != NULL) {
			local_multiaddr = (const char*)local_node->repo->config->addresses->swarm_head->item;
		}
		libp2p_discovery_set_identity(local_node->discovery, local_node->identity->peer->id, local_multiaddr);
		libp2p_discovery_config_t discovery_config = {
		        .mdns_enabled = local_node->repo->config->discovery.mdns.enabled,
		        .mdns_interval = local_node->repo->config->discovery.mdns.interval,
		        .relay_enabled = local_node->repo->config->discovery.relay.enabled,
		        .relay_hop = local_node->repo->config->discovery.relay.hop,
		        .autonat_enabled = local_node->repo->config->discovery.autonat.enabled,
		        .hole_punch_enabled = local_node->repo->config->discovery.hole_punch.enabled};
		libp2p_discovery_configure(local_node->discovery, &discovery_config);
		if (discovery_config.mdns_enabled || discovery_config.relay_enabled || discovery_config.autonat_enabled || discovery_config.hole_punch_enabled) {
			libp2p_discovery_start(local_node->discovery);
		}
	}

	// fire up the API
	/* 128: the old cap of 10 wedged any node with a browser dashboard
	 * (webui keep-alives hold slots indefinitely) plus CLI/helper traffic —
	 * git-remote-ipfs materialization alone burns 3+ connections per fetch
	 * and hit "Limit of connections reached (10)" within one clone+push. */
	api_start(local_node, 128, 5);

	return 1;
}

/***
 * build an offline IpfsNode
 * @param repo_path where the IPFS repository directory is
 * @param node the completed IpfsNode struct
 * @returns true(1) on success
 */
int ipfs_node_offline_new(const char* repo_path, struct IpfsNode** node) {
	struct FSRepo* fs_repo = NULL;

	*node = ipfs_node_new();
	if (*node == NULL)
		return 0;

	struct IpfsNode* local_node = *node;

	// build the struct
	if (!ipfs_repo_fsrepo_new(repo_path, NULL, &fs_repo)) {
		ipfs_node_free(local_node);
		*node = NULL;
		return 0;
	}
	// open the repo
	if (!ipfs_repo_fsrepo_open(fs_repo)) {
		ipfs_node_free(local_node);
		*node = NULL;
		return 0;
	}

	// fill in the node
	local_node->repo = fs_repo;
	local_node->identity = fs_repo->config->identity;
	local_node->peerstore = libp2p_peerstore_new(local_node->identity->peer);
	local_node->providerstore = libp2p_providerstore_new(fs_repo->config->datastore, local_node->identity->peer);
	local_node->blockstore = ipfs_blockstore_new(fs_repo);
	local_node->protocol_handlers = ipfs_node_online_build_protocol_handlers(local_node);
	local_node->mode = MODE_OFFLINE;
	local_node->routing = ipfs_routing_new_offline(local_node, &fs_repo->config->identity->private_key.rsa);
	local_node->exchange = ipfs_bitswap_new(local_node);
	local_node->swarm = libp2p_swarm_new(local_node->protocol_handlers, local_node->repo->config->datastore, local_node->repo->config->filestore);
	/* Same box-pointer contract as the online dialer above. */
	local_node->dialer = libp2p_conn_dialer_new(local_node->identity->peer, local_node->peerstore, (struct RsaPrivateKey*)&local_node->identity->private_key, local_node->swarm);
	local_node->dialer->noise_handshake = ipfs_noise_handshake_legacy_2arg;
	local_node->discovery = libp2p_discovery_new();
	if (local_node->discovery != NULL) {
		const char* local_multiaddr = NULL;
		if (local_node->repo->config->addresses != NULL &&
		    local_node->repo->config->addresses->swarm_head != NULL &&
		    local_node->repo->config->addresses->swarm_head->item != NULL) {
			local_multiaddr = (const char*)local_node->repo->config->addresses->swarm_head->item;
		}
		libp2p_discovery_set_identity(local_node->discovery, local_node->identity->peer->id, local_multiaddr);
		libp2p_discovery_config_t discovery_config = {
		        .mdns_enabled = local_node->repo->config->discovery.mdns.enabled,
		        .mdns_interval = local_node->repo->config->discovery.mdns.interval,
		        .relay_enabled = local_node->repo->config->discovery.relay.enabled,
		        .relay_hop = local_node->repo->config->discovery.relay.hop,
		        .autonat_enabled = local_node->repo->config->discovery.autonat.enabled,
		        .hole_punch_enabled = local_node->repo->config->discovery.hole_punch.enabled};
		libp2p_discovery_configure(local_node->discovery, &discovery_config);
		if (discovery_config.mdns_enabled || discovery_config.relay_enabled || discovery_config.autonat_enabled || discovery_config.hole_punch_enabled) {
			libp2p_discovery_start(local_node->discovery);
		}
	}

	if (api_running(local_node))
		local_node->mode = MODE_API_AVAILABLE;

	return 1;
}

/***
 * Free resources from the creation of an IpfsNode
 * @param node the node to free
 * @returns true(1)
 */
int ipfs_node_free(struct IpfsNode* node) {
	if (node != NULL) {
		/* stop the Kubo RPC listener and drain in-flight workers (incl.
		 * pubsub/sub streams) before freeing repo/peerstore/exchange */
		ipfs_http_rpc_stop(node);
		/* stop and join QUIC listeners so they cannot accept or pump on a
		 * freed node/peerstore/repo */
		ipfs_null_stop_quic_listeners(node);
		/* stop and join the mDNS service: mdns_peer_found() runs on the
		 * mDNS thread and dereferences node (identity key, dial cache) —
		 * freeing under it was an ASan heap-use-after-free (2027-01-02) */
		if (node->mdns_service != NULL) {
			libp2p_v2_mdns_stop(node->mdns_service);
			libp2p_v2_mdns_free(node->mdns_service);
			node->mdns_service = NULL;
		}
		/* drain detached v2 dial accept threads: they negotiate protocols
		 * against node->protocol_handlers, which we free below (ASan
		 * heap-use-after-free, 2027-01-02) */
		ipfs_v2_bridge_wait_accept_threads(5000);
		/* detach topic associations first: the assoc loop thread
		 * dereferences node->routing every 60s (UAF SEGV otherwise) */
		ipfs_topic_assoc_leave_node(node);
		if (node->api_context != NULL && node->api_context->api_thread != 0)
			api_stop(node);
		if (node->exchange != NULL) {
			node->exchange->Close(node->exchange);
		}
		if (node->providerstore != NULL)
			libp2p_providerstore_free(node->providerstore);
		if (node->peerstore != NULL)
			libp2p_peerstore_free(node->peerstore);
		if (node->repo != NULL)
			ipfs_repo_fsrepo_free(node->repo);
		if (node->protocol_handlers != NULL)
			ipfs_node_online_protocol_handlers_free(node->protocol_handlers);
		if (node->mode == MODE_ONLINE) {
			ipfs_routing_kademlia_free(node->routing);
		}
		if (node->mode == MODE_OFFLINE || node->mode == MODE_API_AVAILABLE) {
			ipfs_routing_offline_free(node->routing);
		}
		if (node->blockstore != NULL) {
			ipfs_blockstore_free(node->blockstore);
		}
		if (node->discovery != NULL) {
			libp2p_discovery_free(node->discovery);
		}
		if (node->nostr_store != NULL) {
			ipfs_nostr_store_free(node->nostr_store);
		}
		pthread_mutex_destroy(&node->nostr_store_lock);
		transport_registry_free(&node->transport_registry);
		free(node);
	}
	return 1;
}
