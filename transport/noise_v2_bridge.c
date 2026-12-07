#include <stdlib.h>
#include <string.h>

#include "libp2p/net/stream.h"
#include "libp2p/net/tcp.h"
#include "libp2p/conn/noise.h"
#include "libp2p/utils/logger.h"
#include "libp2p/utils/debug.h"
#include "libp2p/crypto/rsa.h"
#include "libp2p/crypto/key.h"
#include "libp2p/crypto/identity_key.h"
#include "ipfs/crypto/verify.h"
/* v2 crypto module (c-libp2p/v2/src/crypto/verify.c, linked before -lp2p). */
extern int libp2p_crypto_verify_secp256k1(const uint8_t *pubkey, size_t pubkey_len,
                                          const uint8_t *msg, size_t msg_len,
                                          const uint8_t *sig, size_t sig_len);
extern int libp2p_crypto_verify_ecdsa_p256(const uint8_t *pubkey, size_t pubkey_len,
                                           const uint8_t *msg, size_t msg_len,
                                           const uint8_t *sig, size_t sig_len);
#include "ipfs/transport/stream.h"
#include "ipfs/transport/stream_bridge.h"
#include "ipfs/transport/v2_stream_wrapper.h"
#include "ipfs/transport/noise_v2_bridge.h"

/* ============================================================================
 * Identity Callbacks for Noise Handshake Payload
 *
 * private_key is the type-tagged struct Libp2pIdentityKey* box (the v2 noise
 * and TLS APIs pass &Identity.private_key). Dispatch on key_type: ed25519
 * nodes (the init default) carry {KEYTYPE_ED25519, pub32} identity keys;
 * legacy RSA repos keep the DER-based path via &box.rsa.
 * ============================================================================ */

static int noise_rsa_get_identity_key(void *private_key, uint8_t **out_key, size_t *out_len) {
    struct Libp2pIdentityKey *k = (struct Libp2pIdentityKey *)private_key;
    if (!k)
        return 0;

    struct PublicKey pubkey;
    memset(&pubkey, 0, sizeof(pubkey));
    if (k->key_type == KEYTYPE_ED25519) {
        pubkey.type = KEYTYPE_ED25519;
        pubkey.data = (unsigned char *)k->ed25519.pub;
        pubkey.data_size = 32;
    } else {
        struct RsaPrivateKey *rsa = &k->rsa;
        if (!rsa->public_key_der || rsa->public_key_length == 0)
            return 0;
        pubkey.type = KEYTYPE_RSA;
        pubkey.data = (unsigned char *)rsa->public_key_der;
        pubkey.data_size = rsa->public_key_length;
    }

    size_t needed = libp2p_crypto_public_key_protobuf_encode_size(&pubkey);
    unsigned char *buf = malloc(needed);
    if (!buf)
        return 0;

    size_t written = 0;
    if (!libp2p_crypto_public_key_protobuf_encode(&pubkey, buf, needed, &written)) {
        free(buf);
        return 0;
    }

    *out_key = buf;
    *out_len = written;
    return 1;
}

#define NOISE_SIG_PREFIX "noise-libp2p-static-key:"
#define NOISE_SIG_PREFIX_LEN 24

static int noise_rsa_sign(void *private_key, const uint8_t *data, size_t data_len,
                          uint8_t **out_sig, size_t *out_len) {
    struct Libp2pIdentityKey *k = (struct Libp2pIdentityKey *)private_key;
    if (!k)
        return 0;

    char *to_sign = (char *)malloc(NOISE_SIG_PREFIX_LEN + data_len);
    if (!to_sign)
        return 0;

    memcpy(to_sign, NOISE_SIG_PREFIX, NOISE_SIG_PREFIX_LEN);
    memcpy(to_sign + NOISE_SIG_PREFIX_LEN, data, data_len);

    int ret = 0;
    unsigned char *sig = NULL;
    size_t sig_len = 0;
    if (k->key_type == KEYTYPE_ED25519) {
        sig = (unsigned char *)malloc(64);
        if (sig && libp2p_crypto_sign_ed25519(k->ed25519.seed, (const uint8_t *)to_sign,
                                              NOISE_SIG_PREFIX_LEN + data_len, sig)) {
            sig_len = 64;
            ret = 1;
        } else {
            free(sig);
            sig = NULL;
        }
    } else {
        ret = libp2p_crypto_rsa_sign(&k->rsa, to_sign, NOISE_SIG_PREFIX_LEN + data_len, &sig, &sig_len);
    }
    free(to_sign);
    if (!ret)
        return 0;

    *out_sig = sig;
    *out_len = sig_len;
    return 1;
}

