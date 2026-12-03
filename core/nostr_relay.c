#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

#include "ipfs/core/nostr_relay.h"
#include "ipfs/core/ipfs_node.h"
#include "ipfs/nostr/store.h"
#include "ipfs/repo/fsrepo/jsmn.h"
#include "libp2p/net/ws.h"
#include "libp2p/utils/logger.h"

#define NOSTR_WS_MAX_MSG 262144 /* one NIP-01 message (a few max-size events) */
#define NOSTR_SUB_ID_MAX 64
#define NOSTR_FILTER_MAX_IDS 16
#define NOSTR_FILTER_MAX_KINDS 32

/* set once at start: the accept loop hands it to every connection */
static struct NostrStore* g_relay_store = NULL;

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

struct relay_conn {
	struct Libp2pV2Stream* stream;
	struct NostrStore* store;
	char* txbuf; /* NOSTR_WS_MAX_MSG + slack, one per connection */
};

/* one REQ filter parsed out of the message (strings point into msg) */
struct relay_filter {
	char ids[NOSTR_FILTER_MAX_IDS][65];
	int num_ids;
	char authors[NOSTR_FILTER_MAX_IDS][65];
	int num_authors;
	int kinds[NOSTR_FILTER_MAX_KINDS];
	int num_kinds;
	long long since;
	long long until;
	int limit;
};

static int stream_send(struct Libp2pV2Stream* stream, const char* msg, size_t len) {
	ssize_t n = stream->write(stream, (const unsigned char*)msg, len);
	return n == (ssize_t)len;
}

static void send_ok(struct relay_conn* rc, const char* id, int ok, const char* msg) {
	int n = snprintf(rc->txbuf, NOSTR_WS_MAX_MSG, "[\"OK\",\"%s\",%s,\"%s\"]",
	                 id, ok ? "true" : "false", msg);
	if (n > 0)
		stream_send(rc->stream, rc->txbuf, (size_t)n);
}

static void send_notice(struct relay_conn* rc, const char* msg) {
	int n = snprintf(rc->txbuf, NOSTR_WS_MAX_MSG, "[\"NOTICE\",\"%s\"]", msg);
	if (n > 0)
		stream_send(rc->stream, rc->txbuf, (size_t)n);
}

static void handle_event(struct relay_conn* rc, const char* json, int start, int end) {
	char event_json[NOSTR_STORE_MAX_EVENT + 1];
	int len = end - start;
	if (len <= 0 || len > NOSTR_STORE_MAX_EVENT) {
		send_notice(rc, "error: event too large");
		return;
	}
	memcpy(event_json, json + start, (size_t)len);
	event_json[len] = '\0';

	char id[65] = "";
	ipfs_nostr_event_scan(event_json, id, NULL, NULL, NULL);

	int rc_put = ipfs_nostr_store_put(rc->store, event_json);
	if (rc_put == 1)
		send_ok(rc, id, 1, "");
	else if (rc_put == 2)
		send_ok(rc, id, 1, "duplicate: already have this event");
	else
		send_ok(rc, id, 0, "invalid: bad event or signature");
}

struct query_reply_ctx {
	struct relay_conn* rc;
	const char* sub;
	int sub_len;
	int failed;
};

static int query_reply_cb(const char* event_json, void* vctx) {
	struct query_reply_ctx* q = (struct query_reply_ctx*)vctx;
	size_t evlen = strlen(event_json);
	/* ["EVENT","<sub>",<raw event json>] */
	if ((size_t)q->sub_len + evlen + 16 >= NOSTR_WS_MAX_MSG) {
		q->failed = 1;
		return 1;
	}
	char* p = q->rc->txbuf;
	memcpy(p, "[\"EVENT\",\"", 10);
	p += 10;
	memcpy(p, q->sub, (size_t)q->sub_len);
	p += q->sub_len;
	memcpy(p, "\",", 2);
	p += 2;
	memcpy(p, event_json, evlen);
	p += evlen;
	*p++ = ']';
	*p = '\0';
	if (!stream_send(q->rc->stream, q->rc->txbuf, (size_t)(p - q->rc->txbuf))) {
		q->failed = 1;
		return 1;
	}
	return 0;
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
                         struct relay_filter* f) {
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
				e += 1 + (t[e].size > 0 ? token_subtree(t, ntok, e) - 1 : 0);
			}
		} else if (klen == 7 && memcmp(k, "authors", 7) == 0 && t[v].type == JSMN_ARRAY) {
			int e = v + 1;
			for (int i = 0; i < t[v].size && e < ntok && f->num_authors < NOSTR_FILTER_MAX_IDS; i++) {
				if (t[e].type == JSMN_STRING &&
				    json_string(json, &t[e], f->authors[f->num_authors], sizeof(f->authors[0])))
					f->num_authors++;
				e += 1 + (t[e].size > 0 ? token_subtree(t, ntok, e) - 1 : 0);
			}
		} else if (klen == 5 && memcmp(k, "kinds", 5) == 0 && t[v].type == JSMN_ARRAY) {
			int e = v + 1;
			for (int i = 0; i < t[v].size && e < ntok && f->num_kinds < NOSTR_FILTER_MAX_KINDS; i++) {
				long long kv;
				if (json_int(json, &t[e], &kv))
					f->kinds[f->num_kinds++] = (int)kv;
				e += 1 + (t[e].size > 0 ? token_subtree(t, ntok, e) - 1 : 0);
			}
		} else if (klen == 5 && memcmp(k, "since", 5) == 0) {
			json_int(json, &t[v], &f->since);
		} else if (klen == 5 && memcmp(k, "until", 5) == 0) {
			json_int(json, &t[v], &f->until);
		} else if (klen == 5 && memcmp(k, "limit", 5) == 0) {
			long long lv;
			if (json_int(json, &t[v], &lv))
				f->limit = (int)lv;
		}
		/* skip key + value subtree */
		j = v + token_subtree(t, ntok, v);
	}
}

