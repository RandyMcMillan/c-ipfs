#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/socket.h>

#include "ipfs/core/blossom.h"
#include "ipfs/core/ipfs_node.h"
#include "ipfs/nostr/store.h"
#include "ipfs/repo/fsrepo/jsmn.h"
#include "ipfs/blocks/block.h"
#include "ipfs/blocks/blockstore.h"
#include "ipfs/cid/cid.h"
#include "ipfs/merkledag/node.h"
#include "ipfs/importer/importer.h"
#include "ipfs/importer/exporter.h"
#include "ipfs/repo/fsrepo/fs_repo.h"
#include "libp2p/crypto/encoding/base64.h"
#include "ipfs/crypto/sha256.h"
#include "ipfs/crypto/hex.h"

/* blobs up to one raw block go straight into the blockstore (their CIDv1 is
 * the digest itself); larger blobs go through the unixfs importer */
#define BLOSSOM_RAW_MAX 262144
#define BLOSSOM_MAX_UPLOAD (64L * 1024L * 1024L)
#define BLOSSOM_DIGEST_HEX 64

/* ---------- small http helpers ---------- */

static void http_reply(int fd, int code, const char* status, const char* content_type,
                       const char* body, size_t body_len, int head_only) {
	char hdr[512];
	int n = snprintf(hdr, sizeof(hdr),
	                 "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
	                 "Access-Control-Allow-Origin: *\r\n\r\n",
	                 code, status, content_type ? content_type : "application/json", body_len);
	(void)!write(fd, hdr, (size_t)n);
	if (!head_only && body_len > 0)
		(void)!write(fd, body, body_len);
}

static void http_error(int fd, int code, const char* status, const char* msg) {
	char body[256];
	int n = snprintf(body, sizeof(body), "{\"message\":\"%s\"}", msg);
	http_reply(fd, code, status, "application/json", body, (size_t)n, 0);
}

static const char* find_header(const char* head, const char* name, char* out, size_t cap) {
	size_t nl = strlen(name);
	const char* p = head;
	while ((p = strchr(p, '\n')) != NULL) {
		p++;
		if (*p == '\r' || *p == '\n' || *p == 0)
			break;
		if (strncasecmp(p, name, nl) == 0 && p[nl] == ':') {
			p += nl + 1;
			while (*p == ' ' || *p == '\t')
				p++;
			size_t n = 0;
			while (p[n] && p[n] != '\r' && p[n] != '\n' && n < cap - 1) {
				out[n] = p[n];
				n++;
			}
			out[n] = 0;
			return out;
		}
	}
	return NULL;
}

/* ---------- jsmn helpers ---------- */

/* tokens consumed by the subtree rooted at idx */
static int token_subtree(const jsmntok_t* t, int ntok, int idx) {
	if (idx >= ntok)
		return 0;
	int children = t[idx].size;
	if (t[idx].type == JSMN_OBJECT)
		children *= 2;
	int used = 1;
	int j = idx + 1;
	for (int c = 0; c < children && j < ntok; c++) {
		int step = token_subtree(t, ntok, j);
		if (step == 0)
			return used;
		used += step;
		j += step;
	}
	return used;
}

static int tok_string(const char* json, const jsmntok_t* tok, char* out, int cap) {
	int len = tok->end - tok->start;
	if (tok->type != JSMN_STRING || len >= cap)
		return 0;
	memcpy(out, json + tok->start, (size_t)len);
	out[len] = 0;
	return 1;
}

/* ---------- map file: <repo>/nostr/blossom-map.jsonl ---------- */

struct blossom_entry {
	char sha256[65];
	char cid[128]; /* base58 (unixfs root) or CIDv1 string (raw) */
	long long size;
	char pubkey[65];
	char type[128];
	long long uploaded;
};

static void map_path(const struct IpfsNode* node, char* out, size_t cap) {
	snprintf(out, cap, "%s/nostr/blossom-map.jsonl", node->repo->path);
}

