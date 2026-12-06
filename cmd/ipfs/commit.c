/* #44 phase 2: versioned commit DAG on top of sync/watch.
 *
 *   c-ipfs commit <dir> -m "msg"   import dir -> dag-cbor commit node -> IPNS head
 *   c-ipfs log <dir|cid|/ipns/..>  walk parents, oneline
 *   c-ipfs checkout <cid|/ipns/..> <dir>   recreate the committed tree
 *
 * Commit node (dag-cbor, codec 0x71):
 *   {v:1, tree:<link dag-pb>, parents:[<link commit>...], message:str,
 *    ts:int, author:{pubkey:"<64-hex nostr pubkey, '' when no key>"}}
 *
 * The branch head is the node's IPNS name pointing at the COMMIT cid (the
 * plan's v1: identity key; per-dir keys remain the multi-watch follow-up).
 * State lives in the same <repo>/sync/<dirhash>.json as watch, extended
 * with last_commit (watch only reads last_root — formats stay compatible).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <sys/stat.h>

#include "ipfs/cmd/cli.h"
#include "ipfs/core/ipfs_node.h"
#include "ipfs/core/http_request.h"
#include "ipfs/repo/init.h"
#include "ipfs/importer/importer.h"
#include "ipfs/importer/exporter.h"
#include "ipfs/ipld/dag_cbor.h"
#include "ipfs/cid/cid.h"
#include "ipfs/blocks/block.h"
#include "ipfs/blocks/blockstore.h"
#include "ipfs/repo/fsrepo/fs_repo.h"
#include "ipfs/namesys/publisher.h"
#include "ipfs/namesys/name.h"
#include "ipfs/nostr/event.h"
#include "ipfs/pin/pin.h"
#include "ipfs/nostr/event.h"
#include "ipfs/crypto/sha256.h"
#include "ipfs/crypto/hex.h"

#define COMMIT_CODEC 0x71 /* dag-cbor */

/* ---------- state (extends watch's <repo>/sync/<hash>.json) ---------- */

static void commit_state_path(const char* repo, const char* dir, char* out, size_t cap) {
	struct sha256 d;
	sha256(&d, (const unsigned char*)dir, strlen(dir));
	char hexbuf[65];
	hex_encode(d.u.u8, 32, hexbuf, sizeof(hexbuf));
	snprintf(out, cap, "%s/sync/%.16s.json", repo, hexbuf);
}

static void state_field(const char* path, const char* key, char* out, size_t cap) {
	out[0] = 0;
	FILE* f = fopen(path, "rb");
	if (f == NULL)
		return;
	char buf[2048];
	size_t n = fread(buf, 1, sizeof(buf) - 1, f);
	fclose(f);
	buf[n] = 0;
	char pat[64];
	snprintf(pat, sizeof(pat), "\"%s\":\"", key);
	const char* p = strstr(buf, pat);
	if (p == NULL)
		return;
	p += strlen(pat);
	size_t o = 0;
	while (p[o] != '"' && p[o] != '\0' && o + 1 < cap) {
		out[o] = p[o];
		o++;
	}
	out[o] = 0;
}

static void commit_state_save(const char* path, const char* dir, const char* root, const char* commit) {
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
	fprintf(f, "{\"dir\":\"%s\",\"last_root\":\"%s\",\"last_commit\":\"%s\"}\n", dir, root, commit);
	fclose(f);
}

/* ---- #44 phase 3: quota'd version cache ---------------------------------
 * Each commit pins its tree (recursive); <state>.versions lists
 * "commit_cid tree_cid" newest-first; trees past --keep are unpinned so
 * repo growth stays bounded. Pinning the TREE (not the commit) keeps old
 * history from being retained through parent links. */
static int commit_cid_digest(const char* cidstr, unsigned char* digest, size_t* digest_len);

