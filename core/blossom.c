#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <netdb.h>
#include <arpa/inet.h>

#include <curl/curl.h>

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

/* (tok_string removed with the old auth parser — auth_count_tag captures
 * tag values now.) */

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
		while (p[i] && p[i] != '"' && i < sizeof(e->cid) - 1) {
			e->cid[i] = p[i];
			i++;
		}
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
		while (p[i] && p[i] != '"' && i < sizeof(e->type) - 1) {
			e->type[i] = p[i];
			i++;
		}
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

/* A BUD-06 delete tombstones the digest: never pin-on-fetch it back from
 * the swarm, and answer GET/HEAD 404 immediately instead of parking for
 * the full Bitswap GetBlock timeout. A later re-upload clears the tombstone. */
static int map_is_deleted(const struct IpfsNode* node, const char* sha256) {
	char path[600];
	map_path(node, path, sizeof(path));
	FILE* f = fopen(path, "rb");
	if (f == NULL)
		return 0;
	char needle[80];
	snprintf(needle, sizeof(needle), "\"sha256\":\"%s\"", sha256);
	char line[1024];
	int deleted = 0;
	while (fgets(line, sizeof(line), f) != NULL) {
		if (strstr(line, needle) == NULL)
			continue;
		deleted = strstr(line, "\"deleted\":true") != NULL;
	}
	fclose(f);
	return deleted;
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
	char server[160];  /* server tag (bound to our base URL) */
	char url[768];     /* u tag (bound to the full request URL) */
	char method[16];   /* method tag (bound to the HTTP method) */
	long long expiration;
	long long created_at;
	/* blossom-rs verify_unique_tag semantics: every bound tag must appear
	 * EXACTLY ONCE as a 2-element array — count occurrences so duplicates
	 * and missing tags both reject. */
	int t_count;
	int x_count;
	int expiration_count;
	int server_count;
	int u_count;
	int method_count;
};

/* count every tag named `name` (any shape); capture the value when it is a
 * 2-element string array. Returns the count, fills value (first match). */
static int auth_count_tag(const char* json, const jsmntok_t* tags, int ntok, int idx,
                          const char* name, char* val, size_t val_cap) {
	int count = 0;
	val[0] = 0;
	if (idx >= ntok || tags[idx].type != JSMN_ARRAY)
		return 0;
	int e = idx + 1;
	for (int i = 0; i < tags[idx].size && e < ntok; i++) {
		if (tags[e].type == JSMN_ARRAY && tags[e].size >= 1 && e + 1 < ntok &&
		    tags[e + 1].type == JSMN_STRING) {
			int nlen = tags[e + 1].end - tags[e + 1].start;
			if (nlen == (int)strlen(name) &&
			    memcmp(json + tags[e + 1].start, name, (size_t)nlen) == 0) {
				count++;
				if (tags[e].size == 2 && tags[e + 2].type == JSMN_STRING && val[0] == 0) {
					int vlen = tags[e + 2].end - tags[e + 2].start;
					if (vlen < (int)val_cap) {
						memcpy(val, json + tags[e + 2].start, (size_t)vlen);
						val[vlen] = 0;
					}
				}
			}
		}
		e += token_subtree(tags, ntok, e);
	}
	return count;
}

/* pull kind + created_at + the bound tags out of the (already verified)
 * auth event. Returns 1 when the event is a structurally usable 24242. */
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
	ai->created_at = 0;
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
		} else if (klen == 10 && memcmp(k, "created_at", 10) == 0 && t[v].type == JSMN_PRIMITIVE) {
			char num[24];
			int nlen = t[v].end - t[v].start;
			if (nlen > 0 && nlen < (int)sizeof(num)) {
				memcpy(num, json + t[v].start, (size_t)nlen);
				num[nlen] = 0;
				ai->created_at = strtoll(num, NULL, 10);
			}
		} else if (klen == 4 && memcmp(k, "tags", 4) == 0 && t[v].type == JSMN_ARRAY) {
			char val[768];
			ai->t_count = auth_count_tag(json, t, ntok, v, "t", ai->t_verb, sizeof(ai->t_verb));
			ai->x_count = auth_count_tag(json, t, ntok, v, "x", val, sizeof(val));
			if (ai->x_count == 1)
				snprintf(ai->x_digest, sizeof(ai->x_digest), "%s", val);
			char expbuf[24] = "";
			ai->expiration_count = auth_count_tag(json, t, ntok, v, "expiration", expbuf, sizeof(expbuf));
			if (ai->expiration_count == 1)
				ai->expiration = strtoll(expbuf, NULL, 10);
			ai->server_count = auth_count_tag(json, t, ntok, v, "server", ai->server, sizeof(ai->server));
			ai->u_count = auth_count_tag(json, t, ntok, v, "u", ai->url, sizeof(ai->url));
			ai->method_count = auth_count_tag(json, t, ntok, v, "method", ai->method, sizeof(ai->method));
		}
		j = v + token_subtree(t, ntok, v);
	}
	free(t);
	return kind_seen;
}

