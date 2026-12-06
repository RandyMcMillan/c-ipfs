#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <unistd.h>
#include <signal.h>
#include <pthread.h>
#include "libp2p/net/p2pnet.h"
#include "libp2p/peer/peerstore.h"
#include "ipfs/core/daemon.h"
#include "ipfs/core/gateway.h"
#include "ipfs/core/mdns_discovery.h"
#include "ipfs/core/nostr_relay.h"
#include "ipfs/core/relay.h"
#include "ipfs/bitcoin/btc_relay.h"
#include "ipfs/core/null.h" // for ipfs_null_shutdown
#include "ipfs/core/api.h"
#include "ipfs/core/ipfs_node.h"
#include "ipfs/core/bootstrap.h"
#include "ipfs/core/api_kubo_rpc.h"
#include "ipfs/core/v2_listen.h"
#include "ipfs/transport/swarm_dialer_v2_bridge.h"
#include "ipfs/repo/fsrepo/fs_repo.h"
#include "ipfs/repo/init.h"
#include "libp2p/utils/logger.h"

static int http_rpc_port_override = 0; /* IPFS_RPC_PORT; 0 = library default 5011 */
static void* http_rpc_thread_wrapper(void* arg) {
    struct IpfsNode* local_node = (struct IpfsNode*)arg;
    ipfs_start_http_rpc_server(local_node, (uint16_t)http_rpc_port_override);
    return NULL;
}

static void* reprovide_thread_wrapper(void* arg) {
    struct IpfsNode* local_node = (struct IpfsNode*)arg;
    int interval = 12 * 3600;
    if (local_node->repo && local_node->repo->config && local_node->repo->config->reprovider.interval) {
        char *end = NULL;
        long val = strtol(local_node->repo->config->reprovider.interval, &end, 10);
        if (end == local_node->repo->config->reprovider.interval) val = 0;
        if (val > 0 && end && (*end == 'h' || *end == 'H')) interval = (int)(val * 3600);
        else if (val > 0 && end && (*end == 'm' || *end == 'M')) interval = (int)(val * 60);
        else if (val > 0) interval = (int)val;
    }
    for (;;) {
        sleep(interval);
        if (local_node->routing && local_node->routing->Reprovide)
            local_node->routing->Reprovide(local_node->routing);
    }
    return NULL;
}

