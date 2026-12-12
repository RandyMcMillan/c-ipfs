#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "libp2p/conn/session.h"
#include "libp2p/net/ws.h"
#include "libp2p/net/connectionstream.h"
#include "libp2p/net/multistream.h"
#include "libp2p/net/p2pnet.h"
#include "libp2p/net/protocol.h"
#include "libp2p/nodeio/nodeio.h"
#include "libp2p/os/utils.h"
#include "libp2p/record/message.h"
#include "libp2p/routing/dht_protocol.h"
#include "libp2p/secio/secio.h"
#include "libp2p/utils/logger.h"
#include "libp2p/swarm/swarm.h"
#include "ipfs/core/daemon.h"
#include "ipfs/core/ipfs_node.h"
#include "ipfs/core/v2_listen.h"
#include "ipfs/exchange/bitswap/network.h"

#ifdef HAS_LSQUIC
#include "libp2p/net/quic.h"
#include "libp2p/conn/noise.h"
#include "ipfs/transport/noise_v2_bridge.h"
#endif
#include "ipfs/journal/journal.h"
#include "ipfs/merkledag/merkledag.h"
#include "ipfs/merkledag/node.h"
#include "ipfs/routing/routing.h"
#include "ipfs/util/thread_pool.h"
#include "libp2p/swarm/swarm.h"

#define BUF_SIZE 4096

// this should be set to 5 for normal operation, perhaps higher for debugging purposes
#define DEFAULT_NETWORK_TIMEOUT 5

static int null_shutting_down = 0;

/***
 * Listens on a particular stream, and marshals the request
 * @param stream the stream to listen to
 * @param protocol_handlers a vector of protocol handlers
 * @returns <0 on error, 0 if we shouldn't handle this anymore, or 1 on success
 */
int ipfs_null_listen_and_handle(struct Stream* stream, struct Libp2pVector* protocol_handlers) {
	struct StreamMessage* results = NULL;
	int retVal = 0;
	// Read from the network
	if (!stream->read(stream->stream_context, &results, DEFAULT_NETWORK_TIMEOUT)) {
		libp2p_logger_error("null", "Unable to read from network. Exiting.\n");
		return retVal;
	}
	if (results != NULL) {
		libp2p_logger_debug("null", "Attempting to marshal %d bytes from network.\n", results->data_size);
		retVal = libp2p_protocol_marshal(results, stream, protocol_handlers);
		libp2p_logger_debug("null", "The return value from the attempt to marshal %d bytes was %d.\n", results->data_size, retVal);
		libp2p_stream_message_free(results);
	} else {
		libp2p_logger_debug("null", "Attempted read, but results were null. This is normal.\n");
	}
	return retVal;
}

/**
 * We've received a new connection. Find out what they want.
 *
 * @param ptr a pointer to a null_connection_params struct
 */
void ipfs_null_connection(void* ptr) {
	struct null_connection_params* connection_param = (struct null_connection_params*)ptr;
	int retVal = 0;

	struct SessionContext* session = libp2p_session_context_new();
	if (session == NULL) {
		libp2p_logger_error("null", "Unable to allocate SessionContext. Out of memory?\n");
		return;
	}

	session->datastore = connection_param->local_node->repo->config->datastore;
	session->filestore = connection_param->local_node->repo->config->filestore;
	session->host = connection_param->ip;
	session->port = connection_param->port;
	session->insecure_stream = libp2p_net_connection_new(connection_param->file_descriptor, connection_param->ip, connection_param->port, session);
	session->default_stream = session->insecure_stream;

	libp2p_logger_info("null", "Connection %d, count %d\n", connection_param->file_descriptor, *(connection_param->count));

	// try to read from the network
	// handle the call
	for (;;) {
		// Read from the network
		retVal = ipfs_null_listen_and_handle(session->default_stream, connection_param->local_node->protocol_handlers);
		if (retVal < 0) {
			// exit the loop on error
			libp2p_logger_debug("null", "Exiting loop due to retVal being %d.\n", retVal);
			break;
		}
	} // end of loop

	(*(connection_param->count))--; // update counter.
	if (connection_param->ip != NULL)
		free(connection_param->ip);
	free(connection_param);
	return;
}

