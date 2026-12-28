#pragma once

/**
 * Nostr event creation and handling.
 * Provides Schnorr signing via secp256k1.
 */

#include <stdint.h>
#include "ipfs/nostr/tag.h"
#include "ipfs/nostr/store.h"

#define NOSTR_PUBKEY_HEX_LEN 64
#define NOSTR_EVENT_ID_LEN 32
#define NOSTR_SIG_LEN 64
#define NOSTR_SECKEY_LEN 32

struct NostrEvent {
	unsigned char id[NOSTR_EVENT_ID_LEN];
	unsigned char pubkey[NOSTR_EVENT_ID_LEN];
	unsigned char sig[NOSTR_SIG_LEN];

	char content[NOSTR_STORE_MAX_EVENT + 1];
	uint64_t created_at;
	int kind;

	struct NostrTags tags;
};

struct NostrKey {
	unsigned char seckey[NOSTR_SECKEY_LEN];
	unsigned char pubkey[NOSTR_EVENT_ID_LEN];
};

/* Context lifecycle */
void* ipfs_nostr_context_new(void);
void ipfs_nostr_context_free(void* ctx);

/* Key management */
int ipfs_nostr_key_generate(void* ctx, struct NostrKey* key);
int ipfs_nostr_key_from_hex(void* ctx, const char* hex, struct NostrKey* key);

/* Event lifecycle */
void ipfs_nostr_event_init(struct NostrEvent* ev);
/* Returns 1 on success; returns 0 (and clears content) if content is NULL or
 * exceeds NOSTR_STORE_MAX_EVENT — never silently truncates. */
int ipfs_nostr_event_set_content(struct NostrEvent* ev, const char* content);
void ipfs_nostr_event_set_kind(struct NostrEvent* ev, int kind);

/* Event building */
int ipfs_nostr_event_commit(struct NostrEvent* ev, unsigned char* buf, size_t buflen);
int ipfs_nostr_event_sign(void* ctx, struct NostrKey* key, struct NostrEvent* ev);
int ipfs_nostr_event_verify(void* ctx, struct NostrEvent* ev);

/* Parse a NIP-01 event JSON into ev (tags included). Returns 1 on success. */
int ipfs_nostr_event_from_json(const char *json, struct NostrEvent *ev);

/* Serialization */
int ipfs_nostr_event_to_json(struct NostrEvent* ev, char* buf, size_t buflen);
/* NIP-59 rumor serialization: id present, sig field omitted. */
int ipfs_nostr_event_to_json_nosig(struct NostrEvent* ev, char* buf, size_t buflen);
int ipfs_nostr_event_to_envelope_json(struct NostrEvent* ev, char* buf, size_t buflen);

/* Pretty printing */
void ipfs_nostr_event_print(struct NostrEvent* ev);

/* IPFS hybrid helpers */
int ipfs_nostr_event_make_ipfs_content(void* ctx, struct NostrKey* key,
                                       const char* cid, const char* description,
                                       struct NostrEvent* ev);
int ipfs_nostr_event_make_ipfs_provider(void* ctx, struct NostrKey* key,
                                        const char* cid, const char* multiaddr,
                                        struct NostrEvent* ev);
int ipfs_nostr_event_make_ipfs_pin_request(void* ctx, struct NostrKey* key,
                                           const char* cid, const char* relay_hint,
                                           struct NostrEvent* ev);
int ipfs_nostr_event_make_ipfs_pin_confirm(void* ctx, struct NostrKey* key,
                                           const char* cid, const char* request_event_id,
                                           struct NostrEvent* ev);
