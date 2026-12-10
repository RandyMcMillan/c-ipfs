#pragma once

#include <stdlib.h>
#include <string.h>

#include "ipfs/cid/cid.h"
#include "ipfs/path/path.h"

int test_path_from_cid_and_clean(void) {
	unsigned char digest[32];
	memset(digest, 0x2A, sizeof(digest));
	struct Cid* c = ipfs_cid_new(0, digest, sizeof(digest), CID_DAG_PROTOBUF);
	if (!c)
		return 0;

	char* p = ipfs_path_from_cid(c);
	if (!p) {
		ipfs_cid_free(c);
		return 0;
	}
	/* CIDv0 text is "Qm..." (base58 of 0x12 0x20 || digest) — previously
	 * strlen() on raw c->hash stopped at the leading 0x00 and yielded "/ipfs/". */
	int ok = (strncmp(p, "/ipfs/Qm", 8) == 0 && strlen(p) == 6 + 46);
	if (ok) {
		struct Cid* back = NULL;
		ok = ipfs_cid_decode_hash_from_base58((const unsigned char*)(p + 6), strlen(p + 6), &back) && back != NULL &&
		     back->hash_length == sizeof(digest) &&
		     memcmp(back->hash, digest, sizeof(digest)) == 0;
		ipfs_cid_free(back);
	}
	free(p);
	ipfs_cid_free(c);
	if (!ok)
		return 0;

	if (ipfs_path_from_cid(NULL) != NULL)
		return 0;
	if (ipfs_path_clean_path(NULL) != NULL)
		return 0;

	char* cleaned = ipfs_path_clean_path("/a/b/../c");
	if (!cleaned)
		return 0;
	ok = (strcmp(cleaned, "/a/c") == 0);
	free(cleaned);
	if (!ok)
		return 0;

	/* ipfs_path_is_valid returns 0 on valid paths and a non-zero ErrsEnum on invalid */
	if (ipfs_path_is_valid("/ipns/example.com") != 0)
		return 0;
	if (ipfs_path_is_valid("/bogus/example.com") == 0)
		return 0;

	return 1;
}