static void handle_req(struct relay_conn* rc, const char* json, const jsmntok_t* t,
                       int ntok, int sub_tok, int first_filter) {
	char sub[NOSTR_SUB_ID_MAX + 1];
	if (!json_string(json, &t[sub_tok], sub, sizeof(sub))) {
		send_notice(rc, "error: bad subscription id");
		return;
	}

	for (int fi = first_filter; fi < ntok; fi++) {
		if (t[fi].type != JSMN_OBJECT)
			break;
		struct relay_filter rf;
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

		struct query_reply_ctx q = { rc, sub, (int)strlen(sub), 0 };
		ipfs_nostr_store_query(rc->store, &nf, query_reply_cb, &q);
		if (q.failed)
			return;

		fi += token_subtree(t, ntok, fi) - 1; /* for-loop ++ lands past it */
	}

	int n = snprintf(rc->txbuf, NOSTR_WS_MAX_MSG, "[\"EOSE\",\"%s\"]", sub);
	if (n > 0)
		stream_send(rc->stream, rc->txbuf, (size_t)n);
}

/* handle one complete NIP-01 message (a JSON array) */
static void handle_message(struct relay_conn* rc, const char* json, int start, int end) {
	char* msg = (char*)malloc((size_t)(end - start) + 1);
	if (msg == NULL)
		return;
	memcpy(msg, json + start, (size_t)(end - start));
	msg[end - start] = '\0';

	jsmn_parser parser;
	jsmn_init(&parser);
	int ntok = jsmn_parse(&parser, msg, (size_t)(end - start), NULL, 0);
	if (ntok <= 0) {
		free(msg);
		send_notice(rc, "error: malformed JSON");
		return;
	}
	jsmntok_t* t = (jsmntok_t*)malloc((size_t)ntok * sizeof(jsmntok_t));
	if (t == NULL) {
		free(msg);
		return;
	}
	jsmn_init(&parser);
	if (jsmn_parse(&parser, msg, (size_t)(end - start), t, (size_t)ntok) <= 0 ||
	    t[0].type != JSMN_ARRAY || t[0].size < 1) {
		free(t);
		free(msg);
		send_notice(rc, "error: expected JSON array");
		return;
	}

	char cmd[16];
	if (json_string(msg, &t[1], cmd, sizeof(cmd))) {
		if (strcmp(cmd, "EVENT") == 0 && t[0].size >= 2) {
			if (t[2].type == JSMN_OBJECT)
				handle_event(rc, msg, t[2].start, t[2].end);
			else
				send_notice(rc, "error: EVENT needs an event object");
		} else if (strcmp(cmd, "REQ") == 0 && t[0].size >= 3) {
			handle_req(rc, msg, t, ntok, 2, 3);
		} else if (strcmp(cmd, "CLOSE") == 0) {
			/* v1: no live subscriptions, nothing to tear down */
		} else {
			send_notice(rc, "error: unknown command");
		}
	}
	free(t);
	free(msg);
}

