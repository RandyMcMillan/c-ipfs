#include "ipfs/crypto/chacha20.h"

#include <limits.h>
#include <string.h>

#include <openssl/evp.h>

int ipfs_chacha20_xor_ic(unsigned char *out, const unsigned char *in,
                         unsigned long long inlen, const unsigned char *nonce,
                         unsigned int counter, const unsigned char *key)
{
	if (inlen > INT_MAX)
		return 0;
	/* EVP_chacha20 (OpenSSL and BoringSSL alike): the 16-byte iv is the
	 * 32-bit little-endian block counter followed by the 96-bit nonce. */
	unsigned char iv[16];
	iv[0] = (unsigned char)(counter & 0xff);
	iv[1] = (unsigned char)((counter >> 8) & 0xff);
	iv[2] = (unsigned char)((counter >> 16) & 0xff);
	iv[3] = (unsigned char)((counter >> 24) & 0xff);
	memcpy(iv + 4, nonce, 12);

	EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
	if (!ctx)
		return 0;
	int ok = EVP_EncryptInit_ex(ctx, EVP_chacha20(), NULL, key, iv) == 1;
	int outl = 0;
	if (ok && inlen > 0)
		ok = EVP_EncryptUpdate(ctx, out, &outl, in, (int)inlen) == 1;
	EVP_CIPHER_CTX_free(ctx);
	return ok && (unsigned long long)outl == inlen;
}