static int noise_rsa_verify(const uint8_t *identity_key, size_t identity_key_len,
                            const uint8_t *data, size_t data_len,
                            const uint8_t *sig, size_t sig_len) {
    (void)sig_len;

    struct PublicKey *pubkey = NULL;
    if (!libp2p_crypto_public_key_protobuf_decode((unsigned char *)identity_key, identity_key_len, &pubkey))
        return 0;

    if (!pubkey || !pubkey->data) {
        if (pubkey) libp2p_crypto_public_key_free(pubkey);
        return 0;
    }

    if (pubkey->type == KEYTYPE_ED25519) {
        unsigned char *to_verify = (unsigned char *)malloc(NOISE_SIG_PREFIX_LEN + data_len);
        if (!to_verify) {
            libp2p_crypto_public_key_free(pubkey);
            return 0;
        }
        memcpy(to_verify, NOISE_SIG_PREFIX, NOISE_SIG_PREFIX_LEN);
        memcpy(to_verify + NOISE_SIG_PREFIX_LEN, data, data_len);
        int ret = ipfs_crypto_verify_ed25519(pubkey->data, pubkey->data_size,
                                              to_verify, NOISE_SIG_PREFIX_LEN + data_len,
                                              sig, sig_len);
        free(to_verify);
        libp2p_crypto_public_key_free(pubkey);
        return ret;
    }

    /* libp2p key types 2 (secp256k1) and 3 (ecdsa/P-256): DER ECDSA over
     * SHA-256 of the prefixed payload; verified via the v2 crypto module. */
    if (pubkey->type == KEYTYPE_SECP256K1 || pubkey->type == KEYTYPE_ECDSA) {
        unsigned char *to_verify = (unsigned char *)malloc(NOISE_SIG_PREFIX_LEN + data_len);
        if (!to_verify) {
            libp2p_crypto_public_key_free(pubkey);
            return 0;
        }
        memcpy(to_verify, NOISE_SIG_PREFIX, NOISE_SIG_PREFIX_LEN);
        memcpy(to_verify + NOISE_SIG_PREFIX_LEN, data, data_len);
        int ret = (pubkey->type == KEYTYPE_SECP256K1)
            ? libp2p_crypto_verify_secp256k1(pubkey->data, pubkey->data_size,
                                             to_verify, NOISE_SIG_PREFIX_LEN + data_len,
                                             sig, sig_len)
            : libp2p_crypto_verify_ecdsa_p256(pubkey->data, pubkey->data_size,
                                              to_verify, NOISE_SIG_PREFIX_LEN + data_len,
                                              sig, sig_len);
        free(to_verify);
        libp2p_crypto_public_key_free(pubkey);
        return ret;
    }

    if (pubkey->type != KEYTYPE_RSA) {
        libp2p_crypto_public_key_free(pubkey);
        return 0;
    }

    struct RsaPublicKey rsa_pub;
    memset(&rsa_pub, 0, sizeof(rsa_pub));
    rsa_pub.der = pubkey->data;
    rsa_pub.der_length = pubkey->data_size;

    unsigned char *to_verify = (unsigned char *)malloc(NOISE_SIG_PREFIX_LEN + data_len);
    if (!to_verify) {
        libp2p_crypto_public_key_free(pubkey);
        return 0;
    }

    memcpy(to_verify, NOISE_SIG_PREFIX, NOISE_SIG_PREFIX_LEN);
    memcpy(to_verify + NOISE_SIG_PREFIX_LEN, data, data_len);

    int ret = libp2p_crypto_rsa_verify(&rsa_pub, to_verify, NOISE_SIG_PREFIX_LEN + data_len, sig);
    free(to_verify);
    libp2p_crypto_public_key_free(pubkey);
    return ret;
}

static void noise_rsa_free_buffer(uint8_t *buf) {
    free(buf);
}

static const noise_identity_callbacks_t noise_rsa_callbacks = {
    .get_identity_key = noise_rsa_get_identity_key,
    .sign = noise_rsa_sign,
    .verify = noise_rsa_verify,
    .free_buffer = noise_rsa_free_buffer,
};

const noise_identity_callbacks_t *ipfs_noise_rsa_callbacks(void) {
    return &noise_rsa_callbacks;
}

/* ============================================================================
 * Identity Callbacks for libp2p TLS 1.3 SignedKey Extension
 *
 * Same box contract as the noise callbacks above: the QUIC stack hands
 * &Identity.private_key to the v2 TLS layer, which forwards it here.
 * ============================================================================ */

static int tls_rsa_get_identity_key(void *private_key, uint8_t **out_key, size_t *out_len) {
    return noise_rsa_get_identity_key(private_key, out_key, out_len);
}

static int tls_rsa_sign(void *private_key, const uint8_t *data, size_t data_len,
                        uint8_t **out_sig, size_t *out_len) {
    struct Libp2pIdentityKey *k = (struct Libp2pIdentityKey *)private_key;
    if (!k)
        return 0;
    if (k->key_type == KEYTYPE_ED25519) {
        unsigned char *sig = (unsigned char *)malloc(64);
        if (!sig)
            return 0;
        if (!libp2p_crypto_sign_ed25519(k->ed25519.seed, data, data_len, sig)) {
            free(sig);
            return 0;
        }
        *out_sig = sig;
        *out_len = 64;
        return 1;
    }
    return libp2p_crypto_rsa_sign(&k->rsa, (const char *)data, data_len, out_sig, out_len);
}