static int parse_map_line(const char* line, struct blossom_entry* e, int* deleted) {
	const char* p;
	memset(e, 0, sizeof(*e));
	*deleted = strstr(line, "\"deleted\":true") != NULL;
	if ((p = strstr(line, "\"sha256\":\"")) == NULL)
		return 0;
	memcpy(e->sha256, p + 10, BLOSSOM_DIGEST_HEX);
	e->sha256[BLOSSOM_DIGEST_HEX] = 0;
	if ((p = strstr(line, "\"cid\":\"")) != NULL) {
		p += 7;
		size_t i = 0;
		while (p[i] && p[i] != '"' && i < sizeof(e->cid) - 1) { e->cid[i] = p[i]; i++; }
		e->cid[i] = 0;
	}
	if ((p = strstr(line, "\"size\":")) != NULL)
		e->size = strtoll(p + 7, NULL, 10);
	if ((p = strstr(line, "\"pubkey\":\"")) != NULL) {
		memcpy(e->pubkey, p + 10, BLOSSOM_DIGEST_HEX);
		e->pubkey[BLOSSOM_DIGEST_HEX] = 0;
	}
	if ((p = strstr(line, "\"type\":\"")) != NULL) {
		p += 8;
		size_t i = 0;
		while (p[i] && p[i] != '"' && i < sizeof(e->type) - 1) { e->type[i] = p[i]; i++; }
		e->type[i] = 0;
	}
	if ((p = strstr(line, "\"uploaded\":")) != NULL)
		e->uploaded = strtoll(p + 11, NULL, 10);
	return 1;
}

/* last-write-wins view of the map: uploads replace, tombstones remove.
 * Returns a malloc'd array (caller frees) of live entries; optional filters. */
static struct blossom_entry* map_live_entries(const struct IpfsNode* node,
                                              const char* filter_sha, const char* filter_pubkey,
                                              size_t* out_n) {
	*out_n = 0;
	char path[600];
	map_path(node, path, sizeof(path));
	FILE* f = fopen(path, "rb");
	if (f == NULL)
		return NULL;
	struct blossom_entry* items = NULL;
	size_t n = 0, cap = 0;
	char line[1024];
	while (fgets(line, sizeof(line), f) != NULL) {
		struct blossom_entry e;
		int deleted;
		if (!parse_map_line(line, &e, &deleted))
			continue;
		size_t i;
		for (i = 0; i < n; i++)
			if (strcmp(items[i].sha256, e.sha256) == 0)
				break;
		if (deleted) {
			if (i < n)
				items[i] = items[--n];
			continue;
		}
		if (i < n) {
			items[i] = e;
			continue;
		}
		if (n == cap) {
			size_t ncap = cap == 0 ? 16 : cap * 2;
			struct blossom_entry* ni = (struct blossom_entry*)realloc(items, ncap * sizeof(*ni));
			if (ni == NULL)
				break;
			items = ni;
			cap = ncap;
		}
		items[n++] = e;
	}
	fclose(f);
	/* filter in place */
	size_t w = 0;
	for (size_t i = 0; i < n; i++) {
		if (filter_sha != NULL && strcmp(items[i].sha256, filter_sha) != 0)
			continue;
		if (filter_pubkey != NULL && strcmp(items[i].pubkey, filter_pubkey) != 0)
			continue;
		items[w++] = items[i];
	}
	*out_n = w;
	return items;
}

static int map_find(const struct IpfsNode* node, const char* sha256, const char* pubkey,
                    struct blossom_entry* out) {
	size_t n = 0;
	struct blossom_entry* items = map_live_entries(node, sha256, pubkey, &n);
	int hit = n > 0;
	if (hit && out != NULL)
		*out = items[0];
	free(items);
	return hit;
}

static int map_append(const struct IpfsNode* node, const struct blossom_entry* e, int deleted) {
	char dir[560];
	snprintf(dir, sizeof(dir), "%s/nostr", node->repo->path);
	mkdir(dir, 0755);
	char path[600];
	map_path(node, path, sizeof(path));
	FILE* f = fopen(path, "ab");
	if (f == NULL)
		return 0;
	if (deleted)
		fprintf(f, "{\"sha256\":\"%s\",\"deleted\":true}\n", e->sha256);
	else
		fprintf(f, "{\"sha256\":\"%s\",\"cid\":\"%s\",\"size\":%lld,\"pubkey\":\"%s\","
		           "\"type\":\"%s\",\"uploaded\":%lld}\n",
		        e->sha256, e->cid, e->size, e->pubkey, e->type, e->uploaded);
	fclose(f);
	return 1;
}

/* ---------- BUD-01 auth ---------- */

struct auth_info {
	char pubkey[65];
	char x_digest[65]; /* x tag */
	char t_verb[32];   /* t tag */
	long long expiration;
};

