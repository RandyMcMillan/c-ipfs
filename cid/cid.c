/**
 * Content ID
 */

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ipfs/cid/cid.h"
#include "libp2p/crypto/encoding/base58.h"
#include "ipfs/multibase/multibase.h"
#include "mh/hashes.h"
#include "mh/multihash.h"
#include "varint.h"

/* Bounded varint read: c-protobuf's varint_decode takes `int len` and
 * signals truncation/malformation only via *used == 0. */
static int cid_decode_varint(const unsigned char* buf, size_t remaining,
                             unsigned long long* out, size_t* used) {
	if (remaining == 0 || remaining > INT_MAX)
		return 0;
	*out = varint_decode(buf, (int)remaining, used);
	return *used > 0;
}

static int cid_check_length_delimited(const unsigned char* buf, size_t remaining) {
	unsigned long long len = 0;
	size_t n = 0;
	if (!cid_decode_varint(buf, remaining, &len, &n))
		return 0;
	return len <= remaining - n;
}

static int cid_skip_field(const unsigned char* buf, size_t remaining,
                          enum WireType wire_type, size_t* used) {
	unsigned long long val = 0;
	size_t n = 0;
	switch (wire_type) {
	case WIRETYPE_VARINT:
		return cid_decode_varint(buf, remaining, &val, used);
	case WIRETYPE_64BIT:
		if (remaining < 8)
			return 0;
		*used = 8;
		return 1;
	case WIRETYPE_LENGTH_DELIMITED:
		if (!cid_decode_varint(buf, remaining, &val, &n) || val > remaining - n)
			return 0;
		*used = n + (size_t)val;
		return 1;
	case WIRETYPE_32BIT:
		if (remaining < 4)
			return 0;
		*used = 4;
		return 1;
	default:
		return 0;
	}
}

enum WireType ipfs_cid_message_fields[] = {WIRETYPE_VARINT, WIRETYPE_VARINT, WIRETYPE_LENGTH_DELIMITED};

static int ipfs_cid_codec_valid(int codec) {
	switch (codec) {
	case CID_RAW:
	case CID_DAG_PROTOBUF:
	case CID_DAG_CBOR:
	case CID_GIT_RAW:
	case CID_ETHEREUM_BLOCK:
	case CID_ETHEREUM_BLOCKLIST:
	case CID_ETHEREUM_TRIE:
	case CID_ETHEREUM_TX:
	case CID_ETHEREUM_TX_RECEIPT_TRIE:
	case CID_ETHEREUM_TX_RECEIPT:
	case CID_ETHEREUM_STATE_TRIE:
	case CID_ETHEREUM_ACCOUNT_SNAPSHOT:
	case CID_ETHEREUM_STORAGE_TRIE:
	case CID_BITCOIN_BLOCK:
	case CID_BITCOIN_TX:
	case CID_ZCASH_BLOCK:
	case CID_ZCASH_TX:
		return 1;
	default:
		return 0;
	}
}

static int ipfs_cid_codec_supported(int version, int codec) {
	if (version == 0)
		return codec == CID_DAG_PROTOBUF;

	if (version == 1)
		return ipfs_cid_codec_valid(codec);

	return 0;
}

