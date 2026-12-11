#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>

#include "ipfs/repo/config/bootstrap_peers.h"
#include "multiaddr/multiaddr.h"
#include "ipfs/transport/dnsaddr_resolver.h"

/* The system resolver (res_query family) is not thread-safe; concurrent
 * embedded repo inits raced it and the torn results fed garbage multiaddr
 * strings to the parser (embedded-start segfault). Serialize just the
 * resolution; every caller still gets freshly-parsed MultiAddress copies,
 * and mock resolver hooks (tests) keep working per call. */
static pthread_mutex_t resolve_mtx = PTHREAD_MUTEX_INITIALIZER;
static volatile int skip_bootstrap_dns = 0;

void ipfs_repo_config_set_skip_bootstrap_dns(int skip) {
	skip_bootstrap_dns = skip ? 1 : 0;
}

int repo_config_bootstrap_peers_retrieve(struct Libp2pVector** list) {
	*list = libp2p_utils_vector_new(1);

	/* Canonical libp2p bootstrap peers (Kubo v0.43.0 defaults).
	 * NOTE: /dnsaddr/ entries require runtime DNS resolution; only /ip4/
	 * multiaddrs can be parsed directly by c-multiaddr today.
	 */
	char* default_bootstrap_addresses[] = {
	        /* Direct IPv4 bootstrap peer — protocol-labs / ipfs.io infrastructure */
	        "/ip4/104.131.131.82/tcp/4001/p2p/QmaCpDMGvV2BGHeYERUEnRQAwe3N8SzbUtfsmvsqQLuvuJ",
	        /* TODO: resolve /dnsaddr/bootstrap.libp2p.io at runtime:
		 * /dnsaddr/bootstrap.libp2p.io/p2p/QmNnooDu7bfjPFoTZYxMNLWUQJyrVwtbZg5gBMjTezGAJN
		 * /dnsaddr/bootstrap.libp2p.io/p2p/QmQCU2EcMqAqQPR2i9bChDtGNJchTbq5TbXJJ16u19uLTa
		 * /dnsaddr/bootstrap.libp2p.io/p2p/QmbLHAnMoJPWSCR5Zhtx6BHJX9KiKNN6tpvbUcqanj75Nb
		 * /dnsaddr/bootstrap.libp2p.io/p2p/QmcZf1Y3P92VACxpA3r12FKuLDZLGWTu8ams5BL8xaSF8Y
		 */
	};
	int num_peers = sizeof(default_bootstrap_addresses) / sizeof(default_bootstrap_addresses[0]);
	for (int i = 0; i < num_peers; i++) {
		struct MultiAddress* currAddr = multiaddress_new_from_string(default_bootstrap_addresses[i]);
		if (currAddr != NULL) {
			libp2p_utils_vector_add(*list, currAddr);
		}
	}

	/* Resolve canonical /dnsaddr/bootstrap.libp2p.io records, serialized.
	 * Failures are non-fatal: direct IPv4 bootstrap peers remain available. */
	if (!skip_bootstrap_dns) {
		char** resolved = NULL;
		size_t resolved_count = 0;
		pthread_mutex_lock(&resolve_mtx);
		int resolve_rc = ipfs_resolve_dnsaddr("/dnsaddr/bootstrap.libp2p.io", &resolved, &resolved_count);
		pthread_mutex_unlock(&resolve_mtx);
		if (resolve_rc == 0) {
			for (size_t i = 0; i < resolved_count; i++) {
				struct MultiAddress* currAddr = multiaddress_new_from_string(resolved[i]);
				if (currAddr != NULL) {
					libp2p_utils_vector_add(*list, currAddr);
				}
			}
			ipfs_free_resolved_multiaddrs(resolved, resolved_count);
		}
	}
	return 1;
}

int repo_config_bootstrap_peers_free(struct Libp2pVector* list) {
	if (list != NULL) {
		for (int i = 0; i < list->total; i++) {
			struct MultiAddress* currAddr = (struct MultiAddress*)libp2p_utils_vector_get(list, i);
			multiaddress_free(currAddr);
		}
		libp2p_utils_vector_free(list);
	}
	return 1;
}
