#include <stdlib.h>
#include "ipfs/exchange/bitswap/peer_request_queue.h"

/***
 * Create a queue, do some work, free the queue, make sure valgrind likes it.
 */
int test_bitswap_peer_request_queue_new() {
	int retVal = 0;
	struct PeerRequestQueue* queue = NULL;
	struct PeerRequest* request = NULL;

	// create a queue
	queue = ipfs_bitswap_peer_request_queue_new();
	if (queue == NULL)
		goto exit;

	// add a request
	request = ipfs_bitswap_peer_request_new();
	if (request == NULL)
		goto exit;
	ipfs_bitswap_peer_request_queue_add(queue, request);

	retVal = 1;
exit:
	// clean up
	ipfs_bitswap_peer_request_queue_free(queue);
	return retVal;
}

int test_bitswap_peer_request_queue_find() {
	return 0;
	/*
	int retVal = 0;
	struct PeerRequestQueue* queue = NULL;
	struct PeerRequest* request1 = NULL;
	struct PeerRequest* request2 = NULL;
	struct PeerRequestEntry* foundRequestEntry = NULL;

	// create a queue
	queue = ipfs_bitswap_peer_request_queue_new();
	if (queue == NULL)
		goto exit;

	// add a request
	request1 = ipfs_bitswap_peer_request_new();
	if (request1 == NULL)
		goto exit;
	request1->peer_id = 1;
	ipfs_bitswap_peer_request_queue_add(queue, request1);

	// add a second request
	request2 = ipfs_bitswap_peer_request_new();
	if (request2 == NULL)
		goto exit;
	request2->peer_id = 2;
	ipfs_bitswap_peer_request_queue_add(queue, request2);

	// find the first
	foundRequestEntry = ipfs_bitswap_peer_request_queue_find_entry(queue, request1);
	if (foundRequestEntry == NULL)
		goto exit;
	if (foundRequestEntry->current->peer_id != 1)
		goto exit;

	// find the second
	foundRequestEntry = ipfs_bitswap_peer_request_queue_find_entry(queue, request2);
	if (foundRequestEntry == NULL)
		goto exit;
	if (foundRequestEntry->current->peer_id != 2)
		goto exit;

	retVal = 1;
	exit:
	// clean up
	ipfs_bitswap_peer_request_queue_free(queue);
	return retVal;
	*/
}

#include "ipfs/cid/cid.h"
#include "ipfs/exchange/bitswap/network.h"
#include "ipfs/exchange/bitswap/message.h"

static int add_want_to_request(struct Libp2pVector* vec, const struct Cid* cid, enum BitswapWantType want_type, uint8_t send_dont_have) {
	struct CidEntry* entry = ipfs_bitswap_peer_request_cid_entry_new();
	if (entry == NULL)
		return 0;
	entry->cid = ipfs_cid_copy(cid);
	if (entry->cid == NULL) {
		ipfs_bitswap_cid_entry_free(entry);
		return 0;
	}
	entry->want_type = want_type;
	entry->send_dont_have = send_dont_have;
	libp2p_utils_vector_add(vec, entry);
	return 1;
}

