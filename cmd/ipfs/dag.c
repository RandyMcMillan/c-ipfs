#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "ipfs/cmd/ipfs/dag.h"
#include "ipfs/car/car.h"
#include "ipfs/cid/cid.h"
#include "ipfs/repo/init.h"
#include "ipfs/core/ipfs_node.h"
#include "ipfs/ipld/dag_cbor.h"
#include "ipfs/ipld/dag_json.h"
#include "ipfs/blocks/block.h"
#include "libp2p/utils/logger.h"
#include "libp2p/crypto/sha256.h"

static int dag_import(struct IpfsNode* node, const char* path) {
	FILE* input = NULL;
	if (strcmp(path, "-") == 0) {
		input = stdin;
	} else {
		input = fopen(path, "rb");
	}
	if (input == NULL) {
		fprintf(stderr, "dag import: cannot open %s\n", path);
		return 0;
	}
	struct Cid** roots = NULL;
	size_t nroots = 0, nblocks = 0;
	int ok = ipfs_car_import(node->repo, input, &roots, &nroots, &nblocks);
	if (input != stdin)
		fclose(input);
	if (!ok) {
		fprintf(stderr, "dag import: import failed\n");
		return 0;
	}
	for (size_t i = 0; i < nroots; i++) {
		char* root_str = NULL;
		if (ipfs_cid_to_string(roots[i], &root_str) && root_str != NULL) {
			printf("Root: %s\n", root_str);
			free(root_str);
		}
	}
	printf("Imported %zu blocks\n", nblocks);
	ipfs_car_roots_free(roots, nroots);
	return 1;
}

static int dag_export(struct IpfsNode* node, const char* cid_str) {
	struct Cid* root = NULL;
	if (!ipfs_cid_decode_hash_from_base58((const unsigned char*)cid_str, strlen(cid_str), &root) || root == NULL) {
		fprintf(stderr, "dag export: cannot parse CID %s\n", cid_str);
		return 0;
	}
	/* the CAR stream is stdout — nothing else may be printed there */
	size_t nblocks = 0;
	int ok = ipfs_car_export(node->repo, root, stdout, &nblocks);
	ipfs_cid_free(root);
	if (!ok) {
		fprintf(stderr, "dag export: export failed\n");
		return 0;
	}
	fprintf(stderr, "Exported %zu blocks\n", nblocks);
	return 1;
}

/* ---------------------------------------------------------------------------
 * dag put / dag get (#10): kubo-shaped dag-cbor object round-trip.
 *
 * put:  json (default) -> jsmn walk -> DagCborValue -> canonical dag-cbor
 *       (sorted map keys, float64) -> sha2-256 -> CIDv1 -> blockstore.
 *       raw input stores the bytes untouched under the --codec label.
 * get:  blockstore -> dag-cbor decode -> dag-json on stdout (links render
 *       as {"/":"<cid>"}, bytes as {"/":{"$bytes":"<b64>"}}); non-dag-cbor
 *       blocks stream raw.
 * ------------------------------------------------------------------------- */

static uint8_t* dag_read_all(const char* path, size_t* out_len) {
	FILE* f = (strcmp(path, "-") == 0) ? stdin : fopen(path, "rb");
	if (f == NULL)
		return NULL;
	size_t cap = 1 << 16, len = 0;
	uint8_t* buf = malloc(cap);
	if (buf == NULL) {
		if (f != stdin)
			fclose(f);
		return NULL;
	}
	for (;;) {
		if (len == cap) {
			cap *= 2;
			uint8_t* nb = realloc(buf, cap);
			if (nb == NULL) {
				free(buf);
				if (f != stdin)
					fclose(f);
				return NULL;
			}
			buf = nb;
		}
		size_t r = fread(buf + len, 1, cap - len, f);
		len += r;
		if (r == 0)
			break;
	}
	if (f != stdin)
		fclose(f);
	*out_len = len;
	return buf;
}

