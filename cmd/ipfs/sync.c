/* c-ipfs sync <dir> — watch-mode auto-sync (#44 phase 1, brig-inspired).
 *
 * Watches a directory (portable mtime/size scan, debounced) and keeps its
 * IPNS name pointing at the freshest tree: on change -> recursive add ->
 * name publish. Publishing goes through the local daemon's API when one is
 * running (network announce via DHT + pubsub); without a daemon the record
 * is stored locally only (a warning says so). State lives in
 * <repo>/sync/<hash>.json so restarts resume without republishing.
 *
 * v1 is a foreground command; Ctrl-C stops it.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <dirent.h>

#include "ipfs/cmd/cli.h"
#include "ipfs/core/ipfs_node.h"
#include "ipfs/core/http_request.h"
#include "ipfs/repo/init.h"
#include "ipfs/importer/importer.h"
#include "ipfs/cid/cid.h"
#include "ipfs/namesys/publisher.h"
#include "libp2p/utils/vector.h"
#include "ipfs/crypto/sha256.h"
#include "ipfs/crypto/hex.h"

#define SYNC_SCAN_MAX_FILES 100000

struct sync_scan {
	long long newest_mtime;
	long long file_count;
	long long total_size;
};

static void sync_scan_dir(const char* dir, struct sync_scan* out, int depth) {
	if (depth > 32 || out->file_count > SYNC_SCAN_MAX_FILES)
		return;
	DIR* d = opendir(dir);
	if (d == NULL)
		return;
	struct dirent* e;
	while ((e = readdir(d)) != NULL) {
		if (e->d_name[0] == '.')
			continue;
		char p[1024];
		snprintf(p, sizeof(p), "%s/%s", dir, e->d_name);
		struct stat st;
		if (stat(p, &st) != 0)
			continue;
		if (S_ISDIR(st.st_mode)) {
			sync_scan_dir(p, out, depth + 1);
		} else if (S_ISREG(st.st_mode)) {
			out->file_count++;
			out->total_size += (long long)st.st_size;
			if ((long long)st.st_mtime > out->newest_mtime)
				out->newest_mtime = (long long)st.st_mtime;
		}
	}
	closedir(d);
}

/* import the directory; returns 1 + the root cid string on success */
static int sync_add_dir(struct IpfsNode* node, const char* dir, char* cid_out, size_t cap) {
	struct HashtableNode* root = NULL;
	size_t written = 0;
	if (!ipfs_import_file(NULL, (char*)dir, &root, node, &written, 1) || root == NULL)
		return 0;
	unsigned char b58[128];
	b58[0] = 0;
	int ok = ipfs_cid_hash_to_base58(root->hash, root->hash_size, b58, sizeof(b58));
	ipfs_hashtable_node_free(root);
	if (!ok || b58[0] == 0)
		return 0;
	snprintf(cid_out, cap, "%s", b58);
	return 1;
}

/* publish via the daemon API when available, else locally */
static int sync_publish(struct IpfsNode* node, const char* cid, int* via_api) {
	*via_api = 0;
	if (node->mode == MODE_API_AVAILABLE) {
		struct HttpRequest* request = ipfs_core_http_request_new();
		if (request == NULL)
			return 0;
		request->command = "name";
		request->sub_command = "publish";
		request->arguments = libp2p_utils_vector_new(1);
		libp2p_utils_vector_add(request->arguments, (void*)cid);
		char* response = NULL;
		size_t response_size = 0;
		int ok = ipfs_core_http_request_post(node, request, &response, &response_size, "", 0);
		free(response);
		ipfs_core_http_request_free(request);
		if (ok) {
			*via_api = 1;
			return 1;
		}
	}
	return ipfs_namesys_publisher_publish(node, (char*)cid);
}

static void sync_state_path(const char* repo, const char* dir, char* out, size_t cap) {
	struct sha256 d;
	sha256(&d, (const unsigned char*)dir, strlen(dir));
	char hex[65];
	hex_encode(d.u.u8, 32, hex, sizeof(hex));
	snprintf(out, cap, "%s/sync/%.16s.json", repo, hex);
}

static void sync_state_save(const char* path, const char* dir, const char* root) {
	char mk[600];
	snprintf(mk, sizeof(mk), "%s", path);
	char* slash = strrchr(mk, '/');
	if (slash != NULL) {
		*slash = 0;
		mkdir(mk, 0755);
	}
	FILE* f = fopen(path, "wb");
	if (f == NULL)
		return;
	fprintf(f, "{\"dir\":\"%s\",\"last_root\":\"%s\"}\n", dir, root);
	fclose(f);
}

