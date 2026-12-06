#pragma once

/**
 * NIP-04 legacy encrypted DMs (kind 4): AES-256-CBC with the raw secp256k1
 * ECDH x-coordinate as key, random 16-byte IV, content serialized as
 * base64(ciphertext)?iv=base64(iv). Deprecated upstream in favor of NIP-44
 * but still the interop baseline (nostril --dm, most clients).
 */

/**
 * Encrypt `plaintext` from `seckey` (32B) to `pubkey` (32B x-only).
 * `out` receives the malloc'd "b64?iv=b64" string (caller frees).
 * Returns 1 on success, 0 on failure.
 */
int ipfs_nostr_nip04_encrypt(void *secp_ctx, const unsigned char *seckey,
                             const unsigned char *pubkey_xonly,
                             const char *plaintext, char **out);

/**
 * Decrypt a "b64?iv=b64" NIP-04 payload from `pubkey` (32B x-only, the
 * sender) with `seckey` (32B, the receiver). `out` receives the malloc'd
 * NUL-terminated plaintext (caller frees). Returns 1 on success.
 */
int ipfs_nostr_nip04_decrypt(void *secp_ctx, const unsigned char *seckey,
                             const unsigned char *pubkey_xonly,
                             const char *payload, char **out);