int test_bitswap_network_handle_block_presence_cancel(void) {
	int retVal = 0;
	struct PeerRequest* request = NULL;
	struct Cid* cid = NULL;
	struct BitswapBlockPresence* presence = NULL;

	request = ipfs_bitswap_peer_request_new();
	if (request == NULL)
		goto exit;

	cid = ipfs_cid_new(0, (const unsigned char*)"01234567890123456789012345678901", 32, CID_DAG_PROTOBUF);
	if (cid == NULL)
		goto exit;

	/* 1. WANT_TYPE_HAVE + HAVE completes the HAVE query. */
	if (!add_want_to_request(request->cids_we_want, cid, WANT_TYPE_HAVE, 0))
		goto exit;
	ipfs_cid_free(cid);
	cid = NULL;
	presence = ipfs_bitswap_block_presence_new();
	if (presence == NULL)
		goto exit;
	struct CidEntry* e0 = (struct CidEntry*)libp2p_utils_vector_get(request->cids_we_want, 0);
	presence->cid_size = ipfs_cid_to_bytes_size(e0->cid);
	presence->cid = malloc(presence->cid_size);
	if (presence->cid == NULL)
		goto exit;
	if (!ipfs_cid_to_bytes(e0->cid, presence->cid, presence->cid_size, &presence->cid_size))
		goto exit;
	presence->type = BLOCK_PRESENCE_HAVE;
	if (!ipfs_bitswap_network_handle_block_presence(request, presence))
		goto exit;
	if (request->cids_we_want->total != 0)
		goto exit;
	ipfs_bitswap_block_presence_free(presence);
	presence = NULL;

	/* 2. WANT_TYPE_BLOCK + HAVE keeps the block want (payload bytes still needed). */
	cid = ipfs_cid_new(0, (const unsigned char*)"01234567890123456789012345678901", 32, CID_DAG_PROTOBUF);
	if (cid == NULL)
		goto exit;
	if (!add_want_to_request(request->cids_we_want, cid, WANT_TYPE_BLOCK, 0))
		goto exit;
	ipfs_cid_free(cid);
	cid = NULL;
	presence = ipfs_bitswap_block_presence_new();
	if (presence == NULL)
		goto exit;
	struct CidEntry* e1 = (struct CidEntry*)libp2p_utils_vector_get(request->cids_we_want, 0);
	presence->cid_size = ipfs_cid_to_bytes_size(e1->cid);
	presence->cid = malloc(presence->cid_size);
	if (presence->cid == NULL)
		goto exit;
	if (!ipfs_cid_to_bytes(e1->cid, presence->cid, presence->cid_size, &presence->cid_size))
		goto exit;
	presence->type = BLOCK_PRESENCE_HAVE;
	if (!ipfs_bitswap_network_handle_block_presence(request, presence))
		goto exit;
	if (request->cids_we_want->total != 1)
		goto exit;
	presence->type = (enum BitswapBlockPresenceType)99;
	if (ipfs_bitswap_network_handle_block_presence(request, presence) != 0)
		goto exit;
	presence->type = BLOCK_PRESENCE_DONT_HAVE;
	if (!ipfs_bitswap_network_handle_block_presence(request, presence))
		goto exit;
	if (request->cids_we_want->total != 0)
		goto exit;

	retVal = 1;
exit:
	if (cid)
		ipfs_cid_free(cid);
	if (request)
		ipfs_bitswap_peer_request_free(request);
	if (presence)
		ipfs_bitswap_block_presence_free(presence);
	return retVal;
}

#include "ipfs/blocks/blockstore.h"
#include "ipfs/core/ipfs_node.h"

static struct Block* mock_held_block = NULL;

static int mock_blockstore_get(const struct BlockstoreContext* ctx, struct Cid* cid, struct Block** out) {
	(void)ctx;
	*out = NULL;
	if (mock_held_block != NULL && ipfs_cid_compare(mock_held_block->cid, cid) == 0) {
		*out = ipfs_block_copy(mock_held_block);
		return *out != NULL;
	}
	return 0;
}

