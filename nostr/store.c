#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <pthread.h>
#include <sys/stat.h>

#include "ipfs/nostr/store.h"
#include "ipfs/repo/fsrepo/jsmn.h" /* vendored tokenizer (repo/fsrepo/jsmn.c) */
#include "secp256k1.h"
#include "secp256k1_schnorrsig.h"
#include "ipfs/crypto/sha256.h"
#include "ipfs/crypto/hex.h"

struct store_entry {
	char id[65];
	char pubkey[65];
	int kind;
	long long created_at;
	long long offset; /* byte offset of the JSON line in events.jsonl */
	long long len;    /* line length without the newline */
};

struct NostrStore {
	char path[600];   /* <repo>/nostr/events.jsonl */
	FILE* append;     /* append handle */
	secp256k1_context* schnorr;
	struct store_entry* entries;
	size_t count;
	size_t cap;
	pthread_mutex_t lock;
};

/* ---------- NIP-01 validation (self-contained: jsmn + schnorr) ---------- */

/* tokens consumed by the subtree rooted at idx */
static int token_skip(const jsmntok_t* t, int idx, int ntok) {
	if (idx >= ntok)
		return 0;
	int children = t[idx].size;
	if (t[idx].type == JSMN_OBJECT)
		children *= 2; /* key + value per pair */
	int used = 1;
	int j = idx + 1;
	for (int c = 0; c < children && j < ntok; c++) {
		int step = token_skip(t, j, ntok);
		if (step == 0)
			return used;
		used += step;
		j += step;
	}
	return used;
}

static int emit_raw(const char* json, const jsmntok_t* tok, char** p, char* end) {
	int len = tok->end - tok->start;
	if (*p + len >= end)
		return 0;
	memcpy(*p, json + tok->start, (size_t)len);
	*p += len;
	return 1;
}

/* compact re-emission of a token subtree (strips insignificant whitespace,
 * keeps string bytes verbatim) — canonical NIP-01 form for id recompute */
static int emit_compact(const char* json, const jsmntok_t* t, int idx, int ntok,
                        char** p, char* end, int* consumed) {
	if (idx >= ntok)
		return 0;
	const jsmntok_t* tok = &t[idx];
	int used = 1;
	if (tok->type == JSMN_STRING) {
		if (*p + 1 >= end || (**p = '"', (*p)++, !emit_raw(json, tok, p, end)) || *p + 1 >= end)
			return 0;
		**p = '"';
		(*p)++;
	} else if (tok->type == JSMN_PRIMITIVE) {
		if (!emit_raw(json, tok, p, end))
			return 0;
	} else if (tok->type == JSMN_ARRAY || tok->type == JSMN_OBJECT) {
		char open = tok->type == JSMN_ARRAY ? '[' : '{';
		char close = tok->type == JSMN_ARRAY ? ']' : '}';
		if (*p + 1 >= end)
			return 0;
		**p = open;
		(*p)++;
		int j = idx + 1;
		for (int c = 0; c < tok->size && j < ntok; c++) {
			if (c > 0) {
				if (*p + 1 >= end)
					return 0;
				**p = ',';
				(*p)++;
			}
			if (tok->type == JSMN_OBJECT) {
				/* key */
				if (!emit_compact(json, t, j, ntok, p, end, &used))
					return 0;
				int step = token_skip(t, j, ntok);
				j += step;
				if (*p + 1 >= end)
					return 0;
				**p = ':';
				(*p)++;
				/* value */
				if (!emit_compact(json, t, j, ntok, p, end, &used))
					return 0;
				step = token_skip(t, j, ntok);
				j += step;
			} else {
				if (!emit_compact(json, t, j, ntok, p, end, &used))
					return 0;
				int step = token_skip(t, j, ntok);
				j += step;
			}
		}
		if (*p + 1 >= end)
			return 0;
		**p = close;
		(*p)++;
	} else {
		return 0;
	}
	*consumed = used;
	return 1;
}

static int span_is_hex(const char* json, const jsmntok_t* tok, int want_len) {
	if (tok->end - tok->start != want_len)
		return 0;
	for (int i = tok->start; i < tok->end; i++) {
		char c = json[i];
		if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')))
			return 0;
	}
	return 1;
}

/*
 * Full NIP-01 validation: parse, recompute the event id over the canonical
 * serialization, and schnorr-verify the signature against it.
 * On success fills id/pubkey (hex), kind, created_at and returns 1.
 */
