#pragma once

#include "ipfs/core/ipfs_node.h"

/**
 * Start mDNS LAN discovery for the daemon when Discovery.MDNS.Enabled is set
 * in the repo config. Discovered peers are dialed through the v2 stack
 * (session-cached, so repeat announcements are cheap no-ops).
 * Returns the service handle (owned by the daemon; lives until process exit)
 * or NULL when disabled/failed.
 */
void* ipfs_mdns_discovery_start(struct IpfsNode* node, int tcp_port);