static void versions_path(const char* state_path, char* out, size_t cap) {
	snprintf(out, cap, "%s", state_path);
	char* dot = strrchr(out, '.');
	if (dot != NULL)
		*dot = 0;
	strncat(out, ".versions", cap - strlen(out) - 1);
}

static void versions_rotate(struct IpfsNode* node, const char* vpath,
                            const char* commit_cid, const char* tree_cid, int keep) {
	char lines[256][320];
	int n = 0;
	FILE* f = fopen(vpath, "rb");
	if (f != NULL) {
		char buf[320];
		while (n < 256 && fgets(buf, sizeof(buf), f) != NULL) {
			buf[strcspn(buf, "\r\n")] = 0;
			if (buf[0] != 0)
				snprintf(lines[n++], sizeof(lines[0]), "%s", buf);
		}
		fclose(f);
	}
	/* the new entry takes slot 0; old entries at index >= keep-1 fall off */
	for (int i = (keep > 0 ? keep - 1 : 0); i < n; i++) {
		char* sp = strchr(lines[i], ' ');
		const char* old_tree = sp != NULL ? sp + 1 : NULL;
		if (old_tree == NULL || old_tree[0] == 0)
			continue;
		if (strcmp(old_tree, tree_cid) == 0)
			continue; /* same tree recommitted — the new pin covers it */
		unsigned char digest[32];
		size_t digest_len = 0;
		if (commit_cid_digest(old_tree, digest, &digest_len))
			ipfs_pin_rm(node->repo, digest, digest_len);
	}
	f = fopen(vpath, "wb");
	if (f == NULL)
		return;
	fprintf(f, "%s %s\n", commit_cid, tree_cid);
	for (int i = 0; i < n && i < (keep > 0 ? keep - 1 : 0); i++)
		fprintf(f, "%s\n", lines[i]);
	fclose(f);
}

/* ---------- commit node build/read ---------- */

/* binary CIDv1 (01 <codec> 12 20 || digest) for dag-cbor links */
static size_t commit_link_bytes(unsigned char codec, const unsigned char* digest, size_t digest_len,
                                unsigned char* out) {
	out[0] = 0x01;
	out[1] = codec;
	out[2] = 0x12;
	out[3] = 0x20;
	memcpy(out + 4, digest, digest_len);
	return 4 + digest_len;
}

/* decode any cid string (Qm.../bafy...) to its bare sha2-256 digest */
static int commit_cid_digest(const char* cidstr, unsigned char* digest, size_t* digest_len) {
	struct Cid* cid = NULL;
	if (!ipfs_cid_decode_hash_from_base58((const unsigned char*)cidstr, strlen(cidstr), &cid) || cid == NULL)
		return 0;
	const unsigned char* d = NULL;
	size_t dl = 0;
	int ok = ipfs_cid_digest(cid, &d, &dl) && dl == 32;
	if (ok)
		memcpy(digest, d, 32);
	*digest_len = dl;
	ipfs_cid_free(cid);
	return ok;
}

/* store bytes as a dag-cbor block; returns the CIDv1 string */
static int commit_store_node(struct IpfsNode* node, const unsigned char* bytes, size_t len, char* out_cid, size_t cap) {
	struct sha256 d;
	sha256(&d, bytes, len);
	struct Cid cid;
	cid.version = 1;
	cid.codec = COMMIT_CODEC;
	cid.hash = d.u.u8;
	cid.hash_length = 32;
	struct Block block;
	block.cid = &cid;
	block.data = (unsigned char*)bytes;
	block.data_length = len;
	size_t written = 0;
	if (!ipfs_repo_fsrepo_block_write(&block, node->repo, &written))
		return 0;
	/* to_string's v1 branch expects cid->hash to BE the full multihash
	 * (v1 decode's convention) — rebuild 12 20 || digest for the string */
	unsigned char mh[34] = { 0x12, 0x20 };
	memcpy(mh + 2, d.u.u8, 32);
	struct Cid strcid;
	strcid.version = 1;
	strcid.codec = COMMIT_CODEC;
	strcid.hash = mh;
	strcid.hash_length = 34;
	char* s = NULL;
	if (ipfs_cid_to_string(&strcid, &s) == NULL || s == NULL || s[0] == 0) {
		if (s != NULL)
			free(s);
		return 0;
	}
	snprintf(out_cid, cap, "%s", s);
	free(s);
	return 1;
}

