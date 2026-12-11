/***
 * A queue for requests from remote peers
 * NOTE: This should handle multiple threads
 */

#include <stdlib.h>
#include "libp2p/conn/session.h"
#include "libp2p/utils/logger.h"
#include "libp2p/utils/debug.h"
struct YamuxSession;
struct IpfsNode; /* file-scope: keeps the extern's parameter tag global (gcc-14 errors otherwise) */
extern struct YamuxSession* ipfs_v2_listen_session_find(struct IpfsNode* node, const char* peer_id);
#include "ipfs/cid/cid.h"
#include "ipfs/exchange/bitswap/peer_request_queue.h"
#include "ipfs/exchange/bitswap/message.h"
#include "ipfs/exchange/bitswap/network.h"

/***
 * Allocate memory for CidEntry
 * @returns new CidEntry struct
 */
struct CidEntry* ipfs_bitswap_peer_request_cid_entry_new() {
	struct CidEntry* entry = (struct CidEntry*)calloc(1, sizeof(struct CidEntry));
	if (entry != NULL) {
		entry->want_type = WANT_TYPE_BLOCK;
	}
	return entry;
}
/**
 * Allocate resources for a new PeerRequest
 * @returns a new PeerRequest struct or NULL if there was a problem
 */
struct PeerRequest* ipfs_bitswap_peer_request_new() {
	struct PeerRequest* request = (struct PeerRequest*)calloc(1, sizeof(struct PeerRequest));
	if (request == NULL)
		return NULL;
	pthread_mutex_init(&request->request_mutex, NULL);
	request->cids_they_want = libp2p_utils_vector_new(1);
	request->cids_we_want = libp2p_utils_vector_new(1);
	request->blocks_we_want_to_send = libp2p_utils_vector_new(1);
	request->presences_we_want_to_send = libp2p_utils_vector_new(1);
	if (request->cids_they_want == NULL || request->cids_we_want == NULL ||
	    request->blocks_we_want_to_send == NULL || request->presences_we_want_to_send == NULL) {
		if (request->cids_they_want != NULL)
			libp2p_utils_vector_free(request->cids_they_want);
		if (request->cids_we_want != NULL)
			libp2p_utils_vector_free(request->cids_we_want);
		if (request->blocks_we_want_to_send != NULL)
			libp2p_utils_vector_free(request->blocks_we_want_to_send);
		if (request->presences_we_want_to_send != NULL)
			libp2p_utils_vector_free(request->presences_we_want_to_send);
		pthread_mutex_destroy(&request->request_mutex);
		free(request);
		return NULL;
	}
	return request;
}

int ipfs_bitswap_cid_entry_free(struct CidEntry* entry) {
	if (entry != NULL) {
		if (entry->cid != NULL) {
			ipfs_cid_free(entry->cid);
			entry->cid = NULL;
		}
		free(entry);
	}
	return 1;
}

/**
 * Free resources from a PeerRequest
 * @param request the request to free
 * @returns true(1)
 */
int ipfs_bitswap_peer_request_free(struct PeerRequest* request) {
	if (request != NULL) {
		if (request->cids_we_want != NULL) {
			for (int i = 0; i < request->cids_we_want->total; i++) {
				struct CidEntry* entry = (struct CidEntry*)libp2p_utils_vector_get(request->cids_we_want, i);
				ipfs_bitswap_cid_entry_free(entry);
			}
			libp2p_utils_vector_free(request->cids_we_want);
			request->cids_we_want = NULL;
		}
		if (request->cids_they_want != NULL) {
			for (int i = 0; i < request->cids_they_want->total; i++) {
				struct CidEntry* entry = (struct CidEntry*)libp2p_utils_vector_get(request->cids_they_want, i);
				ipfs_bitswap_cid_entry_free(entry);
			}
			libp2p_utils_vector_free(request->cids_they_want);
			request->cids_they_want = NULL;
		}
		if (request->blocks_we_want_to_send != NULL) {
			for (int i = 0; i < request->blocks_we_want_to_send->total; i++) {
				struct Block* block = (struct Block*)libp2p_utils_vector_get(request->blocks_we_want_to_send, i);
				ipfs_block_free(block);
			}
			libp2p_utils_vector_free(request->blocks_we_want_to_send);
			request->blocks_we_want_to_send = NULL;
		}
		if (request->presences_we_want_to_send != NULL) {
			for (int i = 0; i < request->presences_we_want_to_send->total; i++) {
				struct BitswapBlockPresence* bp = (struct BitswapBlockPresence*)libp2p_utils_vector_get(request->presences_we_want_to_send, i);
				ipfs_bitswap_block_presence_free(bp);
			}
			libp2p_utils_vector_free(request->presences_we_want_to_send);
			request->presences_we_want_to_send = NULL;
		}
		pthread_mutex_destroy(&request->request_mutex);
		free(request);
	}
	return 1;
}

