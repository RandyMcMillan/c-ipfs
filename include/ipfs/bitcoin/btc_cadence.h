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
#include <stddef.h>

/* trailing headers of the PoW-verified walk retained for republication
 * (#53b cadence relay): enough work proof that forging the window costs
 * real hashpower, small enough for one pubsub message */
#define IPFS_BTC_WALK_WINDOW 10
/* hard cap for a republished window on the wire */
#define IPFS_BTC_CADENCE_MAX_HEADERS 32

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
    /* the last n_window raw 80-byte headers of the verified walk, ending
     * at tip_hash — the republication window for the cadence relay */
    size_t n_window;
    unsigned char window[IPFS_BTC_WALK_WINDOW][80];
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

/* Verify a trailing window of raw 80-byte headers: sha256d linkage across
 * the window, the nBits PoW target for every header, and (when expect_tip
 * is non-NULL) that the window's last header hashes to expect_tip
 * (internal byte order). *pow_verified (optional) accumulates headers that
 * passed the PoW check. Returns 1 only when every check passes. */
int ipfs_btc_headers_verify_window(const unsigned char *headers, size_t n_headers,
                                   const unsigned char *expect_tip, int *pow_verified);

/* The bitcoin handshake user agent (designer ask: --useragent/--uacomment
 * style knobs). Default /c-ipfs:<VERSION>/; the setters sanitize with
 * Core's SAFE_CHARS_UA_COMMENT and take effect on the next query. A NULL
 * or empty argument resets to the default / clears the comment. A full
 * override must keep the /name:version/ shape or it is ignored. */
void ipfs_btc_cadence_set_user_agent(const char *ua);
void ipfs_btc_cadence_set_ua_comment(const char *comment);
/* render the effective UA into out; returns its length */
size_t ipfs_btc_cadence_user_agent(char *out, size_t cap);

/* The hardcoded mainnet checkpoint the getheaders walk starts from
 * (release-time constant): height and hash in internal byte order. */
long ipfs_btc_checkpoint_height(void);
const unsigned char *ipfs_btc_checkpoint_hash(void);

/* wall-clock sanity band: the highest tip height consistent with the
 * 10-minute cadence since the checkpoint (2x elapsed blocks + a day of
 * slack). Walks and relay messages claiming more are rejected. */
long ipfs_btc_max_plausible_height(void);
