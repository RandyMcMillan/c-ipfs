#ifndef IPFS_CORE_RELAY_H
#define IPFS_CORE_RELAY_H

struct IpfsNode;
struct Libp2pProtocolHandler;

/* Circuit relay v2 service (hop + stop). Registers the
 * /libp2p/circuit/relay/0.2.0/{hop,stop} handlers with the node's protocol
 * handler vector. Reservations expire after RELAY_RESERVATION_TTL_SECONDS. */
int ipfs_relay_register_handlers(struct IpfsNode *node);

/* Drop all reservations (daemon shutdown). */
void ipfs_relay_free(struct IpfsNode *node);

struct Libp2pProtocolHandler* ipfs_relay_build_hop_protocol_handler(struct IpfsNode *node);
struct Libp2pProtocolHandler* ipfs_relay_build_stop_protocol_handler(struct IpfsNode *node);

/* Relay CLIENT (autorelay). Reserve on a relay so this node can be dialed
 * through it; keeps a persistent v2 session (accept loop receives the relay's
 * stop streams -> the /p2p-circuit listener). relay_multiaddr must end in
 * /p2p/<relay-peer-id>. Returns 1 on a confirmed reservation. */
int ipfs_relay_client_reserve(struct IpfsNode *node, const char *relay_multiaddr);

/* Start the autorelay client from the IPFS_RELAY_STATIC env var (comma/space
 * separated relay multiaddrs). No-op if unset. Runs in the background. */
int ipfs_relay_autorelay_start(struct IpfsNode *node);


struct YamuxSession;
struct IpfsNode;
/* Circuit-dial through a relay: CONNECT over the relay's hop protocol, then a
 * full v2 handshake over the resulting relayed stream. Address form:
 * /ip4/.../p2p/<relay-id>/p2p-circuit/p2p/<dest-id>. Returns 1 on success;
 * the session is cached under the destination peer id. */
int ipfs_relay_circuit_dial(struct IpfsNode *node, const char *circuit_multiaddr,
                            struct YamuxSession **out_session);
#endif /* IPFS_CORE_RELAY_H */