int ipfs_null_do_maintenance(struct IpfsNode* local_node, struct Libp2pPeer* peer) {
	if (peer == NULL) {
		return 0;
	}
	if (peer->is_local) {
		return 1;
	}
	// Is this peer one of our backup partners?
	struct ReplicationPeer* replication_peer = repo_config_get_replication_peer(local_node->repo->config->replication, peer);
	long long announce_secs = local_node->repo->config->replication->announce_minutes * 60;
	// If so, has there been enough time since the last attempt a backup?
	if (replication_peer != NULL) {
		announce_secs -= os_utils_gmtime() - replication_peer->lastConnect;
		libp2p_logger_debug("null", "Checking to see if we should send backup notification to peer %s. Time since last backup: %lld.\n", libp2p_peer_id_to_string(replication_peer->peer), announce_secs);
	}
	// should we attempt to connect if we're not already?
	if (replication_peer != NULL && local_node->repo->config->replication->announce && announce_secs < 0) {
		// try to connect if we aren't already
		if (peer->connection_type != CONNECTION_TYPE_CONNECTED) {
			if (!libp2p_peer_connect(local_node->dialer, peer, local_node->peerstore, local_node->repo->config->datastore, 2)) {
				return 0;
			}
		}
		// attempt a backup, don't forget to reset timer
		libp2p_logger_debug("null", "Attempting a sync of node %s.\n", libp2p_peer_id_to_string(peer));
		ipfs_journal_sync(local_node, replication_peer);
		libp2p_logger_debug("null", "Sync message sent. Maintenance complete for node %s.\n", libp2p_peer_id_to_string(peer));
	} else {
		unsigned long long last_comm = libp2p_peer_last_comm(peer);
		/* last_comm==0 means no LEGACY session context — v2-connected peers
		 * never have one, so the legacy ping below would instantly (and
		 * wrongly) unmark them. Only legacy-measurable peers get this
		 * liveness check; v2 liveness needs a v2-native check (#42). */
		if (last_comm != 0 && os_utils_gmtime() - last_comm > 180) {
			// try a ping, but only if we're connected
			libp2p_logger_debug("null", "Attempting ping of %s.\n", libp2p_peer_id_to_string(peer));
			if (peer->connection_type == CONNECTION_TYPE_CONNECTED && !local_node->routing->Ping(local_node->routing, peer)) {
				libp2p_logger_debug("null", "Attempted ping of %s failed.\n", peer->id);
				peer->connection_type = CONNECTION_TYPE_NOT_CONNECTED;
			}
		}
	}
	return 1;
}


#ifdef HAS_LSQUIC
#define NULL_MAX_QUIC_LISTENERS 8

struct quic_listen_entry {
	struct IpfsNode* node;
	struct Libp2pQuicListener* listener;
	pthread_t tid;
	int stop_requested;
	int active;
	int join_claimed;
};

static struct quic_listen_entry quic_entries[NULL_MAX_QUIC_LISTENERS];
static pthread_mutex_t quic_entries_lock = PTHREAD_MUTEX_INITIALIZER;

struct quic_listen_thread_arg {
	char* ip;
	uint16_t port;
	struct IpfsNode* local_node;
	struct quic_listen_entry* entry;
};

