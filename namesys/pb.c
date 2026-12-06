#include <string.h>
#include <stdlib.h>
#include "ipfs/namesys/routing.h"
#include "ipfs/namesys/pb.h"
#include "protobuf.h"
#include "libp2p/crypto/encoding/base58.h"
#include "libp2p/crypto/encoding/base32.h"

/*
int IpnsEntry_ValidityType_value (char *s)
{
    int r;

    if (!s) {
        return -1; // invalid.
    }

    for (r = 0 ; IpnsEntry_ValidityType_name[r] ; r++) {
        if (strcmp (IpnsEntry_ValidityType_name[r], s) == 0) {
            return r; // found
        }
    }

    return -1; // not found.
}
*/

struct ipns_entry* ipfs_namesys_pb_new_ipns_entry ()
{
    return calloc(1, sizeof (struct ipns_entry));
}

void ipfs_namesys_ipnsentry_reset (struct ipns_entry *m)
{
    if (m) {
        if (m->value) {
            free(m->value);
            m->value = NULL;
        }
        if (m->signature) {
            free(m->signature);
            m->signature = NULL;
            m->signature_size = 0;
        }
        if (m->validityType) {
            free(m->validityType);
            m->validityType = NULL;
        }
        if (m->validity) {
            free(m->validity);
            m->validity = NULL;
        }
        if (m->sequence) {
            free(m->sequence);
            m->sequence = NULL;
        }
        if (m->ttl) {
            free(m->ttl);
            m->ttl = NULL;
        }
        if (m->data) {
            free(m->data);
            m->data = NULL;
            m->data_size = 0;
        }
        if (m->pubkey) {
            free(m->pubkey);
            m->pubkey = NULL;
            m->pubkey_size = 0;
        }
        if (m->eol) {
            free(m->eol);
            m->eol = NULL;
        }
        // NOTE: m->cache is not freed here; it is managed separately.
    }
}

char* ipfs_namesys_pb_get_validity (struct ipns_entry* entry)
{
    if (entry) {
        return entry->validity;
    }
    return NULL;
}

char* ipfs_ipns_entry_get_signature(struct ipns_entry* entry)
{
    if (entry) {
        return entry->signature;
    }
    return NULL;
}

int ipfs_namesys_pb_get_value (char** val, struct ipns_entry* entry)
{
    if (!val || !entry) {
        return 0;
    }
    *val = entry->value;
    return 1;
}

IpnsEntry_ValidityType ipfs_namesys_pb_get_validity_type (struct ipns_entry* entry)
{
    if (entry && entry->validityType) {
        return *entry->validityType;
    }
    return IpnsEntry_EOL;
}

int ipfs_namesys_pb_ipns_entry_encode(struct ipns_entry* entry, unsigned char* buffer, size_t max_buffer_size, size_t* bytes_written)
{
    size_t bytes_used = 0;
    *bytes_written = 0;

    if (!entry || !buffer || max_buffer_size == 0) {
        return 0;
    }

    if (entry->value) {
        if (!protobuf_encode_length_delimited(1, WIRETYPE_LENGTH_DELIMITED, entry->value, strlen(entry->value),
                buffer + *bytes_written, max_buffer_size - *bytes_written, &bytes_used))
            return 0;
        *bytes_written += bytes_used;
    }
    if (entry->signature && entry->signature_size > 0) {
        if (!protobuf_encode_length_delimited(2, WIRETYPE_LENGTH_DELIMITED, entry->signature, entry->signature_size,
                buffer + *bytes_written, max_buffer_size - *bytes_written, &bytes_used))
            return 0;
        *bytes_written += bytes_used;
    }
    if (entry->validityType) {
        if (!protobuf_encode_varint(3, WIRETYPE_VARINT, (unsigned long long)*entry->validityType,
                buffer + *bytes_written, max_buffer_size - *bytes_written, &bytes_used))
            return 0;
        *bytes_written += bytes_used;
    }
    if (entry->validity) {
        if (!protobuf_encode_length_delimited(4, WIRETYPE_LENGTH_DELIMITED, entry->validity, strlen(entry->validity),
                buffer + *bytes_written, max_buffer_size - *bytes_written, &bytes_used))
            return 0;
        *bytes_written += bytes_used;
    }
    if (entry->sequence) {
        if (!protobuf_encode_varint(5, WIRETYPE_VARINT, (unsigned long long)*entry->sequence,
                buffer + *bytes_written, max_buffer_size - *bytes_written, &bytes_used))
            return 0;
        *bytes_written += bytes_used;
    }
    if (entry->ttl) {
        if (!protobuf_encode_varint(6, WIRETYPE_VARINT, (unsigned long long)*entry->ttl,
                buffer + *bytes_written, max_buffer_size - *bytes_written, &bytes_used))
            return 0;
        *bytes_written += bytes_used;
    }
    /* spec ipns_entry.proto: 7 = pubKey, 8 = signatureV2, 9 = data.
     * (This encoder previously wrote data at 7 and pubkey at 8 — a layout no
     * spec reader accepts; #48.1.) */
    if (entry->pubkey && entry->pubkey_size > 0) {
        if (!protobuf_encode_length_delimited(7, WIRETYPE_LENGTH_DELIMITED, entry->pubkey, entry->pubkey_size,
                buffer + *bytes_written, max_buffer_size - *bytes_written, &bytes_used))
            return 0;
        *bytes_written += bytes_used;
    }
    if (entry->signature_v2 && entry->signature_v2_size > 0) {
        if (!protobuf_encode_length_delimited(8, WIRETYPE_LENGTH_DELIMITED, entry->signature_v2, entry->signature_v2_size,
                buffer + *bytes_written, max_buffer_size - *bytes_written, &bytes_used))
            return 0;
        *bytes_written += bytes_used;
    }
    if (entry->data && entry->data_size > 0) {
        if (!protobuf_encode_length_delimited(9, WIRETYPE_LENGTH_DELIMITED, entry->data, entry->data_size,
                buffer + *bytes_written, max_buffer_size - *bytes_written, &bytes_used))
            return 0;
        *bytes_written += bytes_used;
    }
    return 1;
}

