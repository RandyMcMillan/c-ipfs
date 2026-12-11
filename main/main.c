#include <stdio.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>

#include "libp2p/utils/logger.h"
#include "ipfs/repo/init.h"
#include "ipfs/importer/importer.h"
#include "ipfs/importer/exporter.h"
#include "ipfs/dnslink/dnslink.h"
#include "ipfs/core/daemon.h"
#include "ipfs/core/swarm.h"
#include "ipfs/cmd/cli.h"
#include "ipfs/cmd/verbs.h"
#include "ipfs/cmd/ipfs/id.h"
#include "ipfs/cmd/ipfs/get.h"
#include "ipfs/cmd/ipfs/dag.h"
#include "ipfs/cmd/ipfs/fractal.h"
#include "ipfs/cmd/ipfs/tui.h"
#include "ipfs/cmd/ipfs/watch.h"
#include "ipfs/cmd/ipfs/nostr.h"
#include "ipfs/namesys/name.h"

#ifndef C_IPFS_VERSION
#define C_IPFS_VERSION "0.0.0-dev"
#endif

static void print_help(FILE* out) {
	fprintf(out, "USAGE:\n");
	fprintf(out, "  ipfs [--config=<path>] <command> [arguments]\n\n");
	fprintf(out, "COMMANDS:\n");
	fprintf(out, "  init          Initialize IPFS repo and generate a new keypair\n");
	fprintf(out, "  add <path>    Add a file to IPFS\n");
	fprintf(out, "  cat <hash>    Display the contents of an IPFS object (CID/path works)\n");
	fprintf(out, "  ls <hash>     List links from an object (CID/path works)\n");
	fprintf(out, "  refs <hash>   List hashes of links from an object\n");
	fprintf(out, "  block         Get raw blocks / block stats\n");
	fprintf(out, "  stats         Operational stats (bw, repo, dht)\n");
	fprintf(out, "  bootstrap     List configured bootstrap peers\n");
	fprintf(out, "  shutdown      Stop the running daemon\n");
	fprintf(out, "  sync <dir>    Keep a folder's IPNS name pointing at its freshest tree (alias: watch)\n");
	fprintf(out, "  commit <dir>  Snapshot a folder as a dag-cbor commit on its IPNS head (-m msg)\n");
	fprintf(out, "  log <dir|cid> Walk the commit history (oneline)\n");
	fprintf(out, "  checkout <cid|/ipns/name> <dir>  Recreate a committed tree\n");
	fprintf(out, "  dag           CAR import/export; dag put/get (dag-cbor, kubo-parity)\n");
	fprintf(out, "  fractal       XOR-parity packetize / mangled-data reconstruct\n");
	/* "tui" verb disabled — see the dispatch in parse_args */
	/* fprintf(out, "  tui           Live node dashboard\n"); */
	fprintf(out, "  get <hash>    Download an IPFS object\n");
	fprintf(out, "  id            Show IPFS node identity\n");
	fprintf(out, "  object get    Get a dag object\n");
	fprintf(out, "  daemon        Run the IPFS daemon\n");
	fprintf(out, "  ping <peer>   Send echo requests to a peer\n");
	fprintf(out, "  swarm         Swarm management options\n");
	fprintf(out, "  name          Publish and resolve IPNS names\n");
	fprintf(out, "  dns <domain>  DNS link resolution\n");
	fprintf(out, "  nostr         Nostr hybrid protocol (publish, repo, patch, issue)\n");
	fprintf(out, "  version       Show version information\n");
	fprintf(out, "  help          Show this help text\n\n");
	fprintf(out, "OPTIONS:\n");
	fprintf(out, "  -c, --config  Path to the configuration directory\n");
	fprintf(out, "  -h, --help    Show this help text\n");
}

#ifdef __MINGW32__
    void bzero(void *s, size_t n)
    {
        memset (s, '\0', n);
    }

    char *strtok_r(char *str, const char *delim, char **save)
    {
        char *res, *last;

        if( !save )
            return strtok(str, delim);
        if( !str && !(str = *save) )
            return NULL;
        last = str + strlen(str);
        if( (*save = res = strtok(str, delim)) )
        {
            *save += strlen(res);
            if( *save < last )
                (*save)++;
            else
                *save = NULL;
        }
        return res;
    }
