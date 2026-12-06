#pragma once

/* Known-answer tests for the absorbed crypto primitives, against the
 * published vectors — not just roundtrips. Constants verified against
 * python's hmac/hashlib and `openssl enc` before embedding.
 *
 *   HMAC-SHA-256: RFC 4231 test cases 1, 2, 6
 *   HKDF-SHA-256: RFC 5869 test cases 1 and 3
 *   AES-256-CBC:  NIST SP 800-38A F.2.5 (first two blocks)
 *   base64:       RFC 4648 §10 ("foobar" family, encode + decode)
 *
 * chacha20 (RFC 8439) and BIP340 schnorr vectors live in
 * test_chacha20_nip44.h and test_secp256k1_nostril.h respectively. */

#include <string.h>

#include "ipfs/crypto/aes.h"
#include "ipfs/crypto/base64.h"
#include "ipfs/crypto/hkdf_sha256.h"
#include "ipfs/crypto/hmac_sha256.h"

static int hexeq(const unsigned char *got, const char *want_hex, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		unsigned int b;
		sscanf(want_hex + 2 * i, "%2x", &b);
		if (got[i] != (unsigned char)b)
			return 0;
	}
	return 1;
}

int test_hmac_sha256_rfc4231(void)
{
	struct hmac_sha256 h;
	int ok = 1;

	unsigned char key1[20];
	memset(key1, 0x0b, sizeof(key1));
	hmac_sha256(&h, key1, sizeof(key1), "Hi There", 8);
	ok &= hexeq(h.sha.u.u8, "b0344c61d8db38535ca8afceaf0bf12b"
			    "881dc200c9833da726e9376c2e32cff7", 32);

	hmac_sha256(&h, "Jefe", 4, "what do ya want for nothing?", 28);
	ok &= hexeq(h.sha.u.u8, "5bdcc146bf60754e6a042426089575c7"
			    "5a003f089d2739839dec58b964ec3843", 32);

	unsigned char key6[131];
	memset(key6, 0xaa, sizeof(key6));
	hmac_sha256(&h, key6, sizeof(key6),
		    "Test Using Larger Than Block-Size Key - Hash Key First", 54);
	ok &= hexeq(h.sha.u.u8, "60e431591ee0b67f0d8a26aacbf5b77f"
			    "8e0bc6213728c5140546040f0ee37f54", 32);

	if (!ok)
		fprintf(stderr, "hmac-sha256 RFC4231 vector mismatch\n");
	return ok;
}

int test_hkdf_sha256_rfc5869(void)
{
	unsigned char okm[42];
	int ok = 1;

	/* case 1: ikm 22x0x0b, salt 000102..0c, info f0f1..f9, L=42 */
	unsigned char ikm[22];
	memset(ikm, 0x0b, sizeof(ikm));
	unsigned char salt1[13];
	for (int i = 0; i < 13; i++) salt1[i] = (unsigned char)i;
	unsigned char info1[10];
	for (int i = 0; i < 10; i++) info1[i] = (unsigned char)(0xf0 + i);
	hkdf_sha256(okm, sizeof(okm), salt1, sizeof(salt1),
		    ikm, sizeof(ikm), info1, sizeof(info1));
	ok &= hexeq(okm, "3cb25f25faacd57a90434f64d0362f2a"
			 "2d2d0a90cf1a5a4c5db02d56ecc4c5bf"
			 "34007208d5b887185865", 42);

	/* case 3: zero-length salt and info */
	hkdf_sha256(okm, sizeof(okm), NULL, 0, ikm, sizeof(ikm), NULL, 0);
	ok &= hexeq(okm, "8da4e775a563c18f715f802a063c5a31"
			 "b8a11f5c5ee1879ec3454e5f3c738d2d"
			 "9d201395faa4b61a96c8", 42);

	if (!ok)
		fprintf(stderr, "hkdf-sha256 RFC5869 vector mismatch\n");
	return ok;
}

int test_aes256_cbc_nist(void)
{
	/* NIST SP 800-38A F.2.5 CBC-AES256, blocks 1-2 */
	static const char *key_hex =
		"603deb1015ca71be2b73aef0857d7781"
		"1f352c073b6108d72d9810a30914dff4";
	static const char *iv_hex = "000102030405060708090a0b0c0d0e0f";
	static const char *pt_hex =
		"6bc1bee22e409f96e93d7e117393172a"
		"ae2d8a571e03ac9c9eb76fac45af8e51";
	static const char *ct_hex =
		"f58c4c04d6e5f1ba779eabfb5f7bfbd6"
		"9cfc4e967edb808d679f777bc6702c7d";

	unsigned char key[32], iv[16], buf[32];
	for (int i = 0; i < 32; i++) sscanf(key_hex + 2 * i, "%2hhx", &key[i]);
	for (int i = 0; i < 16; i++) sscanf(iv_hex + 2 * i, "%2hhx", &iv[i]);
	for (int i = 0; i < 32; i++) sscanf(pt_hex + 2 * i, "%2hhx", &buf[i]);

	struct AES_ctx ctx;
	AES_init_ctx_iv(&ctx, key, iv);
	AES_CBC_encrypt_buffer(&ctx, buf, sizeof(buf));

	if (!hexeq(buf, ct_hex, 32)) {
		fprintf(stderr, "aes-256-cbc NIST vector mismatch\n");
		return 0;
	}
	return 1;
}

int test_base64_rfc4648(void)
{
	static const struct { const char *raw, *b64; } cases[] = {
		{ "", "" },
		{ "f", "Zg==" },
		{ "fo", "Zm8=" },
		{ "foo", "Zm9v" },
		{ "foob", "Zm9vYg==" },
		{ "fooba", "Zm9vYmE=" },
		{ "foobar", "Zm9vYmFy" },
	};
	int ok = 1;
	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		char enc[32];
		ssize_t el = base64_encode(enc, sizeof(enc), cases[i].raw,
					   strlen(cases[i].raw));
		if (el < 0 || (size_t)el != strlen(cases[i].b64) ||
		    memcmp(enc, cases[i].b64, (size_t)el) != 0) {
			fprintf(stderr, "base64 encode mismatch for '%s'\n", cases[i].raw);
			ok = 0;
			continue;
		}
		char dec[32];
		ssize_t dl = base64_decode(dec, sizeof(dec), cases[i].b64,
					   strlen(cases[i].b64));
		if (dl < 0 || (size_t)dl != strlen(cases[i].raw) ||
		    memcmp(dec, cases[i].raw, (size_t)dl) != 0) {
			fprintf(stderr, "base64 decode mismatch for '%s'\n", cases[i].b64);
			ok = 0;
		}
	}
	return ok;
}