/* fetch + decode the commit node for a cid string; caller frees *out */
static int commit_load(struct IpfsNode* node, const char* cidstr, struct DagCborValue** out) {
	struct Cid* cid = NULL;
	if (!ipfs_cid_decode_hash_from_base58((const unsigned char*)cidstr, strlen(cidstr), &cid) || cid == NULL)
		return 0;
	struct BlockstoreContext bsc;
	bsc.fs_repo = node->repo;
	struct Block* block = NULL;
	int ok = ipfs_blockstore_get(&bsc, cid, &block) && block != NULL;
	ipfs_cid_free(cid);
	if (!ok)
		return 0;
	ok = dag_cbor_decode(block->data, block->data_length, out);
	ipfs_block_free(block);
	return ok;
}

static struct DagCborValue* map_get(struct DagCborValue* v, const char* key) {
	if (v == NULL || v->type != DAG_CBOR_TYPE_MAP)
		return NULL;
	for (size_t i = 0; i < v->as.map.count; i++)
		if (strcmp(v->as.map.keys[i], key) == 0)
			return v->as.map.values[i];
	return NULL;
}

/* a link value -> base32 CID string (link bytes are the binary CID) */
static int link_to_string(struct DagCborValue* link, char* out, size_t cap) {
	if (link == NULL || link->type != DAG_CBOR_TYPE_LINK || link->as.link.len < 4)
		return 0;
	const unsigned char* b = link->as.link.bytes;
	size_t digest_len = link->as.link.len - 4;
	/* to_string's v1 branch expects the FULL multihash in cid->hash */
	unsigned char mh[2 + 32];
	if (digest_len > 32)
		return 0;
	mh[0] = 0x12;
	mh[1] = 0x20;
	memcpy(mh + 2, b + 4, digest_len);
	struct Cid cid;
	cid.version = 1;
	cid.codec = b[1];
	cid.hash = mh;
	cid.hash_length = 2 + digest_len;
	char* s = NULL;
	if (ipfs_cid_to_string(&cid, &s) == NULL || s == NULL)
		return 0;
	snprintf(out, cap, "%s", s);
	free(s);
	return 1;
}

/* resolve dir | cid | /ipns/name to a commit cid string */
static int commit_resolve(struct IpfsNode* node, const char* repo_dir, const char* arg, char* out, size_t cap) {
	if (strncmp(arg, "/ipns/", 6) == 0) {
		char* response = NULL;
		size_t response_size = 0;
		if (!ipfs_name_resolve(node, (char*)arg, &response, &response_size) || response == NULL)
			return 0;
		/* response is JSON with "Path": "/ipfs/<cid>" */
		const char* p = strstr(response, "/ipfs/");
		if (p == NULL) {
			free(response);
			return 0;
		}
		p += 6;
		size_t o = 0;
		while (p[o] != '"' && p[o] != '\0' && o + 1 < cap) {
			out[o] = p[o];
			o++;
		}
		out[o] = 0;
		free(response);
		return out[0] != 0;
	}
	struct stat st;
	if (stat(arg, &st) == 0 && S_ISDIR(st.st_mode)) {
		char absdir[900], state[600];
		if (realpath(arg, absdir) == NULL)
			snprintf(absdir, sizeof(absdir), "%s", arg);
		commit_state_path(repo_dir, absdir, state, sizeof(state));
		state_field(state, "last_commit", out, cap);
		return out[0] != 0;
	}
	snprintf(out, cap, "%s", arg);
	return 1;
}

/* ---------- verbs ---------- */