static int validate_event(secp256k1_context* schnorr, const char* json,
                          char* id_hex, char* pubkey_hex, int* kind_out, long long* created_out) {
	size_t jlen = strlen(json);
	if (jlen == 0 || jlen > NOSTR_STORE_MAX_EVENT)
		return 0;

	jsmn_parser parser;
	jsmn_init(&parser);
	int ntok = jsmn_parse(&parser, json, jlen, NULL, 0);
	if (ntok <= 0 || ntok > 4096)
		return 0;
	jsmntok_t* t = (jsmntok_t*)malloc((size_t)ntok * sizeof(jsmntok_t));
	if (t == NULL)
		return 0;
	jsmn_init(&parser);
	if (jsmn_parse(&parser, json, jlen, t, (size_t)ntok) != ntok || t[0].type != JSMN_OBJECT) {
		free(t);
		return 0;
	}

	int tok_id = -1, tok_pub = -1, tok_created = -1, tok_kind = -1;
	int tok_tags = -1, tok_content = -1, tok_sig = -1;
	int j = 1;
	for (int pair = 0; pair < t[0].size && j + 1 < ntok; pair++) {
		const jsmntok_t* key = &t[j];
		int v = j + 1;
		int klen = key->end - key->start;
		const char* k = json + key->start;
		if (klen == 2 && memcmp(k, "id", 2) == 0) tok_id = v;
		else if (klen == 6 && memcmp(k, "pubkey", 6) == 0) tok_pub = v;
		else if (klen == 10 && memcmp(k, "created_at", 10) == 0) tok_created = v;
		else if (klen == 4 && memcmp(k, "kind", 4) == 0) tok_kind = v;
		else if (klen == 4 && memcmp(k, "tags", 4) == 0) tok_tags = v;
		else if (klen == 7 && memcmp(k, "content", 7) == 0) tok_content = v;
		else if (klen == 3 && memcmp(k, "sig", 3) == 0) tok_sig = v;
		j = v + token_skip(t, v, ntok);
	}

	int ok = 0;
	if (tok_id < 0 || tok_pub < 0 || tok_created < 0 || tok_kind < 0 ||
	    tok_content < 0 || tok_sig < 0)
		goto done;
	if (!span_is_hex(json, &t[tok_id], 64) || !span_is_hex(json, &t[tok_pub], 64) ||
	    !span_is_hex(json, &t[tok_sig], 128))
		goto done;
	if (t[tok_created].type != JSMN_PRIMITIVE || t[tok_kind].type != JSMN_PRIMITIVE ||
	    t[tok_content].type != JSMN_STRING)
		goto done;

	/* canonical serialization: [0,"pubkey",created_at,kind,tags,"content"] */
	{
		size_t cap = jlen + 64;
		char* buf = (char*)malloc(cap);
		if (buf == NULL)
			goto done;
		char* p = buf;
		char* end = buf + cap;
		int good = 1;
		if (good && (p + 5 >= end)) good = 0;
		if (good) { memcpy(p, "[0,\"", 4); p += 4; }
		if (good && !emit_raw(json, &t[tok_pub], &p, end)) good = 0;
		if (good && (p + 2 >= end)) good = 0;
		if (good) { memcpy(p, "\",", 2); p += 2; }
		if (good && !emit_raw(json, &t[tok_created], &p, end)) good = 0;
		if (good && (p + 1 >= end)) good = 0;
		if (good) { *p++ = ','; }
		if (good && !emit_raw(json, &t[tok_kind], &p, end)) good = 0;
		if (good && (p + 1 >= end)) good = 0;
		if (good) { *p++ = ','; }
		if (good) {
			if (tok_tags >= 0) {
				int consumed = 0;
				if (!emit_compact(json, t, tok_tags, ntok, &p, end, &consumed))
					good = 0;
			} else {
				if (p + 2 >= end) good = 0;
				else { memcpy(p, "[]", 2); p += 2; }
			}
		}
		if (good && (p + 1 >= end)) good = 0;
		if (good) { *p++ = ','; }
		if (good) {
			if (p + 1 >= end) good = 0;
			else { *p++ = '"'; }
			if (good && !emit_raw(json, &t[tok_content], &p, end)) good = 0;
			if (good && (p + 2 >= end)) good = 0;
			if (good) { *p++ = '"'; *p++ = ']'; }
		}
		if (good) {
			unsigned char id_bin[32];
			struct sha256 d;
			sha256(&d, (unsigned char*)buf, (size_t)(p - buf));
			memcpy(id_bin, d.u.u8, 32);
			char recomputed[65];
			if (hex_encode(id_bin, 32, recomputed, sizeof(recomputed)) != 0) {
				char claimed[65];
				memcpy(claimed, json + t[tok_id].start, 64);
				claimed[64] = '\0';
				for (int i = 0; i < 64; i++)
					if (claimed[i] >= 'A' && claimed[i] <= 'F')
						claimed[i] = (char)(claimed[i] - 'A' + 'a');
				if (strcmp(recomputed, claimed) == 0) {
					unsigned char pub_bin[32], sig_bin[64];
					char pub_lc[65], sig_lc[129];
					memcpy(pub_lc, json + t[tok_pub].start, 64);
					pub_lc[64] = '\0';
					memcpy(sig_lc, json + t[tok_sig].start, 128);
					sig_lc[128] = '\0';
					for (int i = 0; i < 64; i++)
						if (pub_lc[i] >= 'A' && pub_lc[i] <= 'F')
							pub_lc[i] = (char)(pub_lc[i] - 'A' + 'a');
					for (int i = 0; i < 128; i++)
						if (sig_lc[i] >= 'A' && sig_lc[i] <= 'F')
							sig_lc[i] = (char)(sig_lc[i] - 'A' + 'a');
					if (hex_decode(pub_lc, 64, pub_bin, sizeof(pub_bin)) != 0 &&
					    hex_decode(sig_lc, 128, sig_bin, sizeof(sig_bin)) != 0) {
						secp256k1_xonly_pubkey xpub;
						if (secp256k1_xonly_pubkey_parse(schnorr, &xpub, pub_bin) &&
						    secp256k1_schnorrsig_verify(schnorr, sig_bin, id_bin, 32, &xpub)) {
							memcpy(id_hex, recomputed, 65);
							memcpy(pubkey_hex, pub_lc, 65);
							{
								char num[24];
								int nlen = t[tok_created].end - t[tok_created].start;
								if (nlen > 0 && nlen < (int)sizeof(num)) {
									memcpy(num, json + t[tok_created].start, (size_t)nlen);
									num[nlen] = '\0';
									*created_out = strtoll(num, NULL, 10);
								} else {
									*created_out = 0;
								}
								nlen = t[tok_kind].end - t[tok_kind].start;
								if (nlen > 0 && nlen < (int)sizeof(num)) {
									memcpy(num, json + t[tok_kind].start, (size_t)nlen);
									num[nlen] = '\0';
									*kind_out = (int)strtol(num, NULL, 10);
								} else {
									*kind_out = 0;
								}
							}
							ok = 1;
						}
					}
				}
			}
		}
		free(buf);
	}

done:
	free(t);
	return ok;
}

