#ifndef __IPFS_FFI_FFI_H__
#define __IPFS_FFI_FFI_H__

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------------------------
 * Error handling
 * --------------------------------------------------------------------------- */

const char* ipfs_ffi_last_error(void);
void ipfs_ffi_free_string(char* s);

/* ---------------------------------------------------------------------------
 * Version
 * --------------------------------------------------------------------------- */

const char* ipfs_ffi_version(void);

/* ---------------------------------------------------------------------------
 * Repo initialization
 * --------------------------------------------------------------------------- */

int64_t ipfs_ffi_init_repo(const char* repo_path);

/** kubo's networked-init name; ours always initializes swarm-ready. */
int64_t ipfs_ffi_init_repo_networked(const char* repo_path);

/**
 * init_repo, then apply embedder config overrides from config_json.
 * Honors Addresses.API, Addresses.Swarm (strings) and Bootstrap (array of
 * multiaddr strings); Identity is never overwritten. (Kubo's FFI also
 * gates pubsub on Pubsub.Enabled in this JSON; ours does not — the key is
 * harmless to include for kubo compatibility.) 0 on success, -1 with
 * ipfs_ffi_last_error(). */
int64_t ipfs_ffi_init_repo_with_config(const char* repo_path, const char* config_json);

/* ---------------------------------------------------------------------------
 * Node lifecycle
 * --------------------------------------------------------------------------- */

uint64_t ipfs_ffi_node_start(const char* repo_path, uint8_t online);
int64_t ipfs_ffi_node_stop(uint64_t handle);

/* ---------------------------------------------------------------------------
 * Node info
 * --------------------------------------------------------------------------- */

char* ipfs_ffi_node_peer_id(uint64_t handle);
char* ipfs_ffi_node_listening_addrs(uint64_t handle);
char* ipfs_ffi_node_id(uint64_t handle);

/**
 * JSON {"Strings":[api multiaddr]} — the LIVE bound address when the node
 * has a running API listener (#49 phase 5), else the repo config
 * Addresses.API value. Caller frees with ipfs_ffi_free_string.
 */
char* ipfs_ffi_node_api_addrs(uint64_t handle);

/* ---------------------------------------------------------------------------
 * Swarm
 * --------------------------------------------------------------------------- */

int64_t ipfs_ffi_node_connect(uint64_t handle, const char* addr);
char* ipfs_ffi_swarm_peers(uint64_t handle);

/* ---------------------------------------------------------------------------
 * UnixFS
 * --------------------------------------------------------------------------- */

typedef void (*ipfs_ffi_progress_cb)(size_t imported, size_t total, void* user_data);

/**
 * Add bytes to the repo, invoking an optional progress callback before and
 * after the payload is stored.
 */
char* ipfs_ffi_unixfs_add_bytes_with_progress(uint64_t handle,
                                             const uint8_t* data,
                                             size_t length,
                                             ipfs_ffi_progress_cb progress_cb,
                                             void* user_data);

char* ipfs_ffi_unixfs_add_bytes(uint64_t handle, const uint8_t* data, size_t length);
int64_t ipfs_ffi_unixfs_cat(uint64_t handle, const char* cid_str, uint8_t** out, size_t* out_len);

/* ---------------------------------------------------------------------------
 * Block API
 * --------------------------------------------------------------------------- */

char* ipfs_ffi_block_put(uint64_t handle, const uint8_t* data, size_t length);
int64_t ipfs_ffi_block_get(uint64_t handle, const char* cid_str, uint8_t** out, size_t* out_len);
int64_t ipfs_ffi_block_stat(uint64_t handle, const char* cid_str);

/* ---------------------------------------------------------------------------
 * Nostr FFI
 * --------------------------------------------------------------------------- */

char* ipfs_ffi_nostr_generate_key(void);
char* ipfs_ffi_nostr_get_public_key(const char* sk);
char* ipfs_ffi_nostr_event_sign(const char* sk, const char* content, int kind);
/* Sign a note with a tags array ([["t","x"],["r","url"]]) attached. */
char* ipfs_ffi_nostr_note(const char* sk, const char* content, int kind, const char* tags_json);
/* Publish a signed event JSON to one relay. 0 ok / -1 fail. */
int64_t ipfs_ffi_nostr_relay_publish(const char* relay_url, const char* signed_event_json);
/* DM crypto (pool upstream ask): nip-04 (kind 4) / nip-44 (kind 44).
 * sk/peer are 64-hex (32B); peer is the counterparty. Returns malloc'd
 * ciphertext (encrypt) or plaintext (decrypt); NULL on error. */