/* verify the Authorization header; fills ai. Returns 1 on success.
 *
 * Binding matches blossom-rs verify_blossom_auth_bound: the event must be
 * kind 24242 with a tight validity window (created_at within [-60s,+30s],
 * expiration <= created_at+120s), and each of t/x(when want_digest)/expiration/
 * server/u/method must appear EXACTLY once with the expected value. */
static int auth_verify(const char* head, const char* want_verb, const char* want_method,
                       const char* want_digest, const char* want_server, const char* want_url,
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
	if (!ok || ai->t_count != 1 || strcmp(ai->t_verb, want_verb) != 0)
		return 0;
	if (want_digest != NULL && (ai->x_count != 1 || strcmp(ai->x_digest, want_digest) != 0))
		return 0;
	if (ai->expiration_count != 1 || ai->expiration == 0)
		return 0;
	if (ai->server_count != 1 || strcmp(ai->server, want_server) != 0)
		return 0;
	if (ai->u_count != 1 || strcmp(ai->url, want_url) != 0)
		return 0;
	if (ai->method_count != 1 || strcmp(ai->method, want_method) != 0)
		return 0;

	long long now = (long long)time(NULL);
	if (ai->created_at > now + 30 || ai->created_at < now - 60)
		return 0; /* future-dated or stale event (blossom-rs window) */
	if (ai->expiration < now || ai->expiration > ai->created_at + 120)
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
	}

	/* unixfs path: export via the map's base58 cid, then stream the file.
	 * Must precede pin-on-fetch: a chunked blob's sha256 is its dag-pb root,
	 * not a raw leaf, so asking Bitswap for the CIDv1-raw form parks for the
	 * full GetBlock timeout before ever reading our local chunks. */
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

	/* pin-on-fetch (relay-swarm phase 5): unmapped local miss — ask the
	 * bitswap network for the CIDv1-raw block (any blossom node
	 * that accepted the upload stores it raw). A successful fetch
	 * is written into the local blockstore: the consumer becomes
	 * a replica, which is the whole decentralized-CDN behavior.
	 * Offline nodes skip this (exchange stays NULL). HEAD is a local
	 * existence probe and never blocks on a network fetch. */
	if (cid != NULL && !head_only) {
		if (node->exchange != NULL && node->exchange->GetBlock != NULL) {
			struct Block* fb = NULL;
			if (node->exchange->GetBlock(node->exchange, cid, &fb) && fb != NULL) {
				size_t pinned = 0;
				ipfs_blockstore_put(node->blockstore->blockstoreContext, fb, &pinned);
				http_reply(fd, 200, "OK", ctype, (const char*)fb->data, fb->data_length,
				           head_only);
				ipfs_block_free(fb);
				ipfs_cid_free(cid);
				return 1;
			}
		}
		ipfs_cid_free(cid);
	}
	return 0;
}

/* ---------- request handlers ---------- */

