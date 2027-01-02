#include "libp2p/utils/debug.h"
#include <stdlib.h>
#include "libp2p/conn/session.h"
#include "libp2p/utils/vector.h"
#include "libp2p/utils/logger.h"
#include "ipfs/exchange/bitswap/wantlist_queue.h"
#include "ipfs/exchange/bitswap/peer_request_queue.h"

/**
 * Implementation of the WantlistQueue
 */

/**
 * remove this session from the lists of sessions that are looking for this WantListQueueEntry
 * @param entry the entry
 * @param session who was looking for it
 * @returns true(1) on success, false(0) otherwise
 */
int ipfs_bitswap_wantlist_queue_entry_decrement(struct WantListQueueEntry* entry, const struct WantListSession* session) {
	for (size_t i = 0; i < entry->sessionsRequesting->total; i++) {
		const struct WantListSession* current = (const struct WantListSession*)libp2p_utils_vector_get(entry->sessionsRequesting, i);
		if (ipfs_bitswap_wantlist_session_compare(session, current) == 0) {
			libp2p_utils_vector_delete(entry->sessionsRequesting, i);
			return 1;
		}
	}
	return 0;
}


/***
 * Initialize a new Wantlist (there should only be 1 per instance)
 * @returns a new WantList
 */
struct WantListQueue* ipfs_bitswap_wantlist_queue_new() {
	struct WantListQueue* wantlist = (struct WantListQueue*)malloc(sizeof(struct WantListQueue));
	if (wantlist != NULL) {
		pthread_mutex_init(&wantlist->wantlist_mutex, NULL);
		wantlist->head = NULL;
		wantlist->size = 0;
	}
	return wantlist;
}

void ipfs_bitswap_wantlist_queue_lock(struct WantListQueue* wantlist) {
	if (wantlist != NULL)
		pthread_mutex_lock(&wantlist->wantlist_mutex);
}

void ipfs_bitswap_wantlist_queue_unlock(struct WantListQueue* wantlist) {
	if (wantlist != NULL)
		pthread_mutex_unlock(&wantlist->wantlist_mutex);
}

/***
 * Deallocate resources of a WantList
 * @param wantlist the WantList
 * @returns true(1)
 */
int ipfs_bitswap_wantlist_queue_free(struct WantListQueue* wantlist) {
	if (wantlist != NULL) {
		struct WantListQueueEntry* curr = wantlist->head;
		while (curr != NULL) {
			struct WantListQueueEntry* next = curr->next;
			ipfs_bitswap_wantlist_queue_entry_free(curr);
			curr = next;
		}
		wantlist->head = NULL;
		wantlist->size = 0;
		free(wantlist);
	}
	return 1;
}

/***
 * Add a Cid to the WantList
 * @param wantlist the WantList to add to
 * @param cid the Cid to add
 * @returns the correct WantListEntry or NULL if error
 */
struct WantListQueueEntry* ipfs_bitswap_wantlist_queue_add(struct WantListQueue* wantlist, const struct Cid* cid, const struct WantListSession* session) {
	struct WantListQueueEntry* entry = NULL;
	if (wantlist != NULL) {
		pthread_mutex_lock(&wantlist->wantlist_mutex);
		entry = ipfs_bitswap_wantlist_queue_find(wantlist, cid);
		if (entry == NULL) {
			// create a new one
			entry = ipfs_bitswap_wantlist_queue_entry_new();
			if (entry == NULL) {
				pthread_mutex_unlock(&wantlist->wantlist_mutex);
				return NULL;
			}
			entry->cid = ipfs_cid_copy(cid);
			if (entry->cid == NULL) {
				ipfs_bitswap_wantlist_queue_entry_free(entry);
				pthread_mutex_unlock(&wantlist->wantlist_mutex);
				return NULL;
			}
			entry->priority = 1;
			entry->next = wantlist->head;
			wantlist->head = entry;
			wantlist->size++;
		}
		libp2p_utils_vector_add(entry->sessionsRequesting, session);
		pthread_mutex_unlock(&wantlist->wantlist_mutex);
	}
	return entry;
}

/***
 * Remove (decrement the counter) a Cid from the WantList
 * @param wantlist the WantList
 * @param cid the Cid
 * @returns true(1) on success, otherwise false(0)
 */