static void sync_state_load(const char* path, char* root, size_t cap) {
	root[0] = 0;
	FILE* f = fopen(path, "rb");
	if (f == NULL)
		return;
	char buf[1024];
	size_t n = fread(buf, 1, sizeof(buf) - 1, f);
	fclose(f);
	buf[n] = 0;
	const char* p = strstr(buf, "\"last_root\":\"");
	if (p == NULL)
		return;
	p += 13;
	size_t o = 0;
	while (p[o] != '"' && p[o] != '\0' && o + 1 < cap) {
		root[o] = p[o];
		o++;
	}
	root[o] = 0;
}

int ipfs_cli_sync(struct CliArguments* args) {
	setvbuf(stdout, NULL, _IOLBF, 0); /* long-running: survive kill, tail -f */
	const char* dir = NULL;
	int interval = 2;
	for (int i = args->verb_index + 1; i < args->argc; i++) {
		if (strcmp(args->argv[i], "--interval") == 0 && i + 1 < args->argc) {
			interval = atoi(args->argv[++i]);
			if (interval < 1)
				interval = 1;
		} else if (args->argv[i][0] != '-') {
			dir = args->argv[i];
		}
	}
	if (dir == NULL) {
		fprintf(stderr, "usage: c-ipfs sync [--interval <sec>] <dir>\n");
		return 0;
	}
	struct stat st;
	if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
		fprintf(stderr, "sync: %s is not a directory\n", dir);
		return 0;
	}
	char absdir[900];
	if (realpath(dir, absdir) == NULL)
		snprintf(absdir, sizeof(absdir), "%s", dir);

	char* repo_dir = NULL;
	if (!ipfs_repo_get_directory(args->argc, args->argv, &repo_dir) || repo_dir == NULL)
		return 0;
	struct IpfsNode* node = NULL;
	if (!ipfs_node_offline_new(repo_dir, &node))
		return 0;

	char state[600];
	sync_state_path(repo_dir, absdir, state, sizeof(state));
	char last_root[160];
	sync_state_load(state, last_root, sizeof(last_root));

	/* One watch per directory per repo: a second instance would republish
	 * the SAME identity-key IPNS name on every change and the two would
	 * fight (all watches on one repo share the node identity until per-dir
	 * keys land — #44 phase 2). flock is released by the kernel on death,
	 * so stale locks cannot occur. */
	char syncdir[600];
	snprintf(syncdir, sizeof(syncdir), "%s/sync", repo_dir);
	mkdir(syncdir, 0755);
	char lockpath[640];
	snprintf(lockpath, sizeof(lockpath), "%s.lock", state);
	int lockfd = open(lockpath, O_CREAT | O_RDWR, 0644);
	if (lockfd < 0 || flock(lockfd, LOCK_EX | LOCK_NB) != 0) {
		fprintf(stderr, "sync: %s is already watched by another instance (lock %s)\n",
			absdir, lockpath);
		return 0; /* process exits; no frees — same idiom as the early exits above */
	}

	printf("sync: watching %s every %ds%s\n", absdir, interval,
		node->mode == MODE_API_AVAILABLE ? "" : " (no daemon — IPNS record stays local)");
	if (last_root[0])
		printf("sync: resuming from %s\n", last_root);

	struct sync_scan last = { 0, 0, 0 };
	int have_last = 0;
	for (;;) {
		struct sync_scan cur = { 0, 0, 0 };
		sync_scan_dir(absdir, &cur, 0);
		int changed = !have_last || cur.newest_mtime != last.newest_mtime ||
		              cur.file_count != last.file_count || cur.total_size != last.total_size;
		if (changed) {
			/* debounce: wait one interval and re-scan until stable */
			struct sync_scan settle = cur;
			for (;;) {
				sleep(interval);
				struct sync_scan again = { 0, 0, 0 };
				sync_scan_dir(absdir, &again, 0);
				if (again.newest_mtime == settle.newest_mtime &&
				    again.file_count == settle.file_count &&
				    again.total_size == settle.total_size)
					break;
				settle = again;
			}
			char root[160];
			if (!sync_add_dir(node, absdir, root, sizeof(root))) {
				fprintf(stderr, "sync: add failed for %s\n", absdir);
			} else if (strcmp(root, last_root) == 0) {
				printf("sync: content unchanged (%s)\n", root);
			} else {
				int via_api = 0;
				if (sync_publish(node, root, &via_api)) {
					printf("sync: %s -> /ipfs/%s (published via %s)\n",
						absdir, root, via_api ? "daemon" : "local record");
				} else {
					fprintf(stderr, "sync: publish failed for %s\n", root);
				}
				snprintf(last_root, sizeof(last_root), "%s", root);
				sync_state_save(state, absdir, root);
			}
			last = settle;
			have_last = 1;
		}
		sleep(interval);
	}
	/* unreachable */
	ipfs_node_free(node);
	return 1;
}