/* pull kind + t/x/expiration tags out of the (already verified) auth event */
static int auth_parse_tags(const char* json, struct auth_info* ai) {
	jsmn_parser parser;
	jsmn_init(&parser);
	int ntok = jsmn_parse(&parser, json, strlen(json), NULL, 0);
	if (ntok <= 0 || ntok > 1024)
		return 0;
	jsmntok_t* t = (jsmntok_t*)malloc((size_t)ntok * sizeof(jsmntok_t));
	if (t == NULL)
		return 0;
	jsmn_init(&parser);
	if (jsmn_parse(&parser, json, strlen(json), t, (size_t)ntok) <= 0 || t[0].type != JSMN_OBJECT) {
		free(t);
		return 0;
	}
	int kind_seen = 0;
	int j = 1;
	for (int pair = 0; pair < t[0].size && j + 1 < ntok; pair++) {
		int klen = t[j].end - t[j].start;
		const char* k = json + t[j].start;
		int v = j + 1;
		if (klen == 4 && memcmp(k, "kind", 4) == 0 && t[v].type == JSMN_PRIMITIVE) {
			char num[12];
			int nlen = t[v].end - t[v].start;
			if (nlen > 0 && nlen < (int)sizeof(num)) {
				memcpy(num, json + t[v].start, (size_t)nlen);
				num[nlen] = 0;
				kind_seen = (atoi(num) == 24242);
			}
		} else if (klen == 4 && memcmp(k, "tags", 4) == 0 && t[v].type == JSMN_ARRAY) {
			int e = v + 1;
			for (int i = 0; i < t[v].size && e < ntok; i++) {
				if (t[e].type == JSMN_ARRAY && t[e].size >= 2) {
					char name[16], val[80];
					if (tok_string(json, &t[e + 1], name, sizeof(name)) &&
					    tok_string(json, &t[e + 2], val, sizeof(val))) {
						if (strcmp(name, "t") == 0)
							snprintf(ai->t_verb, sizeof(ai->t_verb), "%s", val);
						else if (strcmp(name, "x") == 0 && strlen(val) == BLOSSOM_DIGEST_HEX)
							snprintf(ai->x_digest, sizeof(ai->x_digest), "%s", val);
						else if (strcmp(name, "expiration") == 0)
							ai->expiration = strtoll(val, NULL, 10);
					}
				}
				e += token_subtree(t, ntok, e);
			}
		}
		j = v + token_subtree(t, ntok, v);
	}
	free(t);
	return kind_seen && ai->t_verb[0] != 0 && ai->x_digest[0] != 0 && ai->expiration != 0;
}

/* verify the Authorization header; fills ai. Returns 1 on success. */
static int auth_verify(const char* head, const char* want_verb, const char* want_digest,
                       struct auth_info* ai) {
	char auth[8192];
	if (find_header(head, "Authorization", auth, sizeof(auth)) == NULL)
		return 0;
	if (strncmp(auth, "Nostr ", 6) != 0)
		return 0;
	const char* b64 = auth + 6;
	size_t b64len = strlen(b64);
	/* BUD-01 auth events ride base64url WITHOUT padding (blossom-rs et
	 * al); our decoder wants the standard alphabet padded. Normalize:
	 * '-'->'+', '_'->'/', pad to a 4-boundary. (Interop find: the rust
	 * BUD oracle's uploads 401'd here until this.) */
	char* norm = (char*)malloc(b64len + 4);
	if (norm == NULL)
		return 0;
	size_t ni = 0;
	for (size_t i = 0; i < b64len; i++) {
		char ch = b64[i];
		if (ch == '-')
			ch = '+';
		else if (ch == '_')
			ch = '/';
		norm[ni++] = ch;
	}
	while (ni % 4 != 0)
		norm[ni++] = '=';
	size_t json_cap = libp2p_crypto_encoding_base64_decode_size(ni) + 1;
	unsigned char* json = (unsigned char*)malloc(json_cap);
	if (json == NULL) {
		free(norm);
		return 0;
	}
	size_t json_len = 0;
	if (!libp2p_crypto_encoding_base64_decode((const unsigned char*)norm, ni, json, json_cap - 1, &json_len)) {
		free(norm);
		free(json);
		return 0;
	}
	free(norm);
	json[json_len] = 0;

	memset(ai, 0, sizeof(*ai));
	int ok = ipfs_nostr_event_verify_only((const char*)json, ai->pubkey) &&
	         auth_parse_tags((const char*)json, ai);
	free(json);
	if (!ok)
		return 0;
	if (strcmp(ai->t_verb, want_verb) != 0)
		return 0;
	if (want_digest != NULL && strcmp(ai->x_digest, want_digest) != 0)
		return 0;
	if (ai->expiration < (long long)time(NULL))
		return 0;
	return 1;
}

