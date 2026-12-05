#ifndef IPFS_CORE_API_KUBO_RPC_H
#define IPFS_CORE_API_KUBO_RPC_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

struct IpfsNode;

/* Legacy blocking form (daemon + older tests): runs the accept loop on the
 * CALLER's thread until ipfs_stop_http_rpc_server() signals it. port 0 →
 * 5011, binds 0.0.0.0 (existing daemon behavior, unchanged). */
int ipfs_start_http_rpc_server(struct IpfsNode* local_node, uint16_t port);
void ipfs_stop_http_rpc_server(void);

/* Instance API (#49 phase 5): one API listener per node, each with its own
 * accept thread — the embedder model (gnostr-pool boots N in-process nodes,
 * each with its own loopback CoreAPI).
 *
 * addr is "/ip4/<ip>/tcp/<port>" (port 0 = ephemeral; read the bound port
 * back with ipfs_http_rpc_bound_addr). addr NULL falls back to the node's
 * repo config Addresses.API, then 127.0.0.1:5011.
 *
 * loopback_only != 0 refuses any non-127.x address (the pool's hard rule:
 * the CoreAPI is WRITABLE, so embedders must not expose it off-loopback
 * without an explicit opt-in at a higher layer).
 *
 * At most 8 concurrent instances. Returns 1 on success, 0 on failure. */
int ipfs_http_rpc_start(struct IpfsNode* node, const char* addr, int loopback_only);

/* Signals the node's instance, wakes its accept loop (shutdown(2), not a
 * cross-thread close), joins its thread, and frees it. In-flight requests
 * finish first (worst case the 10s socket timeout); detached pubsub/sub
 * streams own their fds and are NOT touched. Returns 1 if an instance was
 * stopped, 0 if the node had none. */
int ipfs_http_rpc_stop(struct IpfsNode* node);

/* Writes the bound address ("/ip4/<ip>/tcp/<port>") for the node's running
 * instance into out. Returns 1 on success, 0 if no instance / small buffer. */
int ipfs_http_rpc_bound_addr(struct IpfsNode* node, char* out, size_t out_len);

#ifdef __cplusplus
}
#endif

#endif /* IPFS_CORE_API_KUBO_RPC_H */
