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

/* Static dir serving (#49: the pool's dashboard/registry model —
 * start_gateway + add_static, no writable API). Registers prefix -> dir
 * for the node's gateway listener; GET/HEAD only, index.html for dir
 * paths, ".." refused. Returns 1 on success. */
int ipfs_gateway_add_static(struct IpfsNode* node, const char* prefix, const char* dir);

/* Serve target from a registered static prefix; 1 = prefix claimed (a
 * response was written, 200 or 404), 0 = no prefix matched. */
int ipfs_gateway_try_static(int fd, int is_head, const char* target, struct IpfsNode* node);
int ipfs_gateway_try_static_ex(int fd, int is_head, const char* target, int keep_alive, struct IpfsNode* node);

#endif /* IPFS_CORE_GATEWAY_H */
