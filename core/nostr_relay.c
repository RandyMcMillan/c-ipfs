#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

#include "ipfs/core/nostr_relay.h"
#include "ipfs/core/ipfs_node.h"
#include "ipfs/nostr/store.h"
#include "ipfs/nostr/nip01.h"
#include "ipfs/repo/fsrepo/jsmn.h"
#include "libp2p/net/ws.h"
#include "libp2p/utils/logger.h"

#define NOSTR_WS_READ_CHUNK 16384

/* set once at start: the accept loop hands it to every connection */
static struct NostrStore* g_relay_store = NULL;

struct relay_conn {
	struct Libp2pV2Stream* stream;
	struct NostrStore* store;
};

static int ws_send_adapter(const char* msg, size_t len, void* ctx) {
	struct relay_conn* rc = (struct relay_conn*)ctx;
	return rc->stream->write(rc->stream, (const unsigned char*)msg, len) == (ssize_t)len;
}

static void ws_send_notice(struct relay_conn* rc, const char* msg) {
	char buf[160];
	int n = snprintf(buf, sizeof(buf), "[\"NOTICE\",\"%s\"]", msg);
	if (n > 0 && n < (int)sizeof(buf))
		ws_send_adapter(buf, (size_t)n, rc);
}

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

static void* relay_conn_thread(void* arg) {
	struct relay_conn* rc = (struct relay_conn*)arg;
	libp2p_net_ws_listener_stream_set_text(rc->stream, 1);

	char* acc = (char*)malloc(NOSTR_NIP01_MAX_MSG);
	size_t acc_len = 0;
	unsigned char chunk[NOSTR_WS_READ_CHUNK];
	if (acc == NULL)
		goto out;

	for (;;) {
		ssize_t n = rc->stream->read(rc->stream, chunk, sizeof(chunk));
		if (n <= 0)
			break;
		if (acc_len + (size_t)n > NOSTR_NIP01_MAX_MSG) {
			ws_send_notice(rc, "error: message too large");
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
			ws_send_notice(rc, "error: malformed JSON");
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
				ipfs_nostr_nip01_handle(rc->store, acc + t[i].start,
				                        (size_t)(t[i].end - t[i].start),
				                        ws_send_adapter, rc);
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
		pthread_t tid;
		if (pthread_create(&tid, NULL, relay_conn_thread, rc) == 0)
			pthread_detach(tid);
		else {
			free(rc);
			stream->close(stream);
		}
	}
	return NULL;
}

/* NIP-11 relay information document. Served on the relay's HTTP surface for
 * GET requests carrying Accept: application/nostr+json — exactly the probe
 * our own crawler (nostr/crawl.c) sends. Fields we cannot populate yet
 * (operator pubkey/contact) are omitted per the NIP-11 optionality rules. */
static int nip11_info_document(char* buf, int cap, void* ctx) {
	(void)ctx;
	int n = snprintf(buf, (size_t)cap,
	    "{"
	    "\"name\":\"c-ipfs nostr relay\","
	    "\"description\":\"NIP-01 relay embedded in the c-ipfs daemon\","
	    "\"software\":\"https://github.com/RandyMcMillan/c-ipfs\","
	    "\"version\":\"" C_IPFS_VERSION "\","
	    "\"supported_nips\":[1,11,15,20],"
	    "\"limitation\":{\"max_message_length\":%d}"
	    "}",
	    NOSTR_NIP01_MAX_MSG);
	if (n < 0 || n >= cap)
		return 0;
	return n;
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
	libp2p_net_ws_listener_set_http_info_cb(listener, nip11_info_document, node);

	pthread_t tid;
	if (pthread_create(&tid, NULL, relay_accept_loop, listener) != 0) {
		libp2p_net_ws_listener_free(listener);
		return 0;
	}
	pthread_detach(tid);
	libp2p_logger_info("nostr-relay", "NIP-01 relay listening on port %d (NIP-11 info document on HTTP)\n", port);
	return 1;
}