char* ipfs_ffi_nostr_dm_encrypt(const char* sk_hex, const char* peer_hex, const char* plaintext, int64_t kind);
char* ipfs_ffi_nostr_dm_decrypt(const char* sk_hex, const char* peer_hex, const char* payload, int64_t kind);
/* Blocking REQ -> JSON array string of event JSONs ("[]" if none), NULL on
 * dial/write failure. */
char* ipfs_ffi_nostr_relay_query(const char* relay_url, const char* filter_json, int64_t timeout_secs);
/* NIP-59 gift wrap (pool item 7): send returns the SIGNED wrap (kind 1059)
 * event JSON for a kind-14 chat rumor; recv unwraps wrap JSON -> rumor JSON. */
char* ipfs_ffi_nostr_giftwrap_send(const char* sk_hex, const char* to_hex, const char* text);
char* ipfs_ffi_nostr_giftwrap_recv(const char* sk_hex, const char* wrap_json);
int64_t ipfs_ffi_nostr_event_verify(const char* json_str);
/* PIP quorum: seal JSON + JSON array of attestation events (+ optional JSON
 * array of member pubkeys, NULL/"" = no membership check) -> malloc'd JSON
 * {"valid","attest_count","distinct","quorum","satisfied","seal_pubkey","reason"}.
 * Free with ipfs_ffi_free_string. */
char* ipfs_ffi_nostr_pip_seal_verify(const char* seal_json, const char* attest_events_json,
                                     const char* members_json, int quorum);
/* PIP membership join (kind 39082): signed event JSON, NULL on error. */
char* ipfs_ffi_nostr_pip_join(const char* sk, const char* root_id, const char* members_json);

/* ---------------------------------------------------------------------------
 * Git FFI
 * --------------------------------------------------------------------------- */

int64_t ipfs_ffi_git_clone(const char* url, const char* path, uint8_t bare);
uint64_t ipfs_ffi_git_open(const char* path);
char* ipfs_ffi_git_repo_head(uint64_t handle);
int64_t ipfs_ffi_git_repo_free(uint64_t handle);
int64_t ipfs_ffi_git_init(const char* path, uint8_t bare);

/* ---------------------------------------------------------------------------
 * libp2p standalone host FFI
 * --------------------------------------------------------------------------- */

uint64_t ipfs_ffi_libp2p_host_new(void);
int64_t ipfs_ffi_libp2p_host_close(uint64_t handle);
char* ipfs_ffi_libp2p_host_peer_id(uint64_t handle);
char* ipfs_ffi_libp2p_host_listening_addrs(uint64_t handle);
int64_t ipfs_ffi_libp2p_host_connect(uint64_t handle, const char* addr);

/* ---------------------------------------------------------------------------
 * Pubsub (#49 phases 1-3): wire-routed gossipsub between FFI in-process
 * nodes. These were exported from ffi.c since the mesh work but missing
 * from this header — declared now so consumers stop hand-rolling externs.
 * --------------------------------------------------------------------------- */

/** Publish data on topic from the node. 0 on success, -1 with last_error. */
int64_t ipfs_ffi_pubsub_publish(uint64_t handle, const char* topic, const uint8_t* data, size_t length);

/** Subscribe the node to topic. Returns a subscription handle (0 = error). */
uint64_t ipfs_ffi_pubsub_subscribe(uint64_t handle, const char* topic);

/**
 * Next message on a subscription. 1 = message delivered (*out malloc'd,
 * caller frees via ipfs_ffi_free_buffer; *from_out malloc'd peer id string
 * or NULL), 0 = timeout, -1 = error (including after unsubscribe).
 */
int64_t ipfs_ffi_pubsub_next(uint64_t sub_handle, int64_t timeout_ms,
                             uint8_t** out, size_t* out_len, char** from_out);

