#pragma once

#include <stddef.h>

#include "ipfs/nostr/event.h"

/**
 * NIP-59 gift wrap (nostril-compatible layering):
 *   rumor  = the inner event (sender pubkey + id, UNSIGNED, no sig field)
 *   seal   = kind 13, content = nip44(sender -> receiver, rumor json),
 *            sender pubkey, rumor's created_at, SIGNED by sender
 *   wrap   = kind 1059, content = nip44(ephemeral -> receiver, seal json),
 *            ephemeral pubkey, rumor's created_at, p-tag receiver,
 *            SIGNED by the ephemeral key
 *
 * `rumor` arrives with kind/content/tags/created_at set; pubkey and id
 * are filled in. `out_json` receives the signed giftwrap event JSON.
 * `wrap_sec_out` (optional, 32 bytes) receives the ephemeral secret —
 * nostril prints it as giftwrap_sec for the sender's records.
 * Returns 1 on success.
 */
int ipfs_nostr_giftwrap(void *ctx, struct NostrKey *sender,
                        const unsigned char receiver_pubkey[32],
                        struct NostrEvent *rumor,
                        char *out_json, size_t out_cap,
                        unsigned char wrap_sec_out[32]);

/* NIP-59 unwrap (receive): wrap(1059) -> seal(13) -> rumor. `out` receives
 * the rumor event JSON. Returns 1 on success. */
int ipfs_nostr_giftwrap_unwrap(void *ctx, const unsigned char receiver_seckey[32],
                               const char *wrap_json, char *out, size_t out_cap);