/* ---------- index + log ---------- */

static int index_append(struct NostrStore* s, const char* id, const char* pubkey,
                        int kind, long long created_at, long long offset, long long len) {
	if (s->count == s->cap) {
		size_t ncap = s->cap == 0 ? 256 : s->cap * 2;
		struct store_entry* ne = (struct store_entry*)realloc(s->entries, ncap * sizeof(*ne));
		if (ne == NULL)
			return 0;
		s->entries = ne;
		s->cap = ncap;
	}
	struct store_entry* e = &s->entries[s->count++];
	snprintf(e->id, sizeof(e->id), "%s", id);
	snprintf(e->pubkey, sizeof(e->pubkey), "%s", pubkey);
	e->kind = kind;
	e->created_at = created_at;
	e->offset = offset;
	e->len = len;
	return 1;
}

/* pull id/pubkey/kind/created_at out of an event JSON line via jsmn —
 * whitespace-tolerant, unlike a substring scan (real clients emit
 * "id": "..." with spaces). Used by the open() index rebuild and by the
 * NIP-01 relay for OK-reply ids. */
int ipfs_nostr_event_scan(const char* json, char* id_hex, char* pubkey_hex,
                          int* kind_out, long long* created_out) {
	if (json == NULL)
		return 0;
	size_t jlen = strlen(json);
	if (jlen == 0 || jlen > NOSTR_STORE_MAX_EVENT)
		return 0;
	jsmn_parser parser;
	jsmn_init(&parser);
	int ntok = jsmn_parse(&parser, json, jlen, NULL, 0);
	if (ntok <= 0 || ntok > 4096)
		return 0;
	jsmntok_t* t = (jsmntok_t*)malloc((size_t)ntok * sizeof(jsmntok_t));
	if (t == NULL)
		return 0;
	jsmn_init(&parser);
	if (jsmn_parse(&parser, json, jlen, t, (size_t)ntok) <= 0 || t[0].type != JSMN_OBJECT) {
		free(t);
		return 0;
	}
	int tok_id = -1, tok_pub = -1, tok_created = -1, tok_kind = -1;
	int j = 1;
	for (int pair = 0; pair < t[0].size && j + 1 < ntok; pair++) {
		int klen = t[j].end - t[j].start;
		const char* k = json + t[j].start;
		int v = j + 1;
		if (klen == 2 && memcmp(k, "id", 2) == 0) tok_id = v;
		else if (klen == 6 && memcmp(k, "pubkey", 6) == 0) tok_pub = v;
		else if (klen == 10 && memcmp(k, "created_at", 10) == 0) tok_created = v;
		else if (klen == 4 && memcmp(k, "kind", 4) == 0) tok_kind = v;
		j = v + token_skip(t, v, ntok);
	}
	int ok = 0;
	if (tok_id >= 0 && tok_pub >= 0 &&
	    t[tok_id].type == JSMN_STRING && t[tok_pub].type == JSMN_STRING &&
	    t[tok_id].end - t[tok_id].start == 64 && t[tok_pub].end - t[tok_pub].start == 64) {
		if (id_hex != NULL) {
			memcpy(id_hex, json + t[tok_id].start, 64);
			id_hex[64] = '\0';
		}
		if (pubkey_hex != NULL) {
			memcpy(pubkey_hex, json + t[tok_pub].start, 64);
			pubkey_hex[64] = '\0';
		}
		ok = 1;
	}
	if (ok && kind_out != NULL && tok_kind >= 0 && t[tok_kind].type == JSMN_PRIMITIVE) {
		char num[16];
		int nlen = t[tok_kind].end - t[tok_kind].start;
		if (nlen > 0 && nlen < (int)sizeof(num)) {
			memcpy(num, json + t[tok_kind].start, (size_t)nlen);
			num[nlen] = '\0';
			*kind_out = (int)strtol(num, NULL, 10);
		}
	}
	if (ok && created_out != NULL && tok_created >= 0 && t[tok_created].type == JSMN_PRIMITIVE) {
		char num[24];
		int nlen = t[tok_created].end - t[tok_created].start;
		if (nlen > 0 && nlen < (int)sizeof(num)) {
			memcpy(num, json + t[tok_created].start, (size_t)nlen);
			num[nlen] = '\0';
			*created_out = strtoll(num, NULL, 10);
		}
	}
	free(t);
	return ok;
}