int ipfs_cid_from_bytes(const unsigned char* incoming, size_t incoming_size, struct Cid** cid) {
	if (incoming == NULL || incoming_size == 0 || cid == NULL)
		return 0;
	*cid = NULL;

	// CIDv0 is a bare multihash.
	if (incoming_size == 34 && incoming[0] == 18 && incoming[1] == 32) {
		*cid = ipfs_cid_new(0, &incoming[2], incoming_size - 2, CID_DAG_PROTOBUF);
		return *cid != NULL;
	}

	/* libp2p peer id: an IDENTITY multihash (0x00, <digest-length varint>,
	 * <digest>) whose digest is the protobuf-marshaled PublicKey — ed25519
	 * marshals to 36 bytes (12D3KooW…), secp256k1 to 37 (16Uiu2H…). Keys
	 * small enough use this form per the peer-id spec; larger keys hash
	 * (sha256) and arrive as CIDv0 above. RSA peer ids only ever took the
	 * CIDv0 path, which is why this was invisible until ed25519. Not a CID
	 * at all — represented as version 0 with the FULL multihash bytes in
	 * cid->hash, which is how kubo keys IPNS records (record author = the
	 * multihash). Validate the multihash framing: length varint must
	 * consume exactly the rest of the buffer. */
	if (incoming[0] == 0x00 && incoming_size > 2) {
		size_t nb = 0;
		unsigned long long digest_len = 0;
		if (!cid_decode_varint(&incoming[1], incoming_size - 1, &digest_len, &nb))
			return 0;
		if (1 + nb + digest_len == incoming_size) {
			*cid = ipfs_cid_new(0, incoming, incoming_size, CID_DAG_PROTOBUF);
			return *cid != NULL;
		}
		return 0;
	}

	size_t pos = 0;
	size_t num_bytes = 0;
	unsigned long long version = 0;
	if (!cid_decode_varint(&incoming[pos], incoming_size - pos, &version, &num_bytes) ||
	    version > 1 || num_bytes != (size_t)varint_encoding_length(version))
		return 0;
	pos += num_bytes;

	unsigned long long codec = 0;
	if (!cid_decode_varint(&incoming[pos], incoming_size - pos, &codec, &num_bytes) ||
	    codec > 255 || num_bytes != (size_t)varint_encoding_length(codec))
		return 0;
	pos += num_bytes;
	if (pos >= incoming_size)
		return 0;

	if (!ipfs_cid_codec_supported((int)version, (int)codec))
		return 0;

	/* CIDv1 keeps the FULL multihash in cid->hash (the identity-multihash
	 * round-trip and ipfs_cid_to_string depend on it). Consumers that need
	 * the bare digest (blockstore keys, bitswap wants, hash verification)
	 * must go through ipfs_cid_digest(). */
	*cid = ipfs_cid_new((int)version, &incoming[pos], incoming_size - pos, (int)codec);
	return *cid != NULL;
}

/* Digest view of a CID's multihash: v0 stores the bare digest already;
 * v1 stores the full multihash (varint code, varint len, digest) — parse
 * and return the digest. Pointers alias cid->hash. */
int ipfs_cid_digest(const struct Cid* cid, const unsigned char** digest, size_t* digest_len) {
	if (cid == NULL || digest == NULL || digest_len == NULL || cid->hash == NULL)
		return 0;
	if (cid->version == 0) {
		*digest = cid->hash;
		*digest_len = cid->hash_length;
		return 1;
	}
	size_t pos = 0;
	size_t n = 0;
	unsigned long long code = 0;
	if (!cid_decode_varint(&cid->hash[pos], cid->hash_length - pos, &code, &n) ||
	    n >= cid->hash_length)
		return 0;
	pos += n;
	unsigned long long len = 0;
	if (!cid_decode_varint(&cid->hash[pos], cid->hash_length - pos, &len, &n) ||
	    pos + n + len > cid->hash_length)
		return 0;
	pos += n;
	*digest = &cid->hash[pos];
	*digest_len = (size_t)len;
	return 1;
}


size_t ipfs_cid_protobuf_encode_size(const struct Cid* cid) {
	if (cid != NULL)
		return 11 + 12 + cid->hash_length + 11;
	return 0;
}

int ipfs_cid_protobuf_encode(const struct Cid* cid, unsigned char* buffer, size_t buffer_length, size_t* bytes_written) {
	size_t bytes_used;
	*bytes_written = 0;
	int retVal = 0;
	if (cid != NULL) {
		retVal = protobuf_encode_varint(1, ipfs_cid_message_fields[0], cid->version, buffer, buffer_length, &bytes_used);
		if (retVal == 0)
			return 0;
		*bytes_written += bytes_used;
		retVal = protobuf_encode_varint(2, ipfs_cid_message_fields[1], cid->codec, &buffer[*bytes_written], buffer_length - (*bytes_written), &bytes_used);
		if (retVal == 0)
			return 0;
		*bytes_written += bytes_used;
		retVal = protobuf_encode_length_delimited(3, ipfs_cid_message_fields[2], (char*)cid->hash, cid->hash_length, &buffer[*bytes_written], buffer_length - (*bytes_written), &bytes_used);
		if (retVal == 0)
			return 0;
		*bytes_written += bytes_used;
	}
	return 1;
}

