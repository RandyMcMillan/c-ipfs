/* Thin CLI verbs backed by the daemon API (with offline fallbacks where
 * they make sense): shutdown, stats, bootstrap list, refs, block.
 * Kubo-alignment pass — the endpoints existed; these are the verbs. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ipfs/cmd/cli.h"
#include "ipfs/core/ipfs_node.h"
#include "ipfs/core/http_request.h"
#include "ipfs/repo/init.h"
#include "ipfs/repo/fsrepo/fs_repo.h"
#include "ipfs/importer/exporter.h"
#include "ipfs/cid/cid.h"
#include "ipfs/blocks/block.h"
#include "ipfs/blocks/blockstore.h"
#include "libp2p/utils/vector.h"

/* open the repo as an offline node (API mode detected inside) */
static struct IpfsNode* verbs_node(struct CliArguments* args) {
	char* repo_dir = NULL;
	if (!ipfs_repo_get_directory(args->argc, args->argv, &repo_dir) || repo_dir == NULL)
		return NULL;
	struct IpfsNode* node = NULL;
	if (!ipfs_node_offline_new(repo_dir, &node))
		return NULL;
	return node;
}

/* POST /api/v0/<command>[/<sub>]?arg=<arg>; prints the response. */
static int verbs_api(struct IpfsNode* node, const char* command, const char* sub,
                     const char* arg, FILE* out) {
	struct HttpRequest* request = ipfs_core_http_request_new();
	if (request == NULL)
		return 0;
	request->command = (char*)command;
	request->sub_command = (char*)sub;
	if (arg != NULL) {
		request->arguments = libp2p_utils_vector_new(1);
		libp2p_utils_vector_add(request->arguments, (void*)arg);
	}
	char* response = NULL;
	size_t response_size = 0;
	int ok = ipfs_core_http_request_post(node, request, &response, &response_size, "", 0);
	if (ok && response != NULL && response_size > 0) {
		fwrite(response, 1, response_size, out);
		fputc('\n', out);
	}
	free(response);
	ipfs_core_http_request_free(request);
	return ok;
}

/* c-ipfs shutdown — stop the running daemon via the API */
int ipfs_cli_shutdown(struct CliArguments* args) {
	struct IpfsNode* node = verbs_node(args);
	if (node == NULL)
		return 0;
	if (node->mode != MODE_API_AVAILABLE) {
		fprintf(stderr, "no daemon running (nothing to shut down)\n");
		ipfs_node_free(node);
		return 0;
	}
	int ok = verbs_api(node, "shutdown", NULL, NULL, stdout);
	ipfs_node_free(node);
	if (ok)
		printf("daemon shutting down\n");
	return ok;
}

/* c-ipfs stats [bw|repo|dht] — operational stats (repo works offline too) */
int ipfs_cli_stats(struct CliArguments* args) {
	const char* which = args->argv[args->verb_index + 1];
	if (which == NULL)
		which = "repo";
	struct IpfsNode* node = verbs_node(args);
	if (node == NULL)
		return 0;
	int ok = 0;
	if (node->mode == MODE_API_AVAILABLE) {
		ok = verbs_api(node, "stats", which, NULL, stdout);
	} else if (strcmp(which, "repo") == 0) {
		char* repo_dir = NULL;
		long long size = 0, objects = 0;
		if (ipfs_repo_get_directory(args->argc, args->argv, &repo_dir) &&
		    ipfs_repo_fsrepo_stat_path(repo_dir, &size, &objects)) {
			fprintf(stdout, "{\"RepoSize\":%lld,\"NumObjects\":%lld,\"RepoPath\":\"%s\",\"Version\":\"18\"}\n",
				size, objects, repo_dir);
			ok = 1;
		}
	} else {
		fprintf(stderr, "stats %s needs a running daemon\n", which);
	}
	ipfs_node_free(node);
	return ok;
}

