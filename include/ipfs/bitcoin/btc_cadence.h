#pragma once
/* #53 option E: the bitcoin chain as the mesh cadence reference.
 *
 * A minimal bitcoin p2p handshake (version/verack, protocol essentials
 * ported from seeder.bitcoincore.dev's bitcoin.cpp) reads each peer's
 * advertised tip height; the median across several well-known nodes is
 * the shared, canonical, decentralized monotone the weeble/wobble
 * freshness scheme needs — no beacon, no single issuer, verifiable by
 * anyone. (start_height is the peer's best height at handshake time;
 * honest nodes agree within a block or two.)
 *
 * Offline / few responders -> callers fall back to wall-clock windows
 * (the #53 option-D degrade path). */
#include <stdint.h>

typedef struct {
    long height;        /* median advertised tip height, -1 when unknown */
    int responders;     /* how many peers answered the handshake */
    int agree;          /* responders within +/-2 blocks of the median */
    /* PoW-verified tip from the getheaders walk (the crawler pattern):
     * every walked header's linkage + target verified; tip_hash is in
     * display byte order reversed (internal order) */
    int have_tip;
    long tip_height;    /* height derived from the header walk */
    unsigned char tip_hash[32];
    int tip_agree;      /* other responders whose walked tip matched exactly */
    int pow_verified;   /* headers that passed the PoW target check */
} IpfsBtcCadence;

/* Query up to n_hosts bitcoin nodes (hostnames or IPs; each on `port`,
 * wire `magic` = the network's message start, e.g. 0xF9BEB4D9 mainnet in
 * wire byte order). Fills out; returns 1 when at least 2 responders agree
 * within +/-2 blocks, else 0 (caller degrades to wall clock). */
int ipfs_btc_cadence_query(const char **hosts, int n_hosts, uint16_t port,
                           uint32_t magic, IpfsBtcCadence *out);

/* Well-known mainnet DNS seeds (resolved via getaddrinfo at query time). */
extern const char *ipfs_btc_mainnet_seeds[];
extern const int ipfs_btc_mainnet_seed_count;