static int tls_rsa_verify(const uint8_t *identity_key, size_t identity_key_len,
                          const uint8_t *data, size_t data_len,
                          const uint8_t *sig, size_t sig_len) {
    DBG_SCOPE("tls_verify", "tls_rsa_verify: identity_key_len=%zu data_len=%zu sig_len=%zu\n",
              identity_key_len, data_len, sig_len);
    struct PublicKey *pubkey = NULL;
    if (!libp2p_crypto_public_key_protobuf_decode((unsigned char *)identity_key, identity_key_len, &pubkey)) {
        DBG_SCOPE("tls_verify", "failed to decode identity public key\n");
        return 0;
    }
    if (!pubkey || !pubkey->data) {
        if (pubkey) libp2p_crypto_public_key_free(pubkey);
        DBG_SCOPE("tls_verify", "identity public key empty\n");
        return 0;
    }

    DBG_SCOPE("tls_verify", "identity key type=%d data_size=%zu\n", pubkey->type, pubkey->data_size);

    int ret = 0;
    if (pubkey->type == KEYTYPE_ED25519) {
        ret = ipfs_crypto_verify_ed25519(pubkey->data, pubkey->data_size,
                                         data, data_len, sig, sig_len);
    } else if (pubkey->type == KEYTYPE_RSA) {
        struct RsaPublicKey rsa_pub;
        memset(&rsa_pub, 0, sizeof(rsa_pub));
        rsa_pub.der = pubkey->data;
        rsa_pub.der_length = pubkey->data_size;
        ret = libp2p_crypto_rsa_verify(&rsa_pub, data, data_len, sig);
    } else {
        DBG_SCOPE("tls_verify", "unsupported identity key type=%d\n", pubkey->type);
    }

    DBG_SCOPE("tls_verify", "tls_rsa_verify result=%d\n", ret);
    libp2p_crypto_public_key_free(pubkey);
    return ret;
}

static const noise_identity_callbacks_t tls_rsa_callbacks = {
    .get_identity_key = tls_rsa_get_identity_key,
    .sign = tls_rsa_sign,
    .verify = tls_rsa_verify,
    .free_buffer = noise_rsa_free_buffer,
};

const noise_identity_callbacks_t *ipfs_tls_rsa_callbacks(void) {
    return &tls_rsa_callbacks;
}

/* ============================================================================
 * Bridge Functions
 * ============================================================================ */

struct Stream *ipfs_noise_handshake_legacy(struct Stream *legacy_raw_stream,
                                            void *private_key,
                                            const noise_identity_callbacks_t *callbacks) {
    if (!legacy_raw_stream) {
        libp2p_logger_error("noise_bridge", "NULL legacy stream passed to Noise handshake\n");
        return NULL;
    }

    /* 1. Wrap legacy stream as v2 stream */
    struct Libp2pV2Stream *v2_raw = ipfs_v2_stream_from_legacy(legacy_raw_stream);
    if (!v2_raw) {
        libp2p_logger_error("noise_bridge", "Failed to wrap legacy stream for v2\n");
        return NULL;
    }

    /* 2. Run v2 Noise handshake (raw — caller must have already negotiated
     *    `/noise` over multistream). */
    struct Libp2pV2Stream *v2_noise = libp2p_noise_handshake_raw(v2_raw, private_key, NULL, callbacks);
    if (!v2_noise) {
        libp2p_logger_error("noise_bridge", "Noise handshake failed\n");
        ipfs_v2_stream_wrapper_free(v2_raw);
        return NULL;
    }

    /* 3. v2_raw is now owned by v2_noise via nctx->raw_stream; it will be
     *    closed and freed when the noise stream is closed. */
    (void)v2_raw;

    /* 4. Wrap v2 noise stream as libp2p_stream_t */
    libp2p_stream_t *lstream = ipfs_v2_stream_wrap(v2_noise);
    if (!lstream) {
        libp2p_logger_error("noise_bridge", "Failed to wrap v2 noise stream\n");
        if (v2_noise->close)
            v2_noise->close(v2_noise);
        return NULL;
    }

    /* 5. Bridge libp2p_stream_t back to legacy Stream (multiaddr without a
     * /noise suffix: "noise" is not a multiaddr protocol and made the parser
     * fail with "No such protocol: noise"). */
    struct Stream *legacy_noise = ipfs_transport_stream_bridge_new(lstream, "/ip4/127.0.0.1/tcp/0");
    if (!legacy_noise) {
        libp2p_logger_error("noise_bridge", "Failed to bridge noise stream to legacy\n");
        lstream->close(lstream);
        return NULL;
    }

    /* Wire parent_stream so handle_upgrade propagates to the raw TCP stream,
     * which updates session_context->default_stream for yamux. */
    legacy_noise->parent_stream = legacy_raw_stream;

    libp2p_logger_info("noise_bridge", "Noise handshake completed and bridged to legacy stream\n");
    return legacy_noise;
}

struct Stream *ipfs_noise_handshake_legacy_2arg(struct Stream *legacy_raw_stream,
                                                 void *private_key) {
    return ipfs_noise_handshake_legacy(legacy_raw_stream, private_key, &noise_rsa_callbacks);
}