int ipfs_namesys_pb_ipns_entry_decode(const unsigned char* buffer, size_t buffer_size, struct ipns_entry** entry)
{
    size_t pos = 0;
    int field_no;
    enum WireType field_type;
    size_t bytes_read = 0;

    if (!buffer || buffer_size == 0 || !entry) {
        return 0;
    }

    *entry = ipfs_namesys_pb_new_ipns_entry();
    if (!*entry) {
        return 0;
    }

    while (pos < buffer_size) {
        if (!protobuf_decode_field_and_type(&buffer[pos], buffer_size - pos, &field_no, &field_type, &bytes_read)) {
            goto error;
        }
        pos += bytes_read;

        switch (field_no) {
            case 1: // value
                if (!protobuf_decode_string(&buffer[pos], buffer_size - pos, &(*entry)->value, &bytes_read)) {
                    goto error;
                }
                pos += bytes_read;
                break;
            case 2: { // signature (binary)
                char* sig = NULL;
                size_t sig_len = 0;
                if (!protobuf_decode_length_delimited(&buffer[pos], buffer_size - pos, &sig, &sig_len, &bytes_read)) {
                    goto error;
                }
                (*entry)->signature = sig;
                (*entry)->signature_size = sig_len;
                pos += bytes_read;
                break;
            }
            case 3: { // validityType
                unsigned long long vt = 0;
                if (!protobuf_decode_varint(&buffer[pos], buffer_size - pos, &vt, &bytes_read)) {
                    goto error;
                }
                (*entry)->validityType = malloc(sizeof(int32_t));
                if (!(*entry)->validityType) {
                    goto error;
                }
                *(*entry)->validityType = (int32_t)vt;
                pos += bytes_read;
                break;
            }
            case 4: // validity
                if (!protobuf_decode_string(&buffer[pos], buffer_size - pos, &(*entry)->validity, &bytes_read)) {
                    goto error;
                }
                pos += bytes_read;
                break;
            case 5: { // sequence
                unsigned long long seq = 0;
                if (!protobuf_decode_varint(&buffer[pos], buffer_size - pos, &seq, &bytes_read)) {
                    goto error;
                }
                (*entry)->sequence = malloc(sizeof(uint64_t));
                if (!(*entry)->sequence) {
                    goto error;
                }
                *(*entry)->sequence = (uint64_t)seq;
                pos += bytes_read;
                break;
            }
            case 6: { // ttl
                unsigned long long ttl = 0;
                if (!protobuf_decode_varint(&buffer[pos], buffer_size - pos, &ttl, &bytes_read)) {
                    goto error;
                }
                (*entry)->ttl = malloc(sizeof(uint64_t));
                if (!(*entry)->ttl) {
                    goto error;
                }
                *(*entry)->ttl = (uint64_t)ttl;
                pos += bytes_read;
                break;
            }
            case 7: { // spec: pubKey — legacy records stored data here
                char* f7 = NULL;
                size_t f7_len = 0;
                if (!protobuf_decode_length_delimited(&buffer[pos], buffer_size - pos, &f7, &f7_len, &bytes_read)) {
                    goto error;
                }
                /* Legacy layout (no field 9, data at 7) always begins with the
                 * value ("/ipfs/..."); a libp2p pubkey protobuf begins 0x08. */
                if (f7 != NULL && f7_len > 0 && (unsigned char)f7[0] == 0x08) {
                    (*entry)->pubkey = f7;
                    (*entry)->pubkey_size = f7_len;
                } else if (f7 != NULL) {
                    (*entry)->data = f7;
                    (*entry)->data_size = f7_len;
                }
                pos += bytes_read;
                break;
            }
            case 8: { // spec: signatureV2 — legacy records stored the pubkey here
                char* f8 = NULL;
                size_t f8_len = 0;
                if (!protobuf_decode_length_delimited(&buffer[pos], buffer_size - pos, &f8, &f8_len, &bytes_read)) {
                    goto error;
                }
                if (f8 != NULL && f8_len > 0 && (unsigned char)f8[0] == 0x08) {
                    /* legacy pubkey (libp2p protobuf envelope) */
                    (*entry)->pubkey = f8;
                    (*entry)->pubkey_size = f8_len;
                } else if (f8 != NULL) {
                    (*entry)->signature_v2 = f8;
                    (*entry)->signature_v2_size = f8_len;
                }
                pos += bytes_read;
                break;
            }
            case 9: { // spec: data (canonical V2 CBOR payload)
                char* data = NULL;
                size_t data_len = 0;
                if (!protobuf_decode_length_delimited(&buffer[pos], buffer_size - pos, &data, &data_len, &bytes_read)) {
                    goto error;
                }
                if (data) {
                    (*entry)->data = data;
                    (*entry)->data_size = data_len;
                }
                pos += bytes_read;
                break;
            }
            default:
                // skip unknown fields
                if (field_type == WIRETYPE_VARINT) {
                    unsigned long long dummy;
                    if (!protobuf_decode_varint(&buffer[pos], buffer_size - pos, &dummy, &bytes_read)) {
                        goto error;
                    }
                    pos += bytes_read;
                } else if (field_type == WIRETYPE_LENGTH_DELIMITED) {
                    char* dummy = NULL;
                    size_t dummy_len = 0;
                    if (!protobuf_decode_length_delimited(&buffer[pos], buffer_size - pos, &dummy, &dummy_len, &bytes_read)) {
                        goto error;
                    }
                    if (dummy) free(dummy);
                    pos += bytes_read;
                } else if (field_type == WIRETYPE_64BIT) {
                    pos += 8;
                } else if (field_type == WIRETYPE_32BIT) {
                    pos += 4;
                } else {
                    // start/end group - shouldn't happen for this schema
                    goto error;
                }
                break;
        }
    }
    return 1;

error:
    ipfs_namesys_ipnsentry_reset(*entry);
    free(*entry);
    *entry = NULL;
    return 0;
}

