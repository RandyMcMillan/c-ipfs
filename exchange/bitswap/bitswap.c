/**
 * Methods for the Bitswap exchange
 */
#include <stdlib.h>
#include <unistd.h> // for sleep()
#include <pthread.h>
#include <sys/time.h>
#include "libp2p/os/utils.h"
#include "libp2p/utils/debug.h"
#include "libp2p/utils/logger.h"
#include "libp2p/net/stream.h"
#include "libp2p/net/connectionstream.h"
#include "libp2p/net/multistream.h"
#include "libp2p/net/protocol.h"
#include "ipfs/core/ipfs_node.h"
#include "ipfs/datastore/ds_helper.h"
#include "ipfs/exchange/exchange.h"
#include "ipfs/cid/cid.h"
#include "ipfs/exchange/bitswap/bitswap.h"
#include "ipfs/exchange/bitswap/message.h"
#include "ipfs/exchange/bitswap/network.h"

/* ipfs_v2_dispatch_set_on_close, duck-typed: declaring the one symbol here
 * (instead of including ipfs/core/v2_dispatch.h) keeps libp2p/net/tcp.h
 * out of this TU — the exchange include paths carry the old libp2p tree
 * and v2_dispatch.h assumes the v2 ones (network.c includes them by hand).
 * Must match include/ipfs/core/v2_dispatch.h. */
struct Stream;
typedef void (*ipfs_v2_dispatch_on_close_cb)(struct Stream* stream, void* user);
int ipfs_v2_dispatch_set_on_close(struct Stream* stream, ipfs_v2_dispatch_on_close_cb cb, void* user);
#include "ipfs/exchange/bitswap/peer_request_queue.h"
#include "ipfs/exchange/bitswap/want_manager.h"

static int bitswap_version_from_line(const uint8_t* data, size_t size) {
	if (data == NULL || size != 20 || memcmp(data, "/ipfs/bitswap/1.", 16) != 0 || data[19] != '\n')
		return 0;
	if (data[16] == '0' && data[17] == '.' && data[18] == '0')
		return BITSWAP_VERSION_1_0;
	if (data[16] == '1' && data[17] == '.' && data[18] == '0')
		return BITSWAP_VERSION_1_1;
	if (data[16] == '2' && data[17] == '.' && data[18] == '0')
		return BITSWAP_VERSION_1_2;
	return 0;
}

int ipfs_bitswap_can_handle(const struct StreamMessage* msg) {
	fprintf(stderr, "[BITSWAP_CAN_HANDLE] data_size=%zu first=%02x\n", msg ? msg->data_size : 0, (msg && msg->data_size > 0) ? msg->data[0] : 0);
	if (msg == NULL || msg->data == NULL || msg->data_size == 0)
		return 0;
	return bitswap_version_from_line(msg->data, msg->data_size) != 0;
}

int ipfs_bitswap_shutdown_handler(void* context) {
	return 1;
}

/* dispatch on_close hook (fires BEFORE the stream is freed): drop every
 * arrival-registry entry that points at the closing stream. */
static void bitswap_arrival_stream_closing(struct Stream* stream, void* user) {
	struct BitswapContext* bc = (struct BitswapContext*)user;
	if (bc != NULL)
		ipfs_bitswap_network_unregister_arrival_stream(bc, stream);
}

/* Remember the stream this peer's bitswap traffic arrives on: v2 sessions
 * present an ephemeral peer id the send path cannot resolve through the
 * peerstore, so answers must ride the arrival stream (registry + close
 * hook; see bitswap.h). Only dispatch streams register — legacy streams
 * resolve by identity. Called for EVERY message (first and read-loop), so
 * the entry follows the stream the peer is actually using. */
static void bitswap_maybe_register_arrival(const struct IpfsNode* local_node,
                                           const struct SessionContext* session_context,
                                           struct Stream* stream,
                                           int version) {
	if (stream == NULL || session_context == NULL ||
	    session_context->remote_peer_id == NULL || session_context->remote_peer_id[0] == 0 ||
	    local_node == NULL || local_node->exchange == NULL)
		return;
	struct BitswapContext* bc = (struct BitswapContext*)local_node->exchange->exchangeContext;
	if (bc != NULL && ipfs_v2_dispatch_set_on_close(stream, bitswap_arrival_stream_closing, bc))
		ipfs_bitswap_network_register_arrival(bc, session_context->remote_peer_id, stream, version);
}