int ipfs_daemon_start(char* repo_path) {
    int count_pths = 0, retVal = 0;
    pthread_t work_pths[MAX];
    struct IpfsNodeListenParams listen_param;
    struct MultiAddress* ma = NULL;

    signal(SIGPIPE, SIG_IGN);
    libp2p_logger_info("daemon", "Initializing daemon for %s...\n", repo_path);

    struct IpfsNode* local_node = NULL;
    if (!ipfs_node_online_new(repo_path, &local_node))
    	goto exit;

    // Set null router param
    if (local_node->repo->config->addresses->swarm_head == NULL) {
    		libp2p_logger_error("daemon", "No swarm listen addresses configured\n");
    		goto exit;
    }
    ma = multiaddress_new_from_string(local_node->repo->config->addresses->swarm_head->item);
    listen_param.port = multiaddress_get_ip_port(ma);
    listen_param.ipv4 = 0; // ip 0.0.0.0, all interfaces
    listen_param.local_node = local_node;

    // Create pthread for swarm listener.
    if (pthread_create(&work_pths[count_pths++], NULL, local_node->routing->Listen, &listen_param)) {
    		libp2p_logger_error("daemon", "Error creating thread for ipfs null listen\n");
    		goto exit;
    }

    // Create pthread for Kubo-compatible HTTP RPC server on the dedicated RPC port.
    /* IPFS_RPC_PORT: unset -> 5011 (default); a port -> that port; 0/off ->
     * no RPC listener (test fleets run N daemons whose hardcoded 5011
     * duplicate-binds and cross-talks — a watcher posting adds to 5011
     * landed on gate daemons and the import overflowed the accept thread's
     * small default stack, SIGBUS). The listener thread gets 8MB for the
     * same reason the gateway connections do (the unixfs importer runs on
     * it for /api/v0/add). */
    const char* rpc_env = getenv("IPFS_RPC_PORT");
    int rpc_port = rpc_env ? atoi(rpc_env) : 0;
    http_rpc_port_override = rpc_port;
    if (rpc_env != NULL && rpc_port == 0) {
        libp2p_logger_info("daemon", "HTTP RPC listener disabled (IPFS_RPC_PORT=0)\n");
    } else {
        pthread_attr_t rpc_attr;
        pthread_attr_init(&rpc_attr);
        pthread_attr_setstacksize(&rpc_attr, 8L * 1024L * 1024L);
        if (pthread_create(&work_pths[count_pths++], &rpc_attr, http_rpc_thread_wrapper, (void*)local_node) != 0) {
            libp2p_logger_error("daemon", "Error creating thread for HTTP RPC server\n");
            pthread_attr_destroy(&rpc_attr);
            goto exit;
        }
        pthread_attr_destroy(&rpc_attr);
    }

    /* Dedicated HTTP gateway on Addresses.Gateway (/ipfs/, /ipns/ serving);
     * no-op when no Gateway address is configured. */
    ipfs_gateway_start(local_node, NULL, 0);

    /* mDNS LAN discovery (Discovery.MDNS.Enabled, kubo default true):
     * announces us on 224.0.0.251:5353 and dials discovered peers. */
    ipfs_mdns_discovery_start(local_node, listen_param.port);

    /* NIP-01 nostr relay server (Nostr.Relay.Enabled, default off):
     * websocket EVENT/REQ/CLOSE over the shared node event store. */
    ipfs_nostr_relay_start(local_node);

    pthread_t reprovide_tid;
    if (pthread_create(&reprovide_tid, NULL, reprovide_thread_wrapper, (void*)local_node) == 0) {
        pthread_detach(reprovide_tid);
    }

    local_node->routing->Bootstrap(local_node->routing);

    /* Autorelay client: if IPFS_RELAY_STATIC is set, reserve on those relays so
     * this node can be dialed through them (background; no-op if unset). */
    ipfs_relay_autorelay_start(local_node);

    /* #53b bitcoin cadence: IPFS_BTC_RELAY polls the chain and publishes the
     * PoW-verified tip on btc-cadence/v1; IPFS_BTC_CADENCE subscribes and
     * adopts verified heights from the mesh (both no-op when unset). */
    ipfs_btc_relay_start(local_node);
    ipfs_btc_cadence_subscribe_start(local_node);

    libp2p_logger_info("daemon", "Daemon for %s is ready on port %d\n", listen_param.local_node->identity->peer->id, listen_param.port);

    // Wait for pthreads to finish.
    while (count_pths) {
        if (pthread_join(work_pths[--count_pths], NULL)) {
        	libp2p_logger_error("daemon", "Error joining thread\n");
            goto exit;
        }
    }

    retVal = 1;
    exit:
	libp2p_logger_debug("daemon", "Cleaning up daemon processes for %s\n", repo_path);
	/* #6: GO_AWAY every live session (both registries) so peers see a clean
	 * close instead of a TCP reset on daemon shutdown. */
	ipfs_v2_listen_goaway_all();
	ipfs_v2_dial_goaway_all();
    // clean up
    if (ma != NULL)
    	multiaddress_free(ma);
    if (local_node != NULL) {
    	api_stop(local_node);
    	ipfs_node_free(local_node);
    }
    return retVal;

}

int ipfs_daemon_stop() {
    ipfs_stop_http_rpc_server();
    return ipfs_null_shutdown();
}

int ipfs_daemon (int argc, char **argv)
{
	char* repo_path = NULL;

	libp2p_logger_add_class("daemon");
	libp2p_logger_add_class("mdns");
	libp2p_logger_add_class("nostr-relay");
	if (!ipfs_repo_get_directory(argc, argv, &repo_path)) {
		libp2p_logger_error("daemon", "Unable to open repo: %s\n", repo_path);
		return 0;
	}

	return ipfs_daemon_start(repo_path);
}
