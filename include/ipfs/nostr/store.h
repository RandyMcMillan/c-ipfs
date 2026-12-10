#pragma once

/**
 * Nostr event store (#37/#38/#39 shared foundation).
 *
 * Verified events persisted to <repo>/nostr/events.jsonl with an in-memory
 * index (id, pubkey, kind, created_at) rebuilt at open. Filters follow the
 * NIP-01 subset: ids / authors / kinds / since / until / limit, plus
 * NIP-50 free-text search, newest first. Thread-safe.
 */

#include <stddef.h>

/* single-line events only: the store reads its log with a bounded buffer */
#define NOSTR_STORE_MAX_EVENT 60000

struct NostrStore;

struct NostrFilter {
	const char **ids;      int num_ids;      /* hex event ids */
	const char **authors;  int num_authors;  /* hex pubkeys (prefix match per NIP-01) */
	const int *kinds;      int num_kinds;
	long long since;       /* 0 = unbounded */
	long long until;       /* 0 = unbounded */
	int limit;             /* 0 = unbounded */
	const char* search;    /* NIP-50 free-text; NULL = unset */
};

struct nostr_rec {
	long long ts;
	unsigned char id[32];
};

/**
 * Collect filter-matching events as (created_at, id) records sorted by
 * (ts asc, id asc) — the ordering negentropy requires. *out is malloc'd
 * (NULL when the match set is empty); the caller frees it.
 * @returns 1 ok, 0 failure
 */
int ipfs_nostr_store_collect(struct NostrStore* s, const struct NostrFilter* filter,
                             struct nostr_rec** out, size_t* n_out);

struct NostrStore* ipfs_nostr_store_open(const char* repo_path);
void ipfs_nostr_store_free(struct NostrStore* store);

/**
 * Verify (schnorr + id) and persist an event.
 * @returns 1 stored, 0 invalid, 2 duplicate
 */
int ipfs_nostr_store_put(struct NostrStore* store, const char* event_json);

/**
 * Iterate matching events, newest first. cb returns nonzero to stop.
 * @returns number of events delivered
 */
int ipfs_nostr_store_query(struct NostrStore* store, const struct NostrFilter* filter,
                           int (*cb)(const char* event_json, void* ctx), void* ctx);

size_t ipfs_nostr_store_count(struct NostrStore* store);

/**
 * Whitespace-tolerant field extraction from an event JSON (jsmn-based).
 * id_hex/pubkey_hex must hold 65 bytes. Any out pointer may be NULL.
 * @returns 1 when id+pubkey were found (kind/created best-effort)
 */
int ipfs_nostr_event_scan(const char* event_json, char* id_hex, char* pubkey_hex,
                          int* kind, long long* created);

/**
 * Validate an event (id recompute + schnorr) WITHOUT storing it — for
 * consumers of signed JSON that isn't relay traffic (Blossom BUD-01 auth
 * events, etc). pubkey_hex (65 bytes) receives the verified author.
 * @returns 1 valid, 0 invalid
 */
int ipfs_nostr_event_verify_only(const char* event_json, char* pubkey_hex);