int ipfs_cli_commit(struct CliArguments* args) {
	setvbuf(stdout, NULL, _IOLBF, 0);
	const char* dir = NULL;
	const char* message = NULL;
	int keep = 20;
	for (int i = args->verb_index + 1; i < args->argc; i++) {
		if ((strcmp(args->argv[i], "-m") == 0 || strcmp(args->argv[i], "--message") == 0) && i + 1 < args->argc)
			message = args->argv[++i];
		else if (strcmp(args->argv[i], "--keep") == 0 && i + 1 < args->argc) {
			keep = atoi(args->argv[++i]);
			if (keep < 1)
				keep = 1;
		} else if (args->argv[i][0] != '-')
			dir = args->argv[i];
	}
	if (dir == NULL) {
		fprintf(stderr, "usage: c-ipfs commit <dir> -m \"message\" [--keep N]\n");
		return 0;
	}
	if (message == NULL)
		message = "commit";
	struct stat st;
	if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
		fprintf(stderr, "commit: %s is not a directory\n", dir);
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

	char state[600], last_root[160], last_commit[160];
	commit_state_path(repo_dir, absdir, state, sizeof(state));
	state_field(state, "last_root", last_root, sizeof(last_root));
	state_field(state, "last_commit", last_commit, sizeof(last_commit));

	/* import the tree (importer returns the root node; convert to a cid) */
	char root[160] = "";
	{
		struct HashtableNode* root_node = NULL;
		size_t written = 0;
		if (!ipfs_import_file(NULL, (char*)absdir, &root_node, node, &written, 1) || root_node == NULL) {
			fprintf(stderr, "commit: import failed for %s\n", absdir);
			return 0;
		}
		unsigned char b58[128];
		b58[0] = 0;
		int ok = ipfs_cid_hash_to_base58(root_node->hash, root_node->hash_size, b58, sizeof(b58));
		ipfs_hashtable_node_free(root_node);
		if (!ok || b58[0] == 0) {
			fprintf(stderr, "commit: cannot render root cid\n");
			return 0;
		}
		snprintf(root, sizeof(root), "%s", b58);
	}
	if (last_commit[0] != 0 && strcmp(last_root, root) == 0) {
		printf("nothing to commit (tree unchanged: %s)\n", root);
		ipfs_node_free(node);
		return 1;
	}

	unsigned char tree_digest[32];
	size_t tree_digest_len = 0;
	if (!commit_cid_digest(root, tree_digest, &tree_digest_len)) {
		fprintf(stderr, "commit: cannot digest tree cid %s\n", root);
		return 0;
	}

	/* author: the repo's persistent nostr identity when present */
	char author_hex[65] = "";
	{
		char keypath[600];
		snprintf(keypath, sizeof(keypath), "%s/nostr.key", repo_dir);
		FILE* kf = fopen(keypath, "rb");
		if (kf != NULL) {
			char stored[80] = "";
			size_t kn = fread(stored, 1, sizeof(stored) - 1, kf);
			fclose(kf);
			stored[kn] = 0;
			while (kn > 0 && (stored[kn-1] == '\n' || stored[kn-1] == '\r')) stored[--kn] = 0;
			void* ctx = ipfs_nostr_context_new();
			struct NostrKey key;
			if (ctx != NULL && kn == 64 && ipfs_nostr_key_from_hex(ctx, stored, &key))
				hex_encode(key.pubkey, 32, author_hex, sizeof(author_hex));
			/* no key file -> anonymous commit; `nostr` verbs create one */
		}
	}

	/* build the commit node */
	struct DagCborValue* commit = dag_cbor_value_new_map();
	dag_cbor_value_map_set(commit, "v", dag_cbor_value_new_int(1));
	unsigned char linkbuf[40];
	size_t linklen = commit_link_bytes(0x70, tree_digest, tree_digest_len, linkbuf);
	dag_cbor_value_map_set(commit, "tree", dag_cbor_value_new_link(linkbuf, linklen));
	struct DagCborValue* parents = dag_cbor_value_new_array();
	if (last_commit[0] != 0) {
		unsigned char pdigest[32];
		size_t pdlen = 0;
		if (commit_cid_digest(last_commit, pdigest, &pdlen)) {
			unsigned char plink[40];
			size_t pllen = commit_link_bytes(COMMIT_CODEC, pdigest, pdlen, plink);
			dag_cbor_value_array_append(parents, dag_cbor_value_new_link(plink, pllen));
		}
	}
	dag_cbor_value_map_set(commit, "parents", parents);
	dag_cbor_value_map_set(commit, "message", dag_cbor_value_new_string(message));
	dag_cbor_value_map_set(commit, "ts", dag_cbor_value_new_int((int64_t)time(NULL)));
	struct DagCborValue* author = dag_cbor_value_new_map();
	dag_cbor_value_map_set(author, "pubkey", dag_cbor_value_new_string(author_hex));
	dag_cbor_value_map_set(commit, "author", author);

	unsigned char* enc = NULL;
	size_t enc_len = 0;
	if (!dag_cbor_encode(commit, &enc, &enc_len) || enc == NULL) {
		fprintf(stderr, "commit: encode failed\n");
		dag_cbor_value_free(commit);
		return 0;
	}
	dag_cbor_value_free(commit);

	char commit_cid[160] = "";
	if (!commit_store_node(node, enc, enc_len, commit_cid, sizeof(commit_cid))) {
		fprintf(stderr, "commit: cannot store commit node\n");
		free(enc);
		return 0;
	}
	free(enc);

	/* branch head: publish IPNS at the commit cid (daemon API when up) */
	int published = 0;
	if (node->mode == MODE_API_AVAILABLE) {
		struct HttpRequest* request = ipfs_core_http_request_new();
		if (request != NULL) {
			request->command = "name";
			request->sub_command = "publish";
			request->arguments = libp2p_utils_vector_new(1);
			libp2p_utils_vector_add(request->arguments, commit_cid);
			char* response = NULL;
			size_t response_size = 0;
			published = ipfs_core_http_request_post(node, request, &response, &response_size, "", 0);
			if (response != NULL)
				free(response);
			ipfs_core_http_request_free(request);
		}
	}
	if (!published)
		published = ipfs_namesys_publisher_publish(node, commit_cid);

	commit_state_save(state, absdir, root, commit_cid);

	/* #44 phase 3: pin the new tree and enforce the version quota */
	{
		unsigned char tdigest[32];
		size_t tdigest_len = 0;
		if (commit_cid_digest(root, tdigest, &tdigest_len))
			ipfs_pin_add(node->repo, tdigest, tdigest_len, Recursive);
		char vpath[640];
		versions_path(state, vpath, sizeof(vpath));
		versions_rotate(node, vpath, commit_cid, root, keep);
	}

	printf("%s\n", commit_cid);
	printf("commit: %s -> tree %s (%s)\n", commit_cid, root,
		published ? (node->mode == MODE_API_AVAILABLE ? "published via daemon" : "IPNS record local") : "IPNS publish FAILED");
	ipfs_node_free(node);
	return 1;
}