static void* ipfs_null_listen_quic(void* arg) {
	struct quic_listen_thread_arg* qa = (struct quic_listen_thread_arg*)arg;
	if (!qa || !qa->local_node) {
		free(qa);
		return NULL;
	}

	libp2p_logger_info("null", "Starting QUIC listener on %s:%u\n", qa->ip, qa->port);

	const noise_identity_callbacks_t* tls_cbs = ipfs_tls_rsa_callbacks();

	struct Libp2pQuicListener* listener = libp2p_net_quic_listener_new(
	        qa->ip, qa->port, &qa->local_node->identity->private_key, tls_cbs);

	pthread_mutex_lock(&quic_entries_lock);
	if (!listener) {
		libp2p_logger_error("null", "Failed to create QUIC listener on %s:%u\n", qa->ip, qa->port);
		qa->entry->active = 0;
		qa->entry->node = NULL;
		pthread_mutex_unlock(&quic_entries_lock);
		free(qa->ip);
		free(qa);
		return NULL;
	}
	if (qa->entry->stop_requested) {
		pthread_mutex_unlock(&quic_entries_lock);
		libp2p_net_quic_listener_free(listener);
		pthread_mutex_lock(&quic_entries_lock);
		qa->entry->active = 0;
		qa->entry->node = NULL;
		pthread_mutex_unlock(&quic_entries_lock);
		free(qa->ip);
		free(qa);
		return NULL;
	}
	qa->entry->listener = listener;
	pthread_mutex_unlock(&quic_entries_lock);

	ipfs_v2_quic_listen_handler(listener, qa->local_node);

	libp2p_net_quic_listener_free(listener);
	pthread_mutex_lock(&quic_entries_lock);
	qa->entry->active = 0;
	qa->entry->listener = NULL;
	qa->entry->node = NULL;
	pthread_mutex_unlock(&quic_entries_lock);
	free(qa->ip);
	free(qa);
	return NULL;
}

static int ipfs_null_listen_quic_start(const char* multiaddr, struct IpfsNode* local_node) {
	if (!multiaddr || !local_node)
		return 0;

	char ip[INET6_ADDRSTRLEN];
	unsigned int port = 0;
	int parsed = sscanf(multiaddr, "/ip4/%15[^/]/udp/%u/quic-v1", ip, &port);
	if (parsed != 2)
		parsed = sscanf(multiaddr, "/ip6/%45[^/]/udp/%u/quic-v1", ip, &port);
	if (parsed != 2 || port == 0 || port > 65535)
		return 0;

	struct quic_listen_thread_arg* qa = (struct quic_listen_thread_arg*)malloc(sizeof(*qa));
	if (!qa)
		return 0;
	qa->ip = strdup(ip);
	qa->port = (uint16_t)port;
	qa->local_node = local_node;
	qa->entry = NULL;
	if (!qa->ip) {
		free(qa);
		return 0;
	}

	pthread_mutex_lock(&quic_entries_lock);
	struct quic_listen_entry* entry = NULL;
	for (int i = 0; i < NULL_MAX_QUIC_LISTENERS; i++) {
		if (!quic_entries[i].active) {
			entry = &quic_entries[i];
			break;
		}
	}
	if (!entry) {
		pthread_mutex_unlock(&quic_entries_lock);
		free(qa->ip);
		free(qa);
		return 0;
	}
	entry->node = local_node;
	entry->listener = NULL;
	entry->stop_requested = 0;
	entry->active = 1;
	entry->join_claimed = 0;
	qa->entry = entry;
	if (pthread_create(&entry->tid, NULL, ipfs_null_listen_quic, qa) != 0) {
		entry->active = 0;
		entry->node = NULL;
		pthread_mutex_unlock(&quic_entries_lock);
		free(qa->ip);
		free(qa);
		return 0;
	}
	pthread_mutex_unlock(&quic_entries_lock);
	return 1;
}
#endif

void ipfs_null_stop_quic_listeners(struct IpfsNode* node) {
#ifdef HAS_LSQUIC
	pthread_t tids[NULL_MAX_QUIC_LISTENERS];
	int n = 0;
	pthread_mutex_lock(&quic_entries_lock);
	for (int i = 0; i < NULL_MAX_QUIC_LISTENERS; i++) {
		struct quic_listen_entry* e = &quic_entries[i];
		if (!e->active || e->join_claimed || (node != NULL && e->node != node))
			continue;
		e->stop_requested = 1;
		e->join_claimed = 1;
		if (e->listener)
			libp2p_net_quic_listener_stop(e->listener);
		tids[n++] = e->tid;
	}
	pthread_mutex_unlock(&quic_entries_lock);
	for (int i = 0; i < n; i++)
		pthread_join(tids[i], NULL);
#else
	(void)node;
#endif
}

