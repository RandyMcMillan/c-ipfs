/**
 * an "Identity"
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ipfs/repo/config/identity.h"
#include "libp2p/crypto/rsa.h"
#include "libp2p/crypto/peerutils.h"
#include "libp2p/crypto/encoding/base64.h"
#include "libp2p/crypto/encoding/x509.h"
#include "libp2p/crypto/key.h"
#include "libp2p/crypto/identity_key.h"

/**
 * Describe the identity's public key as a libp2p PublicKey struct pointing
 * INTO the identity box (do not free pub_key->data).
 * @param identity the identity to read
 * @param pub_key where to put the type/data/size triple
 * @returns true(1) on success
 */
int repo_config_identity_public_key(const struct Identity* identity, struct PublicKey* pub_key) {
	if (identity == NULL || pub_key == NULL)
		return 0;
	memset(pub_key, 0, sizeof(*pub_key));
	if (identity->private_key.key_type == KEYTYPE_ED25519) {
		pub_key->type = KEYTYPE_ED25519;
		pub_key->data = (unsigned char*)identity->private_key.ed25519.pub;
		pub_key->data_size = 32;
		return 1;
	}
	if (identity->private_key.rsa.public_key_der == NULL || identity->private_key.rsa.public_key_length == 0)
		return 0;
	pub_key->type = KEYTYPE_RSA;
	pub_key->data = (unsigned char*)identity->private_key.rsa.public_key_der;
	pub_key->data_size = identity->private_key.rsa.public_key_length;
	return 1;
}

/**
 * Sign a message with the identity key. Dispatches on key_type.
 * The caller owns *sig_out (heap) and must free it.
 * @returns true(1) on success
 */
int repo_config_identity_sign(const struct Identity* identity, const uint8_t* msg, size_t msg_len,
                              unsigned char** sig_out, size_t* sig_len_out) {
	if (identity == NULL || msg == NULL || sig_out == NULL || sig_len_out == NULL)
		return 0;
	if (identity->private_key.key_type == KEYTYPE_ED25519) {
		unsigned char* sig = (unsigned char*)malloc(64);
		if (sig == NULL)
			return 0;
		if (!libp2p_crypto_sign_ed25519(identity->private_key.ed25519.seed, msg, msg_len, sig)) {
			free(sig);
			return 0;
		}
		*sig_out = sig;
		*sig_len_out = 64;
		return 1;
	}
	return libp2p_crypto_rsa_sign((struct RsaPrivateKey*)&identity->private_key.rsa,
	                              (const char*)msg, msg_len, sig_out, sig_len_out);
}

/**
 * Builds the Peer ID using the private key, and places it in the identity->peer_id
 * @param identity Where to get the public key material
 * @returns true(1) on success
 */
int repo_config_identity_build_peer_id(struct Identity* identity) {

	struct PublicKey public_key;
	if (!repo_config_identity_public_key(identity, &public_key))
		return 0;
	if (identity->peer == NULL)
		identity->peer = libp2p_peer_new();
	if (identity->peer->id != NULL) {
		free(identity->peer->id);
		identity->peer->id = NULL;
	}
	if (!libp2p_crypto_public_key_to_peer_id(&public_key, &identity->peer->id))
		return 0;
	identity->peer->id_size = strlen(identity->peer->id);
	return 1;
}

/***
 * public methods
 */

/***
 * Initializes a new Identity. NOTE: This builds a new private/public key pair.
 * num_bits_for_keypair == 0 (or <1024) generates ed25519 (the default);
 * >= 1024 generates RSA (legacy repos/tests).
 * @param identity the identity to fill
 * @param num_bits_for_keypair the number of bits for an RSA keypair, or 0 for ed25519
 * @returns true(1) on success, false(0) otherwise
 */
int repo_config_identity_init(struct Identity* identity, unsigned long num_bits_for_keypair) {
	// start from a clean, type-tagged box (a zeroed box is KEYTYPE_RSA)
	memset(&identity->private_key, 0, sizeof(identity->private_key));

	if (num_bits_for_keypair < 1024) {
		identity->private_key.key_type = KEYTYPE_ED25519;
		if (!libp2p_crypto_ed25519_keypair(identity->private_key.ed25519.seed,
		                                   identity->private_key.ed25519.pub))
			return 0;
	} else {
		identity->private_key.key_type = KEYTYPE_RSA;
		if (!libp2p_crypto_rsa_generate_keypair(&(identity->private_key.rsa), num_bits_for_keypair))
			return 0;
	}

	if (!repo_config_identity_build_peer_id(identity)) {
		repo_config_identity_clear(identity);
		return 0;
	}

	return 1;
}