struct NostrStore* ipfs_nostr_store_open(const char* repo_path) {
	if (repo_path == NULL)
		return NULL;
	struct NostrStore* s = (struct NostrStore*)calloc(1, sizeof(*s));
	if (s == NULL)
		return NULL;
	pthread_mutex_init(&s->lock, NULL);
	s->schnorr = secp256k1_context_create(SECP256K1_CONTEXT_VERIFY);
	if (s->schnorr == NULL) {
		free(s);
		return NULL;
	}

	char dir[560];
	snprintf(dir, sizeof(dir), "%s/nostr", repo_path);
	mkdir(dir, 0755);
	snprintf(s->path, sizeof(s->path), "%s/events.jsonl", dir);

	/* rebuild the index */
	FILE* f = fopen(s->path, "rb");
	if (f != NULL) {
		long long offset = 0;
		char line[NOSTR_STORE_MAX_EVENT + 2];
		while (fgets(line, sizeof(line), f) != NULL) {
			size_t len = strlen(line);
			while (len > 0 && (line[len-1] == '\n' || line[len-1] == '\r'))
				len--;
			if (len > 0) {
				char id[65], pubkey[65];
				int kind = 0;
				long long created = 0;
				if (ipfs_nostr_event_scan(line, id, pubkey, &kind, &created))
					index_append(s, id, pubkey, kind, created, offset, (long long)len);
			}
			offset += (long long)strlen(line);
		}
		fclose(f);
	}
	s->append = fopen(s->path, "a+b"); /* one handle: appends + indexed reads */
	if (s->append == NULL) {
		secp256k1_context_destroy(s->schnorr);
		free(s->entries);
		free(s);
		return NULL;
	}
	return s;
}

