#pragma once

#include "libp2p/net/stream.h"
#include "libp2p/net/tcp.h"

struct IpfsNode;
struct Libp2pPeer;

/**
 * Wrap an accepted v2 stream (post multistream negotiation) in the legacy
 * struct Stream interface so the v1 protocol handlers (kad, bitswap) can be
 * driven from the v2 listener.
 *
 * The adapter speaks msgio-style varint-length-delimited messages on the
 * wire, matching go-libp2p: writes are prefixed with an unsigned varint
 * length; reads strip the prefix and return exactly one message. Legacy
 * peers that send raw unframed payloads are tolerated by a heuristic that
 * falls back to returning the raw chunk.
 *
 * The handler receives the negotiated protocol line as its first message
 * (the dispatcher queues it there); the stream itself is positioned after
 * negotiation so reads return application messages directly. Writes of the
 * exact protocol line back to the peer are swallowed, because the v2
 * negotiation already sent the ack.
 *
 * A minimal parent chain (this stream -> root ConnectionContext ->
 * SessionContext with remote_peer_id) is fabricated so that handlers that
 * resolve the session via libp2p_net_connection_get_session_context()
 * (bitswap) get a usable context.
 *
 * @param v2 the accepted v2 stream, owned by the adapter after this call
 * @param protocol_line the negotiated protocol id including trailing "\n"
 * @param remote_peer the authenticated remote peer (may be NULL)
 * @returns an allocated Stream, or NULL on error
 */
struct Stream* ipfs_v2_dispatch_wrap(struct Libp2pV2Stream* v2,
                                     const char* protocol_line,
                                     const struct Libp2pPeer* remote_peer);

/**
 * If the given legacy Stream is a v2 dispatch adapter, return the underlying
 * v2 stream (borrowed reference, valid while the adapter lives). Used by
 * handlers that need raw v2 access, e.g. the /ipfs/id/push/1.0.0 receiver.
 * Returns NULL for any other stream.
 */
struct Libp2pV2Stream* ipfs_v2_dispatch_get_v2(struct Stream* wrapped);

/**
 * Take over any bytes the dispatch reader buffered beyond the last framed
 * message (read-ahead stash).  Relay hop streams switch to raw byte
 * bridging after the STATUS exchange; bytes the peer pipelined after its
 * CONNECT frame would otherwise be lost.  Returns 1 on success (with
 * *out_buf/*out_len possibly NULL/0 when nothing was stashed); the caller
 * owns the returned buffer.
 */
int ipfs_v2_dispatch_take_stash(struct Stream* wrapped, uint8_t** out_buf, size_t* out_len);

/**
 * Detach the underlying v2 stream from a wrapped dispatch stream so
 * dispatch_close will not close it.  The relay hop handler transfers
 * ownership to its pump threads and closes the stream itself; without
 * this, the dispatch thread's post-handler close would double-free.
 */
void ipfs_v2_dispatch_release_v2(struct Stream* wrapped);

/**
 * Look up a protocol handler for the negotiated protocol and invoke it on
 * its own thread. Takes ownership of the v2 stream (frees it on exit).
 *
 * @param v2 the accepted v2 stream (post negotiation)
 * @param protocol the negotiated protocol id (no trailing newline)
 * @param node the local node (for the protocol handler vector)
 * @param remote_peer the authenticated remote peer (may be NULL)
 * @returns 1 if a handler was invoked, 0 otherwise (stream is closed either way)
 */
int ipfs_v2_dispatch_stream(struct Libp2pV2Stream* v2,
                            const char* protocol,
                            struct IpfsNode* node,
                            const struct Libp2pPeer* remote_peer);

/** Pre-free liveness hook: callers that retain a dispatch Stream* (e.g.
 * bitswap's arrival registry) register a callback that runs at the TOP of
 * dispatch_close — before the underlying v2 stream and the context are
 * freed — so the retained pointer is invalidated while still valid.
 * @returns 1 when the stream is a dispatch stream and the hook was set, 0
 *          otherwise (non-dispatch streams are untouched). Re-setting
 *          overwrites the previous hook. cb == NULL clears. */
typedef void (*ipfs_v2_dispatch_on_close_cb)(struct Stream* stream, void* user);
int ipfs_v2_dispatch_set_on_close(struct Stream* stream, ipfs_v2_dispatch_on_close_cb cb, void* user);
