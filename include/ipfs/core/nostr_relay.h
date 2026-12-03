#pragma once

/**
 * NIP-01 nostr relay server (#38).
 *
 * Serves the nostr wire protocol over WebSocket (via c-libp2p's v2 ws
 * listener) backed by the node's NostrStore. Enabled with config
 * "Nostr": { "Relay": { "Enabled": true, "Port": 7777 } } (default off,
 * default port 7777). v1 serves historical queries (REQ → EVENT… → EOSE);
 * live subscription push and tag (#e/#p) filters are not implemented yet.
 */

struct IpfsNode;

/**
 * Start the relay listener when config enables it (no-op otherwise).
 * Called from the daemon startup path.
 * @returns 1 started, 0 not enabled / failure
 */
int ipfs_nostr_relay_start(struct IpfsNode* node);

/**
 * Shared per-node event store, opened lazily on first use.
 * Also used by the /nostr/1.0.0 stream handler (#37) and Blossom (#39).
 */
struct NostrStore* ipfs_node_nostr_store(struct IpfsNode* node);