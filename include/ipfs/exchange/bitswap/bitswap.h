#pragma once

/***
 * Bitswap implements the "exchange" and "Libp2pProtocolHandler" interfaces
 * @see ../exchange.h
 * @see libp2p/net/protocol.h
 */

#include "libp2p/net/protocol.h"
#include "ipfs/core/ipfs_node.h"
#include "ipfs/exchange/exchange.h"
#include "ipfs/exchange/bitswap/engine.h"
#include "ipfs/exchange/bitswap/wantlist_queue.h"

#include <pthread.h>

struct Stream; /* arrival registry stores negotiated streams duck-typed */

int ipfs_bitswap_can_handle(const struct StreamMessage* msg);
struct Libp2pProtocolHandler* ipfs_bitswap_build_protocol_handler(const struct IpfsNode* local_node);

/* Cross-node answer path (2026-12-08 MM finding): wants arrive from v2
 * sessions under an ephemeral session id the peerstore cannot resolve, so
 * identity-based sends all fail. The stream the want CAME IN on is
 * bidirectional and msgio-framed — record it per peer and, failing every
 * identity path, answer on it. Entries are invalidated through the
 * dispatch on_close hook (see ipfs_v2_dispatch_set_on_close), which fires
 * BEFORE the stream is freed, and the registry mutex is held across the
 * answer write so close cannot interleave with it. */
#define BITSWAP_ARRIVAL_MAX 16
struct BitswapArrival {
    char peer_id[128];
    struct Stream* stream;
    int version;
    int in_use;
};

struct BitswapContext {
	struct IpfsNode* ipfsNode;
	struct WantListQueue* localWantlist;
	struct PeerRequestQueue* peerRequestQueue;
	struct BitswapEngine* bitswap_engine;
	struct BitswapArrival arrivals[BITSWAP_ARRIVAL_MAX];
	pthread_mutex_t arrivals_mutex;
};

/**
 * Start up the bitswap exchange
 * @param ipfsNode the context
 * @returns an Exchange struct that refers to the exchange
 */
struct Exchange* ipfs_bitswap_new(struct IpfsNode* ipfsNode);

/***
 * These are the implementation methods for the exchange "Interface"
 */

/***
 * Checks to see if the Bitswap service is online
 * @param exhcnageContext a pointer to a BitswapContext
 * @reutrns true(1) if online, false(0) otherwise.
 */
int ipfs_bitswap_is_online(struct Exchange* exchange);

/***
 * Closes down the Bitswap network
 * @param exchangeContext a pointer to a BitswapContext
 * @returns true(1)
 */
int ipfs_bitswap_close(struct Exchange* exchange);

/****
 * Notify the BitswapNetwork that we have this block
 * @param exchangeContext a pointer to a BitswapContext
 * @block the block that we have
 * @reutrns true(1) if successful, false(0) if not.
 */
int ipfs_bitswap_has_block(struct Exchange* exchange, struct Block* block);

/**
 * Retrieve a block from the BitswapNetwork
 * Note: This may pull the file from the local blockstore.
 * Note: If false(0) is returned, block will be NULL
 *
 * @param exchangeContext a pointer to a BitswapContext
 * @param cid the Cid of the block we're looking for
 * @param block a pointer to the block when we find it.
 * @returns true(1) on success, false(0) otherwise.
 */
int ipfs_bitswap_get_block(struct Exchange* exchange, struct Cid* cid, struct Block** block);

/**
 * Retrieve a block from the BitswapNetwork
 *
 * @param exchangeContext a pointer to a BitswapContext
 * @param cid the Cid of the block we're looking for
 * @param queue a pointer to the queue that will change if the block arrives
 * @returns true(1) on success, false(0) otherwise.
 */
int ipfs_bitswap_get_block_async(struct Exchange* exchange, struct Cid* cid, struct Block** block);

/***
 * Retrieve a collection of blocks from the BitswapNetwork
 * Note: The return of false(0) means that not all blocks were found.
 *
 * @param exchangeContext a pointer to a BitswapContext
 * @param cids a collection of Cid structs
 * @param blocks a collection that contains the results.
 * @param true(1) on success, false(0) otherwise
 */
int ipfs_bitswap_get_blocks(struct Exchange* exchange, struct Libp2pVector* cids, struct Libp2pVector** blocks);