/**
 * Build kubo's canonical IPNS routing key from a name or peer-id string:
 * "/ipns/b" + base32lower-nopad(multihash bytes) — observed live from
 * kubo 0.43 ("putting value {\"key\": \"/ipns/baasaqa…\"}"). The multihash
 * comes from base58-decoding the name (peer-id form); Qm-style names get
 * the sha2-256 multihash header re-attached. Returns 1 on success.
 */
/* The DHT routing key for IPNS is BINARY: "/ipns/" + the raw peer-id
 * multihash bytes — boxo's ipns.Name.RoutingKey: "we append raw multihash
 * bytes (no multibase)". Kubo's PUT validator runs peer.IDFromBytes on the
 * suffix, so any baseXX STRING form (including our older "/ipns/b<b32>")
 * fails with "validating record: name is invalid" (#11 root cause). */
int ipfs_namesys_routing_key_binary(const char* name, unsigned char* out, size_t* out_len) {
	if (name == NULL || out == NULL || out_len == NULL)
		return 0;
	const char* id = name;
	if (strncmp(id, "/ipns/", 6) == 0)
		id += 6;
	unsigned char mh[96];
	unsigned char* p = mh;
	size_t mh_len = libp2p_crypto_encoding_base58_decode_size(strlen(id));
	if (mh_len == 0 || mh_len > sizeof(mh) ||
	    !libp2p_crypto_encoding_base58_decode((unsigned char*)id, strlen(id), &p, &mh_len))
		return 0;
	if (6 + mh_len > *out_len)
		return 0;
	memcpy(out, "/ipns/", 6);
	memcpy(out + 6, mh, mh_len);
	*out_len = 6 + mh_len;
	return 1;
}

int ipfs_namesys_routing_key(const char* name, char* out, size_t cap) {
	if (name == NULL || out == NULL || cap < 16)
		return 0;
	const char* b58 = name;
	if (strncmp(b58, "/ipns/", 6) == 0)
		b58 += 6;
	unsigned char mh[96];
	unsigned char* p = mh;
	size_t mh_len = libp2p_crypto_encoding_base58_decode_size(strlen(b58));
	if (mh_len == 0 || mh_len > sizeof(mh) ||
	    !libp2p_crypto_encoding_base58_decode((unsigned char*)b58, strlen(b58), &p, &mh_len))
		return 0;
	/* Qm peer ids decode to the bare 34-byte multihash already (12 20 || d);
	 * identity ids likewise carry their 00 len prefix — mh is complete. */
	unsigned char b32[200];
	size_t b32_len = sizeof(b32);
	if (!libp2p_crypto_encoding_base32_encode(mh, mh_len, b32, &b32_len) || b32_len == 0)
		return 0;
	/* our b32 encode is uppercase with padding — canonicalize */
	size_t o = 0;
	if ((size_t)snprintf(out, cap, "/ipns/b") >= cap)
		return 0;
	o = strlen(out);
	for (size_t i = 0; i < b32_len && o + 1 < cap; i++) {
		unsigned char c = b32[i];
		if (c == '=')
			break;
		if (c >= 'A' && c <= 'Z')
			c = (unsigned char)(c - 'A' + 'a');
		out[o++] = (char)c;
	}
	out[o] = 0;
	return 1;
}
