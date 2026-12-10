#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#include "ipfs/ipld/dag_cbor.h"
#include "ipfs/ipld/dag_json.h"

int test_ipld_dag_cbor_link_encode_decode(void) {
	int retVal = 0;
	uint8_t mock_cid[34] = {0x12, 0x20};
	struct DagCborLink link;
	uint8_t decoded[128];
	size_t decoded_len = sizeof(decoded);

	memset(&mock_cid[2], 0xAB, 32);

	// Test encode
	if (!ipfs_ipld_dag_cbor_link_encode(mock_cid, sizeof(mock_cid), &link)) {
		fprintf(stderr, "encode failed\n");
		goto exit;
	}

	// Expected length: 2 (tag) + 2 (bstr header for 35 >= 24: 0x58 0x23) + 1 (multibase) + 34 (cid) = 39
	if (link.len != 39) {
		fprintf(stderr, "unexpected encoded length: %zu != 39\n", link.len);
		goto exit;
	}

	// Verify tag 42 header
	if (!ipfs_ipld_dag_cbor_link_is_tag42(link.bytes, link.len)) {
		fprintf(stderr, "is_tag42 failed on valid link\n");
		goto exit;
	}

	// Test decode
	if (!ipfs_ipld_dag_cbor_link_decode(&link, decoded, &decoded_len)) {
		fprintf(stderr, "decode failed\n");
		goto exit;
	}

	if (decoded_len != sizeof(mock_cid)) {
		fprintf(stderr, "decoded length mismatch: %zu != %zu\n", decoded_len, sizeof(mock_cid));
		goto exit;
	}

	if (memcmp(decoded, mock_cid, sizeof(mock_cid)) != 0) {
		fprintf(stderr, "decoded bytes mismatch\n");
		goto exit;
	}

	retVal = 1;
exit:
	return retVal;
}

int test_ipld_dag_cbor_link_small_cid(void) {
	int retVal = 0;
	uint8_t small_cid[4] = {0x12, 0x20, 0xAB, 0xCD};
	struct DagCborLink link;
	uint8_t decoded[128];
	size_t decoded_len = sizeof(decoded);

	if (!ipfs_ipld_dag_cbor_link_encode(small_cid, sizeof(small_cid), &link)) {
		goto exit;
	}

	if (link.len != 8) { // 2 + 1 + 1 + 4 = 8
		fprintf(stderr, "small cid length mismatch: %zu != 8\n", link.len);
		goto exit;
	}

	if (!ipfs_ipld_dag_cbor_link_decode(&link, decoded, &decoded_len)) {
		goto exit;
	}

	if (decoded_len != 4 || memcmp(decoded, small_cid, 4) != 0) {
		goto exit;
	}

	retVal = 1;
exit:
	return retVal;
}

int test_ipld_dag_cbor_link_large_cid(void) {
	int retVal = 0;
	uint8_t large_cid[100];
	struct DagCborLink link;
	uint8_t decoded[128];
	size_t decoded_len = sizeof(decoded);

	memset(large_cid, 0x42, sizeof(large_cid));

	if (!ipfs_ipld_dag_cbor_link_encode(large_cid, sizeof(large_cid), &link)) {
		goto exit;
	}

	// 100 + 1 = 101 bytes payload -> needs 2-byte bstr header (0x58 0x65)
	// tag=2, bstr header=2, multibase=1, cid=100 -> total = 105
	if (link.len != 105) {
		fprintf(stderr, "large cid length mismatch: %zu != 105\n", link.len);
		goto exit;
	}

	if (!ipfs_ipld_dag_cbor_link_decode(&link, decoded, &decoded_len)) {
		goto exit;
	}

	if (decoded_len != 100 || memcmp(decoded, large_cid, 100) != 0) {
		goto exit;
	}

	retVal = 1;
exit:
	return retVal;
}

int test_ipld_dag_cbor_link_invalid_inputs(void) {
	int retVal = 0;
	struct DagCborLink link;
	uint8_t mock_cid[4] = {0x12, 0x20, 0xAB, 0xCD};

	// NULL cid_bytes
	if (ipfs_ipld_dag_cbor_link_encode(NULL, 4, &link)) {
		fprintf(stderr, "should reject NULL cid_bytes\n");
		goto exit;
	}

	// NULL out
	if (ipfs_ipld_dag_cbor_link_encode(mock_cid, 4, NULL)) {
		fprintf(stderr, "should reject NULL out\n");
		goto exit;
	}

	// zero length
	if (ipfs_ipld_dag_cbor_link_encode(mock_cid, 0, &link)) {
		fprintf(stderr, "should reject zero length\n");
		goto exit;
	}

	// oversized
	uint8_t big[200];
	if (ipfs_ipld_dag_cbor_link_encode(big, 200, &link)) {
		fprintf(stderr, "should reject oversized cid\n");
		goto exit;
	}

	// is_tag42 on non-tag42 bytes
	uint8_t bad[] = {0xD8, 0x01};
	if (ipfs_ipld_dag_cbor_link_is_tag42(bad, sizeof(bad))) {
		fprintf(stderr, "should reject non-42 tag\n");
		goto exit;
	}

	// is_tag42 too short
	if (ipfs_ipld_dag_cbor_link_is_tag42(bad, 1)) {
		fprintf(stderr, "should reject short buffer\n");
		goto exit;
	}

	retVal = 1;
exit:
	return retVal;
}