int ipfs_cli_log(struct CliArguments* args) {
	const char* arg = NULL;
	for (int i = args->verb_index + 1; i < args->argc; i++)
		if (args->argv[i][0] != '-')
			arg = args->argv[i];
	if (arg == NULL) {
		fprintf(stderr, "usage: c-ipfs log <dir|commit-cid|/ipns/name>\n");
		return 0;
	}
	char* repo_dir = NULL;
	if (!ipfs_repo_get_directory(args->argc, args->argv, &repo_dir) || repo_dir == NULL)
		return 0;
	struct IpfsNode* node = NULL;
	if (!ipfs_node_offline_new(repo_dir, &node))
		return 0;

	char cur[160];
	if (!commit_resolve(node, repo_dir, arg, cur, sizeof(cur))) {
		fprintf(stderr, "log: cannot resolve %s (no commits yet?)\n", arg);
		ipfs_node_free(node);
		return 0;
	}
	int count = 0;
	while (cur[0] != 0 && count < 1000) {
		struct DagCborValue* commit = NULL;
		if (!commit_load(node, cur, &commit)) {
			fprintf(stderr, "log: cannot load commit %s\n", cur);
			break;
		}
		struct DagCborValue* msg = map_get(commit, "message");
		struct DagCborValue* ts = map_get(commit, "ts");
		struct DagCborValue* author = map_get(commit, "author");
		struct DagCborValue* pk = map_get(author, "pubkey");
		char when[32] = "?";
		if (ts != NULL && ts->type == DAG_CBOR_TYPE_INT) {
			time_t t = (time_t)ts->as.integer;
			struct tm tmv;
			localtime_r(&t, &tmv);
			strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", &tmv);
		}
		const char* msg_s = (msg != NULL && msg->type == DAG_CBOR_TYPE_STRING) ? msg->as.string.data : "(no message)";
		if (pk != NULL && pk->type == DAG_CBOR_TYPE_STRING && pk->as.string.len >= 12)
			printf("%s %s %s  [%.12s…]\n", cur, when, msg_s, pk->as.string.data);
		else
			printf("%s %s %s\n", cur, when, msg_s);
		/* first parent */
		char next[160] = "";
		struct DagCborValue* parents = map_get(commit, "parents");
		if (parents != NULL && parents->type == DAG_CBOR_TYPE_ARRAY && parents->as.array.count > 0)
			link_to_string(parents->as.array.items[0], next, sizeof(next));
		dag_cbor_value_free(commit);
		if (next[0] == 0)
			break;
		snprintf(cur, sizeof(cur), "%s", next);
		count++;
	}
	ipfs_node_free(node);
	return 1;
}