int ipfs_bitswap_wantlist_queue_remove(struct WantListQueue* wantlist, const struct Cid* cid, const struct WantListSession* session) {
	if (wantlist != NULL) {
		pthread_mutex_lock(&wantlist->wantlist_mutex);
		struct WantListQueueEntry* entry = ipfs_bitswap_wantlist_queue_find(wantlist, cid);
		if (entry != NULL) {
			ipfs_bitswap_wantlist_queue_entry_decrement(entry, session);
			if (entry->sessionsRequesting->total == 0) {
				if (entry->processing) {
					// The engine owns the pointer right now; let it free when done.
					entry->should_free = 1;
				} else {
					struct WantListQueueEntry** curr = &wantlist->head;
					while (*curr != NULL) {
						if (*curr == entry) {
							*curr = entry->next;
							wantlist->size--;
							break;
						}
						curr = &(*curr)->next;
					}
					/* Serialize with any get_block waiter holding
					 * block_mutex (see done_processing). */
					pthread_mutex_lock(&entry->block_mutex);
					pthread_mutex_unlock(&entry->block_mutex);
					ipfs_bitswap_wantlist_queue_entry_free(entry);
				}
			}
			pthread_mutex_unlock(&wantlist->wantlist_mutex);
			return 1;
		}
		pthread_mutex_unlock(&wantlist->wantlist_mutex);
	}
	return 0;
}

/***
 * Find a Cid in the WantList
 * @param wantlist the list
 * @param cid the Cid
 * @returns the WantListQueueEntry
 */
struct WantListQueueEntry* ipfs_bitswap_wantlist_queue_find(struct WantListQueue* wantlist, const struct Cid* cid) {
	struct WantListQueueEntry* curr = wantlist->head;
	while (curr != NULL) {
		if (curr->cid == NULL) {
			libp2p_logger_error("wantlist_queue", "Null CID found in wantlist queue entry\n");
			return NULL;
		}
		if (ipfs_cid_compare(cid, curr->cid) == 0) {
			return curr;
		}
		curr = curr->next;
	}
	return NULL;
}

/***
 * Pops the top one off the queue
 *
 * @param wantlist the list
 * @returns the WantListQueueEntry
 */
struct WantListQueueEntry* ipfs_bitswap_wantlist_queue_pop(struct WantListQueue* wantlist) {
	struct WantListQueueEntry* entry = NULL;

	if (wantlist == NULL)
		return entry;

	pthread_mutex_lock(&wantlist->wantlist_mutex);
	struct WantListQueueEntry* curr = wantlist->head;
	while (curr != NULL) {
		if (curr->block == NULL && !curr->asked_network && !curr->processing) {
			entry = curr;
			entry->processing = 1;
			// Hold a reference for the engine so the entry cannot be freed
			// while we are processing it.
			static struct WantListSession engine_session;
			static int engine_session_initialized = 0;
			if (!engine_session_initialized) {
				engine_session.type = WANTLIST_SESSION_TYPE_ENGINE;
				engine_session.context = NULL;
				engine_session_initialized = 1;
			}
			libp2p_utils_vector_add(entry->sessionsRequesting, &engine_session);
			break;
		}
		curr = curr->next;
	}
	pthread_mutex_unlock(&wantlist->wantlist_mutex);
	return entry;
}

void ipfs_bitswap_wantlist_queue_done_processing(struct WantListQueue* wantlist, struct WantListQueueEntry* entry) {
	if (wantlist == NULL || entry == NULL)
		return;

	pthread_mutex_lock(&wantlist->wantlist_mutex);
	entry->processing = 0;
	if (entry->sessionsRequesting != NULL) {
		struct WantListSession engine_session;
		engine_session.type = WANTLIST_SESSION_TYPE_ENGINE;
		engine_session.context = NULL;
		ipfs_bitswap_wantlist_queue_entry_decrement(entry, &engine_session);
	}
	if (entry->sessionsRequesting == NULL || entry->sessionsRequesting->total == 0) {
		struct WantListQueueEntry** curr = &wantlist->head;
		while (*curr != NULL) {
			if (*curr == entry) {
				*curr = entry->next;
				wantlist->size--;
				break;
			}
			curr = &(*curr)->next;
		}
		/* A get_block waiter holds block_mutex across its final read of
		 * entry->block and its cond waits; serialize the free with those
		 * (lock order wantlist -> block, same as ipfs_bitswap_has_block).
		 * Without this the free destroyed block_mutex/block_cond under a
		 * waiting thread (ASan heap-use-after-free, 2027-01-02). */
		pthread_mutex_lock(&entry->block_mutex);
		pthread_mutex_unlock(&entry->block_mutex);
		ipfs_bitswap_wantlist_queue_entry_free(entry);
	}
	pthread_mutex_unlock(&wantlist->wantlist_mutex);
}

/***
 * Initialize a WantListQueueEntry
 * @returns a new WantListQueueEntry
 */
struct WantListQueueEntry* ipfs_bitswap_wantlist_queue_entry_new() {
	struct WantListQueueEntry* entry = (struct WantListQueueEntry*)malloc(sizeof(struct WantListQueueEntry));
	if (entry != NULL) {
		entry->sessionsRequesting = libp2p_utils_vector_new(1);
		if (entry->sessionsRequesting == NULL) {
			free(entry);
			return NULL;
		}
		entry->block = NULL;
		entry->cid = NULL;
		entry->priority = 0;
		entry->attempts = 0;
		entry->asked_network = 0;
		entry->processing = 0;
		entry->should_free = 0;
		entry->terminal = 0;
		entry->next = NULL;
		entry->future = NULL;
		pthread_mutex_init(&entry->block_mutex, NULL);
		pthread_cond_init(&entry->block_cond, NULL);
	}
	return entry;
}