int ipfs_cid_protobuf_decode(unsigned char* buffer, size_t buffer_length, struct Cid** output) {
	if (output == NULL || (buffer == NULL && buffer_length > 0))
		return 0;
	*output = NULL;
	// short cut for nulls
	if (buffer_length == 0)
		return 1;

	size_t pos = 0;
	int version = 0;
	int codec = 0;
	unsigned char* hash = NULL;
	size_t hash_length = 0;
	int have_hash = 0;
	struct Cid* decoded = NULL;

	while (pos < buffer_length) {
		size_t tag_len = 0;
		unsigned long long tag = 0;
		if (!cid_decode_varint(buffer + pos, buffer_length - pos, &tag, &tag_len))
			goto exit;
		pos += tag_len;

		int field_no = (int)(tag >> 3);
		enum WireType field_type = (enum WireType)(tag & 0x07);
		if (field_no <= 0)
			goto exit;

		size_t remaining = buffer_length - pos;
		size_t bytes_read = 0;
		unsigned long long v = 0;
		switch (field_no) {
		case (1):
			if (field_type != WIRETYPE_VARINT ||
			    !cid_decode_varint(buffer + pos, remaining, &v, &bytes_read) ||
			    v > INT_MAX)
				goto exit;
			version = (int)v;
			pos += bytes_read;
			break;
		case (2):
			if (field_type != WIRETYPE_VARINT ||
			    !cid_decode_varint(buffer + pos, remaining, &v, &bytes_read) ||
			    v > INT_MAX)
				goto exit;
			codec = (int)v;
			pos += bytes_read;
			break;
		case (3):
			if (field_type != WIRETYPE_LENGTH_DELIMITED ||
			    !cid_check_length_delimited(buffer + pos, remaining) ||
			    protobuf_decode_length_delimited(buffer + pos, remaining,
			                                     (char**)&hash, &hash_length, &bytes_read) == 0 ||
			    bytes_read == 0 || bytes_read > remaining)
				goto exit;
			have_hash = 1;
			pos += bytes_read;
			break;
		default:
			if (!cid_skip_field(buffer + pos, remaining, field_type, &bytes_read))
				goto exit;
			pos += bytes_read;
			break;
		}
	}

	if (!have_hash)
		goto exit;
	decoded = ipfs_cid_new(version, hash, hash_length, codec);
	if (decoded == NULL)
		goto exit;
	*output = decoded;
	decoded = NULL;

exit:
	ipfs_cid_free(decoded);
	free(hash);
	return *output != NULL;
}

/**
 * Create a new CID based on the given hash
 * @param version the version
 * @param hash the multihash
 * @param hash_length the length of the multihash in bytes
 * @param codec the codec to be used (NOTE: For version 0, this should be CID_DAG_PROTOBUF)
 * @returns the new Cid or NULL if there was a problem
 */
struct Cid* ipfs_cid_new(int version, const unsigned char* hash, size_t hash_length, int codec) {
	struct Cid* cid = (struct Cid*)malloc(sizeof(struct Cid));
	if (cid != NULL) {
		cid->hash_length = hash_length;
		if (hash_length == 0 || hash == NULL) {
			cid->hash = NULL;
		} else {
			cid->hash = (unsigned char*)malloc(sizeof(unsigned char) * hash_length);
			if (cid->hash == NULL) {
				free(cid);
				return NULL;
			}
			memcpy(cid->hash, hash, hash_length);
		}
		// assign other values
		cid->version = version;
		cid->codec = codec;
	}
	return cid;
}

/***
 * Free the resources from a Cid
 * @param cid the struct
 * @returns 1
 */
int ipfs_cid_free(struct Cid* cid) {
	if (cid != NULL) {
		if (cid->hash != NULL) {
			free(cid->hash);
			cid->hash = NULL;
		}
		free(cid);
	}
	return 1;
}

/***
 * Make a copy of a Cid
 * @param original the original
 * @returns a copy of the original
 */
struct Cid* ipfs_cid_copy(const struct Cid* original) {
	if (original == NULL || (original->hash_length > 0 && original->hash == NULL))
		return NULL;
	struct Cid* copy = (struct Cid*)malloc(sizeof(struct Cid));
	if (copy != NULL) {
		copy->codec = original->codec;
		copy->version = original->version;
		copy->hash_length = original->hash_length;
		copy->hash = NULL;
		if (original->hash_length > 0) {
			copy->hash = (unsigned char*)malloc(original->hash_length);
			if (copy->hash == NULL) {
				free(copy);
				return NULL;
			}
			memcpy(copy->hash, original->hash, original->hash_length);
		}
	}
	return copy;
}

/***
 * Create a CID from an ipfs or ipns string (i.e. "/ipns/QmAb12CD..."
 * @param incoming the incoming string
 * @param cid the resultant Cid
 * @returns true(1) on success, false(0) otherwise
 */
