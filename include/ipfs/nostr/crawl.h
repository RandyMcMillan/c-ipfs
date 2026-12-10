#pragma once

/**
 * Nostr relay crawler — PHASE 1: relay-set + NIP-11 harvest.
 *
 * See docs/PLAN_NOSTR_CRAWLER.md. Maintains a relay set (built-in seed or a
 * gnostr-shaped relays.yml via --relays), fetches each relay's NIP-11
 * relay-information document over HTTP(S) (curl, thread pool for
 * concurrency), parses it with the vendored jsmn tokenizer into c-libnostr's
 * nostr_relay_info_t document, and persists a JSON record per relay into an
 * LMDB catalog at <repo>/nostr/crawl keyed crawl/relay/<url> (idempotent
 * overwrite). `--report` renders the persisted catalog instead of crawling.
 */

/**
 * Crawl the relay set and store the harvested NIP-11 catalog.
 * @param repo_path repo home (IPFS_PATH); the catalog lives at
 *                  <repo_path>/nostr/crawl and is created if missing
 * @param relays_file optional flat relay list (gnostr relays.yml shape:
 *                    one ws(s)/http(s) URL per line, '#' comments); NULL
 *                    selects the built-in seed set
 * @param shitlist_file optional denylist (gnostr shitlist.yaml shape);
 *                    any relay URL containing a listed entry is skipped;
 *                    NULL = no filtering
 * @param workers thread-pool size (clamped to 1..32; default 8)
 * @param timeout_ms per-relay curl timeout (default 5000)
 * @param fetch_online nonzero to merge the online bootstrap lists (bitchat
 *        CSV + sesseor TXT) when relays_file is NULL
 * @param out_ok/out_total optional outcome counts (relays stored / attempted)
 * @param seeders/nseeders optional --seeder sources (local file, http(s)
 *        relays.json/relays.yaml, or ws(s) Nostr relay queried for kinds
 *        10002/30166/10166); merged after built-in/repo seeds
 * @returns 1 when at least one relay document was fetched and stored, 0 otherwise
 */
int ipfs_nostr_crawl_run(const char* repo_path,
                         const char* relays_file,
                         const char* shitlist_file,
                         int workers,
                         long timeout_ms,
                         int fetch_online,
                         int* out_ok,
                         int* out_total,
                         const char* const* seeders,
                         int nseeders);

/**
 * Print the persisted crawl catalog (url, software, name, age) to stdout.
 * @param repo_path repo home (IPFS_PATH)
 * @returns 1 when the catalog was opened, 0 otherwise
 */
int ipfs_nostr_crawl_report(const char* repo_path);

/**
 * PHASE 2 — relay discovery: stream per-relay NIP-01 REQ
 * (kinds 10002/3/1/6/30166/10166) over the thread pool, harvest r-tag relay
 * URLs, and probe new candidates with the phase-1 NIP-11 fetch (the fetch
 * is the liveness check). New relays are stored in the catalog with a
 * discovered_from field naming the relay that yielded them.
 * Harvested events are ALSO ingested into the local event store
 * (<repo>/nostr/events.jsonl via ipfs_nostr_store_put — the store verifies
 * and dedups by event id internally), with first-seen per-relay provenance
 * recorded under the crawl/provenance/<event-id> LMDB keyspace.
 * Relay set / shitlist / workers / timeout_ms: same as ipfs_nostr_crawl_run.
 * @param limit per-relay event limit (default 200, clamped 1..1000)
 * @param ingest nonzero to ingest harvested events (0 = --no-ingest)
 * @param fetch_online nonzero to merge the online bootstrap lists when
 *        relays_file is NULL
 * @param max_active cap on concurrent websocket harvest relays (default 50);
 *        relays beyond the cap are still NIP-11 probed if not yet cataloged
 * @param out_new/out_candidates optional counts (relays stored / harvested)
 * @param seeders/nseeders optional --seeder sources (same as ipfs_nostr_crawl_run)
 * @returns 1 when ≥1 new relay was probed+stored, or the harvest completed
 *          with nothing new to probe; 0 on operational failure or when
 *          candidates were found but every probe failed
 */
int ipfs_nostr_crawl_discover(const char* repo_path,
                              const char* relays_file,
                              const char* shitlist_file,
                              int workers,
                              long timeout_ms,
                              int limit,
                              int ingest,
                              int fetch_online,
                              int max_active,
                              int* out_new,
                              int* out_candidates,
                              const char* const* seeders,
                              int nseeders);

/**
 * Parse one bootstrap-list line (YAML "- url", CSV "url,...", bare host, or
 * ws(s):// URL) into a canonical dedupable relay URL, rejecting private/CGNAT
 * IPv4 hosts (gnostr relay_io semantics). Returns 1 on success.
 */
int crawl_parse_relay_line(const char* line, char* out, size_t out_size);

/**
 * Classify a NIP-11 probe outcome (CURLcode as int + HTTP status) into a
 * short stable token: "" (ok), "auth" (401/402/403/407), "gone" (404/410/451),
 * "rate-limit" (429), "server" (5xx), "http", "dns", "tls", "timeout", or
 * "network". Persisted as "last_error" in the catalog and shown in PROBE.
 */
const char* crawl_classify_probe(int curl_code, long http_status);

/**
 * Parse a seeder payload into a deduplicated list of canonical relay URLs.
 * Accepts relays.json ({"relays":[{"url":...}]} or {"urls":[...]}), signed
 * NIP-65/NIP-66 event JSON (["r"|"d", url] tags), {"relays":{"url":{...}}},
 * or flat YAML/CSV/host-per-line text. Private/CGNAT IPv4 hosts are rejected.
 * @param out_urls malloc'd array of malloc'd strings (caller frees via
 *        ipfs_nostr_crawl_free_string_list); NULL when count is 0
 * @param out_count number of URLs returned
 * @returns 1 on parseable input (even if 0 URLs found), 0 on bad arguments
 */
int ipfs_nostr_crawl_parse_seed_text(const char* text, size_t len,
                                     char*** out_urls, size_t* out_count);

void ipfs_nostr_crawl_free_string_list(char** urls, size_t count);

/**
 * Fetch a --seeder source: ws(s):// (NIP-01 REQ kinds 10002/30166/10166),
 * http(s):// (GET relays.json / relays.yaml / gateway /ipns/...), or a local
 * file path. Returns 1 on successful fetch+parse (0 URLs is still success).
 */
int ipfs_nostr_crawl_fetch_seeder(const char* source, char*** out_urls, size_t* out_count);

/**
 * Render the persisted catalog (scores included) as the relay-directory
 * JSON document: {"generated_at":...,"relays":[...]}. Import/CAR/IPNS
 * machinery consumes this from the CLI (cmd/ipfs/crawl_export.c) where the
 * node-side headers compile without the c-libnostr include collision.
 * @param repo_path repo home (IPFS_PATH)
 * @returns malloc'd JSON (caller frees), NULL when the catalog is missing
 *          or empty
 */
char* ipfs_nostr_crawl_catalog_json(const char* repo_path);