/***
 * Free a WantListQueueENtry struct
 * @param entry the struct
 * @returns true(1)
 */
int ipfs_bitswap_wantlist_queue_entry_free(struct WantListQueueEntry* entry) {
	if (entry != NULL) {
		if (entry->block != NULL) {
			ipfs_block_free(entry->block);
			entry->block = NULL;
		}
		if (entry->cid != NULL) {
			ipfs_cid_free(entry->cid);
			entry->cid = NULL;
		}
		if (entry->sessionsRequesting != NULL) {
			libp2p_utils_vector_free(entry->sessionsRequesting);
			entry->sessionsRequesting = NULL;
		}
		if (entry->future != NULL) {
			bitswap_future_free(entry->future);
			entry->future = NULL;
		}
		pthread_mutex_destroy(&entry->block_mutex);
		pthread_cond_destroy(&entry->block_cond);
		entry->next = NULL;
		free(entry);
	}
	return 1;
}

int ipfs_bitswap_wantlist_session_compare(const struct WantListSession* a, const struct WantListSession* b) {
	if (a == NULL && b == NULL)
		return 0;
	if (a == NULL && b != NULL)
		return -1;
	if (a != NULL && b == NULL)
		return 1;
	if (a->type != b->type)
		return b->type - a->type;
	if (a->type == WANTLIST_SESSION_TYPE_LOCAL) {
		// it's local, there should be only 1
		return 0;
	}
	if (a->type == WANTLIST_SESSION_TYPE_ENGINE) {
		// all engine references are equivalent
		return 0;
	}
	struct Libp2pPeer* contextA = (struct Libp2pPeer*)a->context;
	struct Libp2pPeer* contextB = (struct Libp2pPeer*)b->context;
	return libp2p_peer_compare(contextA, contextB);
}

/**
 * Create a new WantListSession
 * @returns the newly allocated WantListSession
 */
struct WantListSession* ipfs_bitswap_wantlist_session_new() {
	struct WantListSession* ret = (struct WantListSession*)malloc(sizeof(struct WantListSession));
	if (ret != NULL) {
		ret->context = NULL;
		ret->type = WANTLIST_SESSION_TYPE_LOCAL;
	}
	return ret;
}


/**
 * determine if any of the sessions are referring to the local node
 * @param sessions a vector of WantlistSession
 * @returns true(1) if any of the sessions are local, false otherwise
 */
int ipfs_bitswap_wantlist_local_request(struct Libp2pVector* sessions) {
	for (int i = 0; i < sessions->total; i++) {
		struct WantListSession* curr = (struct WantListSession*)libp2p_utils_vector_get(sessions, i);
		if (curr != NULL && curr->type == WANTLIST_SESSION_TYPE_LOCAL)
			return 1;
	}
	return 0;
}

/***
 * Attempt to retrieve a block from the local blockstore
 *
 * @param context the BitswapContext
 * @param cid the id to look for
 * @param block where to put the results
 * @returns true(1) if found, false(0) otherwise
 */
int ipfs_bitswap_wantlist_get_block_locally(struct BitswapContext* context, struct Cid* cid, struct Block** block) {
	return context->ipfsNode->blockstore->Get(context->ipfsNode->blockstore->blockstoreContext, cid, block);
}

/***
 * Retrieve a block. The only information we have is the cid
 *
 * This will ask the network for who has the file, using the router.
 * It will then ask the specific nodes for the file. This method
 * does not queue anything. It actually does the work. The remotes
 * will queue the file, but we'll return before they respond.
 *
 * @param context the BitswapContext
 * @param cid the id of the file
 * @returns true(1) if we found some providers to ask, false(0) otherwise
 */
/**
 * Add a CID to a specific peer's Bitswap request queue and attempt to send it.
 */
static int ipfs_bitswap_wantlist_send_cid_to_peer(struct BitswapContext* context, struct Libp2pPeer* peer, struct Cid* cid) {
	struct PeerRequest* queueEntry = ipfs_peer_request_queue_find_peer(context->peerRequestQueue, peer);
	if (queueEntry == NULL)
		return 0;
	struct CidEntry* entry = ipfs_bitswap_peer_request_cid_entry_new();
	if (entry == NULL)
		return 0;
	entry->cid = ipfs_cid_copy(cid);
	libp2p_utils_vector_add(queueEntry->cids_we_want, entry);
	return ipfs_bitswap_peer_request_process_entry(context, queueEntry);
}