static int dag_put(struct IpfsNode* node, const char* path, const char* input_enc, const char* codec_name) {
	int codec;
	if (strcmp(codec_name, "dag-cbor") == 0)
		codec = CID_DAG_CBOR;
	else if (strcmp(codec_name, "raw") == 0)
		codec = CID_RAW;
	else {
		fprintf(stderr, "dag put: unsupported codec %s (dag-cbor, raw)\n", codec_name);
		return 0;
	}

	size_t input_len = 0;
	uint8_t* input = dag_read_all(path, &input_len);
	if (input == NULL) {
		fprintf(stderr, "dag put: cannot read %s\n", path);
		return 0;
	}

	uint8_t* block_bytes = NULL;
	size_t block_len = 0;
	if (strcmp(input_enc, "json") == 0 || strcmp(input_enc, "dag-json") == 0) {
		if (!ipfs_ipld_dag_json_to_cbor((const char*)input, input_len, &block_bytes, &block_len)) {
			fprintf(stderr, "dag put: invalid or unsupported dag-json input\n");
			free(input);
			return 0;
		}
	} else if (strcmp(input_enc, "raw") == 0) {
		block_bytes = input;
		block_len = input_len;
		input = NULL; /* ownership moved */
	} else {
		fprintf(stderr, "dag put: unsupported input-enc %s (json, raw)\n", input_enc);
		free(input);
		return 0;
	}
	free(input);

	uint8_t digest[32];
	libp2p_crypto_hashing_sha256(block_bytes, block_len, digest);

	/* CIDv1 carries the FULL multihash in cid->hash (the #10 convention) */
	unsigned char mh[34];
	mh[0] = 0x12;
	mh[1] = 0x20;
	memcpy(mh + 2, digest, 32);
	struct Cid* cid = ipfs_cid_new(1, mh, sizeof(mh), codec);
	if (cid == NULL) {
		free(block_bytes);
		return 0;
	}

	/* store under the bare-digest key convention (flatfs + lmdb record) */
	struct Cid store_cid;
	store_cid.version = cid->version;
	store_cid.codec = cid->codec;
	store_cid.hash = digest;
	store_cid.hash_length = sizeof(digest);
	struct Block block;
	block.cid = &store_cid;
	block.data = block_bytes;
	block.data_length = block_len;
	size_t written = 0;
	if (!ipfs_repo_fsrepo_block_write(&block, node->repo, &written)) {
		fprintf(stderr, "dag put: blockstore write failed\n");
		ipfs_cid_free(cid);
		free(block_bytes);
		return 0;
	}
	free(block_bytes);

	char* cid_str = NULL;
	ipfs_cid_to_string(cid, &cid_str);
	ipfs_cid_free(cid);
	if (cid_str == NULL) {
		fprintf(stderr, "dag put: cid render failed\n");
		return 0;
	}
	printf("%s\n", cid_str);
	free(cid_str);
	return 1;
}

static int dag_get(struct IpfsNode* node, const char* cid_str) {
	struct Cid* cid = NULL;
	if (!ipfs_cid_decode_hash_from_base58((const unsigned char*)cid_str, strlen(cid_str), &cid) || cid == NULL) {
		fprintf(stderr, "dag get: cannot parse CID %s\n", cid_str);
		return 0;
	}
	const unsigned char* digest = NULL;
	size_t digest_len = 0;
	if (!ipfs_cid_digest(cid, &digest, &digest_len)) {
		ipfs_cid_free(cid);
		return 0;
	}
	struct Block* block = NULL;
	if (!ipfs_repo_fsrepo_block_read(digest, digest_len, &block, node->repo) || block == NULL) {
		fprintf(stderr, "dag get: block not found (offline read; fetch via the daemon first)\n");
		ipfs_cid_free(cid);
		return 0;
	}
	int codec = cid->codec;
	ipfs_cid_free(cid);

	int ok = 1;
	if (codec == CID_DAG_CBOR) {
		char* json = NULL;
		size_t json_len = 0;
		if (!ipfs_ipld_cbor_to_dag_json(block->data, block->data_length, &json, &json_len)) {
			fprintf(stderr, "dag get: dag-cbor decode failed\n");
			ok = 0;
		} else {
			if (json_len > 0 && fwrite(json, 1, json_len, stdout) != json_len)
				ok = 0;
			if (ok)
				fputc('\n', stdout);
			free(json);
		}
	} else {
		if (block->data_length > 0 && fwrite(block->data, 1, block->data_length, stdout) != block->data_length)
			ok = 0;
	}
	ipfs_block_free(block);
	return ok;
}