/***
 * Called by the daemon to listen for connections
 * @param ptr a pointer to an IpfsNodeListenParams struct
 * @returns nothing useful.
 */
/* WebSocket swarm listener: for each /ws swarm address in the config, run an
 * lws listener whose accepted connections (Libp2pV2Stream, same shape as an
 * accepted TCP fd) feed the standard v2 inbound pipeline. This is what lets
 * browser nodes (which can only speak WebSocket) reach c-ipfs. The v2 API is
 * a graceful no-op when libwebsockets is not compiled in. */
struct ws_listen_thread_arg {
	char addr[256];
	struct IpfsNode* node;
};

static void* ipfs_null_listen_ws_thread(void* argp) {
	struct ws_listen_thread_arg* a = (struct ws_listen_thread_arg*)argp;
	char ip[64];
	unsigned int port = 0;
	if (sscanf(a->addr, "/ip4/%63[^/]/tcp/%u/ws", ip, &port) != 2) {
		libp2p_logger_error("null", "bad /ws swarm addr: %s\n", a->addr);
		free(a);
		return NULL;
	}
	struct IpfsNode* node = a->node;
	struct WsListener* l = libp2p_net_ws_listener_new(ip, (uint16_t)port);
	if (l == NULL) {
		libp2p_logger_error("null", "WS listener failed on %s:%u\n", ip, port);
		free(a);
		return NULL;
	}
	free(a);
	libp2p_logger_info("null", "WebSocket swarm listener ready on port %u\n", port);
	for (;;) {
		struct Libp2pV2Stream* s = libp2p_net_ws_listener_accept(l);
		if (s == NULL)
			break;
		ipfs_v2_handle_inbound_stream(s, node, NULL, 0);
	}
	libp2p_net_ws_listener_free(l);
	return NULL;
}

static int ipfs_null_listen_ws_start(const char* addr, struct IpfsNode* node) {
	struct ws_listen_thread_arg* a = (struct ws_listen_thread_arg*)calloc(1, sizeof(*a));
	if (a == NULL)
		return 0;
	snprintf(a->addr, sizeof(a->addr), "%s", addr);
	a->node = node;
	pthread_t tid;
	if (pthread_create(&tid, NULL, ipfs_null_listen_ws_thread, a) != 0) {
		free(a);
		return 0;
	}
	pthread_detach(tid);
	return 1;
}