/**
 * Allocate resources for a new queue
 */
struct PeerRequestQueue* ipfs_bitswap_peer_request_queue_new() {
	struct PeerRequestQueue* queue = malloc(sizeof(struct PeerRequestQueue));
	if (queue != NULL) {
		pthread_mutex_init(&queue->queue_mutex, NULL);
		queue->first = NULL;
		queue->last = NULL;
	}
	return queue;
}

/**
 * Free all resources related to the queue
 * @param queue the queue
 * @returns true(1)
 */
int ipfs_bitswap_peer_request_queue_free(struct PeerRequestQueue* queue) {
	pthread_mutex_lock(&queue->queue_mutex);
	struct PeerRequestEntry* current = queue->last;
	while (current != NULL) {
		struct PeerRequestEntry* prior = current->prior;
		ipfs_bitswap_peer_request_entry_free(current);
		current = prior;
	}
	pthread_mutex_unlock(&queue->queue_mutex);
	free(queue);
	return 1;
}

/**
 * Adds a peer request to the end of the queue
 * @param queue the queue
 * @param request the request
 * @returns true(1) on success, otherwise false
 */
int ipfs_bitswap_peer_request_queue_add(struct PeerRequestQueue* queue, struct PeerRequest* request) {
	if (request != NULL) {
		struct PeerRequestEntry* entry = ipfs_bitswap_peer_request_entry_new();
		entry->current = request;
		pthread_mutex_lock(&queue->queue_mutex);
		entry->prior = queue->last;
		queue->last = entry;
		if (queue->first == NULL) {
			queue->first = entry;
		}
		pthread_mutex_unlock(&queue->queue_mutex);
		return 1;
	}
	return 0;
}

/**
 * Removes a peer request from the queue, no mather where it is
 * @param queue the queue
 * @param request the request
 * @returns true(1) on success, otherwise false(0)
 */
int ipfs_bitswap_peer_request_queue_remove(struct PeerRequestQueue* queue, struct PeerRequest* request) {
	if (request != NULL) {
		struct PeerRequestEntry* entry = ipfs_bitswap_peer_request_queue_find_entry(queue, request->peer);
		if (entry != NULL) {
			pthread_mutex_lock(&queue->queue_mutex);
			// remove the entry's link, and hook prior and next together
			entry->prior->next = entry->next;
			entry->prior = NULL;
			entry->next = NULL;
			ipfs_bitswap_peer_request_entry_free(entry);
			pthread_mutex_unlock(&queue->queue_mutex);
			return 1;
		}
	}
	return 0;
}

/**
 * Finds a PeerRequestEntry that contains the specified Peer
 * @param queue the queue to look through
 * @param peer what we're looking for
 * @returns the PeerRequestEntry or NULL if not found
 */
struct PeerRequestEntry* ipfs_bitswap_peer_request_queue_find_entry(struct PeerRequestQueue* queue, struct Libp2pPeer* peer) {
	if (peer != NULL) {
		struct PeerRequestEntry* current = queue->first;
		while (current != NULL) {
			if (libp2p_peer_compare(current->current->peer, peer) == 0)
				return current;
			current = current->next;
		}
	}
	return NULL;
}

/***
 * Determine if any of the cids in the list are waiting to be filled
 * @param cidEntries a Vector of CidEntry objects
 * @returns true(1) if we have some waiting, false(0) otherwise
 */
int ipfs_bitswap_peer_request_cids_waiting(struct Libp2pVector* cidEntries) {
	if (cidEntries == NULL)
		return 0;
	for (int i = 0; i < cidEntries->total; i++) {
		const struct CidEntry* entry = (const struct CidEntry*)libp2p_utils_vector_get(cidEntries, i);
		if (entry != NULL && !entry->cancel)
			return 1;
	}
	return 0;
}

/***
 * Determine if there is something to process in this request
 * @param entry the entry to look at
 * @returns true(1) if there is something to do
 */