void ipfs_nostr_store_free(struct NostrStore* s) {
	if (s == NULL)
		return;
	if (s->append != NULL)
		fclose(s->append);
	if (s->schnorr != NULL)
		secp256k1_context_destroy(s->schnorr);
	free(s->entries);
	pthread_mutex_destroy(&s->lock);
	free(s);
}

size_t ipfs_nostr_store_count(struct NostrStore* s) {
	if (s == NULL)
		return 0;
	pthread_mutex_lock(&s->lock);
	size_t n = s->count;
	pthread_mutex_unlock(&s->lock);
	return n;
}

int ipfs_nostr_store_put(struct NostrStore* s, const char* event_json) {
	if (s == NULL || event_json == NULL)
		return 0;
	char id[65], pubkey[65];
	int kind;
	long long created;
	if (!validate_event(s->schnorr, event_json, id, pubkey, &kind, &created))
		return 0;

	pthread_mutex_lock(&s->lock);
	for (size_t i = 0; i < s->count; i++) {
		if (strcmp(s->entries[i].id, id) == 0) {
			pthread_mutex_unlock(&s->lock);
			return 2; /* duplicate */
		}
	}
	/* in "a+b" the write always lands at EOF; ftell alone would report the
	 * (stale) read position, so seek to the end first */
	if (fseek(s->append, 0, SEEK_END) != 0) {
		pthread_mutex_unlock(&s->lock);
		return 0;
	}
	long long offset = (long long)ftell(s->append);
	size_t len = strlen(event_json);
	if (fwrite(event_json, 1, len, s->append) != len ||
	    fwrite("\n", 1, 1, s->append) != 1 ||
	    fflush(s->append) != 0) {
		pthread_mutex_unlock(&s->lock);
		return 0;
	}
	int ok = index_append(s, id, pubkey, kind, created, offset, (long long)len);
	pthread_mutex_unlock(&s->lock);
	return ok ? 1 : 0;
}

int ipfs_nostr_event_verify_only(const char* event_json, char* pubkey_hex) {
	if (event_json == NULL)
		return 0;
	secp256k1_context* ctx = secp256k1_context_create(SECP256K1_CONTEXT_VERIFY);
	if (ctx == NULL)
		return 0;
	char id[65], pub[65];
	int kind;
	long long created;
	int ok = validate_event(ctx, event_json, id, pub, &kind, &created);
	secp256k1_context_destroy(ctx);
	if (ok && pubkey_hex != NULL)
		memcpy(pubkey_hex, pub, 65);
	return ok;
}

static int prefix_match(const char* full, const char* prefix) {
	return strncmp(full, prefix, strlen(prefix)) == 0;
}

/* NIP-50 free-text match: ASCII case-insensitive substring. Portable
 * strcasestr replacement — macOS/BSD lack it. */
static int ci_contains(const char* hay, const char* needle) {
	if (hay == NULL || needle == NULL)
		return 0;
	size_t nl = strlen(needle);
	if (nl == 0)
		return 1;
	for (const char* p = hay; *p; p++) {
		size_t i = 0;
		while (i < nl && p[i] != '\0' &&
		       tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i]))
			i++;
		if (i == nl)
			return 1;
	}
	return 0;
}

/* NIP-01/NIP-50 filter match over one index entry. The search term reads
 * the raw log line (the index holds no event text). */
static int entry_matches(struct NostrStore* s, const struct store_entry* e,
                         const struct NostrFilter* filter) {
	if (filter == NULL)
		return 1;
	if (filter->since != 0 && e->created_at < filter->since) return 0;
	if (filter->until != 0 && e->created_at > filter->until) return 0;
	if (filter->num_kinds > 0) {
		int km = 0;
		for (int k = 0; k < filter->num_kinds; k++)
			if (filter->kinds[k] == e->kind) { km = 1; break; }
		if (!km) return 0;
	}
	if (filter->num_authors > 0) {
		int am = 0;
		for (int a = 0; a < filter->num_authors; a++)
			if (prefix_match(e->pubkey, filter->authors[a])) { am = 1; break; }
		if (!am) return 0;
	}
	if (filter->num_ids > 0) {
		int im = 0;
		for (int d = 0; d < filter->num_ids; d++)
			if (prefix_match(e->id, filter->ids[d])) { im = 1; break; }
		if (!im) return 0;
	}
	if (filter->search != NULL && filter->search[0] != '\0') {
		char line[NOSTR_STORE_MAX_EVENT + 2];
		if (fseek(s->append, e->offset, SEEK_SET) != 0)
			return 0;
		size_t want = (size_t)e->len;
		if (want >= sizeof(line) || fread(line, 1, want, s->append) != want)
			return 0;
		line[want] = '\0';
		if (!ci_contains(line, filter->search))
			return 0;
	}
	return 1;
}

