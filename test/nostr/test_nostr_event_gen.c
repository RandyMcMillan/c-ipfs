/* Prints one freshly signed kind-1 nostr event as JSON on stdout.
 * Used by test/scripts/test_nostr_relay.sh to feed the NIP-01 relay gate;
 * a fresh key each run keeps event ids unique across runs.
 * Usage: test_nostr_event_gen [created_at]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ipfs/nostr/event.h"

int main(int argc, char** argv) {
	long long created = argc > 1 ? atoll(argv[1]) : 1700000000LL;
	void* ctx = ipfs_nostr_context_new();
	if (ctx == NULL)
		return 1;
	struct NostrKey key;
	if (!ipfs_nostr_key_generate(ctx, &key))
		return 1;

	struct NostrEvent ev;
	unsigned char cbuf[8192];
	ipfs_nostr_event_init(&ev);
	ev.kind = 1;
	ev.created_at = (uint64_t)created;
	ipfs_nostr_event_set_content(&ev, "c-ipfs relay gate");
	memcpy(ev.pubkey, key.pubkey, 32);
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