void* ipfs_null_listen(void* ptr) {
	null_shutting_down = 0;
	int socketfd, s, count = 0;
	//threadpool thpool = thpool_init(25);
	struct IpfsNodeListenParams* listen_param;

	listen_param = (struct IpfsNodeListenParams*)ptr;

	if ((socketfd = socket_listen(socket_tcp4(), &(listen_param->ipv4), &(listen_param->port))) <= 0) {
		libp2p_logger_error("null", "Failed to init null router. Address: %d, Port: %d\n", listen_param->ipv4, listen_param->port);
		return (void*)2;
	}

	libp2p_logger_info("null", "Ipfs listening on %d\n", listen_param->port);
	if (listen_param->local_node != NULL)
		listen_param->local_node->bound_swarm_port = listen_param->port;

#ifdef HAS_LSQUIC
	/* Start a QUIC listener thread for each /quic-v1 swarm address in config. */
	if (listen_param->local_node->repo && listen_param->local_node->repo->config &&
	    listen_param->local_node->repo->config->addresses &&
	    listen_param->local_node->repo->config->addresses->swarm_head) {
		struct Libp2pLinkedList* cur = listen_param->local_node->repo->config->addresses->swarm_head;
		while (cur) {
			if (cur->item && strstr((char*)cur->item, "/quic-v1") != NULL) {
				if (ipfs_null_listen_quic_start((char*)cur->item, listen_param->local_node)) {
					libp2p_logger_info("null", "Started QUIC listener for %s\n", (char*)cur->item);
				} else {
					libp2p_logger_error("null", "Failed to start QUIC listener for %s\n", (char*)cur->item);
				}
			}
			cur = cur->next;
		}
	}
#endif

	/* Start a WebSocket listener thread for each /ws swarm address in config
     * (browser peers can only dial /ws). */
	if (listen_param->local_node->repo && listen_param->local_node->repo->config &&
	    listen_param->local_node->repo->config->addresses &&
	    listen_param->local_node->repo->config->addresses->swarm_head) {
		struct Libp2pLinkedList* cur = listen_param->local_node->repo->config->addresses->swarm_head;
		while (cur) {
			const char* item = cur->item ? (char*)cur->item : NULL;
			if (item && strstr(item, "/ws") != NULL && strstr(item, "/wss") == NULL) {
				if (ipfs_null_listen_ws_start(item, listen_param->local_node)) {
					libp2p_logger_info("null", "Started WebSocket listener for %s\n", item);
				} else {
					libp2p_logger_error("null", "Failed to start WebSocket listener for %s\n", item);
				}
			}
			cur = cur->next;
		}
	}

	// when we have nothing to do, check on the connections to see if we're still connected
	struct Libp2pLinkedList* current_peer_entry = NULL;
	if (listen_param->local_node->peerstore->head_entry != NULL)
		current_peer_entry = listen_param->local_node->peerstore->head_entry;

	// the main loop, listening for new connections
	for (;;) {
		//libp2p_logger_debug("null", "%s Attempting socket read with fd %d.\n", listen_param->local_node->identity->peer->id, socketfd);
		int numDescriptors = socket_read_select4(socketfd, 2);
		if (null_shutting_down) {
			libp2p_logger_debug("null", "%s null_listen shutting down.\n", listen_param->local_node->identity->peer->id);
			break;
		}
		if (numDescriptors > 0) {
			uint32_t remote_ip = 0;
			uint16_t remote_port = 0;
			s = socket_accept4(socketfd, &remote_ip, &remote_port);
			if (count >= CONNECTIONS) { // limit reached.
				close(s);
				continue;
			}

			// Handle connection with v2 stack (Noise + Yamux + Identify)
			ipfs_v2_listen_handler(s, listen_param->local_node);

			/*
			count++;
			connection_param = malloc (sizeof (struct null_connection_params));
			if (connection_param) {
				connection_param->file_descriptor = s;
				connection_param->count = &count;
				connection_param->local_node = listen_param->local_node;
				connection_param->port = listen_param->port;
				connection_param->ip = malloc(INET_ADDRSTRLEN);
				if (connection_param->ip == NULL) {
					// we are out of memory
					free(connection_param);
					continue;
				}
				if (inet_ntop(AF_INET, &(listen_param->ipv4), connection_param->ip, INET_ADDRSTRLEN) == NULL) {
					free(connection_param->ip);
					connection_param->ip = NULL;
					connection_param->port = 0;
				}
				// Create pthread for ipfs_null_connection.
				thpool_add_work(thpool, ipfs_null_connection, connection_param);
			}
			*/
		} else {
			// timeout... do maintenance
			//struct PeerEntry* entry = current_peer_entry->item;
			// JMJ Debugging
			//ipfs_null_do_maintenance(listen_param->local_node, entry->peer);
			if (current_peer_entry != NULL)
				current_peer_entry = current_peer_entry->next;
			if (current_peer_entry == NULL)
				current_peer_entry = listen_param->local_node->peerstore->head_entry;
		}
	}

	//thpool_destroy(thpool);

	close(socketfd);

	return (void*)2;
}

int ipfs_null_shutdown() {
	null_shutting_down = 1;
	ipfs_null_stop_quic_listeners(NULL);
	return 1;
}