int repo_config_identity_init_ed25519(struct Identity* identity) {
	return repo_config_identity_init(identity, 0);
}

int repo_config_identity_new(struct Identity** identity) {
	*identity = (struct Identity*)malloc(sizeof(struct Identity));
	if (*identity == NULL)
		return 0;

	memset(*identity, 0, sizeof(struct Identity));

	(*identity)->peer = NULL;

	return 1;
}

void repo_config_identity_clear(struct Identity* identity) {
	if (identity == NULL)
		return;
	/* only the RSA member owns heap buffers; ed25519 is inline bytes */
	if (identity->private_key.key_type == KEYTYPE_RSA) {
		if (identity->private_key.rsa.public_key_der != NULL) {
			free(identity->private_key.rsa.public_key_der);
			identity->private_key.rsa.public_key_der = NULL;
			identity->private_key.rsa.public_key_length = 0;
		}
		if (identity->private_key.rsa.der != NULL) {
			free(identity->private_key.rsa.der);
			identity->private_key.rsa.der = NULL;
			identity->private_key.rsa.der_length = 0;
		}
	}
	memset(&identity->private_key, 0, sizeof(identity->private_key));
	if (identity->peer != NULL) {
		libp2p_peer_free(identity->peer);
		identity->peer = NULL;
	}
}

int repo_config_identity_free(struct Identity* identity) {
	if (identity != NULL) {
		repo_config_identity_clear(identity);
		free(identity);
	}
	return 1;
}

/***
 * Build the identity key from a base64 string of the protobuf-encoded
 * PrivateKey (config LOAD path). Dispatches on the protobuf key type.
 * @param identity where to put the new struct
 * @param base64 the null terminated base 64 encoded private key protobuf
 * @returns true(1) on success
 */
int repo_config_identity_build_private_key(struct Identity* identity, const char* base64) {
	size_t decoded_size = libp2p_crypto_encoding_base64_decode_size(strlen(base64));
	unsigned char decoded[decoded_size];

	int retVal = libp2p_crypto_encoding_base64_decode((unsigned char*)base64, strlen(base64), decoded, decoded_size, &decoded_size);
	if (retVal == 0)
		return 0;

	// now we have a protobuf'd struct PrivateKey. Unprotobuf it
	struct PrivateKey* priv_key;
	if (!libp2p_crypto_private_key_protobuf_decode(decoded, decoded_size, &priv_key))
			return 0;

	// reset the box before filling it (a zeroed box reads as KEYTYPE_RSA)
	memset(&identity->private_key, 0, sizeof(identity->private_key));

	if (priv_key->type == KEYTYPE_ED25519) {
		// kubo stores the 32-byte seed as the key material; the public key
		// is derived at load.
		if (priv_key->data == NULL || priv_key->data_size != 32) {
			libp2p_crypto_private_key_free(priv_key);
			return 0;
		}
		identity->private_key.key_type = KEYTYPE_ED25519;
		memcpy(identity->private_key.ed25519.seed, priv_key->data, 32);
		if (!libp2p_crypto_ed25519_pubkey_from_seed(identity->private_key.ed25519.seed,
		                                            identity->private_key.ed25519.pub)) {
			libp2p_crypto_private_key_free(priv_key);
			return 0;
		}
		libp2p_crypto_private_key_free(priv_key);
		return repo_config_identity_build_peer_id(identity);
	}

	if (priv_key->type != KEYTYPE_RSA) {
		libp2p_crypto_private_key_free(priv_key);
		return 0;
	}

	// RSA: convert DER to RsaPrivateKey
	identity->private_key.key_type = KEYTYPE_RSA;
	retVal = libp2p_crypto_encoding_x509_der_to_private_key(priv_key->data, priv_key->data_size, &identity->private_key.rsa);
	libp2p_crypto_private_key_free(priv_key);
	if (retVal == 0)
		return 0;

	// now build the private key DER
	retVal = libp2p_crypto_rsa_private_key_fill_public_key(&identity->private_key.rsa);
	if (retVal == 0)
		return 0;

	// now build PeerID
	retVal = repo_config_identity_build_peer_id(identity);

	return retVal;
}
