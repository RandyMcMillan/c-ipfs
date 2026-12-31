#ifndef IPFS_NOSTR_NOSTR_CLIENT_H
#define IPFS_NOSTR_NOSTR_CLIENT_H

#ifdef __cplusplus
extern "C" {
#endif

/* Stub nostr client for hybrid routing compatibility */
char* ipfs_nostr_sign_event(void* event_json, const char* secp256k1_privkey);
int ipfs_nostr_relay_publish(const char* relay_url, const char* signed_event_json);
char* ipfs_nostr_relay_query_single(const char* relay_url, const char* filter_json);

/* Streaming REQ: invokes cb for every EVENT until EOSE (or the deadline),
 * then CLOSEs. Returns the number of events delivered, or -1 on dial/write
 * failure. The event_json pointer is only valid inside the callback. */
typedef void (*ipfs_nostr_event_cb)(const char* event_json, void* ctx);
int ipfs_nostr_relay_query(const char* relay_url, const char* filter_json,
                           ipfs_nostr_event_cb cb, void* ctx, int timeout_sec);

/* Negentropy exchange (strfry framing) over one websocket: sends
 * ["NEG-OPEN","cipfs",filter,32,initial_hex] (32 = idSize; strfry >=0.9.6
 * requires the 5-element form), then alternates NEG-MSG with
 * the relay. step(their_payload_hex, ctx) returns a malloc'd hex string
 * for the next NEG-MSG, or NULL when the sync is complete (empty
 * response). Returns 0 on success, -1 on dial/write/timeout failure, -2
 * when the relay answers NEG-ERR. Assumes each NEG-MSG fits one ws read
 * (true for this engine's outputs at realistic store sizes). */
typedef char* (*ipfs_nostr_neg_step)(const char* their_hex, void* ctx);
int ipfs_nostr_relay_neg_sync(const char* relay_url, const char* filter_json,
                              const char* initial_hex, ipfs_nostr_neg_step step, void* ctx);

/* Incremental NIP-01 root-value framer: ws stream reads are TCP-chunk
 * aligned (not websocket-message aligned), so feed() buffers across reads
 * and invokes on_msg once per complete root JSON value (incomplete tails
 * are retained for the next feed). on_msg returns nonzero to stop early. */
struct ipfs_nostr_rx;
struct ipfs_nostr_rx* ipfs_nostr_rx_new(int (*on_msg)(const char* msg, size_t len, void* ctx),
                                        void* ctx);
int ipfs_nostr_rx_feed(struct ipfs_nostr_rx* rx, const char* data, size_t len);
void ipfs_nostr_rx_free(struct ipfs_nostr_rx* rx);

#ifdef __cplusplus
}
#endif

#endif /* IPFS_NOSTR_NOSTR_CLIENT_H */