static void* relay_conn_thread(void* arg) {
	struct relay_conn* rc = (struct relay_conn*)arg;
	libp2p_net_ws_listener_stream_set_text(rc->stream, 1);

	char* acc = (char*)malloc(NOSTR_WS_MAX_MSG);
	size_t acc_len = 0;
	unsigned char chunk[16384];
	if (acc == NULL)
		goto out;

	for (;;) {
		ssize_t n = rc->stream->read(rc->stream, chunk, sizeof(chunk));
		if (n <= 0)
			break;
		if (acc_len + (size_t)n > NOSTR_WS_MAX_MSG) {
			send_notice(rc, "error: message too large");
			break;
		}
		memcpy(acc + acc_len, chunk, (size_t)n);
		acc_len += (size_t)n;

		/* JSON-completeness: jsmn returns PART while the message is split
		 * across frames, >=0 once at least one full value is buffered */
		jsmn_parser parser;
		jsmn_init(&parser);
		int total = jsmn_parse(&parser, acc, acc_len, NULL, 0);
		if (total == JSMN_ERROR_PART || total == JSMN_ERROR_NOMEM)
			continue;
		if (total < 0) {
			send_notice(rc, "error: malformed JSON");
			acc_len = 0;
			continue;
		}
		/* process every complete root value in the buffer (coalesced
		 * frames), then keep any trailing partial value */
		jsmn_init(&parser);
		jsmntok_t* t = (jsmntok_t*)malloc((size_t)total * sizeof(jsmntok_t));
		if (t == NULL)
			break;
		int got = jsmn_parse(&parser, acc, acc_len, t, (size_t)total);
		int consumed = 0;
		int i = 0;
		while (i < got) {
			if (t[i].type == JSMN_ARRAY || t[i].type == JSMN_OBJECT) {
				handle_message(rc, acc, t[i].start, t[i].end);
				consumed = t[i].end;
			}
			i += token_subtree(t, got, i);
		}
		free(t);
		if (consumed > 0) {
			memmove(acc, acc + consumed, acc_len - (size_t)consumed);
			acc_len -= (size_t)consumed;
			while (acc_len > 0 && (acc[0] == ' ' || acc[0] == '\n' || acc[0] == '\r' || acc[0] == '\t')) {
				memmove(acc, acc + 1, --acc_len);
			}
		}
	}
	free(acc);
out:
	rc->stream->close(rc->stream);
	free(rc->txbuf);
	free(rc);
	return NULL;
}

static void* relay_accept_loop(void* arg) {
	struct WsListener* listener = (struct WsListener*)arg;
	for (;;) {
		struct Libp2pV2Stream* stream = libp2p_net_ws_listener_accept(listener);
		if (stream == NULL)
			break;
		struct relay_conn* rc = (struct relay_conn*)calloc(1, sizeof(*rc));
		if (rc == NULL) {
			stream->close(stream);
			continue;
		}
		rc->stream = stream;
		rc->store = g_relay_store;
		rc->txbuf = (char*)malloc(NOSTR_WS_MAX_MSG);
		if (rc->txbuf == NULL) {
			free(rc);
			stream->close(stream);
			continue;
		}
		pthread_t tid;
		if (pthread_create(&tid, NULL, relay_conn_thread, rc) == 0)
			pthread_detach(tid);
		else {
			free(rc->txbuf);
			free(rc);
			stream->close(stream);
		}
	}
	return NULL;
}

struct NostrStore* ipfs_node_nostr_store(struct IpfsNode* node) {
	if (node == NULL)
		return NULL;
	pthread_mutex_lock(&node->nostr_store_lock);
	if (node->nostr_store == NULL && node->repo != NULL)
		node->nostr_store = ipfs_nostr_store_open(node->repo->path);
	struct NostrStore* s = node->nostr_store;
	pthread_mutex_unlock(&node->nostr_store_lock);
	return s;
}

int ipfs_nostr_relay_start(struct IpfsNode* node) {
	if (node == NULL || node->repo == NULL || node->repo->config == NULL)
		return 0;
	if (!node->repo->config->nostr_relay.enabled)
		return 0;

	int port = node->repo->config->nostr_relay.port;
	if (port <= 0)
		port = 7777;

	struct NostrStore* store = ipfs_node_nostr_store(node);
	if (store == NULL) {
		libp2p_logger_error("nostr-relay", "cannot open nostr store\n");
		return 0;
	}

	struct WsListener* listener = libp2p_net_ws_listener_new("0.0.0.0", (uint16_t)port);
	if (listener == NULL) {
		libp2p_logger_error("nostr-relay", "cannot listen on port %d\n", port);
		return 0;
	}
	g_relay_store = store;

	pthread_t tid;
	if (pthread_create(&tid, NULL, relay_accept_loop, listener) != 0) {
		libp2p_net_ws_listener_free(listener);
		return 0;
	}
	pthread_detach(tid);
	libp2p_logger_info("nostr-relay", "NIP-01 relay listening on port %d\n", port);
	return 1;
}
