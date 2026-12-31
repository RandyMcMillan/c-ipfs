#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ipfs/nostr/nip01.h"
#include "ipfs/nostr/store.h"
#include "ipfs/nostr/negentropy.h"
#include "ipfs/crypto/hex.h"
#include "ipfs/repo/fsrepo/jsmn.h"

#define NOSTR_SUB_ID_MAX 64
#define NOSTR_FILTER_MAX_IDS 16
#define NOSTR_FILTER_MAX_KINDS 32
#define NOSTR_REPLY_SMALL 256 /* OK / EOSE / NOTICE fit easily */

struct nip01_out {
	int (*send)(const char* msg, size_t len, void* ctx);
	void* ctx;
	int failed;
};

/* one REQ filter parsed out of the message (strings copied) */
struct nip01_filter {
	char ids[NOSTR_FILTER_MAX_IDS][65];
	int num_ids;
	char authors[NOSTR_FILTER_MAX_IDS][65];
	int num_authors;
	int kinds[NOSTR_FILTER_MAX_KINDS];
	int num_kinds;
	long long since;
	long long until;
	int limit;
	char search[128]; /* NIP-50 free-text; empty = unset */
};

/* tokens consumed by the subtree rooted at idx */
static int token_subtree(const jsmntok_t* t, int ntok, int idx) {
	if (idx >= ntok)
		return 0;
	/* Vendored jsmn: keys carry size=1 and object size is the pair count,
	 * so t[].size already walks the subtree — doubling here (as crawl.c
	 * did pre-phase-1) miscounts nested objects. Harmless only as long as
	 * NIP-01 filters contain no nested objects; fix the assumption. */
	int children = t[idx].size;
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

static void out_small(struct nip01_out* out, const char* msg, int len) {
	if (out->failed || len <= 0)
		return;
	if (!out->send(msg, (size_t)len, out->ctx))
		out->failed = 1;
}

static void send_ok(struct nip01_out* out, const char* id, int ok, const char* msg) {
	char buf[NOSTR_REPLY_SMALL];
	int n = snprintf(buf, sizeof(buf), "[\"OK\",\"%s\",%s,\"%s\"]",
	                 id, ok ? "true" : "false", msg);
	out_small(out, buf, n < (int)sizeof(buf) ? n : 0);
}

static void send_notice(struct nip01_out* out, const char* msg) {
	char buf[NOSTR_REPLY_SMALL];
	int n = snprintf(buf, sizeof(buf), "[\"NOTICE\",\"%s\"]", msg);
	out_small(out, buf, n < (int)sizeof(buf) ? n : 0);
}

static void handle_event(struct nip01_out* out, struct NostrStore* store,
                         const char* json, int start, int end) {
	int len = end - start;
	if (len <= 0 || len > NOSTR_STORE_MAX_EVENT) {
		send_notice(out, "error: event too large");
		return;
	}
	char* event_json = (char*)malloc((size_t)len + 1);
	if (event_json == NULL)
		return;
	memcpy(event_json, json + start, (size_t)len);
	event_json[len] = '\0';

	char id[65] = "";
	ipfs_nostr_event_scan(event_json, id, NULL, NULL, NULL);

	int rc = ipfs_nostr_store_put(store, event_json);
	free(event_json);
	if (rc == 1)
		send_ok(out, id, 1, "");
	else if (rc == 2)
		send_ok(out, id, 1, "duplicate: already have this event");
	else
		send_ok(out, id, 0, "invalid: bad event or signature");
}

struct query_reply_ctx {
	struct nip01_out* out;
	const char* sub;
	int sub_len;
};

static int query_reply_cb(const char* event_json, void* vctx) {
	struct query_reply_ctx* q = (struct query_reply_ctx*)vctx;
	size_t evlen = strlen(event_json);
	size_t need = (size_t)q->sub_len + evlen + 16;
	char* buf = (char*)malloc(need);
	if (buf == NULL) {
		q->out->failed = 1;
		return 1;
	}
	char* p = buf;
	memcpy(p, "[\"EVENT\",\"", 10);
	p += 10;
	memcpy(p, q->sub, (size_t)q->sub_len);
	p += q->sub_len;
	memcpy(p, "\",", 2);
	p += 2;
	memcpy(p, event_json, evlen);
	p += evlen;
	*p++ = ']';
	if (!q->out->send(buf, (size_t)(p - buf), q->out->ctx))
		q->out->failed = 1;
	free(buf);
	return q->out->failed;
}

static int json_int(const char* json, const jsmntok_t* tok, long long* out) {
	char num[24];
	int len = tok->end - tok->start;
	if (tok->type != JSMN_PRIMITIVE || len <= 0 || len >= (int)sizeof(num))
		return 0;
	memcpy(num, json + tok->start, (size_t)len);
	num[len] = '\0';
	*out = strtoll(num, NULL, 10);
	return 1;
}

static int json_string(const char* json, const jsmntok_t* tok, char* out, int out_cap) {
	int len = tok->end - tok->start;
	if (tok->type != JSMN_STRING || len >= out_cap)
		return 0;
	memcpy(out, json + tok->start, (size_t)len);
	out[len] = '\0';
	return 1;
}

/* parse one filter object into f (strings copied; msg may be reused after) */
static void parse_filter(const char* json, const jsmntok_t* t, int ntok, int obj,
                         struct nip01_filter* f) {
	memset(f, 0, sizeof(*f));
	if (obj >= ntok || t[obj].type != JSMN_OBJECT)
		return;
	int j = obj + 1;
	for (int pair = 0; pair < t[obj].size && j + 1 < ntok; pair++) {
		int klen = t[j].end - t[j].start;
		const char* k = json + t[j].start;
		int v = j + 1;
		if (klen == 3 && memcmp(k, "ids", 3) == 0 && t[v].type == JSMN_ARRAY) {
			int e = v + 1;
			for (int i = 0; i < t[v].size && e < ntok && f->num_ids < NOSTR_FILTER_MAX_IDS; i++) {
				if (t[e].type == JSMN_STRING &&
				    json_string(json, &t[e], f->ids[f->num_ids], sizeof(f->ids[0])))
					f->num_ids++;
				e += token_subtree(t, ntok, e);
			}
		} else if (klen == 7 && memcmp(k, "authors", 7) == 0 && t[v].type == JSMN_ARRAY) {
			int e = v + 1;
			for (int i = 0; i < t[v].size && e < ntok && f->num_authors < NOSTR_FILTER_MAX_IDS; i++) {
				if (t[e].type == JSMN_STRING &&
				    json_string(json, &t[e], f->authors[f->num_authors], sizeof(f->authors[0])))
					f->num_authors++;
				e += token_subtree(t, ntok, e);
			}
		} else if (klen == 5 && memcmp(k, "kinds", 5) == 0 && t[v].type == JSMN_ARRAY) {
			int e = v + 1;
			for (int i = 0; i < t[v].size && e < ntok && f->num_kinds < NOSTR_FILTER_MAX_KINDS; i++) {
				long long kv;
				if (json_int(json, &t[e], &kv))
					f->kinds[f->num_kinds++] = (int)kv;
				e += token_subtree(t, ntok, e);
			}
		} else if (klen == 5 && memcmp(k, "since", 5) == 0) {
			json_int(json, &t[v], &f->since);
		} else if (klen == 5 && memcmp(k, "until", 5) == 0) {
			json_int(json, &t[v], &f->until);
		} else if (klen == 5 && memcmp(k, "limit", 5) == 0) {
			long long lv;
			if (json_int(json, &t[v], &lv))
				f->limit = (int)lv;
		} else if (klen == 6 && memcmp(k, "search", 6) == 0 && t[v].type == JSMN_STRING) {
			json_string(json, &t[v], f->search, sizeof(f->search));
		}
		/* skip key + value subtree */
		j = v + token_subtree(t, ntok, v);
	}
}

static void handle_req(struct nip01_out* out, struct NostrStore* store,
                       const char* json, const jsmntok_t* t, int ntok,
                       int sub_tok, int first_filter) {
	char sub[NOSTR_SUB_ID_MAX + 1];
	if (!json_string(json, &t[sub_tok], sub, sizeof(sub))) {
		send_notice(out, "error: bad subscription id");
		return;
	}

	for (int fi = first_filter; fi < ntok; fi++) {
		if (t[fi].type != JSMN_OBJECT)
			break;
		struct nip01_filter rf;
		parse_filter(json, t, ntok, fi, &rf);

		const char* id_ptrs[NOSTR_FILTER_MAX_IDS];
		const char* author_ptrs[NOSTR_FILTER_MAX_IDS];
		for (int i = 0; i < rf.num_ids; i++)
			id_ptrs[i] = rf.ids[i];
		for (int i = 0; i < rf.num_authors; i++)
			author_ptrs[i] = rf.authors[i];

		struct NostrFilter nf;
		memset(&nf, 0, sizeof(nf));
		nf.ids = id_ptrs;
		nf.num_ids = rf.num_ids;
		nf.authors = author_ptrs;
		nf.num_authors = rf.num_authors;
		nf.kinds = rf.kinds;
		nf.num_kinds = rf.num_kinds;
		nf.since = rf.since;
		nf.until = rf.until;
		nf.limit = rf.limit;
		nf.search = rf.search[0] ? rf.search : NULL;

		struct query_reply_ctx q = {out, sub, (int)strlen(sub)};
		ipfs_nostr_store_query(store, &nf, query_reply_cb, &q);
		if (out->failed)
			return;

		fi += token_subtree(t, ntok, fi) - 1; /* for-loop ++ lands past it */
	}

	char buf[NOSTR_REPLY_SMALL];
	int n = snprintf(buf, sizeof(buf), "[\"EOSE\",\"%s\"]", sub);
	out_small(out, buf, n < (int)sizeof(buf) ? n : 0);
}

#define NEG_SUB_MAX 8
#define NEG_MSG_CAP (1 << 20) /* 1 MiB reconciliation-message ceiling */

struct neg_sub {
	char id[65];
	struct neg_state st;
};

/* NEG-OPEN / NEG-MSG / NEG-CLOSE: negentropy set reconciliation with
 * strfry-compatible nostr framing. Each open sub snapshots the store
 * (filter-scoped) for the duration of the exchange; the snapshot is what
 * negentropy fingerprints over. */

static void send_neg_err(struct nip01_out* out, const char* sub, const char* reason) {
	char buf[NOSTR_REPLY_SMALL];
	int n = snprintf(buf, sizeof(buf), "[\"NEG-ERR\",\"%s\",\"%s\"]", sub, reason);
	out_small(out, buf, n < (int)sizeof(buf) ? n : 0);
}

static void send_neg_msg(struct nip01_out* out, const char* sub,
                         const unsigned char* msg, size_t len) {
	size_t hex_cap = len * 2 + 1;
	char* hex = (char*)malloc(hex_cap);
	if (hex == NULL) {
		out->failed = 1;
		return;
	}
	if (!hex_encode(msg, len, hex, hex_cap)) {
		free(hex);
		out->failed = 1;
		return;
	}
	size_t need = strlen(sub) + hex_cap + 24;
	char* buf = (char*)malloc(need);
	if (buf == NULL) {
		free(hex);
		out->failed = 1;
		return;
	}
	int n = snprintf(buf, need, "[\"NEG-MSG\",\"%s\",\"%s\"]", sub, hex);
	free(hex);
	if (n > 0)
		out_small(out, buf, n < (int)need ? n : 0);
	free(buf);
}

static struct neg_sub* neg_sub_find(struct nip01_session* sess, const char* id) {
	struct neg_sub* subs = (struct neg_sub*)sess->subs;
	for (int i = 0; i < sess->num_subs; i++)
		if (strcmp(subs[i].id, id) == 0)
			return &subs[i];
	return NULL;
}

static void neg_sub_remove(struct nip01_session* sess, const char* id) {
	struct neg_sub* subs = (struct neg_sub*)sess->subs;
	for (int i = 0; i < sess->num_subs; i++) {
		if (strcmp(subs[i].id, id) == 0) {
			neg_state_free(&subs[i].st);
			if (i + 1 < sess->num_subs)
				memmove(&subs[i], &subs[i + 1],
				        (size_t)(sess->num_subs - i - 1) * sizeof(*subs));
			sess->num_subs--;
			return;
		}
	}
}

/* re-open of a live sub id closes the old one first (strfry rule) */
static struct neg_sub* neg_sub_open(struct nip01_session* sess, const char* id) {
	if (sess->num_subs >= NEG_SUB_MAX)
		return NULL;
	neg_sub_remove(sess, id);
	struct neg_sub* subs = (struct neg_sub*)sess->subs;
	struct neg_sub* grown = (struct neg_sub*)realloc(
	        subs, (size_t)(sess->num_subs + 1) * sizeof(*subs));
	if (grown == NULL)
		return NULL;
	sess->subs = grown;
	struct neg_sub* sub = &grown[sess->num_subs++];
	memset(sub, 0, sizeof(*sub));
	snprintf(sub->id, sizeof(sub->id), "%s", id);
	return sub;
}

static void handle_neg_open(struct nip01_session* sess, struct nip01_out* out,
                            const char* json, const jsmntok_t* t, int ntok) {
	char sub_id[65];
	if (ntok < 5 || !json_string(json, &t[2], sub_id, sizeof(sub_id))) {
		send_notice(out, "error: bad NEG-OPEN");
		return;
	}
	if (t[3].type != JSMN_OBJECT) {
		send_neg_err(out, sub_id, "CLOSED");
		return;
	}
	/* The filter object spans 1 + its key/value tokens ({"kinds":[1]} is
	 * 4 tokens, not 1). Our client appends an id-size integer (32) between
	 * the filter and the hex message; skip it when present so both the
	 * 4-element (filter,hex) and 5-element (filter,32,hex) forms parse. */
	int msg_tok = 3 + token_subtree(t, ntok, 3);
	if (msg_tok < ntok && t[msg_tok].type == JSMN_PRIMITIVE) {
		/* candidate id-size int: confirm it is all digits, then skip it */
		size_t a = (size_t)t[msg_tok].start, b = (size_t)t[msg_tok].end;
		int alldig = b > a;
		for (size_t k = a; k < b; k++)
			if (json[k] < '0' || json[k] > '9') {
				alldig = 0;
				break;
			}
		if (alldig)
			msg_tok++;
	}
	if (msg_tok >= ntok || t[msg_tok].type != JSMN_STRING) {
		send_neg_err(out, sub_id, "CLOSED");
		return;
	}
	size_t hexlen = (size_t)(t[msg_tok].end - t[msg_tok].start);
	const char* hex = json + t[msg_tok].start;
	if (hexlen % 2 != 0 || hexlen / 2 > NEG_MSG_CAP) {
		send_neg_err(out, sub_id, "CLOSED");
		return;
	}
	size_t msglen = hexlen / 2;
	unsigned char* msg = (unsigned char*)malloc(msglen == 0 ? 1 : msglen);
	if (msg == NULL) {
		send_neg_err(out, sub_id, "CLOSED");
		return;
	}
	if (msglen > 0 && !hex_decode(hex, hexlen, msg, msglen)) {
		free(msg);
		send_neg_err(out, sub_id, "CLOSED");
		return;
	}

	/* snapshot through the same filter the client sent */
	struct nip01_filter rf;
	parse_filter(json, t, ntok, 3, &rf);
	const char* id_ptrs[NOSTR_FILTER_MAX_IDS];
	const char* author_ptrs[NOSTR_FILTER_MAX_IDS];
	for (int i = 0; i < rf.num_ids; i++)
		id_ptrs[i] = rf.ids[i];
	for (int i = 0; i < rf.num_authors; i++)
		author_ptrs[i] = rf.authors[i];
	struct NostrFilter nf;
	memset(&nf, 0, sizeof(nf));
	nf.ids = id_ptrs;
	nf.num_ids = rf.num_ids;
	nf.authors = author_ptrs;
	nf.num_authors = rf.num_authors;
	nf.kinds = rf.kinds;
	nf.num_kinds = rf.num_kinds;
	nf.since = rf.since;
	nf.until = rf.until;
	nf.limit = rf.limit;
	nf.search = rf.search[0] ? rf.search : NULL;

	struct nostr_rec* recs = NULL;
	size_t nrecs = 0;
	if (!ipfs_nostr_store_collect(sess->store, &nf, &recs, &nrecs)) {
		free(msg);
		send_neg_err(out, sub_id, "RESULTS_TOO_BIG");
		return;
	}

	struct neg_sub* sub = neg_sub_open(sess, sub_id);
	if (sub == NULL) {
		free(recs);
		free(msg);
		send_neg_err(out, sub_id, "CLOSED");
		return;
	}
	neg_state_init(&sub->st, recs, nrecs);
	sub->st.is_server = 1;

	unsigned char* resp = (unsigned char*)malloc(NEG_MSG_CAP);
	if (resp == NULL) {
		neg_sub_remove(sess, sub_id);
		free(msg);
		send_neg_err(out, sub_id, "CLOSED");
		return;
	}
	size_t rlen = neg_reconcile(&sub->st, msg, msglen, resp, NEG_MSG_CAP,
	                            NULL, NULL, NULL);
	free(msg);
	/* rlen 0 is the empty response (""): a complete answer, possibly an
	 * overflow abort too — both are safe; the client just terminates. */
	send_neg_msg(out, sub_id, resp, rlen);
	free(resp);
}

static void handle_neg_msg(struct nip01_session* sess, struct nip01_out* out,
                           const char* json, const jsmntok_t* t, int ntok) {
	char sub_id[65];
	if (ntok < 4 || !json_string(json, &t[2], sub_id, sizeof(sub_id)) ||
	    t[3].type != JSMN_STRING) {
		send_notice(out, "error: bad NEG-MSG");
		return;
	}
	struct neg_sub* sub = neg_sub_find(sess, sub_id);
	if (sub == NULL) {
		send_neg_err(out, sub_id, "CLOSED");
		return;
	}
	size_t hexlen = (size_t)(t[3].end - t[3].start);
	const char* hex = json + t[3].start;
	if (hexlen % 2 != 0 || hexlen / 2 > NEG_MSG_CAP) {
		neg_sub_remove(sess, sub_id);
		send_neg_err(out, sub_id, "CLOSED");
		return;
	}
	size_t msglen = hexlen / 2;
	unsigned char* msg = (unsigned char*)malloc(msglen == 0 ? 1 : msglen);
	if (msg == NULL) {
		send_neg_err(out, sub_id, "CLOSED");
		return;
	}
	if (msglen > 0 && !hex_decode(hex, hexlen, msg, msglen)) {
		free(msg);
		neg_sub_remove(sess, sub_id);
		send_neg_err(out, sub_id, "CLOSED");
		return;
	}
	unsigned char* resp = (unsigned char*)malloc(NEG_MSG_CAP);
	if (resp == NULL) {
		free(msg);
		send_neg_err(out, sub_id, "CLOSED");
		return;
	}
	size_t rlen = neg_reconcile(&sub->st, msg, msglen, resp, NEG_MSG_CAP,
	                            NULL, NULL, NULL);
	free(msg);
	send_neg_msg(out, sub_id, resp, rlen);
	free(resp);
}

void ipfs_nostr_nip01_session_handle(struct nip01_session* sess, const char* json,
                                     size_t len,
                                     int (*send)(const char* msg, size_t len, void* ctx),
                                     void* ctx) {
	struct nip01_out out = {send, ctx, 0};
	if (sess == NULL || sess->store == NULL || json == NULL || len == 0 ||
	    len > NOSTR_NIP01_MAX_MSG)
		return;

	char* msg = (char*)malloc(len + 1);
	if (msg == NULL)
		return;
	memcpy(msg, json, len);
	msg[len] = '\0';

	jsmn_parser parser;
	jsmn_init(&parser);
	int ntok = jsmn_parse(&parser, msg, len, NULL, 0);
	if (ntok <= 0) {
		free(msg);
		send_notice(&out, "error: malformed JSON");
		return;
	}
	jsmntok_t* t = (jsmntok_t*)malloc((size_t)ntok * sizeof(jsmntok_t));
	if (t == NULL) {
		free(msg);
		return;
	}
	jsmn_init(&parser);
	if (jsmn_parse(&parser, msg, len, t, (size_t)ntok) <= 0 ||
	    t[0].type != JSMN_ARRAY || t[0].size < 1) {
		free(t);
		free(msg);
		send_notice(&out, "error: expected JSON array");
		return;
	}

	char cmd[16];
	if (json_string(msg, &t[1], cmd, sizeof(cmd))) {
		if (strcmp(cmd, "EVENT") == 0 && t[0].size >= 2) {
			if (t[2].type == JSMN_OBJECT)
				handle_event(&out, sess->store, msg, t[2].start, t[2].end);
			else
				send_notice(&out, "error: EVENT needs an event object");
		} else if (strcmp(cmd, "REQ") == 0 && t[0].size >= 3) {
			handle_req(&out, sess->store, msg, t, ntok, 2, 3);
		} else if (strcmp(cmd, "NEG-OPEN") == 0 && t[0].size >= 4) {
			handle_neg_open(sess, &out, msg, t, ntok);
		} else if (strcmp(cmd, "NEG-MSG") == 0 && t[0].size >= 3) {
			handle_neg_msg(sess, &out, msg, t, ntok);
		} else if (strcmp(cmd, "NEG-CLOSE") == 0 && t[0].size >= 2) {
			char sub_id[65];
			if (json_string(msg, &t[2], sub_id, sizeof(sub_id)))
				neg_sub_remove(sess, sub_id);
		} else if (strcmp(cmd, "CLOSE") == 0) {
			/* no live subscriptions in v1, nothing to tear down */
		} else {
			send_notice(&out, "error: unknown command");
		}
	}
	free(t);
	free(msg);
}

void ipfs_nostr_nip01_session_init(struct nip01_session* sess, struct NostrStore* store) {
	if (sess == NULL)
		return;
	sess->store = store;
	sess->subs = NULL;
	sess->num_subs = 0;
}

void ipfs_nostr_nip01_session_free(struct nip01_session* sess) {
	if (sess == NULL)
		return;
	struct neg_sub* subs = (struct neg_sub*)sess->subs;
	for (int i = 0; i < sess->num_subs; i++)
		neg_state_free(&subs[i].st);
	free(sess->subs);
	sess->subs = NULL;
	sess->num_subs = 0;
}

void ipfs_nostr_nip01_handle(struct NostrStore* store, const char* json, size_t len,
                             int (*send)(const char* msg, size_t len, void* ctx), void* ctx) {
	struct nip01_session sess;
	ipfs_nostr_nip01_session_init(&sess, store);
	ipfs_nostr_nip01_session_handle(&sess, json, len, send, ctx);
	ipfs_nostr_nip01_session_free(&sess);
}
