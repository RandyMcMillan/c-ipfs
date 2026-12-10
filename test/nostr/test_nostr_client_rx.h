#pragma once

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ipfs/nostr/nostr_client.h"

struct rx_test_msg {
	char* data;
	size_t len;
};

struct rx_test_acc {
	struct rx_test_msg msgs[8];
	int count;
	int stop_after;
};

static int rx_test_on_msg(const char* msg, size_t len, void* vctx)
{
	struct rx_test_acc* a = vctx;
	if (a->count < 8) {
		a->msgs[a->count].data = strndup(msg, len);
		a->msgs[a->count].len = len;
	}
	a->count++;
	return a->stop_after > 0 && a->count >= a->stop_after;
}

static void rx_test_acc_free(struct rx_test_acc* a)
{
	for (int i = 0; i < a->count && i < 8; i++)
		free(a->msgs[i].data);
	memset(a, 0, sizeof(*a));
}

static int rx_test_check(const struct rx_test_acc* a, const char* expect0)
{
	if (a->count != 3) {
		fprintf(stderr, "rx framer: got %d messages, expected 3\n", a->count);
		return 0;
	}
	for (int i = 0; i < 3; i++) {
		if (a->msgs[i].data == NULL) {
			fprintf(stderr, "rx framer: msg %d missing\n", i);
			return 0;
		}
	}
	if (strcmp(a->msgs[0].data, expect0) != 0) {
		fprintf(stderr, "rx framer: msg 0 mismatch (len %zu vs %zu)\n",
		        a->msgs[0].len, strlen(expect0));
		return 0;
	}
	if (strcmp(a->msgs[1].data, "[\"EVENT\",\"cipfs-req\",{\"id\":\"bbb\",\"kind\":1}]") != 0 ||
	    strcmp(a->msgs[2].data, "[\"EOSE\",\"cipfs-req\"]") != 0) {
		fprintf(stderr, "rx framer: trailing messages mangled: '%s' / '%s'\n",
		        a->msgs[1].data, a->msgs[2].data);
		return 0;
	}
	return 1;
}

int test_nostr_client_rx_framing(void)
{
	char pad[1601];
	memset(pad, 'x', sizeof(pad) - 1);
	pad[sizeof(pad) - 1] = '\0';

	size_t ev0_cap = strlen(pad) + 256;
	char* ev0 = malloc(ev0_cap);
	if (ev0 == NULL)
		return 0;
	snprintf(ev0, ev0_cap,
	         "{\"id\":\"aaa\",\"kind\":10002,\"tags\":[[\"r\",\"wss://nos.lol\"]],"
	         "\"content\":\"[brace] \\\"quote\\\" \\\\ %s\"}", pad);
	size_t env0_cap = strlen(ev0) + 64;
	char* env0 = malloc(env0_cap);
	if (env0 == NULL) {
		free(ev0);
		return 0;
	}
	snprintf(env0, env0_cap, "[\"EVENT\",\"cipfs-req\",%s]", ev0);
	free(ev0);

	const char* env1 = "[\"EVENT\",\"cipfs-req\",{\"id\":\"bbb\",\"kind\":1}]";
	const char* env2 = "[\"EOSE\",\"cipfs-req\"]";
	size_t stream_cap = strlen(env0) + strlen(env1) + strlen(env2) + 8;
	char* stream = malloc(stream_cap);
	if (stream == NULL) {
		free(env0);
		return 0;
	}
	size_t slen = (size_t)snprintf(stream, stream_cap, " %s\n%s %s",
	                               env0, env1, env2);

	/* 1-byte TCP chunks (worst-case segmentation) */
	{
		struct rx_test_acc acc = {0};
		struct ipfs_nostr_rx* rx = ipfs_nostr_rx_new(rx_test_on_msg, &acc);
		int ok = rx != NULL;
		for (size_t i = 0; ok && i < slen; i++)
			ok = ipfs_nostr_rx_feed(rx, stream + i, 1) >= 0;
		ok = ok && rx_test_check(&acc, env0);
		ipfs_nostr_rx_free(rx);
		rx_test_acc_free(&acc);
		if (!ok) {
			free(stream);
			free(env0);
			return 0;
		}
	}

	/* every two-chunk split point */
	for (size_t split = 0; split <= slen; split++) {
		struct rx_test_acc acc = {0};
		struct ipfs_nostr_rx* rx = ipfs_nostr_rx_new(rx_test_on_msg, &acc);
		int ok = rx != NULL;
		if (ok && split > 0)
			ok = ipfs_nostr_rx_feed(rx, stream, split) >= 0;
		if (ok && split < slen)
			ok = ipfs_nostr_rx_feed(rx, stream + split, slen - split) >= 0;
		ok = ok && rx_test_check(&acc, env0);
		ipfs_nostr_rx_free(rx);
		rx_test_acc_free(&acc);
		if (!ok) {
			fprintf(stderr, "rx framer failed at split=%zu\n", split);
			free(stream);
			free(env0);
			return 0;
		}
	}

	/* early stop preserves the unconsumed tail for the next feed */
	{
		struct rx_test_acc acc = {.stop_after = 1};
		struct ipfs_nostr_rx* rx = ipfs_nostr_rx_new(rx_test_on_msg, &acc);
		int ok = rx != NULL &&
		         ipfs_nostr_rx_feed(rx, stream, slen) == 1 &&
		         acc.count == 1 &&
		         strcmp(acc.msgs[0].data, env0) == 0;
		acc.stop_after = 0;
		if (ok)
			ok = ipfs_nostr_rx_feed(rx, "\n", 1) == 2 && acc.count == 3;
		ipfs_nostr_rx_free(rx);
		rx_test_acc_free(&acc);
		if (!ok) {
			fprintf(stderr, "rx framer early-stop tail retention failed\n");
			free(stream);
			free(env0);
			return 0;
		}
	}

	free(stream);
	free(env0);
	return 1;
}
