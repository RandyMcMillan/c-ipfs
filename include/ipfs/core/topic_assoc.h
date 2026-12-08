#pragma once
/* #51: topic association — DHT rendezvous so related nodes find each other.
 *
 * join(topic): the daemon periodically PROVIDEs the topic's rendezvous key
 * (sha2-256 multihash of the topic string) and FIND_PROVIDERS it, dialing
 * every discovered provider. Once connected, the phase-3 pubsub announce
 * grafts the shared-topic mesh automatically — one call associates a set
 * of nodes with no prior knowledge of each other beyond a shared DHT
 * (LAN mDNS, the public DHT, or a well-known bootstrap like the DO node).
 */
struct IpfsNode;

/* join a topic association (idempotent). Returns 1 on success. */
int ipfs_topic_assoc_join(struct IpfsNode* node, const char* topic);

/* remove all associations registered for `node`; ipfs_node_free calls this
 * so the eternal assoc loop never touches a freed node (UAF/SEGV). */
void ipfs_topic_assoc_leave_node(struct IpfsNode* node);
