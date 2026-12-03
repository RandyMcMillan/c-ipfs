#include <stdio.h>
#include <string.h>

#include "ipfs/cmd/ipfs/get.h"
#include "ipfs/importer/exporter.h"
#include "ipfs/repo/init.h"
#include "ipfs/core/ipfs_node.h"
#include "libp2p/utils/logger.h"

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

    int ret = ipfs_exporter_get_path(local_node, hash, outfile);
    if (!ret) {
        fprintf(stderr, "Error: failed to get %s\n", hash);
    } else {
        printf("%s\n", outfile);
    }

    ipfs_node_free(local_node);
    return ret;
}
