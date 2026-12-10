#ifndef TEST_CID_V1_H
#define TEST_CID_V1_H

#include <string.h>
#include <stdlib.h>
#include "ipfs/cid/cid.h"

int test_cid_from_string_v0(void) {
	struct Cid* cid = NULL;
	const unsigned char* hash = (const unsigned char*)"QmdfTbBqBPQ7VNxZEYEj14VmRuZBkqFbiwReogJgS1zR1n";
	int ret = ipfs_cid_decode_hash_from_base58(hash, strlen((const char*)hash), &cid);
	if (!ret || cid == NULL)
		return 0;
	ipfs_cid_free(cid);
	return 1;
}

int test_cid_from_bytes_v0(void) {
	unsigned char mh[34] = {0x12, 0x20};
	for (int i = 2; i < 34; i++)
		mh[i] = (unsigned char)i;
	struct Cid* cid = ipfs_cid_new(0, mh, 34, CID_DAG_PROTOBUF);
	return cid != NULL;
}

int test_cid_v1_decode_rejects_malformed(void) {
	/* valid CIDv1 raw + identity multihash "hi" */
	const unsigned char good[] = {0x01, 0x55, 0x00, 0x02, 'h', 'i'};
	struct Cid* cid = NULL;
	if (!ipfs_cid_from_bytes(good, sizeof(good), &cid) || cid == NULL)
		return 0;
	const unsigned char* digest = NULL;
	size_t digest_len = 0;
	int ok = ipfs_cid_digest(cid, &digest, &digest_len) &&
	         digest_len == 2 && memcmp(digest, "hi", 2) == 0;
	ipfs_cid_free(cid);
	if (!ok)
		return 0;

	/* truncated version varint */
	const unsigned char trunc_ver[] = {0x80};
	if (ipfs_cid_from_bytes(trunc_ver, sizeof(trunc_ver), &cid) || cid != NULL)
		return 0;
	/* codec present but no multihash */
	const unsigned char no_mh[] = {0x01, 0x55};
	if (ipfs_cid_from_bytes(no_mh, sizeof(no_mh), &cid) || cid != NULL)
		return 0;
	/* non-canonical version varint */
	const unsigned char noncanon[] = {0x81, 0x00, 0x55, 0x00, 0x01, 'x'};
	if (ipfs_cid_from_bytes(noncanon, sizeof(noncanon), &cid) || cid != NULL)
		return 0;
	/* invalid base58 character in a 46-char Qm string */
	char bad58[47];
	memset(bad58, '1', 46);
	bad58[0] = 'Q';
	bad58[1] = 'm';
	bad58[10] = '0';
	bad58[46] = '\0';
	if (ipfs_cid_decode_hash_from_base58((const unsigned char*)bad58, 46, &cid) || cid != NULL)
		return 0;
	return 1;
}

int test_cid_compare_v1_multihash_vs_bare_digest(void) {
	/* DAG-CBOR CIDv1 produced by kubo dag put in kubo-relay Test 4 */
	const unsigned char* b58 = (const unsigned char*)"bafyreihlygrpzugfdllxqjqmih2lcf7eqrgmzbedsmy56i5dpngfq7ll5e";
	struct Cid* decoded = NULL;
	if (!ipfs_cid_decode_hash_from_base58(b58, strlen((const char*)b58), &decoded) || decoded == NULL)
		return 0;

	const unsigned char* digest = NULL;
	size_t digest_len = 0;
	if (!ipfs_cid_digest(decoded, &digest, &digest_len) || digest_len != 32) {
		ipfs_cid_free(decoded);
		return 0;
	}

	/* block_to_ipfs_block normalizes arrived blocks to the bare 32-byte digest */
	struct Cid* bare = ipfs_cid_new(1, digest, digest_len, decoded->codec);
	struct Cid* other = ipfs_cid_new(1, digest, digest_len, decoded->codec);
	if (bare == NULL || other == NULL) {
		ipfs_cid_free(decoded);
		ipfs_cid_free(bare);
		ipfs_cid_free(other);
		return 0;
	}
	other->hash[0] ^= 0xff;

	int ok = ipfs_cid_compare(decoded, bare) == 0 &&
	         ipfs_cid_compare(bare, decoded) == 0 &&
	         ipfs_cid_compare(decoded, other) != 0;

	ipfs_cid_free(decoded);
	ipfs_cid_free(bare);
	ipfs_cid_free(other);
	return ok;
}

#endif
