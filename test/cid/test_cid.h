#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mh/hashes.h"
#include "mh/multihash.h"

#include "ipfs/cid/cid.h"
#include "ipfs/multibase/multibase.h"

#include "varint.h"
#include "libp2p/crypto/sha256.h"

int test_cid_new_free() {

	unsigned char* hash = (unsigned char*)"ABC123";

	struct Cid* cid = ipfs_cid_new(0, hash, strlen((char*)hash), CID_DAG_PROTOBUF);

	if (cid == NULL)
		return 0;

	if (cid->version != 0)
		return 0;

	if (cid->codec != CID_DAG_PROTOBUF)
		return 0;

	if (cid->hash_length != strlen((char*)hash))
		return 0;

	if (strncmp((char*)cid->hash, (char*)hash, 6) != 0)
		return 0;

	return ipfs_cid_free(cid);
}

/***
 * Test sending a multibase encoded multihash into cid_cast method
 * that should return a Cid struct
 */
int test_cid_cast_multihash() {
	// first, build a multihash
	char* string_to_hash = "Hello, World!";
	unsigned char hashed[32];
	memset(hashed, 0, 32);
	// hash the string
	libp2p_crypto_hashing_sha256((unsigned char*)string_to_hash, strlen(string_to_hash), hashed);
	size_t multihash_size = mh_new_length(MH_H_SHA2_256, 32);
	unsigned char multihash[multihash_size];
	memset(multihash, 0, multihash_size);
	unsigned char* ptr = multihash;

	int retVal = mh_new(ptr, MH_H_SHA2_256, hashed, 32);
	if (retVal < 0)
		return 0;

	// now call cast
	struct Cid cid;
	retVal = ipfs_cid_cast(multihash, multihash_size, &cid);
	if (retVal == 0)
		return 0;
	// check results
	if (cid.version != 0)
		return 0;
	if (cid.hash_length != 32)
		return 0;
	if (cid.codec != CID_DAG_PROTOBUF)
		return 0;
	if (strncmp((char*)hashed, (char*)cid.hash, 32) != 0)
		return 0;

	return 1;
}

int test_cid_cast_non_multihash() {
	// first, build a hash
	char* string_to_hash = "Hello, World!";
	unsigned char hashed[32];
	memset(hashed, 0, 32);
	// hash the string
	libp2p_crypto_hashing_sha256((unsigned char*)string_to_hash, strlen(string_to_hash), hashed);

	// now make it a hash with a version and codec embedded in varints before the hash
	size_t array_size = 34; // 32 for the hash, 2 for the 2 varints
	unsigned char array[array_size];
	memset(array, 0, array_size);
	// first the version
	array[0] = 0;
	// then the codec
	array[1] = CID_DAG_PROTOBUF;
	// then the hash
	memcpy(&array[2], hashed, 32);

	// now call cast
	struct Cid cid;
	int retVal = ipfs_cid_cast(array, array_size, &cid);
	if (retVal == 0)
		return 0;
	// check results
	if (cid.version != 0)
		return 0;
	if (cid.hash_length != 32)
		return 0;
	if (cid.codec != CID_DAG_PROTOBUF)
		return 0;
	if (strncmp((char*)hashed, (char*)cid.hash, 32) != 0)
		return 0;

	return 1;
}

int test_cid_protobuf_encode_decode() {
	struct Cid tester;
	tester.version = 1;
	tester.codec = CID_ETHEREUM_BLOCK;
	tester.hash = (unsigned char*)"ABC123";
	tester.hash_length = 6;
	size_t bytes_written_to_buffer;

	// encode
	size_t buffer_length = ipfs_cid_protobuf_encode_size(&tester);
	unsigned char buffer[buffer_length];
	ipfs_cid_protobuf_encode(&tester, buffer, buffer_length, &bytes_written_to_buffer);

	// decode
	struct Cid* results;
	ipfs_cid_protobuf_decode(buffer, bytes_written_to_buffer, &results);

	// compare
	if (tester.version != results->version) {
		printf("Version %d does not match version %d\n", tester.version, results->version);
		ipfs_cid_free(results);
		return 0;
	}

	if (tester.codec != results->codec) {
		printf("Codec %02x does not match %02x\n", tester.codec, results->codec);
		ipfs_cid_free(results);
		return 0;
	}

	if (tester.hash_length != results->hash_length) {
		printf("Hash length %d does not match %d\n", (int)tester.hash_length, (int)results->hash_length);
		ipfs_cid_free(results);
		return 0;
	}

	for(int i = 0; i < 6; i++) {
		if (tester.hash[i] != results->hash[i]) {
			printf("Hash character %c does not match %c at position %d", tester.hash[i], results->hash[i], i);
			ipfs_cid_free(results);
			return 0;
		}
	}

	ipfs_cid_free(results);
	return 1;
}

