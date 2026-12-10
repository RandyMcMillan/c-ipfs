#pragma once

#include <stddef.h>

struct NostrStore;

/* hard cap for one NIP-01 message (a few max-size events) */
#define NOSTR_NIP01_MAX_MSG 262144

/**
 * Shared NIP-01 protocol engine (#37/#38): process one complete client
 * message (["EVENT",...] / ["REQ",...] / ["CLOSE",...]) against the store.
 * Replies (["OK",...], ["EVENT",...], ["EOSE",...], ["NOTICE",...]) are
 * handed to send(msg, len, ctx) synchronously; a nonzero return from send
 * aborts further replies for this message. Transports (websocket relay,
 * /nostr/1.0.0 libp2p stream) only frame and forward.
 */
void ipfs_nostr_nip01_handle(struct NostrStore* store, const char* json, size_t len,
                             int (*send)(const char* msg, size_t len, void* ctx), void* ctx);

/* Stateful per-connection session: carries the negentropy sub table so
 * NEG-OPEN/NEG-MSG/NEG-CLOSE sequences can span messages. The websocket
 * relay creates one per connection; the stateless handle above answers
 * NEG-OPEN with NEG-ERR (no place to keep state). */
struct nip01_session {
	struct NostrStore* store;
	void* subs;   /* opaque: neg_sub table owned by nip01.c */
	int num_subs;
};

void ipfs_nostr_nip01_session_init(struct nip01_session* sess, struct NostrStore* store);
void ipfs_nostr_nip01_session_free(struct nip01_session* sess);
void ipfs_nostr_nip01_session_handle(struct nip01_session* sess, const char* json,
                                     size_t len,
                                     int (*send)(const char* msg, size_t len, void* ctx),
                                     void* ctx);
