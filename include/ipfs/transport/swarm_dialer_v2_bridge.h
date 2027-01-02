#ifndef IPFS_TRANSPORT_SWARM_DIALER_V2_BRIDGE_H
#define IPFS_TRANSPORT_SWARM_DIALER_V2_BRIDGE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ipfs_v2_stream_bridge ipfs_v2_stream_bridge_t;

struct IpfsNode;
struct YamuxSession;

/**
 * Dial a peer over the v2 wire protocol stack.
 *
 * @param multiaddr_str  Target multiaddr, e.g. "/ip4/127.0.0.1/tcp/4001".
 * @param protocol       Optional application protocol to negotiate after Identify
 *                       (e.g. "/ipfs/bitswap/1.2.0"). May be NULL.
 * @param private_key    Local node's identity key handle (struct Libp2pIdentityKey* box).
 * @param out_bridge     Output bridge holding the Yamux session and stream.
 * @return 0 on success, negative errno on failure.
 */
int ipfs_swarm_connect_v2_bridge(const char* multiaddr_str,
                                 const char* protocol,
                                 void* private_key,
                                 ipfs_v2_stream_bridge_t** out_bridge);

ssize_t ipfs_v2_stream_write(ipfs_v2_stream_bridge_t* bridge, const void* buf, size_t count);
ssize_t ipfs_v2_stream_read(ipfs_v2_stream_bridge_t* bridge, void* buf, size_t count);
/* Drop buffered Identify-response bytes so the next read() returns
 * application-stream data (protocol clients that frame their own
 * messages need this; returns bytes discarded). */
size_t ipfs_v2_stream_drain_identify(ipfs_v2_stream_bridge_t* bridge);
void ipfs_v2_stream_free(ipfs_v2_stream_bridge_t* bridge);

struct YamuxSession;

/** The bridge's underlying yamux session (for opening/accepting further
 * streams, e.g. relay hop then stop).  Owned by the bridge — valid until
 * ipfs_v2_stream_free. */
struct YamuxSession* ipfs_v2_stream_session(ipfs_v2_stream_bridge_t* bridge);

/**
 * Dial a peer over the v2 stack and CACHE the session so reused connections
 * (inbound streams from the peer) are served by the v2 client accept loop
 * and dispatched to the node's protocol handlers - replacing the legacy v1
 * connection for reused traffic. Returns the cached session on later calls
 * for the same peer id.
 *
 * @param multiaddr_str target "/ip4/<ip>/tcp/<port>" style multiaddr
 * @param peer_id       optional peer id for cache lookup (may be NULL)
 * @param private_key   local identity key handle (struct Libp2pIdentityKey* box)
 * @param node          the local node (handler context for inbound streams)
 * @param out_session   optional output of the live session (borrowed)
 * @returns 0 on success, negative errno on failure
 */
int ipfs_v2_dial_cached(const char* multiaddr_str, const char* peer_id, void* private_key,
                        struct IpfsNode* node, struct YamuxSession** out_session);

/* Copy cached dialed-session peer ids into ids (each >=128 bytes); returns
 * the count. Lets swarm/peers reflect v2 dialed state. */
int ipfs_v2_dial_sessions_snapshot(struct IpfsNode* node, char ids[][128], int max);

/* Find a live cached dialed session by peer id (#49 phase 3). Borrowed
 * reference — the cache owns it. */
struct YamuxSession* ipfs_v2_dial_session_find(struct IpfsNode* node, const char* peer_id);

/* #6: go-yamux-style keepalive for long-lived sessions (kubo enables it by
 * default). IPFS_YAMUX_KEEPALIVE=0 disables; IPFS_YAMUX_KEEPALIVE_MS
 * overrides the 30000ms default (gates use short intervals). Idempotent. */
void ipfs_v2_yamux_keepalive_default(struct YamuxSession* session);

/* #6: graceful-shutdown pass — GO_AWAY every cached dial session so peers
 * see a clean close instead of a TCP reset. Sessions are owned elsewhere;
 * this only signals (goaway is the single-closer CAS). */
void ipfs_v2_dial_goaway_all(void);

/* Wait until no detached v2 dial accept threads remain (bounded by
 * timeout_ms; 0 = unbounded). ipfs_node_free calls this before freeing
 * node->protocol_handlers, which accept threads negotiate against. */
void ipfs_v2_bridge_wait_accept_threads(unsigned timeout_ms);

/* Dial bypassing the session cache (DCUtR punch): on success the new direct
 * session replaces any cached one and the superseded session is shut down;
 * on failure the old session is restored so the relayed path survives. */
int ipfs_v2_dial_fresh(const char* multiaddr_str, const char* peer_id, void* private_key,
                       struct IpfsNode* node, struct YamuxSession** out_session);

/* Run the v2 client pipeline (multistream/noise/yamux/accept-loop/Identify)
 * over an already-established transport stream and cache the session under
 * peer_id. Used by ipfs_v2_dial_cached (TCP) and the circuit relay dial (the
 * hop stream after a successful CONNECT). Takes ownership of the stream. */
struct Libp2pV2Stream;
struct YamuxSession;
struct IpfsNode;
int ipfs_v2_session_over_stream(struct Libp2pV2Stream* transport_stream, const char* peer_id,
                                void* private_key, struct IpfsNode* node,
                                struct YamuxSession** out_session, const char* dialed_addr);

#ifdef __cplusplus
}
#endif

#endif /* IPFS_TRANSPORT_SWARM_DIALER_V2_BRIDGE_H */