int ipfs_cid_decode_hash_from_ipfs_ipns_string(const char* incoming, struct Cid** cid) {
	if (incoming == NULL)
		return 0;

	const char* cid_start = NULL;
	if (strncmp(incoming, "/ipfs/", 6) == 0) {
		cid_start = &incoming[6];
	} else if (strncmp(incoming, "/ipns/", 6) == 0) {
		cid_start = &incoming[6];
	} else {
		return 0;
	}

	const char* slash = strchr(cid_start, '/');
	size_t cid_length = slash == NULL ? strlen(cid_start) : (size_t)(slash - cid_start);
	return ipfs_cid_decode_hash_from_base58((const unsigned char*)cid_start, cid_length, cid);
}

/***
 * Fill a Cid struct based on a base 58 encoded multihash
 * @param incoming the string
 * @param incoming_size the size of the string
 * @cid the Cid struct to fill
 * @return true(1) on success
 */
int ipfs_cid_decode_hash_from_base58(const unsigned char* incoming, size_t incoming_length, struct Cid** cid) {
	int retVal = 0;

	if (incoming == NULL || incoming_length < 2)
		return 0;

	// Attempt multibase decode for any recognized prefix
	size_t buffer_size = multibase_decode_size(incoming[0], incoming, incoming_length);
	if (buffer_size > 0) {
		unsigned char* buffer = (unsigned char*)malloc(buffer_size);
		if (buffer == NULL)
			return 0;

		size_t decoded_length = buffer_size;
		retVal = multibase_decode(incoming, incoming_length, buffer, buffer_size, &decoded_length);
		if (retVal == 0) {
			free(buffer);
			return 0;
		}

		retVal = ipfs_cid_from_bytes(buffer, decoded_length, cid);
		free(buffer);
		return retVal;
	}

	// is this a sha_256 multihash? (CIDv0 base58)
	if (incoming_length == 46 && incoming[0] == 'Q' && incoming[1] == 'm') {
		size_t hash_length = libp2p_crypto_encoding_base58_decode_size(incoming_length);
		unsigned char hash[hash_length];
		unsigned char* ptr = hash;
		retVal = libp2p_crypto_encoding_base58_decode(incoming, incoming_length, &ptr, &hash_length);
		if (retVal == 0)
			return 0;
		// now we have the hash, build the object
		*cid = ipfs_cid_new(0, &hash[2], hash_length - 2, CID_DAG_PROTOBUF);
		return *cid != NULL;
	}

	/* Raw base58 in the libp2p STRING form (no multibase prefix): CIDv0
	 * content hashes AND peer ids. Peer ids are IDENTITY multihashes —
	 * ed25519 ids are 12D3KooW… (0x00 0xed …), not CIDv0's Qm… — so the
	 * decode must hand the bytes to ipfs_cid_from_bytes, which recognizes
	 * both shapes. Widened from the Qm-only fast path above (kept for
	 * clarity); a bogus string just yields a CID no lookup will match. */
	size_t raw_cap = libp2p_crypto_encoding_base58_decode_size(incoming_length);
	if (raw_cap > 0 && raw_cap <= 128) {
		unsigned char raw[raw_cap];
		unsigned char* raw_ptr = raw;
		size_t raw_len = raw_cap;
		if (libp2p_crypto_encoding_base58_decode(incoming, incoming_length, &raw_ptr, &raw_len) && raw_len > 0)
			return ipfs_cid_from_bytes(raw, raw_len, cid);
	}

	return 0;
}

/**
 * Turn a cid hash into a base 58
 * @param hash the hash to work with
 * @param hash_length the length of the existing hash
 * @param buffer where to put the results
 * @param max_buffer_length the maximum space reserved for the results
 * @returns true(1) on success
 */
int ipfs_cid_hash_to_base58(const unsigned char* hash, size_t hash_length, unsigned char* buffer, size_t max_buffer_length) {
	int multihash_len = hash_length + 2;
	unsigned char multihash[multihash_len];
	if (mh_new(multihash, MH_H_SHA2_256, hash, hash_length) < 0) {
		return 0;
	}

	// base58
	size_t b58_size = libp2p_crypto_encoding_base58_encode_size(multihash_len);

	if (b58_size > max_buffer_length) // buffer too small
		return 0;

	if (libp2p_crypto_encoding_base58_encode(multihash, multihash_len, &buffer, &max_buffer_length) == 0) {
		return 0;
	}

	return 1;
}

