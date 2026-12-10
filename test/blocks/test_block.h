#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ipfs/blocks/block.h"
#include "ipfs/cid/cid.h"
#include "libp2p/crypto/sha256.h"
#include "mh/multihash.h"
#include "mh/hashes.h"

int test_block_new_raw() {
	const unsigned char data[] = "raw block data";
	struct Block* block = ipfs_block_new_raw(data, sizeof(data) - 1);
	if (block == NULL)
		return 0;

	if (block->cid == NULL || block->cid->version != 1 || block->cid->codec != CID_RAW) {
		ipfs_block_free(block);
		return 0;
	}

	if (block->data_length != sizeof(data) - 1 || memcmp(block->data, data, sizeof(data) - 1) != 0) {
		ipfs_block_free(block);
		return 0;
	}

	ipfs_block_free(block);
	return 1;
}

int test_block_validate() {
	const unsigned char data[] = "valid block data";
	struct Block* block = ipfs_block_new_raw(data, sizeof(data) - 1);
	if (block == NULL)
		return 0;

	if (!ipfs_block_validate(block)) {
		ipfs_block_free(block);
		return 0;
	}

	// tamper with data
	block->data[0] = 'X';
	if (ipfs_block_validate(block)) {
		ipfs_block_free(block);
		return 0;
	}

	ipfs_block_free(block);
	return 1;
}

static int expect_block_decode_reject(const unsigned char* buf, size_t len, const char* label)
{
	struct Block* decoded = (struct Block*)0x1;
	int rc = ipfs_blocks_block_protobuf_decode(buf, len, &decoded);
	if (rc != 0 || decoded != NULL) {
		fprintf(stderr, "%s: expected decode rejection, got rc=%d block=%p\n",
		        label, rc, (void*)decoded);
		if (rc == 1)
			ipfs_block_free(decoded);
		return 0;
	}
	return 1;
}

int test_block_protobuf_decode_bounds(void)
{
	/* 1. valid encode -> decode roundtrip */
	struct Block* orig = ipfs_block_new_raw((const unsigned char*)"hello world", 11);
	if (orig == NULL)
		return 0;
	size_t cap = ipfs_blocks_block_protobuf_encode_size(orig) + 64;
	unsigned char* wire = malloc(cap);
	if (wire == NULL) {
		ipfs_block_free(orig);
		return 0;
	}
	size_t written = 0;
	if (!ipfs_blocks_block_protobuf_encode(orig, wire, cap, &written)) {
		free(wire);
		ipfs_block_free(orig);
		return 0;
	}
	struct Block* decoded = NULL;
	if (!ipfs_blocks_block_protobuf_decode(wire, written, &decoded) || decoded == NULL ||
	    decoded->data_length != 11 || memcmp(decoded->data, "hello world", 11) != 0 ||
	    decoded->cid == NULL || ipfs_cid_compare(orig->cid, decoded->cid) != 0) {
		fprintf(stderr, "valid block protobuf roundtrip failed\n");
		free(wire);
		ipfs_block_free(orig);
		ipfs_block_free(decoded);
		return 0;
	}
	ipfs_block_free(decoded);
	ipfs_block_free(orig);
	free(wire);

	/* 2. malformed / hostile inputs must fail fast without over-read */
	{
		const unsigned char trunc_varint[] = { 0x80 };
		if (!expect_block_decode_reject(trunc_varint, sizeof(trunc_varint), "truncated tag varint"))
			return 0;
	}
	{
		const unsigned char zero_field[] = { 0x00 };
		if (!expect_block_decode_reject(zero_field, sizeof(zero_field), "field number 0"))
			return 0;
	}
	{
		/* field 1 declares ~268 MB with 1 byte of payload present */
		const unsigned char huge_len[] = { 0x0a, 0xff, 0xff, 0xff, 0x7f, 'x' };
		if (!expect_block_decode_reject(huge_len, sizeof(huge_len), "oversized data length"))
			return 0;
	}
	{
		/* valid field 1, then field 2 tag + truncated length varint */
		const unsigned char trunc_second[] = { 0x0a, 0x02, 'h', 'i', 0x12, 0x80 };
		if (!expect_block_decode_reject(trunc_second, sizeof(trunc_second), "truncated second field"))
			return 0;
	}
	{
		/* valid field 1, then field 2 declares 127 CID bytes with 0 left */
		const unsigned char over_second[] = { 0x0a, 0x02, 'h', 'i', 0x12, 0x7f };
		if (!expect_block_decode_reject(over_second, sizeof(over_second), "second-field over-read"))
			return 0;
	}
	{
		/* deprecated group wire type on an unknown field */
		const unsigned char group_field[] = { 0x0a, 0x02, 'h', 'i', 0x1b };
		if (!expect_block_decode_reject(group_field, sizeof(group_field), "group wire type"))
			return 0;
	}
	{
		struct Block* blk = NULL;
		if (ipfs_blocks_block_protobuf_decode(NULL, 4, &blk) != 0 || blk != NULL ||
		    ipfs_blocks_block_protobuf_decode((const unsigned char*)"", 0, NULL) != 0)
			return 0;
	}

	/* 3. unknown fields (varint / bytes / fixed32 / fixed64) are skipped per spec */
	{
		const unsigned char with_unknown[] = {
			0x0a, 0x02, 'h', 'i',             /* field 1: data = "hi" */
			0x18, 0x96, 0x01,                 /* field 3: varint 150 */
			0x22, 0x03, 'a', 'b', 'c',        /* field 4: bytes "abc" */
			0x2d, 1, 2, 3, 4,                 /* field 5: fixed32 */
			0x31, 1, 2, 3, 4, 5, 6, 7, 8      /* field 6: fixed64 */
		};
		struct Block* blk = NULL;
		if (!ipfs_blocks_block_protobuf_decode(with_unknown, sizeof(with_unknown), &blk) ||
		    blk == NULL || blk->data_length != 2 || memcmp(blk->data, "hi", 2) != 0) {
			fprintf(stderr, "unknown-field skipping failed\n");
			ipfs_block_free(blk);
			return 0;
		}
		ipfs_block_free(blk);
	}
	return 1;
}