struct query_hit {
	const struct store_entry* e;
};

static int hit_cmp_desc(const void* a, const void* b) {
	const struct query_hit* ha = (const struct query_hit*)a;
	const struct query_hit* hb = (const struct query_hit*)b;
	if (ha->e->created_at != hb->e->created_at)
		return ha->e->created_at < hb->e->created_at ? 1 : -1;
	return 0;
}

int ipfs_nostr_store_query(struct NostrStore* s, const struct NostrFilter* filter,
                           int (*cb)(const char* event_json, void* ctx), void* ctx) {
	if (s == NULL || cb == NULL)
		return 0;
	pthread_mutex_lock(&s->lock);

	/* collect matches */
	struct query_hit* hits = NULL;
	size_t nhits = 0, hcap = 0;
	for (size_t i = 0; i < s->count; i++) {
		const struct store_entry* e = &s->entries[i];
		if (!entry_matches(s, e, filter))
			continue;
		if (nhits == hcap) {
			size_t ncap = hcap == 0 ? 64 : hcap * 2;
			struct query_hit* nh = (struct query_hit*)realloc(hits, ncap * sizeof(*nh));
			if (nh == NULL)
				break;
			hits = nh;
			hcap = ncap;
		}
		hits[nhits++].e = e;
	}
	qsort(hits, nhits, sizeof(*hits), hit_cmp_desc);

	int limit = (filter != NULL && filter->limit > 0) ? filter->limit : (int)nhits;
	int delivered = 0;
	char line[NOSTR_STORE_MAX_EVENT + 2];
	for (size_t i = 0; i < nhits && delivered < limit; i++) {
		/* read the raw event back from the log */
		if (fseek(s->append, hits[i].e->offset, SEEK_SET) != 0)
			continue;
		size_t want = (size_t)hits[i].e->len;
		if (want >= sizeof(line))
			continue;
		if (fread(line, 1, want, s->append) != want)
			continue;
		line[want] = '\0';
		delivered++;
		if (cb(line, ctx))
			break;
	}
	free(hits);
	pthread_mutex_unlock(&s->lock);
	return delivered;
}

static int nostr_rec_cmp(const void* a, const void* b) {
	const struct nostr_rec* x = (const struct nostr_rec*)a;
	const struct nostr_rec* y = (const struct nostr_rec*)b;
	if (x->ts != y->ts)
		return x->ts < y->ts ? -1 : 1;
	return memcmp(x->id, y->id, 32);
}

int ipfs_nostr_store_collect(struct NostrStore* s, const struct NostrFilter* filter,
                             struct nostr_rec** out, size_t* n_out) {
	if (out == NULL || n_out == NULL)
		return 0;
	*out = NULL;
	*n_out = 0;
	if (s == NULL)
		return 0;
	pthread_mutex_lock(&s->lock);
	struct nostr_rec* arr = NULL;
	size_t n = 0, cap = 0;
	for (size_t i = 0; i < s->count; i++) {
		const struct store_entry* e = &s->entries[i];
		if (!entry_matches(s, e, filter))
			continue;
		if (n == cap) {
			size_t ncap = cap == 0 ? 256 : cap * 2;
			struct nostr_rec* na = (struct nostr_rec*)realloc(arr, ncap * sizeof(*na));
			if (na == NULL) {
				free(arr);
				pthread_mutex_unlock(&s->lock);
				return 0;
			}
			arr = na;
			cap = ncap;
		}
		arr[n].ts = e->created_at;
		if (!hex_decode(e->id, 64, arr[n].id, 32)) {
			free(arr);
			pthread_mutex_unlock(&s->lock);
			return 0;
		}
		n++;
	}
	pthread_mutex_unlock(&s->lock);
	if (n > 1)
		qsort(arr, n, sizeof(*arr), nostr_rec_cmp);
	*out = arr;
	*n_out = n;
	return 1;
}
