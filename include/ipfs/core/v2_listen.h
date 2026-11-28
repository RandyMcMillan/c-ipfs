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

#endif

/** Multistream negotiation on an already-secured v2 stream (header echo +
 * proposal echo); returns the negotiated protocol without the newline. */
int ipfs_v2_listen_read_protocol(struct Libp2pV2Stream* stream, char* protocol, size_t maxlen);

/** Send our Identify response (pubkey, listen addrs, protocols, versions). */
void ipfs_v2_listen_send_identify(struct Libp2pV2Stream* stream, struct IpfsNode* local_node);

struct YamuxSession;

/**
 * Find a live inbound v2 yamux session by remote peer ID (base58 string).
 * Used by the circuit relay to open stop streams to connected reservers.
 * The returned session is owned by its session thread — do not free; it
 * may be torn down concurrently (peer disconnect), so callers must handle
 * stream_open failure.
 */
struct YamuxSession* ipfs_v2_listen_session_find(const char *peer_id);