/***
 * Turn the hash of this CID into a c string
 * @param cid the cid
 * @param result a place to allocate and store the string
 * @returns a pointer to the string (*result) or NULL if there was a problem
 */
char* ipfs_cid_to_string(const struct Cid* cid, char** result) {
	if (cid == NULL) {
		*result = NULL;
		return NULL;
	}

	if (cid->version == 0) {
		if (!ipfs_cid_codec_supported(cid->version, cid->codec)) {
			*result = NULL;
			return NULL;
		}

		/* CIDv0 text form is base58 of the full multihash (0x12 0x20 ||
		 * digest) — cid->hash holds the bare digest, so rebuild it. */
		size_t mh_len = mh_new_length(MH_H_SHA2_256, cid->hash_length);
		unsigned char multihash[mh_len];
		if (mh_new(multihash, MH_H_SHA2_256, cid->hash, cid->hash_length) < 0) {
			*result = NULL;
			return NULL;
		}
		size_t str_len = libp2p_crypto_encoding_base58_encode_size(mh_len) + 1;
		char* str = (char*)malloc(str_len);
		*result = str;
		if (str != NULL) {
			if (!libp2p_crypto_encoding_base58_encode(multihash, mh_len, (unsigned char**)&str, &str_len)) {
				free(str);
				str = NULL;
			}
		}
		return str;
	}

	if (!ipfs_cid_codec_supported(cid->version, cid->codec)) {
		*result = NULL;
		return NULL;
	}

	size_t version_size = varint_encoding_length(cid->version);
	size_t codec_size = varint_encoding_length(cid->codec);
	size_t cid_bytes_length = version_size + codec_size + cid->hash_length;
	unsigned char* cid_bytes = (unsigned char*)malloc(cid_bytes_length);
	if (cid_bytes == NULL) {
		*result = NULL;
		return NULL;
	}

	size_t bytes_written = 0;
	varint_encode(cid->version, cid_bytes, cid_bytes_length, &bytes_written);
	size_t codec_written = 0;
	varint_encode(cid->codec, &cid_bytes[bytes_written], cid_bytes_length - bytes_written, &codec_written);
	bytes_written += codec_written;
	memcpy(&cid_bytes[bytes_written], cid->hash, cid->hash_length);

	size_t str_len = multibase_encode_size(MULTIBASE_BASE32, cid_bytes, cid_bytes_length);
	char* str = (char*)malloc(str_len);
	if (str == NULL) {
		free(cid_bytes);
		*result = NULL;
		return NULL;
	}

	size_t encoded_length = str_len;
	if (!multibase_encode(MULTIBASE_BASE32, cid_bytes, cid_bytes_length, (unsigned char*)str, str_len, &encoded_length)) {
		free(cid_bytes);
		free(str);
		*result = NULL;
		return NULL;
	}

	free(cid_bytes);
	*result = str;
	return str;
}

size_t ipfs_cid_to_bytes_size(const struct Cid* cid) {
	if (cid == NULL)
		return 0;
	if (cid->version == 0) {
		// CIDv0 is the full SHA2-256 multihash: code + length + digest.
		return mh_new_length(MH_H_SHA2_256, cid->hash_length);
	}
	return varint_encoding_length(cid->version) + varint_encoding_length(cid->codec) + cid->hash_length;
}

int ipfs_cid_to_bytes(const struct Cid* cid, unsigned char* buffer, size_t buffer_length, size_t* bytes_written) {
	if (cid == NULL || buffer == NULL || bytes_written == NULL)
		return 0;
	*bytes_written = 0;
	if (cid->version == 0) {
		// CIDv0 is a raw SHA2-256 multihash, not just the digest.
		size_t mh_len = mh_new_length(MH_H_SHA2_256, cid->hash_length);
		if (buffer_length < mh_len)
			return 0;
		if (mh_new(buffer, MH_H_SHA2_256, cid->hash, cid->hash_length) < 0)
			return 0;
		*bytes_written = mh_len;
		return 1;
	}
	size_t version_size = 0;
	if (!varint_encode(cid->version, buffer, buffer_length, &version_size))
		return 0;
	*bytes_written += version_size;
	size_t codec_size = 0;
	if (!varint_encode(cid->codec, &buffer[*bytes_written], buffer_length - *bytes_written, &codec_size))
		return 0;
	*bytes_written += codec_size;
	if (buffer_length - *bytes_written < cid->hash_length)
		return 0;
	memcpy(&buffer[*bytes_written], cid->hash, cid->hash_length);
	*bytes_written += cid->hash_length;
	return 1;
}

