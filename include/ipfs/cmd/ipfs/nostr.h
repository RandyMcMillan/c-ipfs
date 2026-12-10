#pragma once

struct NostrKey;

/**
 * Nostr hybrid protocol CLI.
 * Subcommands: publish, repo, patch, issue
 */
int ipfs_nostr(int argc, char** argv);

/**
 * Load (or create on first use) the repo home's persistent Nostr identity
 * at <home>/nostr.key (0600). Shared by `ipfs nostr` and `crawl --publish`.
 * @param ctx secp256k1 context from ipfs_nostr_context_new()
 * @param home repo home directory (IPFS_PATH)
 * @param key output keypair (seckey wiped by caller)
 * @param out_is_new optional flag set to 1 when a fresh key was generated
 * @returns 1 on success, 0 otherwise
 */
int ipfs_cli_nostr_load_identity(void* ctx, const char* home,
                                 struct NostrKey* key, int* out_is_new);

/**
 * Relay-directory export (docs/PLAN_NOSTR_CRAWLER.md phase 3): render the
 * scored crawl catalog into <repo>/nostr/crawl-export/ (relays.json +
 * relays.yaml + index.html), import the directory through an offline node,
 * write <repo>/nostr/relay-directory.car, and optionally publish the repo's
 * IPNS name at the root plus a signed NIP-65 kind-10002 seed directory to
 * each relay in relays[0..nrelays) (defaulting to wss://offchain.pub).
 * Implemented in cmd/ipfs/crawl_export.c — separate TU from nostr/crawl.c
 * because the node-side headers cannot share a unit with crawl.c's
 * c-libnostr headers (duplicate struct MultiAddress).
 * @param repo_path repo home (IPFS_PATH)
 * @param publish nonzero to publish /ipns/self -> directory root + kind 10002
 * @param out_cid optional buffer receiving the root CID (base58)
 * @param out_cid_cap capacity of out_cid
 * @param relays optional Nostr relays to publish the kind-10002 seed list to
 * @param nrelays number of entries in relays
 * @returns 1 on success, 0 otherwise
 */
int ipfs_cli_crawl_export(const char* repo_path, int publish, char* out_cid, size_t out_cid_cap,
                          const char* const* relays, int nrelays);

/**
 * Relay/network ASMap builder: combines an optional CIDR->ASN prefix table
 * (--prefix-map) with the local relay crawl catalog to emit a JSON swarm
 * AS-diversity map (default <repo>/nostr/asmap.json) and/or a Bitcoin Core
 * binary asmap.raw (--raw), or answer a single --lookup <ip> query.
 * Implemented in cmd/ipfs/asmap.c.
 * @returns 1 on success, 0 otherwise
 */
int ipfs_cli_nostr_asmap(const char* repo_path, const char* prefix_csv,
                         const char* output_json, const char* raw_path,
                         const char* lookup_ip);

/**
 * Nostr event-store snapshot export (docs/PLAN_RELAY_SWARM.md phase 4):
 * import <repo>/nostr/events.jsonl through an offline node, write a CAR
 * (default <repo>/nostr/events.car), print the root CID, optionally
 * announce it as a kind-1064 event per --relay. Implemented in
 * cmd/ipfs/store_export.c.
 * @returns 1 on success, 0 otherwise
 */
int ipfs_cli_store_export(const char* repo_path, const char* output_car, int publish,
                          const char* const* relays, int nrelays,
                          char* out_cid, size_t out_cid_cap);

/**
 * Nostr event-store snapshot import: read a CAR produced by
 * ipfs_cli_store_export, validate every line as a nostr event, atomically
 * replace <repo>/nostr/events.jsonl (previous log kept as
 * events.jsonl.bak-<ts>).
 * @returns 1 on success, 0 otherwise
 */
int ipfs_cli_store_import(const char* repo_path, const char* car_path);