#endif // MINGW

void stripit(int argc, char** argv) {
	char* old_arg = argv[argc];
	int full_length = strlen(old_arg);
	char *tmp = (char*) malloc(full_length + 1);
	if (tmp == NULL) {
		return;
	}
	char* ptr1 = &old_arg[1];
	strcpy(tmp, ptr1);
	tmp[strlen(tmp)-1] = 0;
	strcpy(old_arg, tmp);
	free(tmp);
	return;
}

void strip_quotes(int argc, char** argv) {
	for(int i = 0; i < argc; i++) {
		if (argv[i][0] == '\'' && argv[i][strlen(argv[i])-1] == '\'') {
			stripit(i, argv);
		}
	}
}

#define INIT 1
#define ADD 2
#define OBJECT_GET 3
#define DNS 4
#define CAT 5
#define DAEMON 6
#define PING 7
#define PUBSUB 30
#define GET 8
#define NAME 9
#define SWARM 10
#define ID 11
#define HELP 12
#define NOSTR 13
#define VERSION 14
#define DAG 15
#define TUI 16
#define LS 17
#define SHUTDOWN 18
#define STATS 19
#define BOOTSTRAP 20
#define REFS 21
#define BLOCK 22
#define SYNC 23
#define COMMIT 24
#define LOG 25
#define CHECKOUT 26
#define FRACTAL 27

/**
 * Find out if this command line argument is part of a switch
 * @param argc the number of arguments
 * @param argv the arguments
 * @param index the argument to look at
 * @returns 0 if not a switch, 1 if it is a regular switch, 2 if the next parameter is also part of the switch
 */
int is_switch(int argc, char** argv, int index) {
	char* to_test = argv[index];
	if (to_test[0] == '-') {
		if (strcmp(to_test, "-c") == 0 || strcmp(to_test, "--config") == 0) {
			return 2;
		}
		return 1;
	}
	return 0;
}

/**
 * Find the command line piece that will actually do something
 * @param argc the number of command line arguments
 * @param argv the actual command line arguments
 * @returns the index of the item that does something, or false(0)
 */
int get_cli_verb(int argc, char** argv) {
	for(int i = 1; i < argc; i++) {
		int advance_by_more_than_one = is_switch(argc, argv, i);
		if (advance_by_more_than_one == 0) {
			// this is the verb
			return i;
		} else {
			if (advance_by_more_than_one == 2) {
				// skip the next one
				i++;
			}
		}
	}
	return 0;
}

/***
 * Basic parsing of command line arguments to figure out where the user wants to go
 */
/* per-verb --help (kubo-style). Verbs that self-handle --help (tui) are
 * not intercepted here. Returns 1 when the verb had an entry. */
