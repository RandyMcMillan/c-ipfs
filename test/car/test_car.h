#pragma once

#include <stdio.h>
#include <string.h>

#include "../test_helper.h"
#include "ipfs/car/car.h"
#include "ipfs/importer/importer.h"
#include "ipfs/importer/exporter.h"
#include "ipfs/core/ipfs_node.h"
#include "ipfs/merkledag/merkledag.h"

/* multi-chunk file -> CAR export -> fresh repo import -> cat == source */
int test_car_roundtrip() {
	size_t bytes_size = 614400; // 600KB > 2 x 256KB chunks
	unsigned char file_bytes[bytes_size];
	const char* fileName = "./tmp/test_car_src.tmp";
	const char* repo1 = "./tmp/car_repo_1";
	const char* repo2 = "./tmp/car_repo_2";
	struct IpfsNode* node1 = NULL;
	struct IpfsNode* node2 = NULL;
	struct HashtableNode* write_node = NULL;
	struct HashtableNode* read_node = NULL;
	struct Cid* root = NULL;
	struct Cid** roots = NULL;
	size_t nroots = 0, nblocks = 0, nimported = 0, bytes_written = 0;
	FILE* car = NULL;
	FILE* out = NULL;
	int retVal = 0;

	create_bytes(file_bytes, bytes_size);
	create_file(fileName, file_bytes, bytes_size);

	if (!drop_and_build_repository(repo1, 4101, NULL, NULL))
		goto exit;
	if (!ipfs_node_offline_new(repo1, &node1))
		goto exit;
	if (ipfs_import_file(NULL, fileName, &write_node, node1, &bytes_written, 1) == 0)
		goto exit;

	root = ipfs_cid_new(0, write_node->hash, write_node->hash_size, CID_DAG_PROTOBUF);
	if (root == NULL)
		goto exit;

	// export
	car = tmpfile();
	if (car == NULL)
		goto exit;
	if (!ipfs_car_export(node1->repo, root, car, &nblocks))
		goto exit;
	if (nblocks < 3) { // root + at least 2 chunks
		fprintf(stderr, "test_car_roundtrip: expected >= 3 blocks, got %zu\n", nblocks);
		goto exit;
	}

	// import into a fresh repo
	if (!drop_and_build_repository(repo2, 4102, NULL, NULL))
		goto exit;
	if (!ipfs_node_offline_new(repo2, &node2))
		goto exit;
	rewind(car);
	if (!ipfs_car_import(node2->repo, car, &roots, &nroots, &nimported))
		goto exit;
	if (nimported != nblocks) {
		fprintf(stderr, "test_car_roundtrip: imported %zu of %zu blocks\n", nimported, nblocks);
		goto exit;
	}
	if (nroots != 1 || roots == NULL || roots[0]->hash_length != write_node->hash_size ||
	    memcmp(roots[0]->hash, write_node->hash, write_node->hash_size) != 0) {
		fprintf(stderr, "test_car_roundtrip: root mismatch after import\n");
		goto exit;
	}

	// cat from repo2 must reproduce the source bytes
	if (!ipfs_merkledag_get(write_node->hash, write_node->hash_size, &read_node, node2->repo))
		goto exit;
	out = tmpfile();
	if (out == NULL)
		goto exit;
	if (!ipfs_exporter_cat_node(read_node, node2, out))
		goto exit;
	fflush(out);
	if (ftell(out) != (long)bytes_size) {
		fprintf(stderr, "test_car_roundtrip: cat size %ld != %zu\n", ftell(out), bytes_size);
		goto exit;
	}
	rewind(out);
	unsigned char buf[65536];
	size_t pos = 0;
	while (pos < bytes_size) {
		size_t want = bytes_size - pos > sizeof(buf) ? sizeof(buf) : bytes_size - pos;
		size_t got = fread(buf, 1, want, out);
		if (got != want || memcmp(buf, &file_bytes[pos], want) != 0) {
			fprintf(stderr, "test_car_roundtrip: content mismatch at offset %zu\n", pos);
			goto exit;
		}
		pos += got;
	}

	retVal = 1;
exit:
	if (car != NULL)
		fclose(car);
	if (out != NULL)
		fclose(out);
	ipfs_car_roots_free(roots, nroots);
	ipfs_cid_free(root);
	if (read_node != NULL)
		ipfs_hashtable_node_free(read_node);
	if (write_node != NULL)
		ipfs_hashtable_node_free(write_node);
	if (node1 != NULL)
		ipfs_node_free(node1);
	if (node2 != NULL)
		ipfs_node_free(node2);
	return retVal;
}

