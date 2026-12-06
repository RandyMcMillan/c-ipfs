#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "ipfs/cmd/ipfs/get.h"
#include "ipfs/importer/exporter.h"
#include "ipfs/repo/init.h"
#include "ipfs/repo/fsrepo/jsmn.h"
#include "ipfs/core/ipfs_node.h"
#include "ipfs/core/http_request.h"
#include "libp2p/utils/logger.h"
#include "libp2p/utils/vector.h"

/* one API round-trip; returns malloc'd response bytes (caller frees) */
static int get_api_post(struct IpfsNode* node, const char* command, const char* arg,
                        char** resp, size_t* resp_size) {
	struct HttpRequest* request = ipfs_core_http_request_new();
	if (request == NULL)
		return 0;
	request->command = (char*)command;
	if (arg != NULL) {
		request->arguments = libp2p_utils_vector_new(1);
		libp2p_utils_vector_add(request->arguments, (void*)arg);
	}
	int ok = ipfs_core_http_request_post(node, request, resp, resp_size, "", 0);
	ipfs_core_http_request_free(request);
	return ok;
}

/* #26: online get — walk the tree through the DAEMON's API (ls + cat), so
 * content the local repo doesn't have is fetched over bitswap by the daemon.
 * Directory = links with names; links with empty names are file chunks (cat
 * reassembles); no links = small file. */
#define GET_WALK_MAX_DEPTH 32

static int get_api_walk(struct IpfsNode* node, const char* path, const char* out, int depth) {
	if (depth > GET_WALK_MAX_DEPTH) {
		fprintf(stderr, "get: max depth exceeded at %s\n", path);
		return 0;
	}

	char* ls_resp = NULL;
	size_t ls_size = 0;
	int nlinks = 0;
	int named_links = 0;
	char (*names)[256] = NULL;
	char (*hashes)[128] = NULL;

	if (get_api_post(node, "ls", path, &ls_resp, &ls_size) && ls_resp != NULL) {
		jsmn_parser parser;
		jsmntok_t toks[1024];
		jsmn_init(&parser);
		int nt = jsmn_parse(&parser, ls_resp, ls_size, toks, 1024);
		if (nt > 0) {
			/* find the "Links" key, then walk its objects for Name/Hash */
			int in_links = 0;
			int cur_name = 0, cur_hash = 0;
			names = calloc(256, sizeof(*names));
			hashes = calloc(256, sizeof(*hashes));
			for (int i = 1; i < nt && nlinks < 256; i++) {
				if (toks[i].type != JSMN_STRING)
					continue;
				int len = toks[i].end - toks[i].start;
				const char* s = ls_resp + toks[i].start;
				if (!in_links) {
					if (len == 5 && memcmp(s, "Links", 5) == 0)
						in_links = 1;
					continue;
				}
				if (len == 4 && memcmp(s, "Name", 4) == 0 && i + 1 < nt) {
					int vlen = toks[i + 1].end - toks[i + 1].start;
					if (vlen > 0 && vlen < 256) {
						memcpy(names[nlinks], ls_resp + toks[i + 1].start,
						       (size_t)(vlen < 255 ? vlen : 255));
						names[nlinks][vlen < 255 ? vlen : 255] = 0;
						cur_name = 1;
					}
				} else if (len == 4 && memcmp(s, "Hash", 4) == 0 && i + 1 < nt) {
					int vlen = toks[i + 1].end - toks[i + 1].start;
					if (vlen > 0 && vlen < 128) {
						memcpy(hashes[nlinks], ls_resp + toks[i + 1].start,
						       (size_t)(vlen < 127 ? vlen : 127));
						hashes[nlinks][vlen < 127 ? vlen : 127] = 0;
						cur_hash = 1;
					}
				}
				if (cur_name && cur_hash) {
					/* strip a trailing '/' some dir links carry */
					size_t nl = strlen(names[nlinks]);
					if (nl > 0 && names[nlinks][nl - 1] == '/')
						names[nlinks][nl - 1] = 0;
					if (names[nlinks][0] != 0)
						named_links++;
					nlinks++;
					cur_name = 0;
					cur_hash = 0;
				}
			}
		}
	}
	free(ls_resp);

	if (nlinks > 0 && named_links == nlinks) {
		/* directory: mkdir + recurse */
		if (mkdir(out, 0755) != 0) {
			struct stat st;
			if (stat(out, &st) != 0 || !S_ISDIR(st.st_mode)) {
				fprintf(stderr, "get: cannot create directory %s\n", out);
				free(names);
				free(hashes);
				return 0;
			}
		}
		int ok = 1;
		for (int i = 0; i < nlinks && ok; i++) {
			char child_out[1024];
			snprintf(child_out, sizeof(child_out), "%s/%s", out, names[i]);
			ok = get_api_walk(node, hashes[i], child_out, depth + 1);
		}
		free(names);
		free(hashes);
		return ok;
	}
	free(names);
	free(hashes);

	/* file (small or chunked): cat streams the reassembled bytes */
	char* data = NULL;
	size_t data_size = 0;
	if (!get_api_post(node, "cat", path, &data, &data_size) || data == NULL) {
		fprintf(stderr, "get: cat failed for %s\n", path);
		free(data);
		return 0;
	}
	FILE* f = fopen(out, "wb");
	if (f == NULL) {
		fprintf(stderr, "get: cannot open %s for writing\n", out);
		free(data);
		return 0;
	}
	size_t wrote = data_size > 0 ? fwrite(data, 1, data_size, f) : 0;
	fclose(f);
	free(data);
	return data_size == 0 || wrote == data_size;
}

int ipfs_get(int argc, char** argv) {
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

    /* Parse: skip the verb (first non-flag token), then <cid>[/path],
     * optional -o/--output <path> or a positional output. The old scan
     * took argv[hash+2] verbatim, so `get <cid> -o dir` wrote to a file
     * literally named "-o". */
    const char* hash = NULL;
    const char* outfile = NULL;
    int seen_verb = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-o") == 0 || strcmp(argv[i], "--output") == 0) {
            if (i + 1 < argc)
                outfile = argv[++i];
            continue;
        }
        if (argv[i][0] == '-')
            continue;
        if (!seen_verb) {
            seen_verb = 1;
            continue;
        }
        if (hash == NULL) {
            hash = argv[i];
            continue;
        }
        if (outfile == NULL)
            outfile = argv[i];
    }
    if (hash == NULL) {
        fprintf(stderr, "Usage: ipfs get <cid>[/path] [-o <out>]\n");
        ipfs_node_free(local_node);
        return 0;
    }
    if (outfile == NULL)
        outfile = hash;

    int ret = 0;
    if (local_node->mode == MODE_API_AVAILABLE) {
        /* #26: a running daemon can FETCH — walk through its API so remote
         * content comes over bitswap instead of failing offline. */
        ret = get_api_walk(local_node, hash, outfile, 0);
    } else {
        ret = ipfs_exporter_get_path(local_node, hash, outfile);
    }
    if (!ret) {
        fprintf(stderr, "Error: failed to get %s\n", hash);
    } else {
        printf("%s\n", outfile);
    }

    ipfs_node_free(local_node);
    return ret;
}