int ipfs_bitswap_peer_request_something_to_do(struct PeerRequestEntry* entry) {
	if (entry != NULL) {
		struct PeerRequest* request = entry->current;
		// do we have something in the queue?
		if (request->blocks_we_want_to_send->total > 0)
			return 1;
		if (request->presences_we_want_to_send != NULL && request->presences_we_want_to_send->total > 0)
			return 1;
		if (request->cids_we_want->total > 0)
			return 1;
		if (ipfs_bitswap_peer_request_cids_waiting(request->cids_they_want))
			return 1;
		// is there something waiting for us on the network?
		if (request->peer->connection_type == CONNECTION_TYPE_CONNECTED) {
			int retVal = request->peer->sessionContext->default_stream->peek(request->peer->sessionContext);
			if (retVal < 0) {
				libp2p_logger_debug("peer_request_queue", "Connection returned %d. Marking connection NOT CONNECTED.\n", retVal);
				libp2p_peer_handle_connection_error(request->peer);
				return 0;
			}
			if (retVal > 0) {
				libp2p_logger_debug("peer_request_queue", "We have something to read. %d bytes.\n", retVal);
			}
			return retVal;
		}
	}
	return 0;
}

/**
 * Pull a PeerRequest off the queue
 * @param queue the queue
 * @returns the PeerRequest that should be handled next, or NULL if the queue is empty
 */
struct PeerRequest* ipfs_bitswap_peer_request_queue_pop(struct PeerRequestQueue* queue) {
	struct PeerRequest* retVal = NULL;
	if (queue != NULL) {
		pthread_mutex_lock(&queue->queue_mutex);
		struct PeerRequestEntry* entry = queue->first;
		if (entry != NULL) {
			if (ipfs_bitswap_peer_request_something_to_do(entry)) {
				retVal = entry->current;
				// move to the end of the queue
				if (queue->first->next != NULL) {
					queue->first = queue->first->next;
					queue->last->next = entry;
					queue->last = entry;
				}
			}
		}
		pthread_mutex_unlock(&queue->queue_mutex);
		// disable temporarily
		// JMJ Debugging
		/*
		if (entry != NULL)
			ipfs_bitswap_peer_request_entry_free(entry);
		*/
	}
	return retVal;
}

/***
 * Allocate resources for a PeerRequestEntry struct
 * @returns the allocated struct or NULL if there was a problem
 */
struct PeerRequestEntry* ipfs_bitswap_peer_request_entry_new() {
	struct PeerRequestEntry* entry = (struct PeerRequestEntry*)malloc(sizeof(struct PeerRequestEntry));
	if (entry != NULL) {
		entry->current = NULL;
		entry->next = NULL;
		entry->prior = NULL;
	}
	return entry;
}

/**
 * Frees resources allocated
 * @param entry the PeerRequestEntry to free
 * @returns true(1)
 */
int ipfs_bitswap_peer_request_entry_free(struct PeerRequestEntry* entry) {
	entry->next = NULL;
	entry->prior = NULL;
	ipfs_bitswap_peer_request_free(entry->current);
	entry->current = NULL;
	free(entry);
	return 1;
}

/***
 * Add a block to the appropriate peer's queue
 * @param queue the queue
 * @param who the session context that identifies the peer
 * @param block the block
 * @returns true(1) on success, otherwise false(0)
 */
int ipfs_bitswap_peer_request_queue_fill(struct PeerRequestQueue* queue, struct Libp2pPeer* who, struct Block* block) {
	// find the right entry
	struct PeerRequest* entry = ipfs_peer_request_queue_find_peer(queue, who);
	if (entry != NULL) {
		// add to the block array
		libp2p_utils_vector_add(entry->blocks_we_want_to_send, block);
	}
	return 0;
}

static int queue_block_presence(struct PeerRequest* request, const struct Cid* cid, enum BitswapBlockPresenceType type) {
	if (request == NULL || cid == NULL || request->presences_we_want_to_send == NULL)
		return 0;
	struct BitswapBlockPresence* bp = ipfs_bitswap_block_presence_new();
	if (bp == NULL)
		return 0;
	bp->cid_size = ipfs_cid_to_bytes_size(cid);
	bp->cid = (unsigned char*)malloc(bp->cid_size);
	if (bp->cid == NULL) {
		ipfs_bitswap_block_presence_free(bp);
		return 0;
	}
	if (!ipfs_cid_to_bytes(cid, bp->cid, bp->cid_size, &bp->cid_size)) {
		ipfs_bitswap_block_presence_free(bp);
		return 0;
	}
	bp->type = type;
	libp2p_utils_vector_add(request->presences_we_want_to_send, bp);
	return 1;
}

