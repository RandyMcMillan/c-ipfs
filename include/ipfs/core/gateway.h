#ifndef IPFS_CORE_GATEWAY_H
#define IPFS_CORE_GATEWAY_H

#include <stddef.h>

struct IpfsNode;

/* Dedicated HTTP gateway listener: serves /ipfs/<cid> and /ipns/<name>
 * GET/HEAD via the gateway handler in core/api.c (plus the Blossom routes).
 *
 * Instance API (#49 phase 5b): one gateway per node, own accept thread.
 * addr is "/ip4/<ip>/tcp/<port>" (port 0 = ephemeral; read back with
 * ipfs_gateway_bound_addr); addr NULL falls back to the node's repo config
 * Addresses.Gateway, and if neither exists the start is a no-op returning 0
 * (the daemon's historical "no Gateway configured" behavior).
 * loopback_only != 0 refuses non-127.x binds. Returns 1 on success. */
int ipfs_gateway_start(struct IpfsNode* node, const char* addr, int loopback_only);

/* Signals the node's gateway instance, joins its accept thread, frees it.
 * In-flight connection threads are detached and finish on their own (stop
 * serving before freeing the node). Returns 1 if one was stopped. */
int ipfs_gateway_stop(struct IpfsNode* node);

/* Writes "/ip4/<ip>/tcp/<port>" of the running instance into out.
 * Returns 1 on success, 0 if no instance / small buffer. */
int ipfs_gateway_bound_addr(struct IpfsNode* node, char* out, size_t out_len);

#endif /* IPFS_CORE_GATEWAY_H */
