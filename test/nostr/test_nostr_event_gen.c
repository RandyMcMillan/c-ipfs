/* Prints one freshly signed nostr event as JSON on stdout.
 * Usage:
 *   test_nostr_event_gen                          kind-1 note
 *   test_nostr_event_gen blossom <verb> <sha256|-> [server url method]
 *                                                 kind-24242 BUD-01 auth event
 *                                                 (tags: t=<verb>, x=<sha> ("-"
 *                                                 skips it, e.g. mirror),
 *                                                 optional server/u/method
 *                                                 binding tags, expiration=
 *                                                 now+110 — blossom-rs caps
 *                                                 expiration at created_at+120)
 * Used by test/scripts/test_nostr_relay.sh, test_nostr_stream.sh and
 * test_blossom.sh; a fresh key each run keeps ids unique across runs.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "ipfs/nostr/event.h"
#include "ipfs/nostr/tag.h"

int main(int argc, char** argv) {
	void* ctx = ipfs_nostr_context_new();
	if (ctx == NULL)
		return 1;
	struct NostrKey key;
	/* NOSTR_SK (hex) reuses one identity across calls (e.g. blossom
	 * upload+delete by the same author); default is a fresh key */
	const char* sk = getenv("NOSTR_SK");
	if (sk != NULL && sk[0] != 0) {
		if (!ipfs_nostr_key_from_hex(ctx, sk, &key)) {
			fprintf(stderr, "bad NOSTR_SK\n");
			return 1;
		}
	} else if (!ipfs_nostr_key_generate(ctx, &key)) {
		return 1;
	}

	struct NostrEvent ev;
	unsigned char cbuf[8192];
	ipfs_nostr_event_init(&ev);
	memcpy(ev.pubkey, key.pubkey, 32);

	if (argc > 1 && strcmp(argv[1], "blossom") == 0) {
		if (argc < 4) {
			fprintf(stderr, "usage: %s blossom <verb> <sha256hex|-> [server url method]\n", argv[0]);
			return 2;
		}
		ev.kind = 24242;
		ipfs_nostr_event_set_content(&ev, "c-ipfs blossom auth");
		/* strict binding (blossom-rs verify_blossom_auth_bound parity):
		 * server/u/method tags bind the event to one origin, URL, and
		 * method; "-" skips the x tag (mirror). */
		if (!ipfs_nostr_tags_add(&ev.tags, "t", argv[2])) {
			fprintf(stderr, "tag add failed\n");
			return 1;
		}
		if (strcmp(argv[3], "-") != 0 && !ipfs_nostr_tags_add(&ev.tags, "x", argv[3])) {
			fprintf(stderr, "tag add failed\n");
			return 1;
		}
		if (argc >= 7) {
			if (!ipfs_nostr_tags_add(&ev.tags, "server", argv[4]) ||
			    !ipfs_nostr_tags_add(&ev.tags, "u", argv[5]) ||
			    !ipfs_nostr_tags_add(&ev.tags, "method", argv[6])) {
				fprintf(stderr, "tag add failed\n");
				return 1;
			}
		}
		/* blossom-rs caps expiration at created_at+120s */
		char exp[24];
		snprintf(exp, sizeof(exp), "%lld", (long long)time(NULL) + 110);
		if (!ipfs_nostr_tags_add(&ev.tags, "expiration", exp)) {
			fprintf(stderr, "tag add failed\n");
			return 1;
		}
	} else {
		long long created = argc > 1 ? atoll(argv[1]) : 1700000000LL;
		ev.kind = 1;
		ev.created_at = (uint64_t)created;
		ipfs_nostr_event_set_content(&ev, "c-ipfs relay gate");
	}

	if (!ipfs_nostr_event_commit(&ev, cbuf, sizeof(cbuf)))
		return 1;
	if (!ipfs_nostr_event_sign(ctx, &key, &ev))
		return 1;

	char json[8192];
	if (!ipfs_nostr_event_to_json(&ev, json, sizeof(json)))
		return 1;
	printf("%s\n", json);
	ipfs_nostr_context_free(ctx);
	return 0;
}