static int print_verb_help(const char* verb) {
	struct { const char* verb; const char* text; } entries[] = {
		{ "daemon",
"USAGE\n  c-ipfs daemon\n\n"
"  Start the long-running node: v2 swarm listener (noise/yamux),\n"
"  identify/ping/bitswap/kad/gossipsub/relay/autonat/dcutr handlers,\n"
"  legacy API (Addresses.API) + kubo RPC (:5011), gateway\n"
"  (Addresses.Gateway), mDNS, autorelay, and the nostr relay when\n"
"  Nostr.Relay.Enabled. Stop with 'c-ipfs shutdown'.\n" },
		{ "add",
"USAGE\n  c-ipfs add [-r] [--ignore-rules-path <file>] [--no-ignore] <path>\n\n"
"  Add a file or directory; prints kubo-identical CIDs. Honors\n"
"  .ipfsignore at the walk root plus the global ~/.config/c-ipfs/ignore.\n"
"  --no-ignore disables ignore rules (.ipfsignore itself is still skipped).\n" },
		{ "cat",
"USAGE\n  c-ipfs cat <cid>\n\n"
"  Print an object's data (raw blocks and dag-pb files; 'cid/path'\n"
"  resolution is #40). For directory paths use the gateway:\n"
"  http://127.0.0.1:8080/ipfs/<cid>/<path>\n" },
		{ "get",
"USAGE\n  c-ipfs get <cid>\n\n  Download an object (online fetch, directory recursion).\n" },
		{ "swarm",
"USAGE\n  c-ipfs swarm connect <multiaddr>\n  c-ipfs swarm peers\n\n"
"  Manage p2p connections. peers lists live v2 + legacy sessions.\n" },
		{ "name",
"USAGE\n  c-ipfs name publish <cid>\n  c-ipfs name resolve <peer|/ipns/...>\n\n"
"  Signed IPNS v2 records; publish propagates via DHT + pubsub.\n" },
		{ "ping",
"USAGE\n  c-ipfs ping <multiaddr|peer>\n\n  Measure latency to a peer (/ipfs/ping/1.0.0).\n" },
		{ "dag",
"USAGE\n  c-ipfs dag import <file.car|->\n  c-ipfs dag export <cid>\n\n"
"  CAR v1 import/export, kubo-compatible both directions.\n" },
		{ "fractal",
"USAGE\n  c-ipfs fractal packetize <input-file|-> --out-dir <dir> [--leaf-size <bytes>]\n"
"  c-ipfs fractal reconstruct <manifest.json> --slices <dir> --out <output-file|->\n\n"
"  Binary XOR-parity tree with SHA-256-verified manifest; rebuilds any\n"
"  single missing or mangled slice per sibling pair locally.\n" },
		{ "pubsub",
"USAGE\n  c-ipfs pubsub pub <peer-multiaddr> <topic> <msg>\n"
"  c-ipfs pubsub sub <peer-multiaddr> <topic> [secs]\n\n"
"  Gossipsub publish/subscribe (signed, strictly verified).\n" },
		{ "nostr",
"USAGE\n  c-ipfs nostr <publish|repo|patch|issue|sync|...>\n\n"
"  Nostr hybrid: kind-1064/39078 publishing, NIP-34 git events, PIP\n"
"  manifests. 'c-ipfs nostr' alone prints its subcommand help.\n" },
		{ "id",
"USAGE\n  c-ipfs id\n\n  Show this node's identity and addresses.\n" },
		{ "version",
"USAGE\n  c-ipfs version\n\n  Show version and repo-format information.\n" },
	};
	for (size_t i = 0; i < sizeof(entries) / sizeof(entries[0]); i++) {
		if (strcmp(verb, entries[i].verb) == 0) {
			printf("%s — c-ipfs (Kubo-compatible)\n\n%s", verb, entries[i].text);
			return 1;
		}
	}
	return 0;
}

