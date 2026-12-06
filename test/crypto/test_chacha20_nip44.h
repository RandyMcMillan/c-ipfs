#pragma once

#include <string.h>
#include <stdlib.h>

#include <secp256k1.h>
#include <secp256k1_extrakeys.h>

#include "ipfs/crypto/chacha20.h"
#include "ipfs/nostr/nip44.h"

/* Phase 1 of PLAN_CGNOSTR: the absorbed crypto must prove itself against
 * public vectors, not just against itself. */

static int hexval(int c) {
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

static size_t unhex(const char *hex, unsigned char *out, size_t max) {
	size_t n = 0;
	while (hex[0] && hex[1] && n < max) {
		int hi = hexval(hex[0]), lo = hexval(hex[1]);
		if (hi < 0 || lo < 0) break;
		out[n++] = (unsigned char)((hi << 4) | lo);
		hex += 2;
	}
	return n;
}

/* RFC 8439 A.2: "Ladies and Gentlemen of the class of '99..." with
 * key 00..1f, nonce 000000000000004a00000000, initial counter 1. */
int test_chacha20_rfc8439_vector() {
	static const char *plaintext =
		"Ladies and Gentlemen of the class of '99: If I could offer you "
		"only one tip for the future, sunscreen would be it.";
	static const char *want_ct_prefix =
		"6e2e359a2568f98041ba0728dd0d6981"; /* first 16 bytes of the vector */
	unsigned char key[32], nonce[12], out[128];

	for (int i = 0; i < 32; i++) key[i] = (unsigned char)i;
	unhex("000000000000004a00000000", nonce, sizeof(nonce));

	if (!ipfs_chacha20_xor_ic(out, (const unsigned char *)plaintext,
				  strlen(plaintext), nonce, 1, key))
		return 0;

	unsigned char want[16];
	unhex(want_ct_prefix, want, sizeof(want));
	for (int i = 0; i < 16; i++) {
		if (out[i] != want[i]) {
			fprintf(stderr, "chacha20 vector mismatch at byte %d\n", i);
			return 0;
		}
	}

	/* stream XOR is an involution: applying it twice restores the input */
	unsigned char back[128];
	if (!ipfs_chacha20_xor_ic(back, out, strlen(plaintext), nonce, 1, key))
		return 0;
	if (memcmp(back, plaintext, strlen(plaintext)) != 0) {
		fprintf(stderr, "chacha20 roundtrip failed\n");
		return 0;
	}
	return 1;
}

/* NIP-44 v2 encrypt -> decrypt roundtrip through the absorbed nip44.c
 * (ECDH via root secp256k1, hkdf/hmac/chacha via crypto/). */
int test_nip44_roundtrip() {
	secp256k1_context *ctx =
		secp256k1_context_create(SECP256K1_CONTEXT_SIGN | SECP256K1_CONTEXT_VERIFY);
	if (!ctx) return 0;

	/* two fixed keys (1 and 2 — valid secret keys); nip44 takes 32-byte
	 * X-ONLY pubkeys (it prepends the compression prefix internally) */
	unsigned char sec_a[32] = {0}, sec_b[32] = {0};
	sec_a[31] = 1;
	sec_b[31] = 2;
	unsigned char pub_a[32], pub_b[32];
	{
		secp256k1_keypair ka, kb;
		secp256k1_xonly_pubkey xa, xb;
		if (!secp256k1_keypair_create(ctx, &ka, sec_a)) return 0;
		if (!secp256k1_keypair_create(ctx, &kb, sec_b)) return 0;
		if (!secp256k1_keypair_xonly_pub(ctx, &xa, NULL, &ka)) return 0;
		if (!secp256k1_keypair_xonly_pub(ctx, &xb, NULL, &kb)) return 0;
		secp256k1_xonly_pubkey_serialize(ctx, pub_a, &xa);
		secp256k1_xonly_pubkey_serialize(ctx, pub_b, &xb);
	}

	const char *msg = "c-gnostr phase 1 roundtrip: the quick brown fox";
	unsigned char buf[4096];
	char *payload = NULL;
	ssize_t payload_len = 0;
	enum ndb_decrypt_result r =
		nip44_encrypt(ctx, sec_a, pub_b, (const unsigned char *)msg,
			      (uint16_t)strlen(msg), buf, sizeof(buf), &payload, &payload_len);
	if (r != 0 || !payload) {
		fprintf(stderr, "nip44_encrypt failed: %d\n", r);
		secp256k1_context_destroy(ctx);
		return 0;
	}

	unsigned char dbuf[4096];
	unsigned char *decrypted = NULL;
	uint16_t decrypted_len = 0;
	r = nip44_decrypt(ctx, pub_a, sec_b, payload, (int)payload_len,
			  dbuf, sizeof(dbuf), &decrypted, &decrypted_len);
	int ok = (r == 0 && decrypted && decrypted_len == strlen(msg) &&
		  memcmp(decrypted, msg, decrypted_len) == 0);
	if (!ok)
		fprintf(stderr, "nip44_decrypt failed: %d (len %u)\n", r, decrypted_len);

	/* payload/decrypted point into buf/dbuf — nothing to free */
	secp256k1_context_destroy(ctx);
	return ok;
}
