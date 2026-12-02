#ifndef IPFS_CORE_GATEWAY_H
#define IPFS_CORE_GATEWAY_H

struct IpfsNode;

/* Dedicated HTTP gateway listener thread (Addresses.Gateway): serves
 * /ipfs/<cid> and /ipns/<name> GET/HEAD via the gateway handler in
 * core/api.c. Started by the daemon; exits immediately when no Gateway
 * address is configured. */
void *ipfs_gateway_listen_thread(void *arg);

#endif /* IPFS_CORE_GATEWAY_H */