static int handle_upload(int fd, const char* head, long body_start, size_t head_len,
                         struct IpfsNode* node, const char* want_server, const char* want_url) {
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
	if (!auth_verify(head, "upload", "PUT", digest_hex, want_server, want_url, &ai)) {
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

static int handle_delete(int fd, const char* head, struct IpfsNode* node, const char* sha_hex,
                         const char* want_server, const char* want_url) {
	struct auth_info ai;
	if (!auth_verify(head, "delete", "DELETE", sha_hex, want_server, want_url, &ai)) {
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

/* ---------- ops endpoints (BUD-06, status, health) ---------- */

/* one scan of the map: live blobs/bytes/users + lifetime upload appends */
static void map_stats(const struct IpfsNode* node, size_t* blobs, long long* total_bytes,
                      size_t* users, size_t* uploads) {
	*blobs = 0;
	*total_bytes = 0;
	*users = 0;
	*uploads = 0;
	size_t n = 0;
	struct blossom_entry* items = map_live_entries(node, NULL, NULL, &n);
	if (items != NULL) {
		*blobs = n;
		for (size_t i = 0; i < n; i++) {
			*total_bytes += items[i].size;
			int seen = 0;
			for (size_t j = 0; j < i; j++)
				if (strcmp(items[j].pubkey, items[i].pubkey) == 0) {
					seen = 1;
					break;
				}
			if (!seen)
				(*users)++;
		}
		free(items);
	}
	char path[600];
	map_path(node, path, sizeof(path));
	FILE* f = fopen(path, "rb");
	if (f == NULL)
		return;
	char line[1024];
	while (fgets(line, sizeof(line), f) != NULL) {
		if (strstr(line, "\"deleted\":true") == NULL && strstr(line, "\"sha256\":\"") != NULL)
			(*uploads)++;
	}
	fclose(f);
}

static int handle_status(int fd, struct IpfsNode* node) {
	size_t blobs, users, uploads;
	long long total_bytes;
	map_stats(node, &blobs, &total_bytes, &users, &uploads);
	char body[256];
	int n = snprintf(body, sizeof(body),
	                 "{\"blobs\":%zu,\"total_bytes\":%lld,\"uploads\":%zu,\"users\":%zu}",
	                 blobs, total_bytes, uploads, users);
	http_reply(fd, 200, "OK", "application/json", body, (size_t)n, 0);
	return 1;
}

/* ---------- BUD-04 mirror (SSRF-guarded fetch, 1:1 with blossom-rs) ---------- */

static int is_blocked_mirror_ip(const struct sockaddr_storage* ss) {
	if (ss->ss_family == AF_INET) {
		const unsigned char* o = (const unsigned char*)&((const struct sockaddr_in*)ss)->sin_addr;
		unsigned char a = o[0], b = o[1], c = o[2];
		return a == 0 || a == 10 || a == 127 || a >= 224 ||
		       (a == 100 && b >= 64 && b <= 127) ||
		       (a == 169 && b == 254) ||
		       (a == 172 && b >= 16 && b <= 31) ||
		       (a == 192 && b == 168) ||
		       (a == 192 && b == 0) ||
		       (a == 192 && b == 88 && c == 99) ||
		       (a == 198 && (b == 18 || b == 19)) ||
		       (a == 198 && b == 51 && c == 100) ||
		       (a == 203 && b == 0 && c == 113);
	}
	if (ss->ss_family == AF_INET6) {
		const struct in6_addr* in6 = &((const struct sockaddr_in6*)ss)->sin6_addr;
		const unsigned char* s = in6->s6_addr;
		/* v4-mapped / v4-compat: defer to the v4 rules */
		if ((s[0] == 0 && s[1] == 0 && s[2] == 0 && s[3] == 0 && s[4] == 0 && s[5] == 0 &&
		     s[6] == 0 && s[7] == 0 && s[8] == 0 && s[9] == 0 && s[10] == 0xff && s[11] == 0xff) ||
		    (s[0] == 0 && s[1] == 0 && s[2] == 0 && s[3] == 0 && s[4] == 0 && s[5] == 0 &&
		     s[6] == 0 && s[7] == 0 && s[8] == 0 && s[9] == 0 && s[10] == 0 && s[11] == 0)) {
			unsigned char a = s[12], b = s[13], c = s[14];
			struct sockaddr_in v4;
			memset(&v4, 0, sizeof(v4));
			v4.sin_family = AF_INET;
			v4.sin_addr.s_addr = htonl(((uint32_t)a << 24) | ((uint32_t)b << 16) | ((uint32_t)c << 8) | s[15]);
			struct sockaddr_storage ss4;
			memcpy(&ss4, &v4, sizeof(v4));
			return is_blocked_mirror_ip(&ss4);
		}
		unsigned short first = (unsigned short)((s[0] << 8) | s[1]);
		return (s[0] == 0 && s[1] == 0 && s[2] == 0 && s[3] == 0 && s[4] == 0 && s[5] == 0 &&
		        s[6] == 0 && s[7] == 0 && s[8] == 0 && s[9] == 0 && s[10] == 0 && s[11] == 0 &&
		        s[12] == 0 && s[13] == 0 && s[14] == 0 && (s[15] == 0 || s[15] == 1)) || /* ::/::1 */
		       (s[0] == 0xff) ||                                                         /* multicast */
		       (first & 0xfe00) == 0xfc00 ||                                             /* fc00::/7 */
		       (first & 0xffc0) == 0xfe80 ||                                             /* fe80::/10 */
		       (first & 0xffc0) == 0xfec0 ||                                             /* fec0::/10 */
		       (s[0] == 0x20 && s[1] == 0x01 && s[2] == 0x0d && s[3] == 0xb8);           /* 2001:db8::/32 */
	}
	return 1; /* unknown families are not mirrorable */
}

struct mirror_buf {
	unsigned char* data;
	size_t len;
	size_t cap;
	int too_big;
};

static size_t mirror_write_cb(char* ptr, size_t size, size_t nmemb, void* userdata) {
	struct mirror_buf* b = (struct mirror_buf*)userdata;
	size_t n = size * nmemb;
	if (b->len + n > BLOSSOM_MAX_UPLOAD) {
		b->too_big = 1;
		return 0; /* abort: over the upload ceiling */
	}
	if (b->len + n > b->cap) {
		size_t ncap = b->cap == 0 ? 65536 : b->cap * 2;
		while (ncap < b->len + n)
			ncap *= 2;
		unsigned char* nd = (unsigned char*)realloc(b->data, ncap);
		if (nd == NULL) {
			b->too_big = 1;
			return 0;
		}
		b->data = nd;
		b->cap = ncap;
	}
	memcpy(b->data + b->len, ptr, n);
	b->len += n;
	return n;
}

struct mirror_head {
	char content_type[128];
	char location[768];
	long status;
};

static size_t mirror_header_cb(char* buffer, size_t size, size_t nitems, void* userdata) {
	struct mirror_head* h = (struct mirror_head*)userdata;
	size_t n = size * nitems;
	if (n > 8 && strncasecmp(buffer, "Content-Type:", 13) == 0) {
		size_t i = 13, o = 0;
		while (i < n && (buffer[i] == ' ' || buffer[i] == '\t'))
			i++;
		while (i < n && buffer[i] != '\r' && buffer[i] != '\n' && o < sizeof(h->content_type) - 1)
			h->content_type[o++] = buffer[i++];
		h->content_type[o] = 0;
	} else if (n > 10 && strncasecmp(buffer, "Location:", 9) == 0) {
		size_t i = 9, o = 0;
		while (i < n && (buffer[i] == ' ' || buffer[i] == '\t'))
			i++;
		while (i < n && buffer[i] != '\r' && buffer[i] != '\n' && o < sizeof(h->location) - 1)
			h->location[o++] = buffer[i++];
		h->location[o] = 0;
	}
	return n;
}

/* minimal absolute-URL resolution for redirect Location headers */
static int mirror_resolve_url(const char* loc, const char* base,
                              char* out, size_t out_cap) {
	if (strncmp(loc, "http://", 7) == 0 || strncmp(loc, "https://", 8) == 0) {
		snprintf(out, out_cap, "%s", loc);
		return 1;
	}
	const char* sep = strstr(base, "://");
	if (sep == NULL)
		return 0;
	sep += 3;
	const char* path = strchr(sep, '/');
	if (loc[0] == '/') {
		if (path != NULL)
			snprintf(out, out_cap, "%.*s%s", (int)(path - base), base, loc);
		else
			snprintf(out, out_cap, "%s%s", base, loc);
		return 1;
	}
	if (path == NULL)
		return 0;
	char dir[512];
	snprintf(dir, sizeof(dir), "%.*s", (int)(path - base), base);
	char* slash = strrchr(dir, '/');
	if (slash != NULL)
		*slash = 0;
	snprintf(out, out_cap, "%s/%s", dir, loc);
	return 1;
}

/* split an http(s) URL into scheme/host/port/path; rejects userinfo and
 * non-http(s) schemes. host is lowercased? no — DNS is case-insensitive and
 * the Host header comparison in auth is case-sensitive; keep as-is. */
static int mirror_parse_url(const char* url, char* scheme, size_t scheme_cap,
                            char* host, size_t host_cap, char* port, size_t port_cap,
                            const char** path_out) {
	const char* sep = strstr(url, "://");
	if (sep == NULL)
		return 0;
	size_t sl = (size_t)(sep - url);
	if (sl >= scheme_cap)
		return 0;
	memcpy(scheme, url, sl);
	scheme[sl] = 0;
	for (size_t i = 0; i < sl; i++)
		if (scheme[i] >= 'A' && scheme[i] <= 'Z')
			scheme[i] = (char)(scheme[i] - 'A' + 'a');
	if (strcmp(scheme, "http") != 0 && strcmp(scheme, "https") != 0)
		return 0;
	const char* rest = sep + 3;
	/* userinfo: anything up to '@' before the first '/' */
	const char* at = strchr(rest, '@');
	const char* slash = strchr(rest, '/');
	if (at != NULL && (slash == NULL || at < slash))
		return 0;
	size_t hl = slash ? (size_t)(slash - rest) : strlen(rest);
	/* strip :port */
	const char* colon = memchr(rest, ':', hl);
	size_t hlen = colon ? (size_t)(colon - rest) : hl;
	if (hlen == 0 || hlen >= host_cap)
		return 0;
	memcpy(host, rest, hlen);
	host[hlen] = 0;
	if (colon != NULL) {
		size_t pl = hl - hlen - 1;
		if (pl == 0 || pl >= port_cap)
			return 0;
		memcpy(port, colon + 1, pl);
		port[pl] = 0;
		for (size_t i = 0; i < pl; i++)
			if (port[i] < '0' || port[i] > '9')
				return 0;
	} else {
		snprintf(port, port_cap, "%s", strcmp(scheme, "https") == 0 ? "443" : "80");
	}
	*path_out = slash ? slash : "/";
	return 1;
}

/* fetch a remote blob with blossom-rs's SSRF guards: per-hop scheme +
 * userinfo validation, getaddrinfo with EVERY resolved address checked
 * against the blocked ranges, redirect cap (4), connect 5s / total 60s,
 * size ceiling. Returns malloc'd body or 0 with a short error message. */
static unsigned char* mirror_fetch(const char* url_in, size_t* out_len, char* ctype, size_t ctype_cap,
                                   char* err, size_t err_cap) {
	char cur[768];
	snprintf(cur, sizeof(cur), "%s", url_in);
	for (int hop = 0; hop <= 4; hop++) {
		char scheme[8], host[256], port[8];
		const char* path;
		if (!mirror_parse_url(cur, scheme, sizeof(scheme), host, sizeof(host), port, sizeof(port), &path)) {
			snprintf(err, err_cap, "invalid or disallowed mirror URL");
			return NULL;
		}
		struct addrinfo hints, *res = NULL;
		memset(&hints, 0, sizeof(hints));
		hints.ai_socktype = SOCK_STREAM;
		hints.ai_family = AF_UNSPEC;
		if (getaddrinfo(host, port, &hints, &res) != 0 || res == NULL) {
			snprintf(err, err_cap, "mirror DNS lookup failed");
			return NULL;
		}
		int blocked = 0, any = 0;
		for (struct addrinfo* ai = res; ai != NULL; ai = ai->ai_next) {
			if (ai->ai_family != AF_INET && ai->ai_family != AF_INET6)
				continue;
			any = 1;
			struct sockaddr_storage ss;
			memset(&ss, 0, sizeof(ss));
			memcpy(&ss, ai->ai_addr, ai->ai_addrlen < sizeof(ss) ? ai->ai_addrlen : sizeof(ss));
			if (is_blocked_mirror_ip(&ss)) {
				blocked = 1;
				break;
			}
		}
		freeaddrinfo(res);
		if (!any) {
			snprintf(err, err_cap, "mirror DNS lookup returned no addresses");
			return NULL;
		}
		if (blocked) {
			snprintf(err, err_cap, "mirror destination resolves to a blocked network");
			return NULL;
		}

		char full[900];
		snprintf(full, sizeof(full), "%s://%s:%s%s", scheme, host, port, path);
		CURL* c = curl_easy_init();
		if (c == NULL) {
			snprintf(err, err_cap, "out of memory");
			return NULL;
		}
		struct mirror_buf buf = {0, 0, 0, 0};
		struct mirror_head mh;
		memset(&mh, 0, sizeof(mh));
		curl_easy_setopt(c, CURLOPT_URL, full);
		curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, mirror_write_cb);
		curl_easy_setopt(c, CURLOPT_WRITEDATA, &buf);
		curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, mirror_header_cb);
		curl_easy_setopt(c, CURLOPT_HEADERDATA, &mh);
		curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 0L);
		curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 5L);
		curl_easy_setopt(c, CURLOPT_TIMEOUT, 60L);
		curl_easy_setopt(c, CURLOPT_MAXFILESIZE_LARGE, (curl_off_t)BLOSSOM_MAX_UPLOAD);
		curl_easy_setopt(c, CURLOPT_USERAGENT, "c-ipfs-blossom/1.0");
		curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
		CURLcode rc = curl_easy_perform(c);
		curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &mh.status);
		curl_easy_cleanup(c);
		if (rc != CURLE_OK) {
			free(buf.data);
			if (buf.too_big) {
				snprintf(err, err_cap, "mirror body exceeds upload ceiling");
				return NULL;
			}
			snprintf(err, err_cap, "mirror fetch failed");
			return NULL;
		}
		if (mh.status >= 300 && mh.status < 400) {
			/* redirect: every hop re-runs the full guard set */
			free(buf.data);
			if (mh.location[0] == 0) {
				snprintf(err, err_cap, "mirror redirect missing Location");
				return NULL;
			}
			if (!mirror_resolve_url(mh.location, cur, cur, sizeof(cur))) {
				snprintf(err, err_cap, "invalid redirect URL");
				return NULL;
			}
			continue;
		}
		if (mh.status < 200 || mh.status >= 300) {
			free(buf.data);
			snprintf(err, err_cap, "remote returned status %ld", mh.status);
			return NULL;
		}
		if (ctype != NULL && ctype_cap > 0) {
			if (mh.content_type[0])
				snprintf(ctype, ctype_cap, "%s", mh.content_type);
			else
				snprintf(ctype, ctype_cap, "application/octet-stream");
		}
		*out_len = buf.len;
		return buf.data;
	}
	snprintf(err, err_cap, "too many mirror redirects");
	return NULL;
}