/***
 * Handles the message * @param incoming the incoming data buffer
 * @param incoming_size the size of the incoming data buffer
 * @param session_context the information about the incoming connection
 * @param protocol_context the protocol-dependent context
 * @returns 0 if the caller should not continue looping, <0 on error, >0 on success
 */
int ipfs_bitswap_handle_message(const struct StreamMessage* msg, struct Stream* stream, void* protocol_context) {
	fprintf(stderr, "[BITSWAP_HANDLE_MESSAGE] data_size=%zu first=%c\n", msg ? msg->data_size : 0, (msg && msg->data_size > 0) ? msg->data[0] : '?');
	struct IpfsNode* local_node = (struct IpfsNode*)protocol_context;
	struct SessionContext* session_context = libp2p_net_connection_get_session_context(stream);
	if (session_context == NULL)
		return -1;

	// Tag this multistream as belonging to Bitswap so subsequent length-prefixed
	// protobuf messages are routed here even though they don't contain a newline.
	if (stream != NULL && stream->stream_type == STREAM_TYPE_MULTISTREAM) {
		struct MultistreamContext* ms_ctx = (struct MultistreamContext*)stream->stream_context;
		if (ms_ctx != NULL && ms_ctx->negotiated_handler == NULL) {
			const struct Libp2pProtocolHandler* self = libp2p_protocol_get_handler(local_node->protocol_handlers, "/ipfs/bitswap/1.2.0\n");
			if (self != NULL)
				ms_ctx->negotiated_handler = self;
		}
	}

	// If this is the protocol id proposal, ack the negotiated version and then
	// consume the remaining Bitswap messages on this stream.
	int stream_version = BITSWAP_VERSION_1_2;
	int proposed = bitswap_version_from_line(msg->data, msg->data_size);
	if (proposed != 0) {
		stream_version = proposed;
		struct StreamMessage ack;
		ack.data = (uint8_t*)msg->data;
		ack.data_size = msg->data_size;
		stream->write(stream->stream_context, &ack);
	} else {
		bitswap_maybe_register_arrival(local_node, session_context, stream, stream_version);
		ipfs_bitswap_network_handle_message_ex(local_node, session_context, msg->data, msg->data_size, stream_version);
	}

	// Continue reading Bitswap messages until the stream closes or times out.
	struct StreamMessage* next = NULL;
	while (stream->read(stream->stream_context, &next, 5) && next != NULL) {
		proposed = bitswap_version_from_line(next->data, next->data_size);
		if (proposed != 0) {
			// protocol re-negotiation on the same stream; ack and continue
			stream_version = proposed;
			struct StreamMessage ack;
			ack.data = (uint8_t*)next->data;
			ack.data_size = next->data_size;
			stream->write(stream->stream_context, &ack);
		} else {
			bitswap_maybe_register_arrival(local_node, session_context, stream, stream_version);
			ipfs_bitswap_network_handle_message_ex(local_node, session_context, next->data, next->data_size, stream_version);
		}
		libp2p_stream_message_free(next);
		next = NULL;
	}

	return 1;
}

struct Libp2pProtocolHandler* ipfs_bitswap_build_protocol_handler(const struct IpfsNode* local_node) {
	struct Libp2pProtocolHandler* handler = (struct Libp2pProtocolHandler*)malloc(sizeof(struct Libp2pProtocolHandler));
	if (handler != NULL) {
		handler->context = (void*)local_node;
		handler->CanHandle = ipfs_bitswap_can_handle;
		handler->HandleMessage = ipfs_bitswap_handle_message;
		handler->Shutdown = ipfs_bitswap_shutdown_handler;
	}
	return handler;
}

/**
 * Create a new bitswap exchange
 * @param sessionContext the context
 * @returns an allocated Exchange structure
 */
