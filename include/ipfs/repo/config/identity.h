#ifndef __REPO_CONFIG_IDENTITY_H__
#define __REPO_CONFIG_IDENTITY_H__

#include <stdint.h>
#include <stddef.h>

#include "libp2p/crypto/key.h"
#include "libp2p/crypto/identity_key.h"
#include "libp2p/peer/peer.h"

struct Identity {
	struct Libp2pPeer* peer; // a Peer object
	struct Libp2pIdentityKey private_key; // type-tagged identity key box (RSA or ed25519)
};

/***
 * initializes a new keypair, and puts it in the Identity struct
 * @param identity the identity to fill
 * @param num_bits_for_keypair 0 (or <1024) generates an ed25519 keypair
 *        (kubo-compatible default); >=1024 generates an RSA keypair (legacy)
 * @returns true(1) on success, false(0) otherwise
 */
int repo_config_identity_init(struct Identity* identity, unsigned long num_bits_for_keypair);

/***
 * initializes a new ed25519 identity (the init default since the
 * type-tagged identity-key box landed; kubo-compatible peer ids)
 * @param identity the identity to fill
 * @returns true(1) on success, false(0) otherwise
 */
int repo_config_identity_init_ed25519(struct Identity* identity);

/***
 * Describe the identity's public key as a libp2p PublicKey struct pointing
 * INTO the identity box (do not free pub_key->data).
 * @param identity the identity to read
 * @param pub_key where to put the type/data/size triple
 * @returns true(1) on success
 */
int repo_config_identity_public_key(const struct Identity* identity, struct PublicKey* pub_key);

/***
 * Sign a message with the identity key. Dispatches on key_type: RSA via
 * libp2p_crypto_rsa_sign, ed25519 via libp2p_crypto_sign_ed25519 (64-byte sig).
 * The caller owns *sig_out (heap) and must free it.
 * @returns true(1) on success
 */
int repo_config_identity_sign(const struct Identity* identity, const uint8_t* msg, size_t msg_len,
                              unsigned char** sig_out, size_t* sig_len_out);

/***
 * Build the identity key from a base64 string of the protobuf-encoded
 * PrivateKey (as stored in the config file). Dispatches on the protobuf
 * key type: KEYTYPE_ED25519 (32-byte seed) or KEYTYPE_RSA (DER).
 * @param identity where to put the new struct
 * @param base64 the null terminated base 64 encoded private key protobuf
 * @returns true(1) on success
 */
int repo_config_identity_build_private_key(struct Identity* identity, const char* base64);

/***
 * Clears resources held by Identity without freeing the struct itself.
 * Used between retry attempts during key generation.
 * @param identity the identity to clear
 */
void repo_config_identity_clear(struct Identity* identity);

/***
 * Frees resources held by Identity
 * @param identity the identity that we're cleaning up
 * @returns true(0)
 */
int repo_config_identity_free(struct Identity* identity);

/***
 * Initializes a new identity struct that will need to be identity_free'd
 * @param identity the identity to allocate memory for
 * @returns true(1) on success
 */
int repo_config_identity_new(struct Identity** identity);

#endif /* identity_h */
