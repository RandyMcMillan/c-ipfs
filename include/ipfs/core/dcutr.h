#ifndef IPFS_CORE_DCUTR_H
#define IPFS_CORE_DCUTR_H

struct IpfsNode;
struct Libp2pProtocolHandler;
struct Libp2pV2Stream;

/* DCUtR — Direct Connection Upgrade through Relay (hole punching).
 * Wire codec lives in c-libp2p (libp2p/relay/dcutr.h). This is the daemon-side
 * state machine: the /libp2p/dcutr responder + the initiator, which exchange
 * observed addresses over an existing (relayed) connection and then
 * simultaneously dial each other to establish a direct connection. */

#define DCUTR_PROTOCOL_ID "/libp2p/dcutr"

struct Libp2pProtocolHandler* ipfs_dcutr_build_protocol_handler(struct IpfsNode *node);
int ipfs_dcutr_register_handler(struct IpfsNode *node);

/* Initiate DCUtR toward the peer on an established (relayed) v2 stream: run the
 * CONNECT/SYNC handshake and dial the peer's observed addresses. Returns 1 if a
 * direct dial succeeded. */
int ipfs_dcutr_initiate(struct IpfsNode *node, struct Libp2pV2Stream *stream, const char *peer_id);

/* Record a multiaddr a peer reports seeing us at (Identify observedAddr).
 * The DCUtR CONNECT payload prefers these over configured listen addrs. */
void ipfs_dcutr_note_observed_addr(const char *ma_string);

#endif /* IPFS_CORE_DCUTR_H */