/** Unsubscribe. Subsequent next() on the handle returns -1. 0 on success, -1 on error. */
int64_t ipfs_ffi_pubsub_unsubscribe(uint64_t sub_handle);

/** JSON list of peer ids meshed on topic. Caller frees via free_string. */
char* ipfs_ffi_pubsub_peers(uint64_t handle, const char* topic);

/** JSON list of topics with local subscriptions. Caller frees. */
char* ipfs_ffi_pubsub_ls(uint64_t handle);

/* ---------------------------------------------------------------------------
 * Serving (#49 phase 5)
 * --------------------------------------------------------------------------- */

/**
 * kubo_node_start_api analogue: starts the node's writable CoreAPI listener.
 * multiaddr is "/ip4/<ip>/tcp/<port>" (port 0 = ephemeral); NULL falls back
 * to the repo config Addresses.API, then 127.0.0.1:5011. Loopback-only
 * unless IPFS_FFI_ALLOW_NON_LOOPBACK_API is set (the CoreAPI is WRITABLE —
 * gnostr-pool hard rule). Returns the bound multiaddr (caller frees with
 * ipfs_ffi_free_string), or NULL with ipfs_ffi_last_error().
 */
char* ipfs_ffi_node_start_api(uint64_t handle, const char* multiaddr);

/**
 * kubo_node_start_gateway analogue: starts the node's gateway listener
 * (/ipfs/, /ipns/, Blossom routes — no writable CoreAPI; safe to bind
 * publicly by design). multiaddr NULL falls back to repo config
 * Addresses.Gateway. Returns the bound multiaddr (caller frees with
 * ipfs_ffi_free_string), or NULL with ipfs_ffi_last_error().
 */
char* ipfs_ffi_node_start_gateway(uint64_t handle, const char* multiaddr);

/**
 * kubo_node_add_static analogue: register a static directory served by the
 * node's gateway listener at a URL prefix (e.g. "/dashboard" -> assets
 * dir). GET/HEAD only; index.html for directory paths. Call before or
 * after start_gateway — the registry is consulted per request. Returns 0
 * on success, -1 with ipfs_ffi_last_error().
 */
int64_t ipfs_ffi_node_add_static(uint64_t handle, const char* prefix, const char* dir);

/**
 * kubo_get_logs analogue: the accumulated v2 log output since the last
 * call (drain semantics — the pool's sidecar drains every 2s into
 * ipfs-nodes.log). Process-global, no handle. Caller frees with
 * ipfs_ffi_free_string. Never NULL on success; empty string when quiet.
 */
char* ipfs_ffi_get_logs(void);

/**
 * Process-global v2 wire counters (libp2p_yamux_bw_totals): payload bytes
 * served by yamux streams, in and out. Cumulative since process start.
 * No handle — the counters are process-wide by design (#42c); any embedded
 * node's TUI/sidecar reads the same totals. Returns 1 on success.
 */
int ipfs_ffi_bw_totals(uint64_t* total_in, uint64_t* total_out);

/* ---------------------------------------------------------------------------
 * Commands (#49 phase 4)
 * --------------------------------------------------------------------------- */

/**
 * Generic in-process command dispatch — the pool's binding shape
 * (kubo_ffi_run_command_on_node): (repo_path, handle, argc, argv) with
 * argv carrying the command WITHOUT the leading "ipfs" token. Token 0 is
 * the command; token 1 becomes the sub-command for the families that
 * dispatch on one (block bootstrap config dag dht diag key object pin
 * pubsub repo routing stats swarm version); remaining tokens are positional
 * arguments. Routed through the same command processor the HTTP API uses.
 *
 * Returns the command's emitted body as a malloc'd NUL-terminated string
 * (caller frees with ipfs_ffi_free_string) — often a struct dump, not
 * plain text; not for binary content (use ipfs_ffi_unixfs_cat). NULL with
 * ipfs_ffi_last_error() on failure. repo_path is contract context; the
 * handle is the node.
 */
char* ipfs_ffi_run_command_on_node(const char* repo_path, uint64_t handle,
                                   int argc, char** argv);