/****
 * Find blocks/presences they want, and put them in the request
 */
int ipfs_bitswap_peer_request_get_blocks_they_want(const struct BitswapContext* context, struct PeerRequest* request) {
	if (context == NULL || request == NULL)
		return 0;
	for (int i = 0; i < request->cids_they_want->total; i++) {
		struct CidEntry* cidEntry = (struct CidEntry*)libp2p_utils_vector_get(request->cids_they_want, i);
		if (cidEntry != NULL && cidEntry->cid != NULL && !cidEntry->cancel) {
			struct Block* block = NULL;
			context->ipfsNode->blockstore->Get(context->ipfsNode->blockstore->blockstoreContext, cidEntry->cid, &block);
			DBG_SCOPE("bitswap_engine", "blockstore get cid_version=%d codec=%d hash_len=%zu found=%d want_type=%d send_dont_have=%d\n",
			          cidEntry->cid->version, cidEntry->cid->codec, cidEntry->cid->hash_length, block != NULL,
			          (int)cidEntry->want_type, (int)cidEntry->send_dont_have);
			if (block != NULL) {
				if (cidEntry->want_type == WANT_TYPE_HAVE) {
					/* HAVE wants are answered with a BlockPresence, never payload bytes. */
					queue_block_presence(request, cidEntry->cid, BLOCK_PRESENCE_HAVE);
					ipfs_block_free(block);
				} else {
					libp2p_utils_vector_add(request->blocks_we_want_to_send, block);
				}
				cidEntry->cancel = 1;
			} else if (cidEntry->want_type == WANT_TYPE_HAVE || cidEntry->send_dont_have) {
				/* Explicit absence (Bitswap 1.2.0): WANT_TYPE_HAVE always gets
				 * HAVE/DONT_HAVE; WANT_TYPE_BLOCK gets DONT_HAVE when sendDontHave=1. */
				queue_block_presence(request, cidEntry->cid, BLOCK_PRESENCE_DONT_HAVE);
				cidEntry->cancel = 1;
			}
		}
	}
	return 0;
}

/***
 * Determine if we have anything we want (that we haven't sent already)
 * @param cid_entries the list of CidEntries that are in our queue to be sent
 * @returns true(1) if we have something to send, false(0) otherwise
 */
int ipfs_bitswap_peer_request_we_want_cids(struct Libp2pVector* cid_entries) {
	if (cid_entries == NULL)
		return 0;
	if (cid_entries->total == 0)
		return 0;
	for (int i = 0; i < cid_entries->total; i++) {
		const struct CidEntry* entry = (const struct CidEntry*)libp2p_utils_vector_get(cid_entries, i);
		if (entry->cancel && !entry->cancel_has_been_sent)
			return 1;
		if (!entry->cancel && !entry->request_has_been_sent)
			return 1;
	}
	return 0;
}

/****
 * Handle a PeerRequest
 * @param context the BitswapContext
 * @param request the request to process
 * @returns true(1) if something was done, otherwise false(0)
 */