/* c-ipfs bootstrap list — configured bootstrap peers (offline, from config) */
int ipfs_cli_bootstrap(struct CliArguments* args) {
	const char* sub = args->argv[args->verb_index + 1];
	if (sub != NULL && strcmp(sub, "list") != 0) {
		fprintf(stderr, "usage: c-ipfs bootstrap list\n");
		return 0;
	}
	struct IpfsNode* node = verbs_node(args);
	if (node == NULL)
		return 0;
	int ok = 0;
	if (node->mode == MODE_API_AVAILABLE) {
		ok = verbs_api(node, "bootstrap", "list", NULL, stdout);
	} else if (node->repo != NULL && node->repo->config != NULL &&
	           node->repo->config->bootstrap_peers != NULL) {
		fprintf(stdout, "{\"Peers\":[");
		struct Libp2pVector* peers = node->repo->config->bootstrap_peers;
		for (int i = 0; i < peers->total; i++) {
			struct MultiAddress* ma = (struct MultiAddress*)libp2p_utils_vector_get(peers, i);
			fprintf(stdout, "%s\"%s\"", i > 0 ? "," : "",
				(ma != NULL && ma->string != NULL) ? ma->string : "");
		}
		fprintf(stdout, "]}\n");
		ok = 1;
	}
	ipfs_node_free(node);
	return ok;
}

/* c-ipfs refs <cid> — hashes of an object's direct links (kubo refs) */
int ipfs_cli_refs(struct CliArguments* args) {
	const char* arg = args->argv[args->verb_index + 1];
	if (arg == NULL) {
		fprintf(stderr, "usage: c-ipfs refs <cid>[/path]\n");
		return 0;
	}
	if (strncmp(arg, "/ipfs/", 6) == 0)
		arg += 6;
	struct IpfsNode* node = verbs_node(args);
	if (node == NULL)
		return 0;
	int ok = 0;
	if (node->mode == MODE_API_AVAILABLE) {
		ok = verbs_api(node, "refs", NULL, arg, stdout);
	} else {
		/* offline: reuse the #40 walker via ls JSON, extract the link hashes */
		char* ls_json = NULL;
		size_t ls_size = 0;
		FILE* mem = open_memstream(&ls_json, &ls_size);
		ok = ipfs_exporter_ls_path(node, arg, mem);
		fclose(mem);
		if (ok && ls_json != NULL) {
			const char* p = ls_json;
			int printed = 0;
			while ((p = strstr(p, "\"Links\":[")) != NULL) {
				p += 9;
				while (*p != '\0' && *p != ']') {
					const char* h = strstr(p, "\"Hash\":\"");
					if (h == NULL || h > strchr(p, ']'))
						break;
					h += 8;
					const char* e = strchr(h, '"');
					if (e == NULL)
						break;
					fprintf(stdout, "%.*s\n", (int)(e - h), h);
					printed++;
					p = e;
				}
				break;
			}
			ok = printed > 0 || strstr(ls_json, "\"Links\":[]") != NULL;
		}
		free(ls_json);
	}
	ipfs_node_free(node);
	return ok;
}

/* c-ipfs block get|stat <cid> — raw block bytes / size */
int ipfs_cli_block(struct CliArguments* args) {
	const char* sub = args->argv[args->verb_index + 1];
	const char* arg = args->argv[args->verb_index + 2];
	if (sub == NULL || arg == NULL ||
	    (strcmp(sub, "get") != 0 && strcmp(sub, "stat") != 0)) {
		fprintf(stderr, "usage: c-ipfs block get|stat <cid>\n");
		return 0;
	}
	struct IpfsNode* node = verbs_node(args);
	if (node == NULL)
		return 0;
	int ok = 0;
	if (node->mode == MODE_API_AVAILABLE) {
		ok = verbs_api(node, "block", sub, arg, stdout);
	} else {
		struct Cid* cid = NULL;
		if (ipfs_cid_decode_hash_from_base58((unsigned char*)arg, strlen(arg), &cid) && cid != NULL) {
			struct BlockstoreContext bsc;
			bsc.fs_repo = node->repo;
			struct Block* block = NULL;
			if (ipfs_blockstore_get(&bsc, cid, &block) && block != NULL) {
				if (strcmp(sub, "get") == 0) {
					fwrite(block->data, 1, block->data_length, stdout);
				} else {
					fprintf(stdout, "{\"Key\":\"%s\",\"Size\":%zu}\n", arg, block->data_length);
				}
				ipfs_block_free(block);
				ok = 1;
			}
			ipfs_cid_free(cid);
		}
	}
	ipfs_node_free(node);
	return ok;
}