int test_ipld_dag_cbor_link_decode_corrupt(void) {
	int retVal = 0;
	struct DagCborLink link;
	uint8_t decoded[128];
	size_t decoded_len = sizeof(decoded);

	// Bad tag
	uint8_t bad_tag[] = {0xD8, 0x01, 0x45, 0x00, 0x12, 0x20, 0xAB, 0xCD};
	memcpy(link.bytes, bad_tag, sizeof(bad_tag));
	link.len = sizeof(bad_tag);
	if (ipfs_ipld_dag_cbor_link_decode(&link, decoded, &decoded_len)) {
		fprintf(stderr, "should reject wrong tag\n");
		goto exit;
	}

	// Bad multibase prefix
	uint8_t bad_base[] = {0xD8, 0x2A, 0x45, 0x01, 0x12, 0x20, 0xAB, 0xCD};
	memcpy(link.bytes, bad_base, sizeof(bad_base));
	link.len = sizeof(bad_base);
	if (ipfs_ipld_dag_cbor_link_decode(&link, decoded, &decoded_len)) {
		fprintf(stderr, "should reject wrong multibase prefix\n");
		goto exit;
	}

	// Truncated
	uint8_t truncated[] = {0xD8, 0x2A, 0x45};
	memcpy(link.bytes, truncated, sizeof(truncated));
	link.len = sizeof(truncated);
	if (ipfs_ipld_dag_cbor_link_decode(&link, decoded, &decoded_len)) {
		fprintf(stderr, "should reject truncated data\n");
		goto exit;
	}

	retVal = 1;
exit:
	return retVal;
}

int test_dag_cbor_value_roundtrip(void) {
	struct DagCborValue* m = dag_cbor_value_new_map();
	dag_cbor_value_map_set(m, "a", dag_cbor_value_new_int(42));
	dag_cbor_value_map_set(m, "b", dag_cbor_value_new_bool(1));
	dag_cbor_value_map_set(m, "c", dag_cbor_value_new_string("hello"));
	struct DagCborValue* arr = dag_cbor_value_new_array();
	dag_cbor_value_array_append(arr, dag_cbor_value_new_int(1));
	dag_cbor_value_array_append(arr, dag_cbor_value_new_int(2));
	dag_cbor_value_map_set(m, "d", arr);

	uint8_t* buf = NULL;
	size_t len = 0;
	if (!dag_cbor_encode(m, &buf, &len)) {
		dag_cbor_value_free(m);
		return 0;
	}

	struct DagCborValue* dec = NULL;
	if (!dag_cbor_decode(buf, len, &dec)) {
		free(buf);
		dag_cbor_value_free(m);
		return 0;
	}

	int ok = (dec->type == DAG_CBOR_TYPE_MAP && dec->as.map.count == 4);
	free(buf);
	dag_cbor_value_free(m);
	dag_cbor_value_free(dec);
	return ok;
}