static int handle_mirror(int fd, const char* head, long body_start, size_t head_len,
                         struct IpfsNode* node, const char* want_server, const char* want_url) {
	char cl[32];
	if (find_header(head, "Content-Length", cl, sizeof(cl)) == NULL) {
		http_error(fd, 411, "Length Required", "Content-Length required");
		return 1;
	}
	long long body_len = strtoll(cl, NULL, 10);
	if (body_len <= 0 || body_len > 4096) {
		http_error(fd, 413, "Payload Too Large", "mirror request body too large");
		return 1;
	}
	unsigned char* body = (unsigned char*)malloc((size_t)body_len + 1);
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
	body[body_len] = 0;

	/* {"url":"..."} */
	jsmn_parser parser;
	jsmn_init(&parser);
	int ntok = jsmn_parse(&parser, (const char*)body, (size_t)body_len, NULL, 0);
	if (ntok <= 0 || ntok > 64) {
		free(body);
		http_error(fd, 400, "Bad Request", "body is not a JSON object");
		return 1;
	}
	jsmntok_t* t = (jsmntok_t*)malloc((size_t)ntok * sizeof(jsmntok_t));
	if (t == NULL) {
		free(body);
		http_error(fd, 500, "Internal Server Error", "out of memory");
		return 1;
	}
	jsmn_init(&parser);
	if (jsmn_parse(&parser, (const char*)body, (size_t)body_len, t, (size_t)ntok) <= 0 ||
	    t[0].type != JSMN_OBJECT) {
		free(t);
		free(body);
		http_error(fd, 400, "Bad Request", "body is not a JSON object");
		return 1;
	}
	char mirror_url[700];
	mirror_url[0] = 0;
	for (int pair = 0; pair < t[0].size * 2 && pair + 1 < ntok; pair += 2) {
		if (t[1 + pair].type == JSMN_STRING &&
		    t[1 + pair].end - t[1 + pair].start == 3 &&
		    memcmp(body + t[1 + pair].start, "url", 3) == 0 &&
		    t[2 + pair].type == JSMN_STRING) {
			int vl = t[2 + pair].end - t[2 + pair].start;
			if (vl < (int)sizeof(mirror_url)) {
				memcpy(mirror_url, body + t[2 + pair].start, (size_t)vl);
				mirror_url[vl] = 0;
			}
		}
	}
	free(t);
	free(body);
	if (mirror_url[0] == 0) {
		http_error(fd, 400, "Bad Request", "missing url");
		return 1;
	}

	struct auth_info ai;
	if (!auth_verify(head, "mirror", "PUT", NULL, want_server, want_url, &ai)) {
		http_error(fd, 401, "Unauthorized", "bad or missing Nostr auth event");
		return 1;
	}

	size_t blob_len = 0;
	char ctype[128] = "application/octet-stream";
	char err[160];
	unsigned char* blob = mirror_fetch(mirror_url, &blob_len, ctype, sizeof(ctype), err, sizeof(err));
	if (blob == NULL) {
		http_error(fd, 400, "Bad Request", err);
		return 1;
	}

	struct sha256 d;
	sha256(&d, blob, blob_len);
	char digest_hex[65];
	hex_encode(d.u.u8, 32, digest_hex, sizeof(digest_hex));

	char cid[128] = {0};
	if (!store_blob(node, blob, blob_len, d.u.u8, cid, sizeof(cid))) {
		free(blob);
		http_error(fd, 500, "Internal Server Error", "could not store blob");
		return 1;
	}

	struct blossom_entry e;
	memset(&e, 0, sizeof(e));
	snprintf(e.sha256, sizeof(e.sha256), "%s", digest_hex);
	snprintf(e.cid, sizeof(e.cid), "%s", cid);
	e.size = (long long)blob_len;
	snprintf(e.pubkey, sizeof(e.pubkey), "%s", ai.pubkey);
	snprintf(e.type, sizeof(e.type), "%s", ctype);
	e.uploaded = (long long)time(NULL);
	map_append(node, &e, 0);
	free(blob);

	char resp[640];
	int n = snprintf(resp, sizeof(resp),
	                 "{\"url\":\"/%s\",\"sha256\":\"%s\",\"size\":%lld,\"type\":\"%s\",\"uploaded\":%lld}",
	                 e.sha256, e.sha256, e.size, e.type, e.uploaded);
	http_reply(fd, 200, "OK", "application/json", resp, (size_t)n, 0);
	return 1;
}