struct Exchange* ipfs_bitswap_new(struct IpfsNode* ipfs_node) {
	struct Exchange* exchange = (struct Exchange*)malloc(sizeof(struct Exchange));
	if (exchange != NULL) {
		struct BitswapContext* bitswapContext = (struct BitswapContext*)malloc(sizeof(struct BitswapContext));
		if (bitswapContext == NULL) {
			free(exchange);
			return NULL;
		}
		bitswapContext->bitswap_engine = ipfs_bitswap_engine_new();
		if (bitswapContext->bitswap_engine == NULL) {
			free(bitswapContext);
			free(exchange);
			return NULL;
		}
		bitswapContext->localWantlist = ipfs_bitswap_wantlist_queue_new();
		bitswapContext->peerRequestQueue = ipfs_bitswap_peer_request_queue_new();
		bitswapContext->ipfsNode = ipfs_node;
		/* arrival registry (cross-node answer fallback) — see bitswap.h */
		memset(bitswapContext->arrivals, 0, sizeof(bitswapContext->arrivals));
		pthread_mutex_init(&bitswapContext->arrivals_mutex, NULL);

		exchange->exchangeContext = (void*)bitswapContext;
		exchange->IsOnline = ipfs_bitswap_is_online;
		exchange->Close = ipfs_bitswap_close;
		exchange->HasBlock = ipfs_bitswap_has_block;
		exchange->GetBlock = ipfs_bitswap_get_block;
		exchange->GetBlockAsync = ipfs_bitswap_get_block_async;
		exchange->GetBlocks = ipfs_bitswap_get_blocks;

		// Start the threads for the network
		ipfs_bitswap_engine_start(bitswapContext);
		libp2p_logger_debug("bitswap", "Bitswap engine started\n");
	}
	return exchange;
}

/**
 * Clean up resources within an Exchange struct
 * @param exchange the exchange to free
 * @returns true(1)
 */
int ipfs_bitswap_free(struct Exchange* exchange) {
	if (exchange != NULL) {
		if (exchange->exchangeContext != NULL) {
			struct BitswapContext* bitswapContext = (struct BitswapContext*)exchange->exchangeContext;
			if (bitswapContext != NULL)
				ipfs_bitswap_engine_stop(bitswapContext);
			if (bitswapContext->localWantlist != NULL) {
				ipfs_bitswap_wantlist_queue_free(bitswapContext->localWantlist);
				bitswapContext->localWantlist = NULL;
			}
			if (bitswapContext->peerRequestQueue != NULL) {
				ipfs_bitswap_peer_request_queue_free(bitswapContext->peerRequestQueue);
				bitswapContext->peerRequestQueue = NULL;
			}
			/* engine + protocol threads are stopped above; no arrival writes
			 * can be in flight once the engine is down */
			pthread_mutex_destroy(&bitswapContext->arrivals_mutex);
			free(exchange->exchangeContext);
		}
		free(exchange);
	}
	return 1;
}

/**
 * Implements the Exchange->IsOnline method
 */
int ipfs_bitswap_is_online(struct Exchange* exchange) {
	return 1;
}

/***
 * Implements the Exchange->Close method
 */
int ipfs_bitswap_close(struct Exchange* exchange) {
	ipfs_bitswap_free(exchange);
	return 0;
}

/**
 * Implements the Exchange->HasBlock method
 * Some notes from the GO version say that this is normally called by user
 * interaction (i.e. user added a file).
 * But this does not make sense right now, as the GO code looks like it
 * adds the block to the blockstore. This still has to be sorted.
 */
