#pragma once

/**
 * Nostr hybrid protocol CLI.
 * Subcommands: publish, repo, patch, issue
 */
int ipfs_nostr(int argc, char** argv);

/**
 * Relay-directory export (docs/PLAN_NOSTR_CRAWLER.md phase 3): render the
 * scored crawl catalog into <repo>/nostr/crawl-export/ (relays.json +
 * index.html), import the directory through an offline node, write
 * <repo>/nostr/relay-directory.car, and optionally publish the repo's IPNS
 * name at the root. Implemented in cmd/ipfs/crawl_export.c — separate TU
 * from nostr/crawl.c because the node-side headers cannot share a unit
 * with crawl.c's c-libnostr headers (duplicate struct MultiAddress).
 * @param repo_path repo home (IPFS_PATH)
 * @param publish nonzero to publish /ipns/self -> directory root
 * @param out_cid optional buffer receiving the root CID (base58)
 * @param out_cid_cap capacity of out_cid
 * @returns 1 on success, 0 otherwise
 */
int ipfs_cli_crawl_export(const char* repo_path, int publish, char* out_cid, size_t out_cid_cap);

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