/***
 * Turn a multibase decoded string of bytes into a Cid struct
 * @param incoming the multibase decoded array
 * @param incoming_size the size of the array
 * @param cid the Cid structure to fill
 */
int ipfs_cid_cast(const unsigned char* incoming, size_t incoming_size, struct Cid* cid) {
	if (incoming == NULL || incoming_size == 0 || cid == NULL)
		return 0;

	if (incoming_size == 34 && incoming[0] == 18 && incoming[1] == 32) {
		// this is a multihash
		cid->hash_length = mh_multihash_length(incoming, incoming_size);
		cid->codec = CID_DAG_PROTOBUF;
		cid->version = 0;

		mh_multihash_digest(incoming, incoming_size, &cid->hash, &cid->hash_length);
		return 1;
	}

	// This is not a multihash. Perhaps it is using varints. Try to peel the information out of the bytes.
	// first the version
	size_t pos = 0;
	size_t num_bytes = 0;
	unsigned long long version = 0;
	if (!cid_decode_varint(&incoming[pos], incoming_size - pos, &version, &num_bytes) ||
	    version > 1)
		return 0;
	pos += num_bytes;
	// now the codec
	uint32_t codec = 0;
	unsigned long long codec_raw = 0;
	if (!cid_decode_varint(&incoming[pos], incoming_size - pos, &codec_raw, &num_bytes) ||
	    codec_raw > UINT32_MAX)
		return 0;
	codec = (uint32_t)codec_raw;
	pos += num_bytes;
	// now what is left
	cid->version = (int)version;
	cid->codec = (int)codec;
	cid->hash_length = incoming_size - pos;
	cid->hash = (unsigned char*)(&incoming[pos]);

	return 1;
}

/**
 * Compare two cids
 *
 * Multihash is compared first: same hash means same content regardless
 * of version or codec differences. For ordering, fall back to version,
 * then codec, then hash bytes.
 *
 * @param a side A
 * @param b side B
 * @returns < 0 if side A is greater, > 0 if side B is greater, or 0 if equal
 */
/* Content digest view for comparison: decoded v1 CIDs carry the full
 * multihash (12 20 <digest>, 34 bytes), while v0 CIDs and normalized v1 CIDs
 * (blockstore keys, bitswap block_to_ipfs_block) carry the bare 32-byte
 * digest. Comparing raw cid->hash missed every CIDv1 want when its block
 * arrived (kubo-relay Test 4 cat slept 60s despite holding the block). */
static int cid_compare_digest(const struct Cid* cid, const unsigned char** digest, size_t* digest_len) {
	if (cid == NULL || cid->hash == NULL)
		return 0;
	if (cid->hash_length == 34 && cid->hash[0] == 0x12 && cid->hash[1] == 0x20) {
		*digest = cid->hash + 2;
		*digest_len = 32;
		return 1;
	}
	if (cid->version == 0 || cid->hash_length == 32) {
		*digest = cid->hash;
		*digest_len = cid->hash_length;
		return 1;
	}
	return ipfs_cid_digest(cid, digest, digest_len);
}

int ipfs_cid_compare(const struct Cid* a, const struct Cid* b) {
	if (a == NULL && b == NULL)
		return 0;
	if (a != NULL && b == NULL)
		return -1;
	if (a == NULL && b != NULL)
		return 1;

	// Compare multihash first: same hash means same content regardless of version/codec
	const unsigned char *ad = NULL, *bd = NULL;
	size_t adl = 0, bdl = 0;
	if (cid_compare_digest(a, &ad, &adl) && cid_compare_digest(b, &bd, &bdl) &&
	    adl == bdl && memcmp(ad, bd, adl) == 0) {
		return 0;
	}
	// For ordering, fall back to version, then codec, then hash
	if (a->version != b->version) {
		return b->version - a->version;
	}
	if (a->codec != b->codec) {
		return ((int)b->codec - (int)a->codec);
	}
	if (a->hash_length != b->hash_length) {
		return b->hash_length - a->hash_length;
	}
	for (size_t i = 0; i < a->hash_length; i++) {
		if (a->hash[i] != b->hash[i]) {
			return ((int)b->hash[i] - (int)a->hash[i]);
		}
	}
	return 0;
}
