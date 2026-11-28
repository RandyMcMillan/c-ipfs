#ifndef IPFS_CORE_AUTONAT_H
#define IPFS_CORE_AUTONAT_H

struct IpfsNode;
struct Libp2pProtocolHandler;

/* AutoNAT v1 service: registers the /libp2p/autonat/1.0.0 handler, which
 * dials back requested addresses and reports OK + the dialed address or
 * E_DIAL_ERROR.  Requester peer IDs must match the stream's authenticated
 * peer (dial-back only), one of the request's addrs must succeed. */
int ipfs_autonat_register_handlers(struct IpfsNode *node);

struct Libp2pProtocolHandler* ipfs_autonat_build_protocol_handler(struct IpfsNode *node);

#endif /* IPFS_CORE_AUTONAT_H */