int ipfs_bitswap_has_block(struct Exchange* exchange, struct Block* block) {
	// add the block to the blockstore
	struct BitswapContext* context = exchange->exchangeContext;
	size_t bytes_written;
	context->ipfsNode->blockstore->Put(context->ipfsNode->blockstore->blockstoreContext, block, &bytes_written);
	// add it to the datastore
	ipfs_datastore_helper_add_block_to_datastore(block, context->ipfsNode->repo->config->datastore);
	// update requests (hold wantlist_mutex so the entry cannot be freed
	// between find and taking block_mutex; lock order is wantlist -> block)
	ipfs_bitswap_wantlist_queue_lock(context->localWantlist);
	struct WantListQueueEntry* queueEntry = ipfs_bitswap_wantlist_queue_find(context->localWantlist, block->cid);
	DBG_SCOPE("bitswap_wantlist", "has_block: block v%d codec=%d hlen=%zu %02x%02x%02x%02x want_match=%s\n",
	          block->cid ? block->cid->version : -1, block->cid ? block->cid->codec : -1,
	          block->cid ? block->cid->hash_length : 0,
	          block->cid && block->cid->hash_length > 0 ? block->cid->hash[0] : 0,
	          block->cid && block->cid->hash_length > 1 ? block->cid->hash[1] : 0,
	          block->cid && block->cid->hash_length > 2 ? block->cid->hash[2] : 0,
	          block->cid && block->cid->hash_length > 3 ? block->cid->hash[3] : 0,
	          queueEntry != NULL ? "YES" : "MISS");
	if (queueEntry != NULL) {
		pthread_mutex_lock(&queueEntry->block_mutex);
		queueEntry->block = block;
		pthread_cond_broadcast(&queueEntry->block_cond);
		if (queueEntry->future != NULL) {
			bitswap_future_resolve(queueEntry->future, block);
		}
		pthread_mutex_unlock(&queueEntry->block_mutex);
	}
	ipfs_bitswap_wantlist_queue_unlock(context->localWantlist);
	// Announce to connected peers that we now have the block (Bitswap 1.2.0 HAVE)
	struct BitswapMessage* announce = ipfs_bitswap_message_new();
	if (announce != NULL) {
		struct BitswapBlockPresence* bp = ipfs_bitswap_block_presence_new();
		if (bp != NULL) {
			bp->cid_size = ipfs_cid_to_bytes_size(block->cid);
			bp->cid = (unsigned char*)malloc(bp->cid_size);
			if (bp->cid != NULL) {
				size_t written = 0;
				ipfs_cid_to_bytes(block->cid, bp->cid, bp->cid_size, &written);
				bp->cid_size = written;
				bp->type = BLOCK_PRESENCE_HAVE;
				if (announce->block_presences == NULL)
					announce->block_presences = libp2p_utils_vector_new(1);
				libp2p_utils_vector_add(announce->block_presences, bp);

				// Send to all connected peers in the peer request queue
				struct PeerRequestEntry* entry = context->peerRequestQueue->first;
				while (entry != NULL) {
					struct PeerRequest* pr = entry->current;
					if (pr != NULL && pr->peer != NULL &&
					    pr->peer->connection_type == CONNECTION_TYPE_CONNECTED) {
						ipfs_bitswap_network_send_message(context, pr->peer, announce);
					}
					entry = entry->next;
				}
			} else {
				ipfs_bitswap_block_presence_free(bp);
			}
		}
		ipfs_bitswap_message_free(announce);
	}
	return 0;
}

/**
 * Implements the Exchange->GetBlock method
 * We're asking for this method to get the block from peers. Perhaps this should be
 * taking in a pointer to a callback, as this could take a while (or fail).
 * @param exchangeContext a BitswapContext
 * @param cid the Cid to look for
 * @param block a pointer to where to put the result
 * @returns true(1) if found, false(0) if not
 */
