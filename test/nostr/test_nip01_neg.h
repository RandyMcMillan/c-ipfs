#pragma once

#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "ipfs/nostr/nip01.h"
#include "ipfs/nostr/store.h"

static int test_neg_ws_collect(const char* msg, size_t len, void* ctx)
{
	char* buf = (char*)ctx;
	size_t n = strlen(buf);
	if (n + len + 1 < 4096) {
		memcpy(buf + n, msg, len);
		buf[n + len] = '\n';
		buf[n + len + 1] = '\0';
	}
	return 1;
}

int test_nip01_neg_open_filtered(void)
{
	const char* dir = "./tmp/test-nip01-neg";
	char cmd[256];
	snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
	system(cmd);
	mkdir(dir, 0755);
	struct NostrStore* store = ipfs_nostr_store_open(dir);
	if (store == NULL) {
		fprintf(stderr, "FAIL: NEG-OPEN store_open(%s) returned NULL\n", dir);
		return 0;
	}

	/* Non-empty filter: the hex message token follows the whole filter
	 * subtree, not hardcoded t[4] (regression: NEG-ERR CLOSED on kinds). */
	const char* msg = "[\"NEG-OPEN\",\"cipfs\",{\"kinds\":[1]},\"6100000200\"]";
	char out[4096] = {0};
	ipfs_nostr_nip01_handle(store, msg, strlen(msg), test_neg_ws_collect, out);
	int ok = strstr(out, "[\"NEG-MSG\",\"cipfs\",\"") != NULL &&
	         strstr(out, "NEG-ERR") == NULL;

	/* Empty filter still works. */
	char out2[4096] = {0};
	const char* msg2 = "[\"NEG-OPEN\",\"s2\",{},\"6100000200\"]";
	ipfs_nostr_nip01_handle(store, msg2, strlen(msg2), test_neg_ws_collect, out2);
	ok = ok && strstr(out2, "[\"NEG-MSG\",\"s2\",\"") != NULL;

	ipfs_nostr_store_free(store);
	snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
	system(cmd);
	if (!ok)
		fprintf(stderr, "FAIL: NEG-OPEN filtered reply: %s\n", out);
	return ok;
}
