#pragma once

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "ipfs/nostr/event.h"
#include "ipfs/nostr/store.h"

/* build a signed, serializable event with explicit kind/created_at */
static int make_store_event(void* ctx, struct NostrKey* key, int kind,
                            const char* content, uint64_t created_at,
                            char* json, size_t json_len) {
	struct NostrEvent ev;
	unsigned char commit_buf[8192];
	ipfs_nostr_event_init(&ev);
	ev.kind = kind;
	ev.created_at = created_at;
	ipfs_nostr_event_set_content(&ev, content);
	memcpy(ev.pubkey, key->pubkey, 32);
	if (!ipfs_nostr_event_commit(&ev, commit_buf, sizeof(commit_buf)))
		return 0;
	if (!ipfs_nostr_event_sign(ctx, key, &ev))
		return 0;
	return ipfs_nostr_event_to_json(&ev, json, json_len);
}

struct collect_ctx {
	char lines[8][8192];
	int count;
};

static int collect_cb(const char* event_json, void* vctx) {
	struct collect_ctx* c = (struct collect_ctx*)vctx;
	if (c->count < 8) {
		strncpy(c->lines[c->count], event_json, sizeof(c->lines[0]) - 1);
		c->lines[c->count][sizeof(c->lines[0]) - 1] = '\0';
	}
	c->count++;
	return 0;
}

static long long json_created_at(const char* json) {
	const char* p = strstr(json, "\"created_at\":");
	return p == NULL ? -1 : strtoll(p + 13, NULL, 10);
}

