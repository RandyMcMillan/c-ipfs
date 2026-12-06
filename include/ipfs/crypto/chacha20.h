#pragma once

/**
 * Raw ChaCha20 stream (IETF variant: 96-bit nonce, 32-bit block counter).
 * Wraps EVP_chacha20, which both BoringSSL and OpenSSL provide, so the
 * same call works in either build flavor. This is the one primitive
 * nostril's nip44 pulled from libsodium — absorbed so libsodium never
 * enters this tree.
 */

/**
 * XOR the stream over `in` into `out` (in-place allowed), starting at
 * block counter `counter`. `nonce` is 12 bytes, `key` is 32 bytes.
 * Returns 1 on success, 0 on failure.
 */
int ipfs_chacha20_xor_ic(unsigned char *out, const unsigned char *in,
                         unsigned long long inlen, const unsigned char *nonce,
                         unsigned int counter, const unsigned char *key);