int test_cid_v1_multibase_roundtrip() {
	char* string_to_hash = "Hello, CIDv1!";
	unsigned char hashed[32];
	memset(hashed, 0, 32);
	libp2p_crypto_hashing_sha256((unsigned char*)string_to_hash, strlen(string_to_hash), hashed);

	size_t multihash_size = mh_new_length(MH_H_SHA2_256, 32);
	unsigned char multihash[multihash_size];
	memset(multihash, 0, multihash_size);
	if (mh_new(multihash, MH_H_SHA2_256, hashed, 32) < 0)
		return 0;

	size_t cid_bytes_size = varint_encoding_length(1) + varint_encoding_length(CID_RAW) + multihash_size;
	unsigned char cid_bytes[cid_bytes_size];
	size_t bytes_written = 0;
	varint_encode(1, cid_bytes, cid_bytes_size, &bytes_written);
	size_t codec_written = 0;
	varint_encode(CID_RAW, &cid_bytes[bytes_written], cid_bytes_size - bytes_written, &codec_written);
	bytes_written += codec_written;
	memcpy(&cid_bytes[bytes_written], multihash, multihash_size);
	bytes_written += multihash_size;

	size_t encoded_size = multibase_encode_size(MULTIBASE_BASE32, cid_bytes, bytes_written);
	unsigned char encoded[encoded_size];
	memset(encoded, 0, encoded_size);
	size_t encoded_length = encoded_size;
	if (!multibase_encode(MULTIBASE_BASE32, cid_bytes, bytes_written, encoded, encoded_size, &encoded_length))
		return 0;

	if (encoded[0] != MULTIBASE_BASE32)
		return 0;

	struct Cid* decoded = NULL;
	if (!ipfs_cid_decode_hash_from_base58(encoded, encoded_length - 1, &decoded))
		return 0;

	if (decoded->version != 1 || decoded->codec != CID_RAW || decoded->hash_length != multihash_size) {
		ipfs_cid_free(decoded);
		return 0;
	}

	if (memcmp(decoded->hash, multihash, multihash_size) != 0) {
		ipfs_cid_free(decoded);
		return 0;
	}

	char path[256];
	snprintf(path, sizeof(path), "/ipfs/%s/sub/path", encoded);
	char original_path[256];
	memcpy(original_path, path, sizeof(path));

	struct Cid* path_cid = NULL;
	if (!ipfs_cid_decode_hash_from_ipfs_ipns_string(path, &path_cid)) {
		ipfs_cid_free(decoded);
		return 0;
	}

	if (strcmp(path, original_path) != 0) {
		ipfs_cid_free(decoded);
		ipfs_cid_free(path_cid);
		return 0;
	}

	if (path_cid->version != decoded->version || path_cid->codec != decoded->codec || path_cid->hash_length != decoded->hash_length || memcmp(path_cid->hash, decoded->hash, decoded->hash_length) != 0) {
		ipfs_cid_free(decoded);
		ipfs_cid_free(path_cid);
		return 0;
	}

	char* rendered = NULL;
	if (ipfs_cid_to_string(decoded, &rendered) == NULL || rendered == NULL) {
		ipfs_cid_free(decoded);
		ipfs_cid_free(path_cid);
		return 0;
	}

	int retVal = strcmp(rendered, (char*)encoded) == 0;
	free(rendered);
	ipfs_cid_free(decoded);
	ipfs_cid_free(path_cid);
	return retVal;
}

int test_cid_v1_rejects_unsupported_codec() {
	char* string_to_hash = "Hello, unsupported CID!";
	unsigned char hashed[32];
	memset(hashed, 0, 32);
	libp2p_crypto_hashing_sha256((unsigned char*)string_to_hash, strlen(string_to_hash), hashed);

	size_t multihash_size = mh_new_length(MH_H_SHA2_256, 32);
	unsigned char multihash[multihash_size];
	memset(multihash, 0, multihash_size);
	if (mh_new(multihash, MH_H_SHA2_256, hashed, 32) < 0)
		return 0;

	struct Cid* cid = ipfs_cid_new(1, multihash, multihash_size, 0xFF);
	if (cid == NULL)
		return 0;

	char* rendered = NULL;
	if (ipfs_cid_to_string(cid, &rendered) != NULL || rendered != NULL) {
		free(rendered);
		ipfs_cid_free(cid);
		return 0;
	}

	ipfs_cid_free(cid);
	return 1;
}