int test_nostr_store(void) {
	char dir[] = "/tmp/nostr_store_XXXXXX";
	if (mkdtemp(dir) == NULL) {
		fprintf(stderr, "FAIL: mkdtemp\n");
		return 0;
	}

	void* ctx = ipfs_nostr_context_new();
	if (ctx == NULL) {
		fprintf(stderr, "FAIL: context creation\n");
		return 0;
	}
	struct NostrKey key;
	if (!ipfs_nostr_key_generate(ctx, &key)) {
		fprintf(stderr, "FAIL: keygen\n");
		ipfs_nostr_context_free(ctx);
		return 0;
	}

	char json_a[8192], json_b[8192];
	if (!make_store_event(ctx, &key, 1, "first note", 1000, json_a, sizeof(json_a)) ||
	    !make_store_event(ctx, &key, 1064, "second event", 2000, json_b, sizeof(json_b))) {
		fprintf(stderr, "FAIL: event creation\n");
		ipfs_nostr_context_free(ctx);
		return 0;
	}
	ipfs_nostr_context_free(ctx);

	struct NostrStore* store = ipfs_nostr_store_open(dir);
	if (store == NULL) {
		fprintf(stderr, "FAIL: store open\n");
		return 0;
	}

	/* put: valid=1, dup=2, garbage=0, tampered=0 */
	if (ipfs_nostr_store_put(store, json_a) != 1) {
		fprintf(stderr, "FAIL: put valid event\n");
		return 0;
	}
	if (ipfs_nostr_store_put(store, json_b) != 1) {
		fprintf(stderr, "FAIL: put second event\n");
		return 0;
	}
	if (ipfs_nostr_store_put(store, json_a) != 2) {
		fprintf(stderr, "FAIL: duplicate not detected\n");
		return 0;
	}
	if (ipfs_nostr_store_put(store, "{\"id\":\"bogus\"}") != 0) {
		fprintf(stderr, "FAIL: garbage accepted\n");
		return 0;
	}
	{
		char tampered[8192];
		strcpy(tampered, json_b);
		/* flip one hex char inside the signature (last field before }) */
		char* sigp = strstr(tampered, "\"sig\":\"");
		if (sigp == NULL) {
			fprintf(stderr, "FAIL: no sig in json\n");
			return 0;
		}
		sigp += 7;
		sigp[10] = (sigp[10] == 'a') ? 'b' : 'a';
		if (ipfs_nostr_store_put(store, tampered) != 0) {
			fprintf(stderr, "FAIL: tampered signature accepted\n");
			return 0;
		}
	}
	if (ipfs_nostr_store_count(store) != 2) {
		fprintf(stderr, "FAIL: count != 2\n");
		return 0;
	}

	/* query all: newest first */
	struct collect_ctx got;
	memset(&got, 0, sizeof(got));
	struct NostrFilter all;
	memset(&all, 0, sizeof(all));
	if (ipfs_nostr_store_query(store, &all, collect_cb, &got) != 2 || got.count != 2) {
		fprintf(stderr, "FAIL: query all count\n");
		return 0;
	}
	if (json_created_at(got.lines[0]) != 2000 || json_created_at(got.lines[1]) != 1000) {
		fprintf(stderr, "FAIL: not newest-first\n");
		return 0;
	}

	/* query by kind */
	struct collect_ctx by_kind;
	memset(&by_kind, 0, sizeof(by_kind));
	int kinds[1] = {1064};
	struct NostrFilter fk;
	memset(&fk, 0, sizeof(fk));
	fk.kinds = kinds;
	fk.num_kinds = 1;
	if (ipfs_nostr_store_query(store, &fk, collect_cb, &by_kind) != 1 ||
	    strstr(by_kind.lines[0], "\"kind\":1064") == NULL) {
		fprintf(stderr, "FAIL: kind filter\n");
		return 0;
	}

	/* query by author prefix (first 16 hex chars) */
	{
		char full_pub[65];
		const char* pp = strstr(json_a, "\"pubkey\":\"");
		if (pp == NULL) {
			fprintf(stderr, "FAIL: no pubkey in json\n");
			return 0;
		}
		memcpy(full_pub, pp + 10, 64);
		full_pub[64] = '\0';
		char prefix[17];
		memcpy(prefix, full_pub, 16);
		prefix[16] = '\0';
		const char* authors[1] = {prefix};
		struct NostrFilter fa;
		memset(&fa, 0, sizeof(fa));
		fa.authors = authors;
		fa.num_authors = 1;
		struct collect_ctx by_author;
		memset(&by_author, 0, sizeof(by_author));
		if (ipfs_nostr_store_query(store, &fa, collect_cb, &by_author) != 2) {
			fprintf(stderr, "FAIL: author prefix filter\n");
			return 0;
		}
	}

	/* query since: excludes the older event */
	struct collect_ctx by_since;
	memset(&by_since, 0, sizeof(by_since));
	struct NostrFilter fs;
	memset(&fs, 0, sizeof(fs));
	fs.since = 1500;
	if (ipfs_nostr_store_query(store, &fs, collect_cb, &by_since) != 1 ||
	    json_created_at(by_since.lines[0]) != 2000) {
		fprintf(stderr, "FAIL: since filter\n");
		return 0;
	}

	/* limit=1 delivers only the newest */
	struct collect_ctx limited;
	memset(&limited, 0, sizeof(limited));
	struct NostrFilter fl;
	memset(&fl, 0, sizeof(fl));
	fl.limit = 1;
	if (ipfs_nostr_store_query(store, &fl, collect_cb, &limited) != 1 ||
	    json_created_at(limited.lines[0]) != 2000) {
		fprintf(stderr, "FAIL: limit\n");
		return 0;
	}

	/* reopen: index rebuilt from the jsonl log */
	ipfs_nostr_store_free(store);
	store = ipfs_nostr_store_open(dir);
	if (store == NULL || ipfs_nostr_store_count(store) != 2) {
		fprintf(stderr, "FAIL: reopen rebuild\n");
		return 0;
	}
	struct collect_ctx again;
	memset(&again, 0, sizeof(again));
	if (ipfs_nostr_store_query(store, &all, collect_cb, &again) != 2 ||
	    json_created_at(again.lines[0]) != 2000) {
		fprintf(stderr, "FAIL: query after reopen\n");
		return 0;
	}
	/* stored event comes back byte-identical */
	if (strcmp(again.lines[0], json_b) != 0 || strcmp(again.lines[1], json_a) != 0) {
		fprintf(stderr, "FAIL: round-trip content mismatch\n");
		return 0;
	}
	ipfs_nostr_store_free(store);

	char cmd[600];
	snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
	if (system(cmd) != 0) { /* best-effort cleanup */
	}
	return 1;
}