int ipfs_bitswap_wantlist_get_block_remote(struct BitswapContext* context, struct Cid* cid) {
	int sent = 0;

	// First, broadcast to all already-connected peers. In the common case where
	// the caller knows a peer (e.g. after swarm connect) this avoids a costly
	// DHT lookup and matches Bitswap 1.2.0's "send wants to all connected peers"
	// behavior.
	struct Libp2pLinkedList* current_entry = context->ipfsNode->peerstore->head_entry;
	while (current_entry != NULL) {
		struct PeerEntry* peerEntry = (struct PeerEntry*)current_entry->item;
		/* Peers that dropped their connection are retried when they still have
		 * an address; ipfs_bitswap_network_send_message reconnects on demand. */
		if (peerEntry != NULL && peerEntry->peer != NULL && !peerEntry->peer->is_local && (peerEntry->peer->connection_type == CONNECTION_TYPE_CONNECTED || (peerEntry->peer->addr_head != NULL && peerEntry->peer->addr_head->item != NULL))) {
			int ok = ipfs_bitswap_wantlist_send_cid_to_peer(context, peerEntry->peer, cid);
			DBG_SCOPE("bitswap_wantlist", "send want to peer=%s ok=%d\n", libp2p_peer_id_to_string(peerEntry->peer), ok);
			if (ok)
				sent = 1;
		}
		current_entry = current_entry->next;
	}

	// Discover providers via the DHT as well: connected peers may not have
	// the block (observed: A connected only to B, C's content never found
	// because the old `if (!sent)` gate skipped discovery whenever ANY peer
	// took the want). Kubo discovers providers whenever a session lacks them.
	{
		struct Libp2pVector* providers = NULL;
		DBG_SCOPE("bitswap_wantlist", "dht discovery: routing=%p FindProviders=%p\n",
		          (void*)context->ipfsNode->routing,
		          context->ipfsNode->routing ? (void*)context->ipfsNode->routing->FindProviders : NULL);
		if (context->ipfsNode->routing != NULL && context->ipfsNode->routing->FindProviders != NULL && context->ipfsNode->routing->FindProviders(context->ipfsNode->routing, cid->hash, cid->hash_length, &providers)) {
			DBG_SCOPE("bitswap_wantlist", "dht discovery: %d providers\n", providers ? providers->total : 0);
			for (int i = 0; i < providers->total; i++) {
				struct Libp2pPeer* current = (struct Libp2pPeer*)libp2p_utils_vector_get(providers, i);
				if (current != NULL) {
					if (ipfs_bitswap_wantlist_send_cid_to_peer(context, current, cid))
						sent = 1;
				}
			}
			libp2p_utils_vector_free(providers);
		}
	}

	return sent;
}

/**
 * Called by the Bitswap engine, this processes an item on the WantListQueue. This is called when
 * we want a file locally from a remote source. Send a message immediately, adding in stuff that
 * perhaps the remote source wanted.
 *
 * @param context the context
 * @param entry the WantListQueueEntry
 * @returns true(1) on success, false(0) if not.
 */
int ipfs_bitswap_wantlist_process_entry(struct BitswapContext* context, struct WantListQueueEntry* entry) {
	int local_request = ipfs_bitswap_wantlist_local_request(entry->sessionsRequesting);
	int have_local = ipfs_bitswap_wantlist_get_block_locally(context, entry->cid, &entry->block);
	DBG_SCOPE("bitswap_wantlist", "process_entry local_request=%d have_local=%d attempts=%d\n", local_request, have_local, entry->attempts);
	// should we go get it?
	if (!local_request && !have_local) {
		return 0;
	}
	if (local_request && !have_local) {
		if (!ipfs_bitswap_wantlist_get_block_remote(context, entry->cid)) {
			// if we were unsuccessful in retrieving it, put it back in the queue?
			// I don't think so. But I'm keeping this counter here until we have
			// a final decision. Maybe lower the priority?
			entry->attempts++;
			return 0;
		} else {
			entry->asked_network = 1;
		}
	}
	if (entry->block != NULL) {
		// okay we have the block.
		// fulfill the requests
		for (size_t i = 0; i < entry->sessionsRequesting->total; i++) {
			struct WantListSession* session = (struct WantListSession*)libp2p_utils_vector_get(entry->sessionsRequesting, i);
			if (session->type == WANTLIST_SESSION_TYPE_LOCAL) {
				// Resolve async future if one was attached to this entry
				if (entry->future != NULL) {
					bitswap_future_resolve(entry->future, entry->block);
				}
			} else {
				struct Libp2pPeer* peer = (struct Libp2pPeer*)session->context;
				ipfs_bitswap_peer_request_queue_fill(context->peerRequestQueue, peer, entry->block);
			}
		}
	}
	return 0;
}
