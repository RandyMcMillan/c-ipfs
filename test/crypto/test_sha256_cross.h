#pragma once

#include <string.h>
#include <stdlib.h>

#include "libp2p/crypto/sha256.h"
#include "ipfs/crypto/sha256.h" /* ex-nostril, now crypto/ */

/* Cross-check the two SHA-256 implementations in the tree — c-libp2p's
 * (mbedtls-backed, used by CID/block hashing) and nostril's (used by the
 * nostr sync/manifest paths) — against each other and against known
 * vectors. A divergence would silently split content addressing from
 * event checksums. */
int test_sha256_cross_impls() {
	static const char *kEmpty =
		"e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";
	static const char *kAbc =
		"ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";

	/* the classic million-'a' vector, streamed in odd-sized chunks */
	size_t big_len = 1000000;
	unsigned char *big = (unsigned char *)malloc(big_len);
	if (big == NULL)
		return 0;
	memset(big, 'a', big_len);
	static const char *kMillionA =
		"cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0";

	/* deterministic pseudo-random buffer */
	size_t rnd_len = 100000;
	unsigned char *rnd = (unsigned char *)malloc(rnd_len);
	if (rnd == NULL) {
		free(big);
		return 0;
	}
	unsigned long seed = 0x5eed;
	for (size_t i = 0; i < rnd_len; i++) {
		seed = seed * 1103515245UL + 12345UL;
		rnd[i] = (unsigned char)(seed >> 16);
	}

	struct {
		const unsigned char *data;
		size_t len;
		const char *known; /* NULL = cross-check only */
	} vectors[] = {
		{ (const unsigned char *)"", 0, kEmpty },
		{ (const unsigned char *)"abc", 3, kAbc },
		{ big, big_len, kMillionA },
		{ rnd, rnd_len, NULL },
	};

	int ok = 1;
	for (size_t v = 0; v < sizeof(vectors) / sizeof(vectors[0]) && ok; v++) {
		/* c-libp2p one-shot */
		unsigned char d1[32];
		if (!libp2p_crypto_hashing_sha256(vectors[v].data, vectors[v].len, d1)) {
			printf("sha256 cross: c-libp2p hash failed (vector %zu)\n", v);
			ok = 0;
			break;
		}
		/* nostril, streamed in 64KB chunks */
		struct sha256_ctx ctx;
		sha256_init(&ctx);
		size_t off = 0;
		while (off < vectors[v].len) {
			size_t chunk = vectors[v].len - off > 65536 ? 65536 : vectors[v].len - off;
			sha256_update(&ctx, vectors[v].data + off, chunk);
			off += chunk;
		}
		if (vectors[v].len == 0)
			sha256_update(&ctx, (const unsigned char *)"", 0);
		struct sha256 d2s;
		sha256_done(&ctx, &d2s);
		unsigned char d2[32];
		memcpy(d2, d2s.u.u8, 32);

		if (memcmp(d1, d2, 32) != 0) {
			printf("sha256 cross: IMPLEMENTATIONS DISAGREE on vector %zu\n", v);
			ok = 0;
			break;
		}
		if (vectors[v].known != NULL) {
			char hex[65];
			for (int i = 0; i < 32; i++)
				snprintf(hex + 2 * i, 3, "%02x", d1[i]);
			hex[64] = '\0';
			if (strcmp(hex, vectors[v].known) != 0) {
				printf("sha256 cross: known-answer mismatch on vector %zu: %s\n", v, hex);
				ok = 0;
				break;
			}
		}
	}

	free(big);
	free(rnd);
	return ok;
}