/* Content > 8 KiB (e.g. a 32 KiB base64 Fractal slice) must round-trip
 * intact through set_content -> commit -> sign -> JSON -> store -> verify,
 * and > NOSTR_STORE_MAX_EVENT must be rejected rather than truncated. */
int test_nostr_event_large_content_roundtrip(void) {
	void* ctx = ipfs_nostr_context_new();
	struct NostrKey key;
	struct NostrEvent* ev = NULL;
	struct NostrStore* store = NULL;
	char* big = NULL;
	char* over = NULL;
	char* json = NULL;
	char dir[] = "/tmp/cipfs-nostr-big-XXXXXX";
	int ok = 0;

	if (ctx == NULL || !ipfs_nostr_key_generate(ctx, &key))
		goto exit;
	if (mkdtemp(dir) == NULL)
		goto exit;
	ev = (struct NostrEvent*)calloc(1, sizeof(*ev));
	big = (char*)malloc(45001);
	over = (char*)malloc(NOSTR_STORE_MAX_EVENT + 2);
	json = (char*)malloc(131072);
	if (ev == NULL || big == NULL || over == NULL || json == NULL)
		goto exit;
	for (size_t i = 0; i < 45000; i++)
		big[i] = "QUJDREVGR0hJSktMTU5PUFFSU1RVVldYWVo="[i % 28];
	big[45000] = '\0';
	memset(over, 'x', NOSTR_STORE_MAX_EVENT + 1);
	over[NOSTR_STORE_MAX_EVENT + 1] = '\0';

	ipfs_nostr_event_init(ev);
	ev->kind = 39079;
	if (!ipfs_nostr_event_set_content(ev, big) || strlen(ev->content) != 45000) {
		fprintf(stderr, "45KB set_content failed\n");
		goto exit;
	}
	if (ipfs_nostr_event_set_content(ev, over) || ev->content[0] != '\0') {
		fprintf(stderr, "oversize content was not rejected cleanly\n");
		goto exit;
	}
	if (!ipfs_nostr_event_set_content(ev, big))
		goto exit;
	memcpy(ev->pubkey, key.pubkey, 32);
	unsigned char* cbuf = (unsigned char*)malloc(NOSTR_STORE_MAX_EVENT + 1);
	if (cbuf == NULL)
		goto exit;
	int committed = ipfs_nostr_event_commit(ev, cbuf, NOSTR_STORE_MAX_EVENT + 1);
	free(cbuf);
	if (!committed || !ipfs_nostr_event_sign(ctx, &key, ev) ||
	    !ipfs_nostr_event_verify(ctx, ev) ||
	    !ipfs_nostr_event_to_json(ev, json, 131072)) {
		fprintf(stderr, "45KB commit/sign/verify/json failed\n");
		goto exit;
	}

	store = ipfs_nostr_store_open(dir);
	if (store == NULL || ipfs_nostr_store_put(store, json) != 1) {
		fprintf(stderr, "45KB store_put failed\n");
		goto exit;
	}
	char path[600];
	snprintf(path, sizeof(path), "%s/nostr/events.jsonl", dir);
	FILE* f = fopen(path, "rb");
	if (f == NULL) {
		fprintf(stderr, "cannot open %s\n", path);
		goto exit;
	}
	fseek(f, 0, SEEK_END);
	long flen = ftell(f);
	fclose(f);
	if (flen != (long)strlen(json) + 1) {
		fprintf(stderr, "stored event truncated: %ld != %zu\n", flen, strlen(json) + 1);
		goto exit;
	}
	ok = 1;
exit:
	if (store != NULL)
		ipfs_nostr_store_free(store);
	char rm[600];
	snprintf(rm, sizeof(rm), "rm -rf %s", dir);
	if (system(rm) != 0) { /* best-effort cleanup */
	}
	free(json);
	free(over);
	free(big);
	free(ev);
	ipfs_nostr_context_free(ctx);
	return ok;
}