/* ---------------------------------------------------------------------------
 * Tier-2 surface: pin, nostr relay/store, crawler, asmap, observed addresses
 * --------------------------------------------------------------------------- */

/* Recursive pin add of a base58 CID (with or without a leading /ipfs/).
 * 1 on success, 0 with ipfs_ffi_last_error() on failure. */
int64_t ipfs_ffi_pin_add(uint64_t handle, const char* cid_base58);

/* Start the built-in NIP-01 nostr relay on the node (config Nostr.Relay must
 * be enabled; port comes from the config). 1 started, 0 failed. */
int64_t ipfs_ffi_nostr_relay_start(uint64_t handle);

/* Export the node's nostr event store to a CAR file. 1 ok, 0 failed. */
int64_t ipfs_ffi_nostr_store_export(const char* repo_path, const char* output_car);

/* Import a CAR (written by store-export, or any node) into the repo store.
 * 1 ok, 0 failed. */
int64_t ipfs_ffi_nostr_store_import(const char* repo_path, const char* car_path);

/* Run the relay crawler. relays_file/shitlist_file/seeders may be NULL.
 * On success out_ok/out_total receive the stored/harvested counts and the
 * return is 1; 0 on failure (ipfs_ffi_last_error). seeders is a NULL-
 * terminated array of seeder sources. */
int64_t ipfs_ffi_nostr_crawl(const char* repo_path,
                             const char* relays_file,
                             const char* shitlist_file,
                             int workers,
                             long timeout_ms,
                             int fetch_online,
                             const char* const* seeders,
                             int* out_ok,
                             int* out_total);

/* Export the repo's asmap (loaded from CSV or built in-process) to a Bitcoin
 * Core binary asmap.raw file. 1 ok, 0 failed. csv_path may be NULL to use
 * the repo's existing asmap store. */
int64_t ipfs_ffi_asmap_export(const char* repo_path, const char* csv_path,
                              const char* output_raw);

/* The node's observed addresses (Identify observedAddr), newline-separated
 * and malloc'd, or NULL with ipfs_ffi_last_error() when none are known. */
char* ipfs_ffi_node_observed_addrs(uint64_t handle);
/* The node's reserved circuit (relay) addresses, newline-separated and
 * malloc'd, or NULL with ipfs_ffi_last_error() when no reservation is active. */
char* ipfs_ffi_node_circuit_addrs(uint64_t handle);

/* ---------------------------------------------------------------------------
 * Batch 3: negentropy sync + nostr hybrid routing
 * --------------------------------------------------------------------------- */

/* Negentropy (strfry) set reconciliation between the repo's nostr store and
 * one relay. filter_json is a NIP-01 filter object ({} = everything);
 * author_hex/since/kinds narrow it further (kinds is a NULL-terminated
 * array, may be NULL). fetch_missing pushes a REQ for the ids the relay
 * has that we lack and stores them; push_local publishes our extra events.
 * out_have/out_need/out_fetched/out_pushed receive the counts (any may be
 * NULL). 0 ok, -1 failed (ipfs_ffi_last_error). */
int64_t ipfs_ffi_nostr_negsync(const char* repo_path,
                               const char* relay_url,
                               const char* filter_json,
                               const char* author_hex,
                               long long since,
                               const int* kinds,
                               int fetch_missing,
                               int push_local,
                               int* out_have,
                               int* out_need,
                               int* out_fetched,
                               int* out_pushed);

/* Hybrid routing: announce a CID as a kind-30023 provider record on a relay
 * (signed with the 64-hex secp256k1 privkey), or resolve a CID back to its
 * multiaddr (malloc'd string, NULL + ipfs_ffi_last_error when not found). */
int64_t ipfs_ffi_nostr_announce_cid(const char* relay_url, const char* cid,
                                    const char* multiaddr, const char* seckey_hex);
char* ipfs_ffi_nostr_resolve_cid(const char* relay_url, const char* cid);

/* ---------------------------------------------------------------------------
 * Memory
 * --------------------------------------------------------------------------- */

void ipfs_ffi_free_buffer(uint8_t* buf);

#ifdef __cplusplus
}
#endif

#endif /* __IPFS_FFI_FFI_H__ */