int ipfs_bitswap_peer_request_process_entry(const struct BitswapContext* context, struct PeerRequest* request) {
	// determine if we have enough information to continue
	if (request == NULL)
		return 0;
	if (request->peer == NULL)
		return 0;
	if (ipfs_bitswap_peer_request_cids_waiting(request->cids_they_want))
		DBG_SCOPE("bitswap_engine", "process_entry peer=%s conn=%d addr=%p sess=%p local=%d\n",
		          libp2p_peer_id_to_string(request->peer), request->peer->connection_type,
		          (void*)request->peer->addr_head, (void*)request->peer->sessionContext, request->peer->is_local);
	if (!request->peer->is_local) {
		if (request->peer->connection_type != CONNECTION_TYPE_CONNECTED)
			if (request->peer->addr_head == NULL || request->peer->addr_head->item == NULL)
				return 0;
	}
	// determine if we're connected
	int connected = request->peer->is_local || request->peer->connection_type == CONNECTION_TYPE_CONNECTED;
	int need_to_connect = ipfs_bitswap_peer_request_we_want_cids(request->cids_we_want) ||
	                      ipfs_bitswap_peer_request_cids_waiting(request->cids_they_want) ||
	                      request->blocks_we_want_to_send->total != 0 ||
	                      request->presences_we_want_to_send->total != 0;

	// determine if we need to connect
	if (need_to_connect) {
		if (!connected && request->peer->addr_head != NULL && request->peer->addr_head->item != NULL) {
			/* ipfs_bitswap_network_send_message dials on demand over the v2
			 * stack (TCP cached session, or the QUIC bridge for /quic-v1
			 * addrs), so any peer with a multiaddr is deliverable. Do NOT
			 * block on the legacy join_swarm dialer here: it can park this
			 * single delivery thread indefinitely (observed: the
			 * peer-request processor stuck in libp2p_peer_connect with
			 * timeout 0, starving ALL want delivery). */
			connected = 1;
			DBG_SCOPE("bitswap_engine", "peer %s: deferring dial to send_message (v2)\n",
			          libp2p_peer_id_to_string(request->peer));
		}
		if (!connected && request->peer->id != NULL && request->peer->id_size > 0) {
			/* No address, but the peer may have dialed US: the v2 listener
			 * keeps that session, and send_message can answer on it. */
			char pid[128];
			size_t pid_len = request->peer->id_size < sizeof(pid) - 1 ? request->peer->id_size : sizeof(pid) - 1;
			memcpy(pid, request->peer->id, pid_len);
			pid[pid_len] = 0;
			if (ipfs_v2_listen_session_find(context->ipfsNode, pid) != NULL) {
				connected = 1;
				DBG_SCOPE("bitswap_engine", "peer %s: deliverable via listener session\n", pid);
			}
		}
		if (!connected) {
			// last resort: bounded legacy connect (no multiaddr to v2-dial)
			connected = libp2p_peer_connect(context->ipfsNode->dialer, request->peer, context->ipfsNode->peerstore, context->ipfsNode->repo->config->datastore, 5);
		}
		if (connected) {
			// build a message
			struct BitswapMessage* msg = ipfs_bitswap_message_new();
			if (msg == NULL)
				return 0;
			// see if we can fulfill any of their requests. If so, fill in msg->payload
			ipfs_bitswap_peer_request_get_blocks_they_want(context, request);
			ipfs_bitswap_message_add_blocks(msg, request->blocks_we_want_to_send, request->cids_they_want);
			if (request->presences_we_want_to_send->total > 0) {
				if (msg->block_presences == NULL)
					msg->block_presences = libp2p_utils_vector_new(request->presences_we_want_to_send->total);
				if (msg->block_presences != NULL) {
					while (request->presences_we_want_to_send->total > 0) {
						void* bp = libp2p_utils_vector_get(request->presences_we_want_to_send, 0);
						libp2p_utils_vector_delete(request->presences_we_want_to_send, 0);
						libp2p_utils_vector_add(msg->block_presences, bp);
					}
				}
			}
			// add requests that we would like
			ipfs_bitswap_message_add_wantlist_items(msg, request->cids_we_want);
			// send message
			if (ipfs_bitswap_network_send_message(context, request->peer, msg)) {
				/* Served HAVE/BLOCK entries stay cancel=1 until a new want
				 * re-arms them; drop them once the answer is on the wire. */
				for (int i = request->cids_they_want->total - 1; i >= 0; i--) {
					struct CidEntry* served = (struct CidEntry*)libp2p_utils_vector_get(request->cids_they_want, i);
					if (served != NULL && served->cancel) {
						libp2p_utils_vector_delete(request->cids_they_want, i);
						ipfs_bitswap_cid_entry_free(served);
					}
				}
				ipfs_bitswap_message_free(msg);
				return 1;
			}
			ipfs_bitswap_message_free(msg);
		}
	}
	return 0;
}

/***
 * Find a PeerRequest related to a peer. If one is not found, it is created.
 *
 * @param peer_request_queue the queue to look through
 * @param peer the peer to look for
 * @returns a PeerRequestEntry or NULL on error
 */
struct PeerRequest* ipfs_peer_request_queue_find_peer(struct PeerRequestQueue* queue, struct Libp2pPeer* peer) {
	struct PeerRequestEntry* entry = queue->first;
	while (entry != NULL) {
		if (libp2p_peer_compare(entry->current->peer, peer) == 0) {
			return entry->current;
		}
		entry = entry->next;
	}

	// we didn't find one, so create one
	entry = ipfs_bitswap_peer_request_entry_new();
	entry->current = ipfs_bitswap_peer_request_new();
	entry->current->peer = peer;
	// attach it to the queue
	if (queue->first == NULL) {
		queue->first = entry;
		queue->last = entry;
	} else {
		queue->last->next = entry;
		entry->prior = queue->last;
		queue->last = entry;
	}

	return entry->current;
}