#define BS_CHECK(cond)                                                                                \
	do {                                                                                          \
		if (!(cond)) {                                                                        \
			fprintf(stderr, "BS_CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
			goto exit;                                                                    \
		}                                                                                     \
	} while (0)

int test_bitswap_serve_want_type_have_and_dont_have(void) {
	int retVal = 0;
	struct Block* missing = NULL;
	struct PeerRequest* req = NULL;
	struct BitswapContext bs_ctx;
	struct IpfsNode node;
	struct Blockstore store;

	mock_held_block = ipfs_block_new_raw((const unsigned char*)"fractal-parity-leaf", 19);
	missing = ipfs_block_new_raw((const unsigned char*)"not-in-blockstore", 17);
	BS_CHECK(mock_held_block != NULL && missing != NULL);

	memset(&store, 0, sizeof(store));
	store.Get = mock_blockstore_get;
	memset(&node, 0, sizeof(node));
	node.blockstore = &store;
	memset(&bs_ctx, 0, sizeof(bs_ctx));
	bs_ctx.ipfsNode = &node;

	/* 1. WANT_TYPE_HAVE on a held block -> HAVE presence, no payload bytes. */
	req = ipfs_bitswap_peer_request_new();
	BS_CHECK(req != NULL);
	BS_CHECK(add_want_to_request(req->cids_they_want, mock_held_block->cid, WANT_TYPE_HAVE, 0));
	BS_CHECK(ipfs_bitswap_peer_request_get_blocks_they_want(&bs_ctx, req) == 0);
	BS_CHECK(req->blocks_we_want_to_send->total == 0 && req->presences_we_want_to_send->total == 1);
	struct BitswapBlockPresence* bp = (struct BitswapBlockPresence*)libp2p_utils_vector_get(req->presences_we_want_to_send, 0);
	BS_CHECK(bp != NULL && bp->type == BLOCK_PRESENCE_HAVE);
	struct CidEntry* ce = (struct CidEntry*)libp2p_utils_vector_get(req->cids_they_want, 0);
	BS_CHECK(ce != NULL && ce->cancel);
	ipfs_bitswap_peer_request_free(req);
	req = NULL;

	/* 2. WANT_TYPE_HAVE on a missing block -> DONT_HAVE presence. */
	req = ipfs_bitswap_peer_request_new();
	BS_CHECK(req != NULL);
	BS_CHECK(add_want_to_request(req->cids_they_want, missing->cid, WANT_TYPE_HAVE, 0));
	ipfs_bitswap_peer_request_get_blocks_they_want(&bs_ctx, req);
	BS_CHECK(req->blocks_we_want_to_send->total == 0 && req->presences_we_want_to_send->total == 1);
	bp = (struct BitswapBlockPresence*)libp2p_utils_vector_get(req->presences_we_want_to_send, 0);
	BS_CHECK(bp != NULL && bp->type == BLOCK_PRESENCE_DONT_HAVE);
	ce = (struct CidEntry*)libp2p_utils_vector_get(req->cids_they_want, 0);
	BS_CHECK(ce != NULL && ce->cancel);
	ipfs_bitswap_peer_request_free(req);
	req = NULL;

	/* 3. WANT_TYPE_BLOCK on a held block -> payload block, no presence. */
	req = ipfs_bitswap_peer_request_new();
	BS_CHECK(req != NULL);
	BS_CHECK(add_want_to_request(req->cids_they_want, mock_held_block->cid, WANT_TYPE_BLOCK, 1));
	ipfs_bitswap_peer_request_get_blocks_they_want(&bs_ctx, req);
	BS_CHECK(req->blocks_we_want_to_send->total == 1 && req->presences_we_want_to_send->total == 0);
	ipfs_bitswap_peer_request_free(req);
	req = NULL;

	/* 4. WANT_TYPE_BLOCK + send_dont_have=1 on a missing block -> DONT_HAVE. */
	req = ipfs_bitswap_peer_request_new();
	BS_CHECK(req != NULL);
	BS_CHECK(add_want_to_request(req->cids_they_want, missing->cid, WANT_TYPE_BLOCK, 1));
	ipfs_bitswap_peer_request_get_blocks_they_want(&bs_ctx, req);
	BS_CHECK(req->blocks_we_want_to_send->total == 0 && req->presences_we_want_to_send->total == 1);
	bp = (struct BitswapBlockPresence*)libp2p_utils_vector_get(req->presences_we_want_to_send, 0);
	BS_CHECK(bp != NULL && bp->type == BLOCK_PRESENCE_DONT_HAVE);
	ipfs_bitswap_peer_request_free(req);
	req = NULL;

	/* 5. WANT_TYPE_BLOCK + send_dont_have=0 on a missing block -> keep waiting. */
	req = ipfs_bitswap_peer_request_new();
	BS_CHECK(req != NULL);
	BS_CHECK(add_want_to_request(req->cids_they_want, missing->cid, WANT_TYPE_BLOCK, 0));
	ipfs_bitswap_peer_request_get_blocks_they_want(&bs_ctx, req);
	BS_CHECK(req->blocks_we_want_to_send->total == 0 && req->presences_we_want_to_send->total == 0);
	ce = (struct CidEntry*)libp2p_utils_vector_get(req->cids_they_want, 0);
	BS_CHECK(ce != NULL && !ce->cancel);

	retVal = 1;
exit:
	if (req)
		ipfs_bitswap_peer_request_free(req);
	if (mock_held_block) {
		ipfs_block_free(mock_held_block);
		mock_held_block = NULL;
	}
	if (missing)
		ipfs_block_free(missing);
	return retVal;
}

int test_bitswap_serve_have_then_block_transition(void) {
	int retVal = 0;
	struct PeerRequest* req = NULL;
	struct BitswapContext bs_ctx;
	struct IpfsNode node;
	struct Blockstore store;
	struct Cid* want_cid = NULL;

	mock_held_block = ipfs_block_new_raw((const unsigned char*)"have-then-block-payload", 23);
	BS_CHECK(mock_held_block != NULL);

	memset(&store, 0, sizeof(store));
	store.Get = mock_blockstore_get;
	memset(&node, 0, sizeof(node));
	node.blockstore = &store;
	memset(&bs_ctx, 0, sizeof(bs_ctx));
	bs_ctx.ipfsNode = &node;

	req = ipfs_bitswap_peer_request_new();
	BS_CHECK(req != NULL);

	/* Kubo 0.43.0 probes with WANT_TYPE_HAVE before requesting payload. */
	want_cid = ipfs_cid_copy(mock_held_block->cid);
	BS_CHECK(want_cid != NULL);
	BS_CHECK(ipfs_bitswap_network_adjust_cid_queue_ex(req->cids_they_want, want_cid, 0, WANT_TYPE_HAVE, 0) == 1);
	want_cid = NULL; /* total grew 0->1: queue owns it */
	BS_CHECK(ipfs_bitswap_peer_request_cids_waiting(req->cids_they_want) == 1);
	ipfs_bitswap_peer_request_get_blocks_they_want(&bs_ctx, req);
	BS_CHECK(req->presences_we_want_to_send->total == 1 && req->blocks_we_want_to_send->total == 0);
	BS_CHECK(ipfs_bitswap_peer_request_cids_waiting(req->cids_they_want) == 0);
	while (req->presences_we_want_to_send->total > 0) {
		struct BitswapBlockPresence* sent = (struct BitswapBlockPresence*)libp2p_utils_vector_get(req->presences_we_want_to_send, 0);
		libp2p_utils_vector_delete(req->presences_we_want_to_send, 0);
		ipfs_bitswap_block_presence_free(sent);
	}

	/* Same CID upgraded to WANT_TYPE_BLOCK must re-arm the fulfilled entry. */
	want_cid = ipfs_cid_copy(mock_held_block->cid);
	BS_CHECK(want_cid != NULL);
	BS_CHECK(ipfs_bitswap_network_adjust_cid_queue_ex(req->cids_they_want, want_cid, 0, WANT_TYPE_BLOCK, 1) == 1);
	ipfs_cid_free(want_cid); /* total stayed 1: caller still owns it */
	want_cid = NULL;
	BS_CHECK(ipfs_bitswap_peer_request_cids_waiting(req->cids_they_want) == 1);
	ipfs_bitswap_peer_request_get_blocks_they_want(&bs_ctx, req);
	BS_CHECK(req->blocks_we_want_to_send->total == 1 && req->presences_we_want_to_send->total == 0);

	retVal = 1;
exit:
	if (want_cid)
		ipfs_cid_free(want_cid);
	if (req)
		ipfs_bitswap_peer_request_free(req);
	if (mock_held_block) {
		ipfs_block_free(mock_held_block);
		mock_held_block = NULL;
	}
	return retVal;
}

#include "ipfs/exchange/bitswap/wantlist_queue.h"

int test_wantlist_queue_done_processing_lifecycle(void) {
	int retVal = 0;
	struct WantListQueue* wl = NULL;
	struct Cid* cid = NULL;

	wl = ipfs_bitswap_wantlist_queue_new();
	BS_CHECK(wl != NULL);
	cid = ipfs_cid_new(0, (const unsigned char*)"01234567890123456789012345678901", 32, CID_DAG_PROTOBUF);
	BS_CHECK(cid != NULL);

	struct WantListSession local = { WANTLIST_SESSION_TYPE_LOCAL, NULL };
	struct WantListQueueEntry* e = ipfs_bitswap_wantlist_queue_add(wl, cid, &local);
	BS_CHECK(e != NULL && wl->size == 1 && e->sessionsRequesting->total == 1);

	/* Failed send: done_processing must re-arm the entry so pop retries it. */
	struct WantListQueueEntry* p1 = ipfs_bitswap_wantlist_queue_pop(wl);
	BS_CHECK(p1 == e && e->processing == 1 && e->sessionsRequesting->total == 2);
	ipfs_bitswap_wantlist_queue_done_processing(wl, e);
	BS_CHECK(e->processing == 0 && e->sessionsRequesting->total == 1 && wl->size == 1);
	struct WantListQueueEntry* p2 = ipfs_bitswap_wantlist_queue_pop(wl);
	BS_CHECK(p2 == e && e->processing == 1);

	/* Waiter gives up mid-processing: ENGINE still holds a ref until
	 * done_processing, which drops it, sees total == 0, and reaps. */
	BS_CHECK(ipfs_bitswap_wantlist_queue_remove(wl, cid, &local) == 1);
	BS_CHECK(e->sessionsRequesting->total == 1 && wl->size == 1);
	ipfs_bitswap_wantlist_queue_done_processing(wl, e);
	BS_CHECK(wl->size == 0 && wl->head == NULL);
	BS_CHECK(ipfs_bitswap_wantlist_queue_find(wl, cid) == NULL);

	/* Normal path: remove after done_processing frees immediately. */
	e = ipfs_bitswap_wantlist_queue_add(wl, cid, &local);
	BS_CHECK(e != NULL && wl->size == 1);
	BS_CHECK(ipfs_bitswap_wantlist_queue_pop(wl) == e);
	ipfs_bitswap_wantlist_queue_done_processing(wl, e);
	BS_CHECK(wl->size == 1);
	BS_CHECK(ipfs_bitswap_wantlist_queue_remove(wl, cid, &local) == 1);
	BS_CHECK(wl->size == 0 && wl->head == NULL);

	retVal = 1;
exit:
	if (wl)
		ipfs_bitswap_wantlist_queue_free(wl);
	if (cid)
		ipfs_cid_free(cid);
	return retVal;
}
