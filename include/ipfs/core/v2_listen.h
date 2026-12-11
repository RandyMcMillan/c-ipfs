#ifndef IPFS_CORE_V2_LISTEN_H
#define IPFS_CORE_V2_LISTEN_H

struct Libp2pV2Stream;

#include "ipfs/core/ipfs_node.h"
#include "libp2p/net/quic.h"

/**
 * Handle an inbound TCP connection using the v2 libp2p stack:
 * multistream → Noise XX → Yamux → Identify.
 *
 * This is intended to be called from ipfs_null_listen (core/null.c)
 * for each accepted socket. It runs synchronously in the caller's
 * thread and closes the fd when done.
 *
 * @param fd        The accepted TCP socket file descriptor.
 * @param local_node The local IpfsNode (for identity key, config, etc.)
 * @return 1 on success, 0 on failure.
 */
int ipfs_v2_listen_handler(int fd, struct IpfsNode* local_node);

/**
 * Handle an inbound libp2p connection that is already an established v2 stream
 * (not a raw fd): multistream → Noise XX → Yamux → Identify/dispatch. This is
 * the transport-agnostic core of ipfs_v2_listen_handler; it is also used to
 * accept connections that arrive over an existing stream, e.g. a circuit-relay
 * stop stream (the /p2p-circuit listener — a relayed inbound connection).
 *
 * Takes ownership of conn_stream (closes it on all paths). Runs synchronously
 * through the handshake, then hands the yamux session to a background thread.
 *
 * @param conn_stream The inbound v2 stream (e.g. a relayed stop stream, or a
 *                    wrapped TCP fd).
 * @param local_node  The local IpfsNode.
 * @return 1 on success, 0 on failure.
 */
int ipfs_v2_handle_inbound_stream(struct Libp2pV2Stream* conn_stream, struct IpfsNode* local_node,
                                  const char* observed_addr, int relayed);

/**
 * Handle inbound QUIC streams from a listener using the v2 libp2p stack.
 * TLS 1.3 and QUIC together provide security and multiplexing, so this
 * skips Noise and yamux and runs multistream-select Identify directly.
 *
 * This blocks accepting streams until the listener is shut down.
 *
 * @param listener   A QUIC listener created with libp2p_net_quic_listener_new().
 * @param local_node The local IpfsNode (for identity key, config, etc.)
 */
void ipfs_v2_quic_listen_handler(struct Libp2pQuicListener *listener, struct IpfsNode* local_node);


/* Spawn the DCUtR auto-trigger for a relayed session (inbound /p2p-circuit
 * listener or outbound circuit dial). Best-effort, detached thread. */
struct YamuxSession;
struct IpfsNode;
void ipfs_v2_dcutr_autotrigger_start(struct YamuxSession *session, struct IpfsNode *node,
                                     const char *peer_id);
#endif

/** Multistream header echo + single proposal read on an already-secured v2
 * stream (no protocol ack); returns the proposal without the newline. */
int ipfs_v2_listen_read_protocol(struct Libp2pV2Stream* stream, char* protocol, size_t maxlen);

/** Confirm a negotiated protocol id (writes "<protocol>\n"). */
int ipfs_v2_listen_ack_protocol(struct Libp2pV2Stream* stream, const char* protocol);

/** True iff `protocol` (without trailing newline) is one of the exact ids
 * served by this node's v2 dispatcher. */
int ipfs_v2_listen_protocol_supported(struct IpfsNode* node, const char* protocol);

/** Full multistream-select responder: echoes the header, answers "na\n" to
 * unsupported proposals (up to 4 tries so the initiator can fall back on the
 * same stream), and acks the first supported one. When `only_protocol` is
 * non-NULL only that id is accepted (used for muxer negotiation). */
int ipfs_v2_listen_negotiate_protocol(struct Libp2pV2Stream* stream, struct IpfsNode* node,
                                      const char* only_protocol, char* protocol, size_t maxlen);

/** Send our Identify response (pubkey, listen addrs, protocols, versions).
 * observed_addr (a multiaddr string) is advertised as field 4 (observedAddr) —
 * the address we see the peer at — or NULL to omit it. */
void ipfs_v2_listen_send_identify(struct Libp2pV2Stream* stream, struct IpfsNode* local_node,
                                  const char* observed_addr);

/* Handle an inbound /ipfs/id/push/1.0.0 stream: reads the pushed Identify,
 * records its observedAddr (our address as the peer sees it) for the DCUtR
 * CONNECT payload, and closes the stream. Used by the listener accept loop
 * and the outbound-session (bridge) accept loop. */
void ipfs_v2_listen_handle_identify_push(struct Libp2pV2Stream* stream);

struct YamuxSession;

/**
 * Find a live inbound v2 yamux session by remote peer ID (base58 string).
 * Used by the circuit relay to open stop streams to connected reservers.
 * The returned session is owned by its session thread — do not free; it
 * may be torn down concurrently (peer disconnect), so callers must handle
 * stream_open failure.
 */
struct YamuxSession* ipfs_v2_listen_session_find(struct IpfsNode *node, const char *peer_id);

/* Copy live inbound session peer ids into ids (each >=128 bytes); returns
 * the count. Lets swarm/peers reflect v2 listener state. */
int ipfs_v2_listen_sessions_snapshot(struct IpfsNode *node, char ids[][128], int max);

/* #6 graceful shutdown: GO_AWAY every live inbound session (borrows — the
 * owners' normal teardown frees). */
void ipfs_v2_listen_goaway_all(void);

/* Remove + return the inbound session for peer_id (NULL if none). The
 * caller shuts it down — DCUtR upgrade closes the superseded relayed
 * connection (#24 remnant). Do NOT free it: the listener session thread
 * owns the final release when the stream dies. */
struct YamuxSession* ipfs_v2_listen_session_take(const char *peer_id);