int parse_arguments(int argc, char** argv) {
	int saw_help = 0;
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
			saw_help = 1;
		}
	}
	int index = get_cli_verb(argc, argv);
	if (argc == 1 || index == 0) {
		return HELP;
	}
	if (strcmp("help", argv[index]) == 0) {
		if (argc > index + 1 && print_verb_help(argv[index + 1]))
			exit(0);
		return HELP;
	}
	if (saw_help && print_verb_help(argv[index]))
		exit(0);
	if (saw_help && strcmp("swarm", argv[index]) == 0) {
		return SWARM;
	}
	if (strcmp("init", argv[index]) == 0) {
		return INIT;
	}
	if (strcmp("add", argv[index]) == 0) {
		return ADD;
	}
	if (strcmp("object", argv[index]) == 0 && argc > 2 && strcmp("get", argv[index+1]) == 0) {
		return OBJECT_GET;
	}
	if (strcmp("cat", argv[index]) == 0) {
		return CAT;
	}
	if (strcmp("ls", argv[index]) == 0) {
		return LS;
	}
	if (strcmp("shutdown", argv[index]) == 0) {
		return SHUTDOWN;
	}
	if (strcmp("stats", argv[index]) == 0) {
		return STATS;
	}
	if (strcmp("bootstrap", argv[index]) == 0) {
		return BOOTSTRAP;
	}
	if (strcmp("refs", argv[index]) == 0) {
		return REFS;
	}
	if (strcmp("block", argv[index]) == 0) {
		return BLOCK;
	}
	if (strcmp("sync", argv[index]) == 0) {
		return SYNC;
	}
	if (strcmp("watch", argv[index]) == 0) {
		return SYNC;
	}
	if (strcmp("commit", argv[index]) == 0) {
		return COMMIT;
	}
	if (strcmp("log", argv[index]) == 0) {
		return LOG;
	}
	if (strcmp("checkout", argv[index]) == 0) {
		return CHECKOUT;
	}
	if (strcmp("dns", argv[index]) == 0) {
		return DNS;
	}
	if (strcmp("daemon", argv[index]) == 0) {
		return DAEMON;
	}
	if (strcmp("ping", argv[index]) == 0) {
		return PING;
	}
	if (strcmp("pubsub", argv[index]) == 0) {
		return PUBSUB;
	}
	if (strcmp("get", argv[index]) == 0) {
		return GET;
	}
	if (strcmp("name", argv[index]) == 0) {
		return NAME;
	}
	if (strcmp("swarm", argv[index]) == 0) {
		return SWARM;
	}
	if (strcmp("id", argv[index]) == 0) {
		return ID;
	}
	if (strcmp("nostr", argv[index]) == 0) {
		return NOSTR;
	}
	if (strcmp("dag", argv[index]) == 0) {
		return DAG;
	}
	if (strcmp("fractal", argv[index]) == 0) {
		return FRACTAL;
	}
	/* 'tui' verb disabled (designer, 2026-12-09): the C tuibox dashboard
	 * stays in the tree — FROZEN, unreachable from the CLI. The ratatui
	 * TUI (cipfs-tui) is the supported dashboard. Re-enable by restoring
	 * this block (and the case below). */
	/*
	if (strcmp("tui", argv[index]) == 0) {
		return TUI;
	}
	*/
	if (strcmp("version", argv[index]) == 0) {
		return VERSION;
	}
	return -1;
}

/***
 * The beginning
 */
