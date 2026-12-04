#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

#include "ipfs/namesys/verify.h"
#include "ipfs/crypto/verify.h"
#include "libp2p/crypto/rsa.h"
#include "libp2p/crypto/key.h"

/**
 * Read a protobuf varint from a buffer.
 */
static int read_varint64(const uint8_t **buf, size_t *len, uint64_t *val) {
    *val = 0;
    uint32_t shift = 0;
    while (*len > 0) {
        uint8_t byte = **buf;
        (*buf)++;
        (*len)--;
        *val |= ((uint64_t)(byte & 0x7F)) << shift;
        if ((byte & 0x80) == 0) return 1;
        shift += 7;
        if (shift >= 64) return 0;
    }
    return 0;
}

/**
 * Parse a libp2p PublicKey protobuf:
 * Field 1: KeyType (varint)
 * Field 2: Data (bytes)
 */
static int parse_libp2p_pubkey(const uint8_t *buf, size_t len, struct IpnsVerifyEntry *entry) {
    const uint8_t *ptr = buf;
    size_t rem = len;

    while (rem > 0) {
        uint64_t tag = 0;
        if (!read_varint64(&ptr, &rem, &tag)) return 0;
        uint32_t field_num = (uint32_t)(tag >> 3);
        uint32_t wire_type = (uint32_t)(tag & 0x07);

        if (wire_type == 0 && field_num == 1) {
            uint64_t ktype = 0;
            if (!read_varint64(&ptr, &rem, &ktype)) return 0;
            entry->key_type = (enum IpfsKeyType)ktype;
        } else if (wire_type == 2 && field_num == 2) {
            uint64_t key_len = 0;
            if (!read_varint64(&ptr, &rem, &key_len)) return 0;
            if (key_len > rem || key_len > sizeof(entry->pubkey_bytes)) return 0;
            memcpy(entry->pubkey_bytes, ptr, key_len);
            entry->pubkey_bytes_len = key_len;
            ptr += key_len;
            rem -= key_len;
        } else {
            return 0;
        }
    }
    return 1;
}

/**
 * Parse a raw protobuf-encoded IPNS entry (with V2 data payload support).
 */
int ipfs_namesys_verify_entry_parse(const uint8_t *buffer, size_t size, struct IpnsVerifyEntry *out_entry) {
    if (!buffer || !out_entry || size == 0) return 0;
    memset(out_entry, 0, sizeof(struct IpnsVerifyEntry));

    const uint8_t *ptr = buffer;
    size_t remaining = size;

    while (remaining > 0) {
        uint64_t tag = 0;
        if (!read_varint64(&ptr, &remaining, &tag)) return 0;

        uint32_t field_number = (uint32_t)(tag >> 3);
        uint32_t wire_type = (uint32_t)(tag & 0x07);

        if (wire_type == 2) {
            uint64_t field_len = 0;
            if (!read_varint64(&ptr, &remaining, &field_len)) return 0;
            if (field_len > remaining) return 0;

            switch (field_number) {
                case 1: // value
                    if (field_len < sizeof(out_entry->value)) {
                        memcpy(out_entry->value, ptr, field_len);
                        out_entry->value_len = field_len;
                    }
                    break;
                case 2: // signatureV1
                    if (field_len <= sizeof(out_entry->signature)) {
                        memcpy(out_entry->signature, ptr, field_len);
                        out_entry->sig_len = field_len;
                    }
                    break;
                case 5: // legacy verify.c convention: pubkey protobuf (spec field 5 is varint sequence — this branch only sees length-delimited)
                    if (field_len <= sizeof(out_entry->pubkey_raw)) {
                        memcpy(out_entry->pubkey_raw, ptr, field_len);
                        out_entry->pubkey_raw_len = field_len;
                        parse_libp2p_pubkey(ptr, field_len, out_entry);
                    }
                    break;
                case 7: // spec: pubKey (libp2p protobuf, starts 0x08) — legacy records stored data here
                    if (field_len > 0 && ptr[0] == 0x08) {
                        if (field_len <= sizeof(out_entry->pubkey_raw)) {
                            memcpy(out_entry->pubkey_raw, ptr, field_len);
                            out_entry->pubkey_raw_len = field_len;
                            parse_libp2p_pubkey(ptr, field_len, out_entry);
                        }
                    } else if (field_len < sizeof(out_entry->data_payload)) {
                        memcpy(out_entry->data_payload, ptr, field_len);
                        out_entry->data_payload_len = field_len;
                    }
                    break;
                case 8: // spec: signatureV2 — legacy records stored the pubkey protobuf here
                    if (field_len > 0 && ptr[0] == 0x08) {
                        if (field_len <= sizeof(out_entry->pubkey_raw)) {
                            memcpy(out_entry->pubkey_raw, ptr, field_len);
                            out_entry->pubkey_raw_len = field_len;
                            parse_libp2p_pubkey(ptr, field_len, out_entry);
                        }
                    } else if (field_len <= sizeof(out_entry->signature_v2)) {
                        memcpy(out_entry->signature_v2, ptr, field_len);
                        out_entry->sig_v2_len = field_len;
                    }
                    break;
                case 9: // spec: data (canonical V2 CBOR payload)
                    if (field_len < sizeof(out_entry->data_payload)) {
                        memcpy(out_entry->data_payload, ptr, field_len);
                        out_entry->data_payload_len = field_len;
                    }
                    break;
                default:
                    break;
            }
            ptr += field_len;
            remaining -= field_len;
        } else if (wire_type == 0) {
            uint64_t val = 0;
            if (!read_varint64(&ptr, &remaining, &val)) return 0;
            if (field_number == 5) out_entry->sequence = val;
            if (field_number == 6) out_entry->validity_nsec = val;
        } else {
            return 0;
        }
    }

    return 1;
}