int ipfs_dag(int argc, char** argv) {
	/* collect positionals in order (dag, sub, target), consuming the
	 * --codec/--store-codec/--input-enc/--input-codec switch values in
	 * either --k v or --k=v form wherever they appear */
	const char* positional[3] = {NULL, NULL, NULL};
	int npositional = 0;
	const char* codec = "dag-cbor";
	const char* input_enc = "json";
	for (int i = 1; i < argc; i++) {
		if (strncmp(argv[i], "--codec=", 8) == 0) {
			codec = argv[i] + 8;
		} else if (strcmp(argv[i], "--codec") == 0 && i + 1 < argc) {
			codec = argv[++i];
		} else if (strncmp(argv[i], "--store-codec=", 14) == 0) {
			codec = argv[i] + 14; /* kubo's spelling */
		} else if (strcmp(argv[i], "--store-codec") == 0 && i + 1 < argc) {
			codec = argv[++i];
		} else if (strncmp(argv[i], "--input-enc=", 12) == 0) {
			input_enc = argv[i] + 12;
		} else if (strcmp(argv[i], "--input-enc") == 0 && i + 1 < argc) {
			input_enc = argv[++i];
		} else if (strncmp(argv[i], "--input-codec=", 14) == 0) {
			input_enc = argv[i] + 14; /* kubo's spelling */
		} else if (strcmp(argv[i], "--input-codec") == 0 && i + 1 < argc) {
			input_enc = argv[++i];
		} else if (argv[i][0] != '-' || strcmp(argv[i], "-") == 0) {
			/* a lone "-" is the conventional stdin/stdout positional, not a
			 * switch (dag import - / dag put -) */
			if (npositional < 3)
				positional[npositional++] = argv[i];
		}
	}
	if (npositional < 3) {
		fprintf(stderr, "Usage: ipfs dag import <file.car>|\"-\" | ipfs dag export <cid>\n"
		                "       ipfs dag put [--input-enc json|raw] [--codec dag-cbor|raw] <file|\"-\">\n"
		                "       ipfs dag get <cid>\n");
		return 0;
	}
	const char* sub = positional[1];
	const char* target = positional[2];

	char* repo_path = NULL;
	if (!ipfs_repo_get_directory(argc, argv, &repo_path)) {
		fprintf(stderr, "Unable to open repository: %s\n", repo_path);
		return 0;
	}
	struct IpfsNode* local_node = NULL;
	if (!ipfs_node_offline_new(repo_path, &local_node)) {
		fprintf(stderr, "Unable to create offline node.\n");
		return 0;
	}

	int ret = 0;
	if (strcmp(sub, "import") == 0) {
		ret = dag_import(local_node, target);
	} else if (strcmp(sub, "export") == 0) {
		ret = dag_export(local_node, target);
	} else if (strcmp(sub, "put") == 0) {
		ret = dag_put(local_node, target, input_enc, codec);
	} else if (strcmp(sub, "get") == 0) {
		ret = dag_get(local_node, target);
	} else {
		fprintf(stderr, "Usage: ipfs dag import <file.car>|\"-\" | ipfs dag export <cid>\n"
		                "       ipfs dag put [--input-enc json|raw] [--codec dag-cbor|raw] <file|\"-\">\n"
		                "       ipfs dag get <cid>\n");
	}

	ipfs_node_free(local_node);
	return ret;
}
