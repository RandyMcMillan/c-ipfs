#ifndef TEST_NOSTR_TEST_NOSTR_PIP_H
#define TEST_NOSTR_TEST_NOSTR_PIP_H

#include <stdio.h>
#include <string.h>

#include "ipfs/crypto/hex.h"
#include "ipfs/nostr/event.h"
#include "ipfs/nostr/kind.h"
#include "ipfs/nostr/pip.h"

/* PIP / NIP-PIP builders (kinds 39076-39082, nostr/pip.c): every builder
 * must produce a committed, signed, verifiable event of the right kind,
 * and the event must round-trip through the generic scanner with the id
 * intact. These events carry Fractal transfer descriptors over nostr
 * (docs/FRACTAL_PROTOCOL.md §transport); a broken builder silently severs
 * the nostr slice-transport path. */

static int pip_check_event(void* ctx, struct NostrEvent* ev, int want_kind,
                           const char* root_id) {
	char json[8192];
	char scan_id[65];
	char want_hex[65];
	int ok = 1;

	if (ev->kind != want_kind) {
		fprintf(stderr, "pip: kind=%d want=%d\n", ev->kind, want_kind);
		ok = 0;
	}
	if (ok && !ipfs_nostr_event_verify(ctx, ev)) {
		fprintf(stderr, "pip: signature verify failed (kind=%d)\n", ev->kind);
		ok = 0;
	}
	if (ok && !ipfs_nostr_event_to_json(ev, json, sizeof(json))) {
		fprintf(stderr, "pip: to_json failed (kind=%d)\n", ev->kind);
		ok = 0;
	}
	if (ok && strstr(json, "\\\"protocol\\\":\\\"nostr-dag-transfer\\\"") == NULL) {
		fprintf(stderr, "pip: protocol marker missing (kind=%d)\n", ev->kind);
		ok = 0;
	}
	if (ok && strstr(json, root_id) == NULL) {
		fprintf(stderr, "pip: root %s missing from json (kind=%d)\n", root_id, ev->kind);
		ok = 0;
	}
	if (ok) {
		memset(scan_id, 0, sizeof(scan_id));
		if (!ipfs_nostr_event_scan(json, scan_id, NULL, NULL, NULL)) {
			fprintf(stderr, "pip: event_scan rejected the json (kind=%d)\n", ev->kind);
			ok = 0;
		}
	}
	if (ok) {
		hex_encode(ev->id, 32, want_hex, sizeof(want_hex));
		want_hex[64] = '\0';
		if (strcmp(scan_id, want_hex) != 0) {
			fprintf(stderr, "pip: id mismatch scan=%s want=%s (kind=%d)\n",
			        scan_id, want_hex, ev->kind);
			ok = 0;
		}
	}
	return ok; /* id survived the wire format */
}

int test_nostr_pip_event_builders(void) {
	void* ctx = ipfs_nostr_context_new();
	if (ctx == NULL)
		return 0;
	struct NostrKey key;
	if (!ipfs_nostr_key_generate(ctx, &key)) {
		ipfs_nostr_context_free(ctx);
		return 0;
	}

	int ok = 1;
	struct NostrEvent ev;
	const char* ROOT = "bafybeigdyrzt5sfp7udm7hu76fhxz7l6trux4v3b3q3b3q3b3q3b3q3b3q";
	const char* SHA = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";

	struct NostrPipManifest m;
	memset(&m, 0, sizeof(m));
	snprintf(m.root, sizeof(m.root), "%s", ROOT);
	snprintf(m.sha256, sizeof(m.sha256), "%s", SHA);
	m.size = 262144;
	m.packets = 4;
	m.depth = 2;
	m.mtu = 65536;
	snprintf(m.encoding, sizeof(m.encoding), "%s", "tar.gz");
	snprintf(m.path, sizeof(m.path), "%s", "repo.car");

	ipfs_nostr_event_init(&ev);
	ok = ipfs_nostr_pip_manifest_create(ctx, &key, &m, &ev) &&
	     pip_check_event(ctx, &ev, NOSTR_KIND_PIP_MANIFEST, ROOT);

	if (ok) {
		ipfs_nostr_event_init(&ev);
		ok = ipfs_nostr_pip_attest_create(ctx, &key, ROOT, SHA,
		                                  "manifest-event-id", &ev) &&
		     pip_check_event(ctx, &ev, NOSTR_KIND_PIP_ATTEST, ROOT);
	}

	if (ok) {
		const char* attest_ids[2] = {"attest-id-1", "attest-id-2"};
		ipfs_nostr_event_init(&ev);
		ok = ipfs_nostr_pip_seal_create(ctx, &key, ROOT, SHA,
		                                attest_ids, 2, &ev) &&
		     pip_check_event(ctx, &ev, NOSTR_KIND_PIP_SEAL, ROOT);
	}

	if (ok) {
		int received[2] = {0, 2};
		int missing[1] = {1};
		ipfs_nostr_event_init(&ev);
		ok = ipfs_nostr_pip_ack_create(ctx, &key, ROOT, "manifest-event-id",
		                               received, 2, missing, 1, 0, &ev) &&
		     pip_check_event(ctx, &ev, NOSTR_KIND_PIP_ACK, ROOT);
	}

	if (ok) {
		int none_r[1] = {0};
		ipfs_nostr_event_init(&ev);
		ok = ipfs_nostr_pip_ack_create(ctx, &key, ROOT, "manifest-event-id",
		                               NULL, 0, none_r, 1, 1, &ev) &&
		     pip_check_event(ctx, &ev, NOSTR_KIND_PIP_ACK, ROOT);
	}

	if (ok) {
		ipfs_nostr_event_init(&ev);
		ok = ipfs_nostr_pip_request_create(ctx, &key, ROOT, "req-42", &ev) &&
		     pip_check_event(ctx, &ev, NOSTR_KIND_PIP_REQUEST, ROOT);
	}

	ipfs_nostr_context_free(ctx);
	return ok;
}

#endif /* TEST_NOSTR_TEST_NOSTR_PIP_H */