int test_cid_identity_multihash_roundtrip() {
	const unsigned char digest[] = { 'h', 'e', 'l', 'l', 'o' };
	size_t id_mh_size = mh_new_length(MH_H_IDENTITY, sizeof(digest));
	unsigned char id_mh[id_mh_size];
	if (mh_new(id_mh, MH_H_IDENTITY, digest, sizeof(digest)) < 0)
		return 0;

	struct Cid* cid = ipfs_cid_new(1, id_mh, id_mh_size, CID_RAW);
	if (cid == NULL)
		return 0;

	char* rendered = NULL;
	if (ipfs_cid_to_string(cid, &rendered) == NULL || rendered == NULL) {
		ipfs_cid_free(cid);
		return 0;
	}

	if (strcmp(rendered, "bafkqablimvwgy3y") != 0) {
		printf("Expected bafkqablimvwgy3y, got %s\n", rendered);
		free(rendered);
		ipfs_cid_free(cid);
		return 0;
	}

	struct Cid* decoded = NULL;
	if (!ipfs_cid_decode_hash_from_base58((const unsigned char*)rendered, strlen(rendered), &decoded)) {
		free(rendered);
		ipfs_cid_free(cid);
		return 0;
	}

	free(rendered);

	if (decoded->version != 1 || decoded->codec != CID_RAW || decoded->hash_length != id_mh_size) {
		ipfs_cid_free(cid);
		ipfs_cid_free(decoded);
		return 0;
	}

	if (memcmp(decoded->hash, id_mh, id_mh_size) != 0) {
		ipfs_cid_free(cid);
		ipfs_cid_free(decoded);
		return 0;
	}

	ipfs_cid_free(cid);
	ipfs_cid_free(decoded);
	return 1;
}

int test_cid_cross_language_vectors() {
	/* Vector 1: CIDv0 of "hello world" (sha2-256, dag-pb) */
	struct Cid* v0 = NULL;
	const unsigned char v0_str[] = "QmaozNR7DZHQK1ZcU9p7QdrshMvXqWK6gpu5rmrkPdT3L4";
	if (!ipfs_cid_decode_hash_from_base58(v0_str, sizeof(v0_str) - 1, &v0)) {
		return 0;
	}
	if (v0->version != 0 || v0->codec != CID_DAG_PROTOBUF) {
		ipfs_cid_free(v0);
		return 0;
	}
	/* hash should be the sha2-256 multihash of "hello world" */
	unsigned char hello_hash[32];
	libp2p_crypto_hashing_sha256((unsigned char*)"hello world", 11, hello_hash);
	size_t hello_mh_size = mh_new_length(MH_H_SHA2_256, 32);
	unsigned char hello_mh[hello_mh_size];
	if (mh_new(hello_mh, MH_H_SHA2_256, hello_hash, 32) < 0) {
		ipfs_cid_free(v0);
		return 0;
	}
	/* cid->hash for v0 is only the digest portion, not full multihash */
	if (v0->hash_length != 32 || memcmp(v0->hash, hello_hash, 32) != 0) {
		ipfs_cid_free(v0);
		return 0;
	}
	ipfs_cid_free(v0);

	/* Vector 2: CIDv1 raw of "hello world" (sha2-256) */
	struct Cid* v1 = NULL;
	const unsigned char v1_str[] = "bafkreifzjut3te2nhyekklss27nh3k72ysco7y32koao5eei66wof36n5e";
	if (!ipfs_cid_decode_hash_from_base58(v1_str, sizeof(v1_str) - 1, &v1)) {
		return 0;
	}
	if (v1->version != 1 || v1->codec != CID_RAW) {
		ipfs_cid_free(v1);
		return 0;
	}
	if (v1->hash_length != hello_mh_size || memcmp(v1->hash, hello_mh, hello_mh_size) != 0) {
		ipfs_cid_free(v1);
		return 0;
	}

	/* Roundtrip vector 2 through ipfs_cid_to_string */
	char* rendered = NULL;
	if (ipfs_cid_to_string(v1, &rendered) == NULL || rendered == NULL) {
		ipfs_cid_free(v1);
		return 0;
	}
	int retVal = strcmp(rendered, (char*)v1_str) == 0;
	if (!retVal) {
		printf("Expected %s, got %s\n", v1_str, rendered);
	}
	free(rendered);
	ipfs_cid_free(v1);
	return retVal;
}

static int expect_cid_pb_reject(unsigned char* buf, size_t len, const char* label)
{
	struct Cid* out = (struct Cid*)0x1;
	int rc = ipfs_cid_protobuf_decode(buf, len, &out);
	if (rc != 0 || out != NULL) {
		fprintf(stderr, "%s: expected CID protobuf rejection, got rc=%d out=%p\n",
		        label, rc, (void*)out);
		if (rc == 1)
			ipfs_cid_free(out);
		return 0;
	}
	return 1;
}