/* ---------- storage ---------- */

/* CIDv1(raw, sha256=digest) — NOTE: ipfs_cid_new takes the BARE digest
 * (this codebase strips multihash prefixes; see blocks/block.c new_raw) */
static struct Cid* cid_raw_from_digest(const unsigned char digest[32]) {
	return ipfs_cid_new(1, digest, 32, CID_RAW);
}

static int store_blob(const struct IpfsNode* node, const unsigned char* body, size_t body_len,
                      const unsigned char digest[32], char* cid_out, size_t cid_cap) {
	if (body_len <= BLOSSOM_RAW_MAX) {
		struct Block* block = ipfs_block_new_raw(body, body_len);
		if (block == NULL)
			return 0;
		size_t written = 0;
		int ok = ipfs_blockstore_put(node->blockstore->blockstoreContext, block, &written);
		ipfs_block_free(block);
		if (!ok)
			return 0;
		struct Cid* cid = cid_raw_from_digest(digest);
		if (cid == NULL)
			return 0;
		char* s = NULL;
		if (ipfs_cid_to_string(cid, &s) == NULL || s == NULL) {
			ipfs_cid_free(cid);
			return 0;
		}
		snprintf(cid_out, cid_cap, "%s", s);
		free(s);
		ipfs_cid_free(cid);
		return 1;
	}

	/* large blob: unixfs import via a temp file (importer is file-based) */
	char dir[560];
	snprintf(dir, sizeof(dir), "%s/nostr", node->repo->path);
	mkdir(dir, 0755);
	char tmp[600];
	snprintf(tmp, sizeof(tmp), "%s/nostr/blossom-XXXXXX", node->repo->path);
	int tfd = mkstemp(tmp);
	if (tfd < 0)
		return 0;
	size_t off = 0;
	while (off < body_len) {
		ssize_t w = write(tfd, body + off, body_len - off);
		if (w <= 0) {
			close(tfd);
			unlink(tmp);
			return 0;
		}
		off += (size_t)w;
	}
	close(tfd);
	struct HashtableNode* root = NULL;
	size_t written = 0;
	int ok = ipfs_import_file(NULL, tmp, &root, (struct IpfsNode*)node, &written, 0);
	unlink(tmp);
	if (!ok || root == NULL)
		return 0;
	char b58[128] = {0};
	if (!ipfs_cid_hash_to_base58(root->hash, root->hash_size, (unsigned char*)b58, sizeof(b58))) {
		ipfs_hashtable_node_free(root);
		return 0;
	}
	ipfs_hashtable_node_free(root);
	snprintf(cid_out, cid_cap, "%s", b58);
	return 1;
}