int main(int argc, char** argv) {
	int retVal = 0;
	/* ipfswatch hardlink: kubo-semantics filesystem watcher (argv[0]
	 * dispatch — same binary, different tool, like kubo ships) */
	if (argc > 0 && argv[0] != NULL) {
		const char* base = strrchr(argv[0], '/');
		base = base ? base + 1 : argv[0];
		if (strstr(base, "ipfswatch") != NULL)
			return ipfs_ipfswatch(argc, argv) ? 0 : 1;
	}
	strip_quotes(argc, argv);
	// CliArguments is the new way to do it. Eventually, all will use this structure
	struct CliArguments* args = cli_arguments_new(argc, argv);
	if (args != NULL) {
		// until then, use the old way
		int cmd = parse_arguments(argc, argv);
		switch (cmd) {
			case (HELP):
				print_help(stdout);
				retVal = 1;
				break;
			case (INIT):
				retVal = ipfs_repo_init(argc, argv);
				break;
			case (ADD):
				retVal = ipfs_import_files(args);
				break;
			case (OBJECT_GET):
				retVal = ipfs_exporter_object_get(argc, argv);
				break;
			case(GET):
				retVal = ipfs_get(argc, argv);
				break;
			case (CAT):
				retVal = ipfs_exporter_object_cat(args, stdout);
				break;
			case (LS):
				retVal = ipfs_cli_ls(args, stdout);
				break;
			case (SHUTDOWN):
				retVal = ipfs_cli_shutdown(args);
				break;
			case (STATS):
				retVal = ipfs_cli_stats(args);
				break;
			case (BOOTSTRAP):
				retVal = ipfs_cli_bootstrap(args);
				break;
			case (REFS):
				retVal = ipfs_cli_refs(args);
				break;
			case (BLOCK):
				retVal = ipfs_cli_block(args);
				break;
			case (SYNC):
				retVal = ipfs_cli_sync(args);
				break;
			case (COMMIT):
				retVal = ipfs_cli_commit(args);
				break;
			case (LOG):
				retVal = ipfs_cli_log(args);
				break;
			case (CHECKOUT):
				retVal = ipfs_cli_checkout(args);
				break;
			case (DNS):
				retVal = ipfs_dns(argc, argv);
				break;
			case (DAEMON):
				retVal = ipfs_daemon(argc, argv);
				break;
			case (PING):
				retVal = ipfs_ping(argc, argv);
				break;
			case (PUBSUB): {
				/* ipfs pubsub pub <peer-multiaddr> <topic> <message>
				 * ipfs pubsub sub <peer-multiaddr> <topic> [seconds] */
				int vi = args->verb_index;
				if (args->argc < vi + 4) {
					fprintf(stderr, "usage: ipfs pubsub pub <peer> <topic> <msg> | ipfs pubsub sub <peer> <topic> [secs]\n");
					retVal = 1;
					break;
				}
				struct FSRepo* ps_repo = NULL;
				char* ps_path = NULL;
				if (!ipfs_repo_get_directory(args->argc, args->argv, &ps_path) ||
				    !ipfs_repo_fsrepo_new(ps_path, NULL, &ps_repo) ||
				    !ipfs_repo_fsrepo_open(ps_repo)) {
					fprintf(stderr, "pubsub: cannot open repo\n");
					retVal = 1;
					break;
				}
				struct IpfsNode ps_node;
				memset(&ps_node, 0, sizeof(ps_node));
				ps_node.repo = ps_repo;
				ps_node.identity = ps_repo->config->identity;
				const char* ps_peer = args->argv[vi + 2];
				const char* ps_topic = args->argv[vi + 3];
				if (strcmp(args->argv[vi + 1], "pub") == 0 && args->argc >= vi + 5) {
					retVal = ipfs_pubsub_pub(&ps_node, ps_peer, ps_topic, args->argv[vi + 4]) ? 0 : 1;
				} else if (strcmp(args->argv[vi + 1], "sub") == 0) {
					int secs = args->argc >= vi + 5 ? atoi(args->argv[vi + 4]) : 15;
					retVal = ipfs_pubsub_sub(&ps_node, ps_peer, ps_topic, secs) ? 0 : 1;
				} else {
					fprintf(stderr, "usage: ipfs pubsub pub <peer> <topic> <msg> | ipfs pubsub sub <peer> <topic> [secs]\n");
					retVal = 1;
				}
				/* The yamux session's reader thread races teardown at process
				 * exit (nondeterministic crash -> bogus exit code); the OS
				 * reclaims everything, so exit hard after flushing. */
				fflush(stdout);
				fflush(stderr);
				_exit(retVal);
			}
			case (NAME):
				retVal = ipfs_name(args);
				break;
			case (SWARM):
				retVal = ipfs_swarm(args);
				break;
			case (ID):
				retVal = ipfs_id(argc, argv);
				break;
			case (NOSTR):
				retVal = ipfs_nostr(argc, argv);
				break;
			case (DAG):
				retVal = ipfs_dag(argc, argv);
				break;
			case (FRACTAL):
				retVal = ipfs_fractal(argc, argv);
				break;
			/*
			case (TUI):
				retVal = ipfs_tui(argc, argv);
				break;
			*/
			case (VERSION):
				printf("c-ipfs version %s\n", C_IPFS_VERSION);
#ifndef C_IPFS_COMMIT
#define C_IPFS_COMMIT "unknown"
#endif
#ifndef C_IPFS_BUILD_DATE
#define C_IPFS_BUILD_DATE "unknown"
#endif
				printf("Commit: %s (built %s)\n", C_IPFS_COMMIT, C_IPFS_BUILD_DATE);
				printf("Repo version 18 (Kubo-compatible)\n");
				/* Verified-compat report: only claim what the interop gates
				 * continuously prove (helia-interop.yml runs the kubo binary-
				 * swap suite on every push). */
				printf("Interop: kubo v0.43.0 profile %s (gate-verified: dag/unixfs bitswap, pubsub, IPNS, relay v2, CAR, identify, API)\n",
				       "c-ipfs-kubo-v0.43");
				retVal = 1;
				break;
			default:
				fprintf(stderr, "Error: unknown command.\n\n");
				print_help(stderr);
				retVal = 0;
				break;
		}
		cli_arguments_free(args);
	}
	libp2p_logger_free();
	exit(retVal == 1 ? EXIT_SUCCESS : EXIT_FAILURE);
}