/* CAR v2 and garbage must be rejected politely */
int test_car_import_rejects_bad_input() {
	const char* repo = "./tmp/car_repo_bad";
	struct IpfsNode* node = NULL;
	int retVal = 0;
	FILE* f = NULL;

	if (!drop_and_build_repository(repo, 4103, NULL, NULL))
		goto exit;
	if (!ipfs_node_offline_new(repo, &node))
		goto exit;

	// CAR v2 pragma: varint(0x0202) = 0x82 0x04
	f = tmpfile();
	if (f == NULL)
		goto exit;
	unsigned char v2[64] = {0x82, 0x04};
	memset(&v2[2], 0, sizeof(v2) - 2);
	fwrite(v2, 1, sizeof(v2), f);
	rewind(f);
	if (ipfs_car_import(node->repo, f, NULL, NULL, NULL)) {
		fprintf(stderr, "test_car_import_rejects_bad_input: v2 accepted\n");
		goto exit;
	}
	fclose(f);
	f = NULL;

	// garbage
	f = tmpfile();
	if (f == NULL)
		goto exit;
	fwrite("this is not a car file at all", 1, 29, f);
	rewind(f);
	if (ipfs_car_import(node->repo, f, NULL, NULL, NULL)) {
		fprintf(stderr, "test_car_import_rejects_bad_input: garbage accepted\n");
		goto exit;
	}
	fclose(f);
	f = NULL;

	/* A 64-bit CBOR byte-string length must not wrap the header cursor. */
	f = tmpfile();
	if (f == NULL)
		goto exit;
	unsigned char wrapped_length[] = {
	        29, 0xa2, 0x65, 'r', 'o', 'o', 't', 's', 0x81, 0xd8, 0x2a, 0x5b,
	        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00,
	        0x67, 'v', 'e', 'r', 's', 'i', 'o', 'n', 0x01};
	if (fwrite(wrapped_length, 1, sizeof(wrapped_length), f) != sizeof(wrapped_length))
		goto exit;
	rewind(f);
	if (ipfs_car_import(node->repo, f, NULL, NULL, NULL)) {
		fprintf(stderr, "test_car_import_rejects_bad_input: wrapping CBOR length accepted\n");
		goto exit;
	}

	retVal = 1;
exit:
	if (f != NULL)
		fclose(f);
	if (node != NULL)
		ipfs_node_free(node);
	return retVal;
}

/* Duplicate "roots" keys in a CAR v1 CBOR header must be rejected without
 * leaking the first roots array. */
int test_car_duplicate_roots_rejected(void) {
	const char* repo = "./tmp/car_repo_dup_roots";
	struct IpfsNode* node = NULL;
	FILE* f = NULL;
	int ok = 0;

	if (!drop_and_build_repository(repo, 4104, NULL, NULL))
		goto exit;
	if (!ipfs_node_offline_new(repo, &node))
		goto exit;
	f = tmpfile();
	if (f == NULL)
		goto exit;

	/* map(3) { "roots": [], "roots": [], "version": 1 } */
	unsigned char hdr[] = {
	        0xa3,
	        0x65, 'r', 'o', 'o', 't', 's', 0x80,
	        0x65, 'r', 'o', 'o', 't', 's', 0x80,
	        0x67, 'v', 'e', 'r', 's', 'i', 'o', 'n', 0x01};
	unsigned char len_byte = (unsigned char)sizeof(hdr);
	if (fwrite(&len_byte, 1, 1, f) != 1 ||
	    fwrite(hdr, 1, sizeof(hdr), f) != sizeof(hdr))
		goto exit;
	rewind(f);
	if (ipfs_car_import(node->repo, f, NULL, NULL, NULL)) {
		fprintf(stderr, "duplicate roots CAR header was accepted\n");
		goto exit;
	}
	ok = 1;
exit:
	if (f != NULL)
		fclose(f);
	if (node != NULL)
		ipfs_node_free(node);
	return ok;
}