/* serve a blob by digest; returns 1 when found + response sent */
static int serve_blob(int fd, const struct IpfsNode* node, const char* sha_hex,
                      const struct blossom_entry* map_e, int head_only) {
	char lc[65];
	snprintf(lc, sizeof(lc), "%s", sha_hex);
	for (int i = 0; i < BLOSSOM_DIGEST_HEX; i++)
		if (lc[i] >= 'A' && lc[i] <= 'F')
			lc[i] = (char)(lc[i] - 'A' + 'a');
	unsigned char digest[32];
	if (hex_decode(lc, BLOSSOM_DIGEST_HEX, digest, sizeof(digest)) == 0)
		return 0;

	const char* ctype = (map_e != NULL && map_e->type[0]) ? map_e->type : "application/octet-stream";

	/* raw block path (also serves raw blocks added outside Blossom) */
	struct Cid* cid = cid_raw_from_digest(digest);
	if (cid != NULL) {
		struct Block* block = NULL;
		if (ipfs_blockstore_get(node->blockstore->blockstoreContext, cid, &block) && block != NULL) {
			http_reply(fd, 200, "OK", ctype, (const char*)block->data, block->data_length, head_only);
			ipfs_block_free(block);
			ipfs_cid_free(cid);
			return 1;
		}
		ipfs_cid_free(cid);
	}

	/* unixfs path: export via the map's base58 cid, then stream the file */
	if (map_e != NULL && map_e->cid[0]) {
		char tmp[600];
		snprintf(tmp, sizeof(tmp), "%s/nostr/serve-XXXXXX", node->repo->path);
		int tfd = mkstemp(tmp);
		if (tfd < 0)
			return 0;
		FILE* tf = fdopen(tfd, "wb");
		if (tf == NULL) {
			close(tfd);
			unlink(tmp);
			return 0;
		}
		int ok = ipfs_exporter_to_filestream((const unsigned char*)map_e->cid, tf,
		                                     (struct IpfsNode*)node);
		fclose(tf);
		if (!ok) {
			unlink(tmp);
			return 0;
		}
		struct stat st;
		if (stat(tmp, &st) != 0) {
			unlink(tmp);
			return 0;
		}
		char hdr[512];
		int n = snprintf(hdr, sizeof(hdr),
		                 "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nContent-Length: %lld\r\n"
		                 "Access-Control-Allow-Origin: *\r\n\r\n",
		                 ctype, (long long)st.st_size);
		(void)!write(fd, hdr, (size_t)n);
		if (!head_only) {
			int sfd = open(tmp, O_RDONLY);
			if (sfd >= 0) {
				char buf[65536];
				ssize_t r;
				while ((r = read(sfd, buf, sizeof(buf))) > 0)
					(void)!write(fd, buf, (size_t)r);
				close(sfd);
			}
		}
		unlink(tmp);
		return 1;
	}
	return 0;
}

/* ---------- request handlers ---------- */

static int handle_upload(int fd, const char* head, long body_start, size_t head_len,
                         struct IpfsNode* node) {
	char cl[32];
	if (find_header(head, "Content-Length", cl, sizeof(cl)) == NULL) {
		http_error(fd, 411, "Length Required", "Content-Length required");
		return 1;
	}
	long long body_len = strtoll(cl, NULL, 10);
	if (body_len <= 0 || body_len > BLOSSOM_MAX_UPLOAD) {
		http_error(fd, 413, "Payload Too Large", "bad or too large Content-Length");
		return 1;
	}

	unsigned char* body = (unsigned char*)malloc((size_t)body_len);
	if (body == NULL) {
		http_error(fd, 500, "Internal Server Error", "out of memory");
		return 1;
	}
	size_t have = 0;
	if (body_start >= 0 && (size_t)body_start < head_len) {
		size_t buffered = head_len - (size_t)body_start;
		if (buffered > (size_t)body_len)
			buffered = (size_t)body_len;
		memcpy(body, head + body_start, buffered);
		have = buffered;
	}
	while (have < (size_t)body_len) {
		ssize_t r = recv(fd, body + have, (size_t)body_len - have, 0);
		if (r <= 0)
			break;
		have += (size_t)r;
	}
	if (have != (size_t)body_len) {
		free(body);
		http_error(fd, 400, "Bad Request", "short body");
		return 1;
	}

	struct sha256 d;
	sha256(&d, body, (size_t)body_len);
	char digest_hex[65];
	hex_encode(d.u.u8, 32, digest_hex, sizeof(digest_hex));

	struct auth_info ai;
	if (!auth_verify(head, "upload", digest_hex, &ai)) {
		free(body);
		http_error(fd, 401, "Unauthorized", "bad or missing Nostr auth event");
		return 1;
	}

	char cid[128] = {0};
	if (!store_blob(node, body, (size_t)body_len, d.u.u8, cid, sizeof(cid))) {
		free(body);
		http_error(fd, 500, "Internal Server Error", "could not store blob");
		return 1;
	}

	char ctype[128] = "application/octet-stream";
	char req_ct[128];
	if (find_header(head, "Content-Type", req_ct, sizeof(req_ct)) != NULL && req_ct[0])
		snprintf(ctype, sizeof(ctype), "%s", req_ct);

	struct blossom_entry e;
	memset(&e, 0, sizeof(e));
	snprintf(e.sha256, sizeof(e.sha256), "%s", digest_hex);
	snprintf(e.cid, sizeof(e.cid), "%s", cid);
	e.size = body_len;
	snprintf(e.pubkey, sizeof(e.pubkey), "%s", ai.pubkey);
	snprintf(e.type, sizeof(e.type), "%s", ctype);
	e.uploaded = (long long)time(NULL);
	map_append(node, &e, 0);
	free(body);

	char resp[640];
	int n = snprintf(resp, sizeof(resp),
	                 "{\"url\":\"/%s\",\"sha256\":\"%s\",\"size\":%lld,\"type\":\"%s\",\"uploaded\":%lld}",
	                 e.sha256, e.sha256, e.size, e.type, e.uploaded);
	http_reply(fd, 201, "Created", "application/json", resp, (size_t)n, 0);
	return 1;
}

