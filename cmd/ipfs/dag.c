#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ipfs/cmd/ipfs/dag.h"
#include "ipfs/car/car.h"
#include "ipfs/cid/cid.h"
#include "ipfs/repo/init.h"
#include "ipfs/core/ipfs_node.h"
#include "libp2p/utils/logger.h"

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

int ipfs_dag(int argc, char** argv) {
	/* locate the verb ("dag"), subcommand, and target, skipping switches */
	int verb_index = -1;
	for (int i = 1; i < argc; i++) {
		if (argv[i][0] != '-') {
			verb_index = i;
			break;
		}
	}
	if (verb_index < 0 || verb_index + 2 >= argc) {
		fprintf(stderr, "Usage: ipfs dag import <file.car>|\"-\" | ipfs dag export <cid>\n");
		return 0;
	}
	const char* sub = argv[verb_index + 1];
	const char* target = argv[verb_index + 2];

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
	} else {
		fprintf(stderr, "Usage: ipfs dag import <file.car>|\"-\" | ipfs dag export <cid>\n");
	}

	ipfs_node_free(local_node);
	return ret;
}
