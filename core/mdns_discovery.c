#include "ipfs/core/mdns_discovery.h"

#include <stdlib.h>
#include <string.h>

#include "libp2p/utils/logger.h"
#include "libp2p/v2/mdns.h"
#include "ipfs/transport/swarm_dialer_v2_bridge.h"

/* mDNS callback: runs on the mDNS service thread. Dial each discovered
 * address once; ipfs_v2_dial_cached dedupes live sessions, so the periodic
 * re-announcements cost a lookup. */
static void mdns_peer_found(const char* peer_id, const char** addrs, size_t addr_count, void* user_data) {
	struct IpfsNode* node = (struct IpfsNode*)user_data;
	if (node == NULL || peer_id == NULL)
		return;
	for (size_t i = 0; i < addr_count; i++) {
		const char* full = addrs[i];
		/* dial_cached wants the transport address without the /p2p/ suffix */
		const char* p2p = strstr(full, "/p2p/");
		if (p2p == NULL)
			continue;
		size_t base_len = (size_t)(p2p - full);
		char base[160];
		if (base_len == 0 || base_len >= sizeof(base))
			continue;
		memcpy(base, full, base_len);
		base[base_len] = '\0';
		libp2p_logger_debug("mdns", "discovered %s at %s — dialing\n", peer_id, full);
		if (ipfs_v2_dial_cached(base, peer_id, &node->identity->private_key, node, NULL) == 0) {
			libp2p_logger_info("mdns", "connected to LAN peer %s\n", peer_id);
			return; /* one working address is enough */
		}
		/* otherwise fall through and try the next advertised address */
	}
}

void* ipfs_mdns_discovery_start(struct IpfsNode* node, int tcp_port) {
	if (node == NULL || node->repo == NULL || node->repo->config == NULL)
		return NULL;
	if (!node->repo->config->discovery.mdns.enabled) {
		libp2p_logger_info("mdns", "Discovery.MDNS.Enabled is false; LAN discovery disabled.\n");
		return NULL;
	}
	if (node->identity == NULL || node->identity->peer == NULL || node->identity->peer->id == NULL)
		return NULL;
	libp2p_v2_mdns_t* m = libp2p_v2_mdns_new(node->identity->peer->id, (uint16_t)tcp_port,
	                                         mdns_peer_found, node);
	if (m == NULL || !libp2p_v2_mdns_start(m)) {
		libp2p_logger_error("mdns", "mDNS service failed to start (multicast unavailable?)\n");
		libp2p_v2_mdns_free(m);
		return NULL;
	}
	node->mdns_service = m;
	return m;
}
