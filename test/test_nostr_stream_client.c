/* /nostr/1.0.0 stream-protocol gate client (#37a).
 *
 * Dials a c-ipfs daemon over the v2 stack (tcp→noise→yamux→multistream
 * /nostr/1.0.0) and exercises the NIP-01 flow: EVENT → OK, duplicate →
 * OK(duplicate:), REQ → EVENT + EOSE. Driven by
 * test/scripts/test_nostr_stream.sh against a live daemon.
 *
 * usage: test_nostr_stream_client <repo_path> <daemon_multiaddr> <event_json>
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>

#include "ipfs/repo/fsrepo/fs_repo.h"
#include "ipfs/transport/swarm_dialer_v2_bridge.h"

#define NOSTR_PROTO "/nostr/1.0.0"

static struct FSRepo* open_repo(const char* repo_path) {
	struct FSRepo* fs_repo = NULL;
	if (!ipfs_repo_fsrepo_new(repo_path, NULL, &fs_repo))
		return NULL;
	if (!ipfs_repo_fsrepo_open(fs_repo)) {
		ipfs_repo_fsrepo_free(fs_repo);
		return NULL;
	}
	return fs_repo;
}

/* the bridge is a raw byte stream: msgio varint framing is ours to add */
static int write_frame(ipfs_v2_stream_bridge_t* bridge, const char* msg) {
	size_t len = strlen(msg);
	uint8_t hdr[10];
	size_t h = 0;
	uint64_t v = len;
	while (v >= 0x80) { hdr[h++] = (uint8_t)(v | 0x80); v >>= 7; }
	hdr[h++] = (uint8_t)v;
	return ipfs_v2_stream_write(bridge, hdr, h) == (ssize_t)h &&
	       ipfs_v2_stream_write(bridge, msg, len) == (ssize_t)len;
}

static ssize_t read_frame(ipfs_v2_stream_bridge_t* bridge, uint8_t* buf, size_t cap) {
	uint64_t v = 0;
	int shift = 0;
	for (;;) {
		uint8_t b;
		if (ipfs_v2_stream_read(bridge, &b, 1) != 1)
			return -1;
		v |= (uint64_t)(b & 0x7F) << shift;
		if (!(b & 0x80))
			break;
		shift += 7;
		if (shift > 56)
			return -1;
	}
	if (v == 0 || v >= cap)
		return -1;
	size_t got = 0;
	while (got < v) {
		ssize_t n = ipfs_v2_stream_read(bridge, buf + got, v - got);
		if (n <= 0)
			return -1;
		got += (size_t)n;
	}
	buf[got] = '\0';
	return (ssize_t)got;
}

static ssize_t rpc(ipfs_v2_stream_bridge_t* bridge, const char* msg, uint8_t* reply, size_t cap) {
	if (!write_frame(bridge, msg))
		return -1;
	return read_frame(bridge, reply, cap);
}

int main(int argc, char** argv) {
	signal(SIGPIPE, SIG_IGN);
	if (argc < 4) {
		fprintf(stderr, "usage: %s <repo> <daemon_multiaddr> <event_json>\n", argv[0]);
		return 2;
	}
	const char* repo_path = argv[1];
	const char* target = argv[2];
	const char* event_json = argv[3];

	struct FSRepo* fs_repo = open_repo(repo_path);
	if (fs_repo == NULL) {
		fprintf(stderr, "FAIL: repo open %s\n", repo_path);
		return 1;
	}

	ipfs_v2_stream_bridge_t* bridge = NULL;
	if (ipfs_swarm_connect_v2_bridge(target, NOSTR_PROTO,
	                                 &fs_repo->config->identity->private_key, &bridge) != 0 || !bridge) {
		fprintf(stderr, "FAIL: dial %s %s\n", target, NOSTR_PROTO);
		ipfs_repo_fsrepo_free(fs_repo);
		return 1;
	}
	/* the bridge serves the peer's buffered Identify response before stream
	 * data — drop it so read_frame sees our varint framing */
	ipfs_v2_stream_drain_identify(bridge);

	uint8_t reply[70000];
	char msg[66000];
	int fails = 0;

	/* 1. EVENT -> OK true */
	snprintf(msg, sizeof(msg), "[\"EVENT\",%s]", event_json);
	if (rpc(bridge, msg, reply, sizeof(reply)) <= 0 || !strstr((char*)reply, "\"OK\"") ||
	    !strstr((char*)reply, "true")) {
		fprintf(stderr, "FAIL: EVENT reply: %s\n", reply);
		fails++;
	} else {
		printf("PASS: /nostr/1.0.0 EVENT accepted (OK true)\n");
	}

	/* 2. duplicate -> OK true "duplicate:" */
	snprintf(msg, sizeof(msg), "[\"EVENT\",%s]", event_json);
	if (rpc(bridge, msg, reply, sizeof(reply)) <= 0 || !strstr((char*)reply, "duplicate")) {
		fprintf(stderr, "FAIL: duplicate reply: %s\n", reply);
		fails++;
	} else {
		printf("PASS: /nostr/1.0.0 duplicate flagged\n");
	}

	/* 3. REQ {} -> our EVENT then EOSE */
	snprintf(msg, sizeof(msg), "[\"REQ\",\"s1\",{}]");
	if (rpc(bridge, msg, reply, sizeof(reply)) <= 0 || !strstr((char*)reply, "\"EVENT\"")) {
		fprintf(stderr, "FAIL: REQ first reply: %s\n", reply);
		fails++;
	} else {
		int eose = strstr((char*)reply, "\"EOSE\"") != NULL;
		for (int i = 0; i < 8 && !eose; i++) {
			ssize_t n = read_frame(bridge, reply, sizeof(reply));
			if (n <= 0)
				break;
			if (strstr((char*)reply, "\"EOSE\""))
				eose = 1;
		}
		if (!eose) {
			fprintf(stderr, "FAIL: REQ no EOSE\n");
			fails++;
		} else {
			printf("PASS: /nostr/1.0.0 REQ -> EVENT + EOSE\n");
		}
	}

	ipfs_v2_stream_free(bridge);
	ipfs_repo_fsrepo_free(fs_repo);
	if (fails == 0)
		printf("ALL NOSTR STREAM CHECKS PASS\n");
	return fails ? 1 : 0;
}