int test_cid_protobuf_decode_bounds(void)
{
	unsigned char mh[34] = { 0x12, 0x20 };
	for (int i = 2; i < 34; i++)
		mh[i] = (unsigned char)i;
	struct Cid* orig = ipfs_cid_new(0, mh, sizeof(mh), CID_DAG_PROTOBUF);
	if (orig == NULL)
		return 0;
	unsigned char wire[256];
	size_t written = 0;
	if (!ipfs_cid_protobuf_encode(orig, wire, sizeof(wire), &written)) {
		ipfs_cid_free(orig);
		return 0;
	}
	struct Cid* decoded = NULL;
	if (!ipfs_cid_protobuf_decode(wire, written, &decoded) || decoded == NULL ||
	    ipfs_cid_compare(orig, decoded) != 0) {
		fprintf(stderr, "CID protobuf roundtrip failed\n");
		ipfs_cid_free(orig);
		ipfs_cid_free(decoded);
		return 0;
	}
	ipfs_cid_free(decoded);
	ipfs_cid_free(orig);

	/* missing field 3 (hash) previously freed an uninitialized stack pointer */
	{
		unsigned char no_hash[] = { 0x08, 0x00, 0x10, 0x70 };
		if (!expect_cid_pb_reject(no_hash, sizeof(no_hash), "missing hash field"))
			return 0;
	}
	{
		unsigned char trunc_tag[] = { 0x80 };
		if (!expect_cid_pb_reject(trunc_tag, sizeof(trunc_tag), "truncated tag varint"))
			return 0;
	}
	{
		unsigned char huge_hash[] = { 0x08, 0x00, 0x10, 0x70, 0x1a, 0xff, 0xff, 0xff, 0x7f, 0x00 };
		if (!expect_cid_pb_reject(huge_hash, sizeof(huge_hash), "oversized hash length"))
			return 0;
	}
	{
		/* valid version + codec, then truncated hash length on 2nd+ field */
		unsigned char trunc_later[] = { 0x08, 0x00, 0x10, 0x70, 0x1a, 0x80 };
		if (!expect_cid_pb_reject(trunc_later, sizeof(trunc_later), "truncated hash varint"))
			return 0;
	}
	return 1;
}

int test_cid_set_operations(void)
{
	struct Cid* a = ipfs_cid_new(1, (const unsigned char*)"aaa", 3, CID_RAW);
	struct Cid* b = ipfs_cid_new(1, (const unsigned char*)"bbb", 3, CID_RAW);
	struct Cid* c = ipfs_cid_new(1, (const unsigned char*)"ccc", 3, CID_RAW);
	struct CidSet* set = ipfs_cid_set_new();
	if (!a || !b || !c || !set) {
		ipfs_cid_free(a); ipfs_cid_free(b); ipfs_cid_free(c);
		ipfs_cid_set_destroy(&set);
		return 0;
	}
	int ok = ipfs_cid_set_add(set, a, 1) == 0 &&
	         ipfs_cid_set_add(set, b, 1) == 0 &&
	         ipfs_cid_set_add(set, c, 1) == 0 &&
	         ipfs_cid_set_len(set) == 3;

	/* removing the head of a 3-node list must not leave a dangling next */
	if (ok)
		ok = ipfs_cid_set_remove(set, a) == 1 &&
		     ipfs_cid_set_len(set) == 2 &&
		     !ipfs_cid_set_has(set, a) &&
		     ipfs_cid_set_has(set, b) &&
		     ipfs_cid_set_has(set, c);

	/* ipfs_cid_set_keys previously looped forever (len++ instead of i++) */
	if (ok) {
		unsigned char** keys = ipfs_cid_set_keys(set);
		ok = keys != NULL && keys[0] != NULL && keys[1] != NULL && keys[2] == NULL &&
		     memcmp(keys[0], "bbb", 3) == 0 && memcmp(keys[1], "ccc", 3) == 0;
		if (keys) {
			for (int i = 0; keys[i] != NULL; i++)
				free(keys[i]);
			free(keys);
		}
	}

	if (ok)
		ok = ipfs_cid_set_remove(set, b) == 1 &&
		     ipfs_cid_set_remove(set, c) == 1 &&
		     ipfs_cid_set_len(set) == 0;
	ipfs_cid_set_destroy(&set);
	ipfs_cid_free(a);
	ipfs_cid_free(b);
	ipfs_cid_free(c);
	return ok;
}
