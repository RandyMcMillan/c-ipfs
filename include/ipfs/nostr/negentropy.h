#pragma once

#include <stddef.h>

#include "ipfs/nostr/store.h"

/**
 * Negentropy set-reconciliation engine (hoytech/negentropy protocol v1).
 * Pure computation over a record snapshot: records in, protocol messages
 * out. The nostr framing (NEG-OPEN/NEG-MSG/NEG-CLOSE) lives in nip01.c
 * (relay side) and nostr_client.c (client side); strfry's docs:
 * https://github.com/hoytech/strfry/blob/next/docs/negentropy.md
 * Wire spec: https://github.com/hoytech/negentropy docs/negentropy-protocol-v1.md
 *
 * Record ordering is the negentropy requirement: (ts asc, id asc). The
 * snapshot comes from ipfs_nostr_store_collect() which returns exactly
 * this order.
 */

#define NEG_PROTO_VERSION 0x61

struct neg_state {
	struct nostr_rec* recs; /* owned; freed by neg_state_free */
	size_t n;
	int is_server;          /* 0 = client/initiator: IdList answers get Skip.
	                           1 = server: IdList answers are echoed with our
	                           own IdList so the client sees both directions */
};

void neg_state_init(struct neg_state* st, struct nostr_rec* recs, size_t n);
void neg_state_free(struct neg_state* st);

/* Fingerprint of recs[lo,hi): SHA-256(little-endian u256 sum of ids
 * concatenated with varint(count)), first 16 bytes. */
void neg_fingerprint_range(const struct neg_state* st, size_t lo, size_t hi,
                           unsigned char out[16]);

/* Client's initial full-universe message (never empty; always ends at the
 * infinity bound). Returns message length, 0 on output overflow. */
size_t neg_build_initial(const struct neg_state* st, unsigned char* out, size_t cap);

/**
 * Process one peer message and build our response. have_cb/need_cb fire
 * per id with 32-byte ids: have = we hold it, the peer does not; need =
 * the peer holds it, we do not. May be NULL.
 *
 * Returns the response length in bytes; 0 means the EMPTY message (all
 * ranges reconciled — the client terminates on this). A 1-byte response
 * of 0x61 is the version-downgrade answer to an unsupported version.
 * Output overflow also yields 0 (sync aborts; no state is corrupted).
 */
size_t neg_reconcile(struct neg_state* st,
                     const unsigned char* msg, size_t msglen,
                     unsigned char* out, size_t cap,
                     void (*have_cb)(const unsigned char id[32], void* ctx),
                     void (*need_cb)(const unsigned char id[32], void* ctx),
                     void* ctx);
