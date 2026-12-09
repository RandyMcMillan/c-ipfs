#include "ipfs/nostr/nip04.h"

#include <stdlib.h>
#include <string.h>

#include <secp256k1.h>
#include <secp256k1_ecdh.h>

#include "ipfs/crypto/aes.h"
#include "ipfs/crypto/base64.h"
#include "ipfs/crypto/random.h"

/* secp256k1_ecdh's NULL hashfn is sha256(compressed point); NIP-04 wants
 * the RAW x coordinate — same copyx trick as nip44.c. */
static int copyx(unsigned char *output, const unsigned char *x,
                 const unsigned char *y, void *data)
{
	(void)y; (void)data;
	memcpy(output, x, 32);
	return 1;
}

/* shared x-coordinate, the NIP-04 key: prepend the compression prefix to
 * the x-only pubkey (same trick as nip44) and take ECDH's x output. */
static int nip04_shared_secret(void *ctx, const unsigned char *seckey,
                               const unsigned char *pubkey_xonly,
                               unsigned char out[32])
{
	secp256k1_pubkey parsed;
	unsigned char compressed[33];
	compressed[0] = 2;
	memcpy(&compressed[1], pubkey_xonly, 32);
	if (!secp256k1_ec_pubkey_parse((secp256k1_context *)ctx, &parsed,
				       compressed, sizeof(compressed)))
		return 0;
	return secp256k1_ecdh((secp256k1_context *)ctx, out, &parsed, seckey,
			      copyx, NULL) == 1;
}

int ipfs_nostr_nip04_encrypt(void *secp_ctx, const unsigned char *seckey,
                             const unsigned char *pubkey_xonly,
                             const char *plaintext, char **out)
{
	unsigned char key[32], iv[16];
	if (!nip04_shared_secret(secp_ctx, seckey, pubkey_xonly, key))
		return 0;
	if (!fill_random(iv, sizeof(iv)))
		return 0;

	/* PKCS7 pad to a 16-byte boundary (always adds 1..16 bytes) */
	size_t inl = strlen(plaintext);
	size_t padded = (inl / 16 + 1) * 16;
	unsigned char *buf = malloc(padded);
	if (!buf)
		return 0;
	memcpy(buf, plaintext, inl);
	memset(buf + inl, (int)(padded - inl), padded - inl);

	struct AES_ctx ctx;
	AES_init_ctx_iv(&ctx, key, iv);
	AES_CBC_encrypt_buffer(&ctx, buf, padded);

	size_t b64_cap = ((padded + 2) / 3) * 4 + 1;
	size_t iv_b64_cap = ((16 + 2) / 3) * 4 + 1;
	char *b64 = malloc(b64_cap);
	char *iv_b64 = malloc(iv_b64_cap);
	if (!b64 || !iv_b64) {
		free(buf); free(b64); free(iv_b64);
		return 0;
	}
	if (base64_encode(b64, b64_cap, (const char *)buf, padded) < 0) {
		free(buf); free(b64); free(iv_b64);
		return 0;
	}
	if (base64_encode(iv_b64, iv_b64_cap, (const char *)iv, 16) < 0) {
		free(buf); free(b64); free(iv_b64);
		return 0;
	}

	size_t total = strlen(b64) + 4 + strlen(iv_b64) + 1;
	*out = malloc(total);
	if (*out)
		snprintf(*out, total, "%s?iv=%s", b64, iv_b64);
	free(buf); free(b64); free(iv_b64);
	return *out != NULL;
}

int ipfs_nostr_nip04_decrypt(void *secp_ctx, const unsigned char *seckey,
                             const unsigned char *pubkey_xonly,
                             const char *payload, char **out)
{
	const char *iv_mark = strstr(payload, "?iv=");
	if (!iv_mark)
		return 0;
	size_t ct_b64_len = (size_t)(iv_mark - payload);
	const char *iv_b64 = iv_mark + 4;

	unsigned char key[32];
	if (!nip04_shared_secret(secp_ctx, seckey, pubkey_xonly, key))
		return 0;

	size_t ct_cap = (ct_b64_len / 4) * 3 + 3;
	unsigned char *ct = malloc(ct_cap);
	/* 32, not 16: ccan's base64_decode writes padding-inclusive bytes and
	 * fails with EOVERFLOW when destlen is below decoded_length(srclen),
	 * even though the real IV is 16 bytes. */
	unsigned char iv[32];
	if (!ct)
		return 0;
	char *ct_b64 = malloc(ct_b64_len + 1);
	if (!ct_b64) { free(ct); return 0; }
	memcpy(ct_b64, payload, ct_b64_len);
	ct_b64[ct_b64_len] = '\0';

	ssize_t ct_len = base64_decode((char *)ct, ct_cap, ct_b64, ct_b64_len);
	ssize_t iv_len = base64_decode((char *)iv, sizeof(iv), iv_b64, strlen(iv_b64));
	free(ct_b64);
	if (ct_len <= 0 || iv_len != 16 || (ct_len % 16) != 0) {
		free(ct);
		return 0;
	}

	struct AES_ctx ctx;
	AES_init_ctx_iv(&ctx, key, iv);
	AES_CBC_decrypt_buffer(&ctx, ct, (size_t)ct_len);

	/* strip PKCS7 */
	int pad = ct[ct_len - 1];
	if (pad < 1 || pad > 16 || pad > ct_len) {
		free(ct);
		return 0;
	}
	ct_len -= pad;
	ct[ct_len] = '\0';
	*out = (char *)ct;
	return 1;
}