/**
 * Verify the signature of a parsed IPNS entry.
 */
int ipfs_namesys_verify_entry_signature(const struct IpnsVerifyEntry *entry) {
    if (!entry || entry->data_payload_len == 0) return 0;
    /* spec records carry signatureV2 (field 8); legacy records signed the
     * prefixed data with the field-2 signature */
    const uint8_t *sig = NULL;
    size_t sig_len = 0;
    if (entry->sig_v2_len > 0) {
        sig = entry->signature_v2;
        sig_len = entry->sig_v2_len;
    } else if (entry->sig_len > 0) {
        sig = entry->signature;
        sig_len = entry->sig_len;
    } else {
        return 0;
    }

    size_t signed_msg_len = IPNS_SIG_PREFIX_LEN + entry->data_payload_len;
    uint8_t *signed_msg = (uint8_t *)malloc(signed_msg_len);
    if (!signed_msg) return 0;

    memcpy(signed_msg, IPNS_SIG_PREFIX, IPNS_SIG_PREFIX_LEN);
    memcpy(signed_msg + IPNS_SIG_PREFIX_LEN, entry->data_payload, entry->data_payload_len);

    int verified = 0;

    switch (entry->key_type) {
        case IPFS_KEY_TYPE_RSA: {
            if (entry->pubkey_bytes_len == 0)
                break; /* no key material — fail verification, never hand mbedtls a NULL DER */
            struct RsaPublicKey rsa_pk;
            rsa_pk.der = (unsigned char*)entry->pubkey_bytes;
            rsa_pk.der_length = entry->pubkey_bytes_len;
            verified = libp2p_crypto_rsa_verify(&rsa_pk, signed_msg, signed_msg_len, sig);
            break;
        }
        case IPFS_KEY_TYPE_ED25519:
            verified = ipfs_crypto_verify_ed25519(entry->pubkey_bytes, entry->pubkey_bytes_len,
                                                   signed_msg, signed_msg_len,
                                                   sig, sig_len);
            break;
        case IPFS_KEY_TYPE_SECP256K1:
            verified = ipfs_crypto_verify_secp256k1(entry->pubkey_bytes, entry->pubkey_bytes_len,
                                                     signed_msg, signed_msg_len,
                                                     sig, sig_len);
            break;
        default:
            fprintf(stderr, "[IPNS Crypt] Unsupported public key type: %d\n", entry->key_type);
            break;
    }

    free(signed_msg);
    return verified;
}

/**
 * Verify an IPNS record signature from raw components.
 */
int ipfs_namesys_verify_ipns_record(enum IpfsKeyType key_type,
                                     const uint8_t *pubkey, size_t pubkey_len,
                                     const uint8_t *cbor_data, size_t cbor_data_len,
                                     const uint8_t *sig, size_t sig_len) {
    if (!pubkey || !cbor_data || !sig) return 0;

    size_t signed_msg_len = IPNS_SIG_PREFIX_LEN + cbor_data_len;
    uint8_t *signed_msg = (uint8_t *)malloc(signed_msg_len);
    if (!signed_msg) return 0;

    memcpy(signed_msg, IPNS_SIG_PREFIX, IPNS_SIG_PREFIX_LEN);
    memcpy(signed_msg + IPNS_SIG_PREFIX_LEN, cbor_data, cbor_data_len);

    int verified = 0;
    if (key_type == IPFS_KEY_TYPE_ED25519) {
        verified = ipfs_crypto_verify_ed25519(pubkey, pubkey_len, signed_msg, signed_msg_len, sig, sig_len);
    } else if (key_type == IPFS_KEY_TYPE_SECP256K1) {
        verified = ipfs_crypto_verify_secp256k1(pubkey, pubkey_len, signed_msg, signed_msg_len, sig, sig_len);
    } else if (key_type == IPFS_KEY_TYPE_RSA) {
        struct PublicKey *public_key = NULL;
        if (libp2p_crypto_public_key_protobuf_decode((unsigned char*)pubkey, (size_t)pubkey_len, &public_key) &&
            public_key != NULL && public_key->type == KEYTYPE_RSA) {
            struct RsaPublicKey rsa_pubkey = {0};
            rsa_pubkey.der = public_key->data;
            rsa_pubkey.der_length = public_key->data_size;
            verified = libp2p_crypto_rsa_verify(&rsa_pubkey, signed_msg, signed_msg_len, sig);
        }
        if (public_key != NULL)
            libp2p_crypto_public_key_free(public_key);
    }

    free(signed_msg);
    return verified;
}

/**
 * Install an externally-derived public key (e.g. from an identity-multihash
 * IPNS name — kubo omits the embedded pubkey for ed25519) and parse it.
 */
int ipfs_namesys_verify_entry_set_pubkey(struct IpnsVerifyEntry *entry, const uint8_t *envelope, size_t envelope_len) {
    if (!entry || !envelope || envelope_len == 0 || envelope_len > sizeof(entry->pubkey_raw))
        return 0;
    memcpy(entry->pubkey_raw, envelope, envelope_len);
    entry->pubkey_raw_len = envelope_len;
    return parse_libp2p_pubkey(envelope, envelope_len, entry);
}