int ipfs_cli_checkout(struct CliArguments* args) {
	const char* target = NULL;
	const char* outdir = NULL;
	for (int i = args->verb_index + 1; i < args->argc; i++) {
		if (args->argv[i][0] == '-')
			continue;
		if (target == NULL)
			target = args->argv[i];
		else if (outdir == NULL)
			outdir = args->argv[i];
	}
	if (target == NULL || outdir == NULL) {
		fprintf(stderr, "usage: c-ipfs checkout <commit-cid|/ipns/name> <dir>\n");
		return 0;
	}
	char* repo_dir = NULL;
	if (!ipfs_repo_get_directory(args->argc, args->argv, &repo_dir) || repo_dir == NULL)
		return 0;
	struct IpfsNode* node = NULL;
	if (!ipfs_node_offline_new(repo_dir, &node))
		return 0;

	char commit_cid[160];
	if (!commit_resolve(node, repo_dir, target, commit_cid, sizeof(commit_cid))) {
		fprintf(stderr, "checkout: cannot resolve %s\n", target);
		ipfs_node_free(node);
		return 0;
	}
	struct DagCborValue* commit = NULL;
	if (!commit_load(node, commit_cid, &commit)) {
		fprintf(stderr, "checkout: cannot load commit %s\n", commit_cid);
		ipfs_node_free(node);
		return 0;
	}
	char tree[160] = "";
	link_to_string(map_get(commit, "tree"), tree, sizeof(tree));
	dag_cbor_value_free(commit);
	if (tree[0] == 0) {
		fprintf(stderr, "checkout: commit %s has no tree link\n", commit_cid);
		ipfs_node_free(node);
		return 0;
	}
	if (!ipfs_exporter_get_path(node, tree, outdir)) {
		fprintf(stderr, "checkout: export of tree %s failed\n", tree);
		ipfs_node_free(node);
		return 0;
	}
	printf("%s -> %s (tree %s)\n", commit_cid, outdir, tree);
	ipfs_node_free(node);
	return 1;
}