static int handle_delete(int fd, const char* head, struct IpfsNode* node, const char* sha_hex) {
	struct auth_info ai;
	if (!auth_verify(head, "delete", sha_hex, &ai)) {
		http_error(fd, 401, "Unauthorized", "bad or missing Nostr auth event");
		return 1;
	}
	struct blossom_entry e;
	if (!map_find(node, sha_hex, ai.pubkey, &e)) {
		http_error(fd, 404, "Not Found", "no such blob for this pubkey");
		return 1;
	}
	map_append(node, &e, 1); /* tombstone */
	unsigned char digest[32];
	if (hex_decode(sha_hex, BLOSSOM_DIGEST_HEX, digest, sizeof(digest)) != 0) {
		struct Cid* cid = cid_raw_from_digest(digest);
		if (cid != NULL) {
			/* raw blobs free their only block; unixfs roots would only
			 * orphan leaves, so their blocks stay (gc's job) */
			ipfs_blockstore_delete(node->blockstore->blockstoreContext, cid);
			ipfs_cid_free(cid);
		}
	}
	http_reply(fd, 200, "OK", "application/json", "{}", 2, 0);
	return 1;
}

static int handle_list(int fd, struct IpfsNode* node, const char* pubkey_hex) {
	size_t n = 0;
	struct blossom_entry* items = map_live_entries(node, NULL, pubkey_hex, &n);
	size_t out_cap = 256 + n * 384;
	char* out = (char*)malloc(out_cap);
	if (out == NULL) {
		free(items);
		http_error(fd, 500, "Internal Server Error", "out of memory");
		return 1;
	}
	size_t o = 0;
	o += snprintf(out + o, out_cap - o, "[");
	for (size_t i = 0; i < n; i++) {
		o += snprintf(out + o, out_cap - o,
		              "%s{\"url\":\"/%s\",\"sha256\":\"%s\",\"size\":%lld,\"type\":\"%s\","
		              "\"uploaded\":%lld}",
		              i ? "," : "", items[i].sha256, items[i].sha256, items[i].size,
		              items[i].type, items[i].uploaded);
	}
	o += snprintf(out + o, out_cap - o, "]");
	free(items);
	http_reply(fd, 200, "OK", "application/json", out, o, 0);
	free(out);
	return 1;
}

int ipfs_blossom_try_handle(int fd, const char* method, const char* target,
                            const char* head, long body_start, size_t head_len,
                            struct IpfsNode* node) {
	if (node == NULL || node->repo == NULL || node->blockstore == NULL)
		return 0;

	int is_get = strcmp(method, "GET") == 0;
	int is_head = strcmp(method, "HEAD") == 0;
	int is_put = strcmp(method, "PUT") == 0;
	int is_del = strcmp(method, "DELETE") == 0;

	if (is_put && strcmp(target, "/upload") == 0)
		return handle_upload(fd, head, body_start, head_len, node);

	if ((is_get || is_head) && strncmp(target, "/list/", 6) == 0) {
		const char* pk = target + 6;
		if (strlen(pk) == BLOSSOM_DIGEST_HEX)
			return handle_list(fd, node, pk);
		return 0;
	}

	/* GET/HEAD/DELETE /<64-hex> */
	const char* p = target;
	if (p[0] == '/')
		p++;
	if (strlen(p) != BLOSSOM_DIGEST_HEX)
		return 0;
	for (int i = 0; i < BLOSSOM_DIGEST_HEX; i++) {
		char c = p[i];
		if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')))
			return 0;
	}
	if (is_del)
		return handle_delete(fd, head, node, p);
	if (is_get || is_head) {
		struct blossom_entry e;
		int have_map = map_find(node, p, NULL, &e);
		if (serve_blob(fd, node, p, have_map ? &e : NULL, is_head))
			return 1;
		http_error(fd, 404, "Not Found", "no such blob");
		return 1;
	}
	return 0;
}