int ipfs_bitswap_get_block(struct Exchange* exchange, struct Cid* cid, struct Block** block) {
	struct BitswapContext* bitswapContext = (struct BitswapContext*)exchange->exchangeContext;
	if (bitswapContext != NULL) {
		// check locally first
		if (bitswapContext->ipfsNode->blockstore->Get(bitswapContext->ipfsNode->blockstore->blockstoreContext, cid, block))
			return 1;
		// now ask the network
		/* Per-want round budget. 60s covers kubo-class provider latency;
		 * multi-leaf DAG cats need every leaf inside this budget, so MM
		 * runs with a slow engine can raise it via the env override. */
		int timeout = 60;
		{
			const char* tenv = getenv("CIPFS_BITSWAP_GETBLOCK_TIMEOUT");
			if (tenv != NULL && atoi(tenv) > 0)
				timeout = atoi(tenv);
		}
		int waitSecs = 1;
		int timeTaken = 0;
		struct WantListSession* wantlist_session = ipfs_bitswap_wantlist_session_new();
		wantlist_session->type = WANTLIST_SESSION_TYPE_LOCAL;
		wantlist_session->context = (void*)bitswapContext->ipfsNode;
		struct WantListQueueEntry* want_entry = ipfs_bitswap_want_manager_add(bitswapContext, cid, wantlist_session);
		if (want_entry != NULL) {
			struct timespec ts;
			struct timeval tv;
			gettimeofday(&tv, NULL);
			ts.tv_sec = tv.tv_sec + timeout;
			ts.tv_nsec = tv.tv_usec * 1000;

			pthread_mutex_lock(&want_entry->block_mutex);
			while (want_entry->block == NULL && !want_entry->terminal) {
				int rc = pthread_cond_timedwait(&want_entry->block_cond, &want_entry->block_mutex, &ts);
				if (rc == ETIMEDOUT) {
					break;
				}
			}
			if (want_entry->block != NULL) {
				*block = ipfs_block_copy(want_entry->block);
			}
			pthread_mutex_unlock(&want_entry->block_mutex);
			ipfs_bitswap_want_manager_remove(bitswapContext, cid);
			if (*block != NULL) {
				return 1;
			}
		}
	}
	return 0;
}

/**
 * Implements the Exchange->GetBlock method
 * We're asking for this method to get the block from peers. Perhaps this should be
 * taking in a pointer to a callback, as this could take a while (or fail).
 * @param exchangeContext a BitswapContext
 * @param cid the Cid to look for
 * @param block a pointer to where to put the result
 * @returns true(1) if found, false(0) if not
 */
int ipfs_bitswap_get_block_async(struct Exchange* exchange, struct Cid* cid, struct Block** block) {
	struct BitswapContext* bitswapContext = (struct BitswapContext*)exchange->exchangeContext;
	if (bitswapContext != NULL) {
		// check locally first
		struct Block* local_block = NULL;
		if (bitswapContext->ipfsNode->blockstore->Get(bitswapContext->ipfsNode->blockstore->blockstoreContext, cid, &local_block)) {
			if (block != NULL)
				*block = local_block;
			return 1;
		}
		// now ask the network
		struct WantListSession* wantlist_session = ipfs_bitswap_wantlist_session_new();
		wantlist_session->type = WANTLIST_SESSION_TYPE_LOCAL;
		wantlist_session->context = (void*)bitswapContext->ipfsNode;
		struct WantListQueueEntry* entry = ipfs_bitswap_want_manager_add(bitswapContext, cid, wantlist_session);
		if (entry != NULL) {
			// Attach an async future so callers can watch for completion
			entry->future = bitswap_future_create();
		}
		return 1;
	}
	return 0;
}

/**
 * Implements the Exchange->GetBlocks method
 */
int ipfs_bitswap_get_blocks(struct Exchange* exchange, struct Libp2pVector* Cids, struct Libp2pVector** blocks) {
	if (exchange == NULL || Cids == NULL || blocks == NULL)
		return 0;

	struct BitswapContext* bitswapContext = (struct BitswapContext*)exchange->exchangeContext;
	if (bitswapContext == NULL)
		return 0;

	*blocks = libp2p_utils_vector_new(1);
	if (*blocks == NULL)
		return 0;

	for (int i = 0; i < Cids->total; i++) {
		struct Cid* cid = (struct Cid*)libp2p_utils_vector_get(Cids, i);
		if (cid == NULL)
			continue;
		struct Block* block = NULL;
		if (ipfs_bitswap_get_block(exchange, cid, &block)) {
			libp2p_utils_vector_add(*blocks, block);
		} else {
			// Partial failure: clean up collected blocks and report failure
			for (int j = 0; j < (*blocks)->total; j++) {
				struct Block* b = (struct Block*)libp2p_utils_vector_get(*blocks, j);
				if (b != NULL)
					ipfs_block_free(b);
			}
			libp2p_utils_vector_free(*blocks);
			*blocks = NULL;
			return 0;
		}
	}
	return 1;
}