int test_dag_cbor_decode_strict_and_bounds(void) {
	int retVal = 0;
	struct DagCborValue* dec = NULL;

	/* trailing garbage after a valid value must be rejected */
	const uint8_t trailing[] = {0x01, 0x00};
	if (dag_cbor_decode(trailing, sizeof(trailing), &dec) || dec != NULL) {
		fprintf(stderr, "should reject trailing bytes\n");
		goto exit;
	}

	/* zero-length tag-42 link payload */
	const uint8_t empty_link[] = {0xD8, 0x2A, 0x40};
	if (dag_cbor_decode(empty_link, sizeof(empty_link), &dec) || dec != NULL) {
		fprintf(stderr, "should reject empty tag-42 link\n");
		goto exit;
	}

	/* 64-bit byte-string length that would wrap *pos + n */
	const uint8_t wrap_bytes[] = {0x5B, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
	if (dag_cbor_decode(wrap_bytes, sizeof(wrap_bytes), &dec) || dec != NULL) {
		fprintf(stderr, "should reject wrapping byte-string length\n");
		goto exit;
	}

	/* map key with an embedded NUL would truncate/collide in the C map API */
	const uint8_t nul_key[] = {0xA1, 0x62, 'a', 0x00, 0x01};
	if (dag_cbor_decode(nul_key, sizeof(nul_key), &dec) || dec != NULL) {
		fprintf(stderr, "should reject embedded-NUL map key\n");
		goto exit;
	}

	/* INT64_MIN negative-int boundary must not hit signed-overflow UB */
	struct DagCborValue* minv = dag_cbor_value_new_int(INT64_MIN);
	uint8_t* buf = NULL;
	size_t len = 0;
	if (!dag_cbor_encode(minv, &buf, &len)) {
		dag_cbor_value_free(minv);
		goto exit;
	}
	dag_cbor_value_free(minv);
	if (!dag_cbor_decode(buf, len, &dec)) {
		free(buf);
		fprintf(stderr, "failed to decode INT64_MIN\n");
		goto exit;
	}
	free(buf);
	int min_ok = (dec->type == DAG_CBOR_TYPE_INT && dec->as.integer == INT64_MIN);
	dag_cbor_value_free(dec);
	dec = NULL;
	if (!min_ok) {
		fprintf(stderr, "INT64_MIN roundtrip mismatch\n");
		goto exit;
	}

	/* half-float +/-Inf and NaN */
	const uint8_t pos_inf[] = {0xF9, 0x7C, 0x00};
	const uint8_t quiet_nan[] = {0xF9, 0x7E, 0x00};
	if (!dag_cbor_decode(pos_inf, sizeof(pos_inf), &dec) || !isinf(dec->as.floating) || dec->as.floating < 0) {
		fprintf(stderr, "half-float +Inf mismatch\n");
		goto exit;
	}
	dag_cbor_value_free(dec);
	dec = NULL;
	if (!dag_cbor_decode(quiet_nan, sizeof(quiet_nan), &dec) || !isnan(dec->as.floating)) {
		fprintf(stderr, "half-float NaN mismatch\n");
		goto exit;
	}
	dag_cbor_value_free(dec);
	dec = NULL;

	/* exercise array + map growth past initial capacity (8) */
	struct DagCborValue* m = dag_cbor_value_new_map();
	char key[16];
	for (int i = 0; i < 20; i++) {
		snprintf(key, sizeof(key), "k%02d", i);
		if (!dag_cbor_value_map_set(m, key, dag_cbor_value_new_int(i))) {
			dag_cbor_value_free(m);
			goto exit;
		}
	}
	if (!dag_cbor_value_map_set(m, "k05", dag_cbor_value_new_string("replaced"))) {
		dag_cbor_value_free(m);
		goto exit;
	}
	buf = NULL;
	len = 0;
	if (!dag_cbor_encode(m, &buf, &len) || !dag_cbor_decode(buf, len, &dec)) {
		free(buf);
		dag_cbor_value_free(m);
		goto exit;
	}
	free(buf);
	dag_cbor_value_free(m);
	int map_ok = (dec->type == DAG_CBOR_TYPE_MAP && dec->as.map.count == 20);
	dag_cbor_value_free(dec);
	dec = NULL;
	if (!map_ok) {
		fprintf(stderr, "20-entry map roundtrip mismatch\n");
		goto exit;
	}

	retVal = 1;
exit:
	dag_cbor_value_free(dec);
	return retVal;
}

int test_ipld_dag_json_roundtrip(void) {
	const char* doc =
	        "{\"zeta\":[1,2,3],\"alpha\":\"cbor-check\",\"raw\":{\"/\":{\"$bytes\":\"aGk=\"}},"
	        "\"link\":{\"/\":\"bafyreihlygrpzugfdllxqjqmih2lcf7eqrgmzbedsmy56i5dpngfq7ll5e\"}}";
	uint8_t* cbor1 = NULL;
	size_t cbor1_len = 0;
	if (!ipfs_ipld_dag_json_to_cbor(doc, strlen(doc), &cbor1, &cbor1_len) || cbor1 == NULL)
		return 0;

	char* rendered = NULL;
	size_t rendered_len = 0;
	if (!ipfs_ipld_cbor_to_dag_json(cbor1, cbor1_len, &rendered, &rendered_len) || rendered == NULL) {
		free(cbor1);
		return 0;
	}

	uint8_t* cbor2 = NULL;
	size_t cbor2_len = 0;
	int ok = ipfs_ipld_dag_json_to_cbor(rendered, rendered_len, &cbor2, &cbor2_len) &&
	         cbor2_len == cbor1_len && memcmp(cbor1, cbor2, cbor1_len) == 0;
	if (!ok)
		fprintf(stderr, "dag-json roundtrip mismatch: %s\n", rendered);

	/* malformed base64 and non-CID links must fail closed */
	uint8_t* bad = NULL;
	size_t bad_len = 0;
	const char* bad_b64 = "{\"x\":{\"/\":{\"$bytes\":\"!!!\"}}}";
	const char* bad_link = "{\"x\":{\"/\":\"not-a-cid\"}}";
	ok = ok && !ipfs_ipld_dag_json_to_cbor(bad_b64, strlen(bad_b64), &bad, &bad_len) && bad == NULL &&
	     !ipfs_ipld_dag_json_to_cbor(bad_link, strlen(bad_link), &bad, &bad_len) && bad == NULL;

	free(cbor1);
	free(cbor2);
	free(rendered);
	return ok;
}