int ipfs_blossom_try_handle(int fd, const char* method, const char* target,
                            const char* full_target,
                            const char* head, long body_start, size_t head_len,
                            struct IpfsNode* node) {
	if (node == NULL || node->repo == NULL || node->blockstore == NULL)
		return 0;

	int is_get = strcmp(method, "GET") == 0;
	int is_head = strcmp(method, "HEAD") == 0;
	int is_put = strcmp(method, "PUT") == 0;
	int is_del = strcmp(method, "DELETE") == 0;

	/* bound-tag expectations: the auth event's server/u/method tags must
	 * match this request's origin, full URL (with query), and method.
	 * Scheme comes from X-Forwarded-Proto when a proxy fronts us. */
	char host[160] = "";
	find_header(head, "Host", host, sizeof(host));
	char xproto[16] = "";
	find_header(head, "X-Forwarded-Proto", xproto, sizeof(xproto));
	const char* scheme = (strcmp(xproto, "https") == 0) ? "https" : "http";
	char want_server[200];
	snprintf(want_server, sizeof(want_server), "%s://%s", scheme, host);
	char want_url[1024];
	snprintf(want_url, sizeof(want_url), "%s%s", want_server,
	         full_target[0] ? full_target : "/");

	if (is_put && strcmp(target, "/upload") == 0)
		return handle_upload(fd, head, body_start, head_len, node, want_server, want_url);

	if (is_put && strcmp(target, "/mirror") == 0)
		return handle_mirror(fd, head, body_start, head_len, node, want_server, want_url);

	if (is_get && strcmp(target, "/upload-requirements") == 0) {
		char body[160];
		int n = snprintf(body, sizeof(body),
		                 "{\"max_size\":%ld,\"allowed_types\":[],\"require_auth\":true}",
		                 (long)BLOSSOM_MAX_UPLOAD);
		http_reply(fd, 200, "OK", "application/json", body, (size_t)n, 0);
		return 1;
	}

	if (is_get && strcmp(target, "/status") == 0)
		return handle_status(fd, node);

	if (is_get && strcmp(target, "/health") == 0) {
		http_reply(fd, 200, "OK", "application/json", "{}", 2, 0);
		return 1;
	}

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
		return handle_delete(fd, head, node, p, want_server, want_url);
	if (is_get || is_head) {
		struct blossom_entry e;
		int have_map = map_find(node, p, NULL, &e);
		if (!have_map && map_is_deleted(node, p)) {
			http_error(fd, 404, "Not Found", "blob deleted");
			return 1;
		}
		if (serve_blob(fd, node, p, have_map ? &e : NULL, is_head))
			return 1;
		http_error(fd, 404, "Not Found", "no such blob");
		return 1;
	}
	return 0;
}
