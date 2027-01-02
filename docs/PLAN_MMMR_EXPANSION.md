# PLAN_MMMR_EXPANSION — multi-region testing, internet snapshots, bench syndication, CLI docs

Status: proposed 2026-12-12. Builds on `scripts/do-fleet.sh` (all 11
`s-1vcpu-1gb` DO regions), `docs/PLAN_RELAY_SWARM.md`,
`docs/PLAN_NOSTR_CRAWLER.md`, and `docs/INFRA.md` (standing decentralization
policy: every centralized convenience ships with its decentralized twin).

## 1. Multi-machine / multi-region (MM/MR) testing expansion

Today MM/MR covers BPro (macOS arm64), M1 (macOS arm64 + Rosetta x86_64),
Intel (`DeepSpaceX86.local`, macOS x86_64), `syd1` (`209.38.92.146`), and
burst 3-region DO fleets (`syd1,fra1,nyc3`). Gaps: Linux ARM64 native,
real CGNAT / residential NAT, IPv6-only paths, lossy/loss-partitioned WANs,
and non-DO ASNs.

### 1a. Accounts / credentials for the designer to provision

| Provider | Why | Cost | Credential to add |
| --- | --- | --- | --- |
| Oracle Cloud Always Free (`VM.Standard.A1.Flex`, `eu-frankfurt-1` / `us-ashburn-1` / `ap-sydney-1`) | Native Linux ARM64 + up to 10 TB egress/mo; permanent free MR anchor | $0 | `OCI_*` config + `~/.oci/oci_api_key.pem` |
| Hetzner Cloud (`cax11` ARM64 / `cx22` x86_64, `fsn1`/`nbg1`/`hel1`/`ash`) | Cheap EU + US ARM64/x86_64 outside DO AS14061 | ~€3–4/mo per node | `HCLOUD_TOKEN` in keychain `hetzner-api-key` |
| Tailscale (free personal plan) | Private overlay, CGNAT traversal, DERP relay fallback, ACL-isolated test mesh | $0 (≤100 devices) | `TS_AUTHKEY` (ephemeral, tagged `tag:c-ipfs-test`) |
| Secondary DO team or GCP/AWS free tier | Region-quota headroom + independent control plane | optional | separate `TOKEN` profile (`DO_TOKEN_ALT`) |

### 1b. `do-fleet.sh` → provider-neutral fleet options

Keep `scripts/do-fleet.sh` as the entry point; add a provider backend and
topology flags without breaking existing invocations:

```bash
scripts/do-fleet.sh up
scripts/do-fleet.sh up --provider hetzner --size cax11 --regions fsn1,nbg1,ash
scripts/do-fleet.sh up --topology mesh --netem "delay=80ms jitter=20ms loss=0.5%"
scripts/do-fleet.sh up --topology partition --groups "nyc1,syd1|fra1,sgp1"
scripts/do-fleet.sh heal
scripts/do-fleet.sh down
```

- `--provider do|hetzner|oci|docker`: `docker` runs N isolated
  `linux/amd64` + `linux/arm64` containers on the local host for PR-fast
  MM without cloud spend.
- `--topology star|ring|mesh|partition`: star/ring/mesh configure
  `swarm connect` edges; `partition` installs `iptables`/`nft` DROP rules
  between `--groups`, runs gossipsub/DHT/IPNS during the split, then
  `heal` removes the rules and asserts reconvergence + zero message loss
  beyond the partition window.
- `--netem "<tc netem args>"`: applies `tc qdisc add dev eth0 root netem ...`
  on fleet members (latency, jitter, loss, reorder, rate cap) so Bitswap,
  Fractal XOR repair, yamux flow control, and DHT deadlines are tested
  under impaired WAN conditions rather than ideal DO backbone links.
- `--arch amd64|arm64|mixed`: selects ARM64 images where the provider
  offers them; gates `cipfs-sys` `build.rs` and the C `asmap`/varint
  paths on native Linux ARM64.
- `--tailscale`: joins each droplet to the ephemeral tailnet; MM tests
  then dial both public IPv4 and tailnet IPv6 (`100.x` / `fd7a:...`).

### 1c. Real NAT / CGNAT / IPv6 gates

- M1 or a spare node on a phone hotspot / CGNAT connection (no inbound
  port mapping) runs `test/scripts/test_nat_triangle.sh` against `syd1`
  (relay hop) + BPro (public/UPnP) to exercise DCUtR hole punching for real.
- IPv6-only droplet (`ipv6_only` on DO/Hetzner) verifies `/ip6/.../tcp/4001`,
  `/ip6/.../udp/4001/quic-v1`, DNS64/NAT64 fallback, and wss dial.

**Gate:** a single `make mm-matrix FLEET=...` target that runs comms,
fractal, git-remote, watch-topic, Bitswap stranger fetch, and partition
healing across the selected fleet, emitting a machine-readable report (§3).

## 2. Distributed asmap / crawler internet snapshots over MM/MR

Today `syd1` runs `nostr crawl` hourly (`:23`) and `--export --publish`
daily (`00:41`) from one vantage point (Team Cymru DNS → `asmap.json`).
One vantage point cannot distinguish a dead relay from regional filtering,
and Cymru DNS is a centralized lookup.

### Phase A — multi-vantage crawl workers
- Run `c-ipfs nostr crawl --workers 8 --export` on 3–5 MR anchors
  (`syd1` APAC, `fra1` EU, `nyc3` US-East, `sgp1` SEA, `blr1` India).
- Record per-relay observations per vantage: `{region, observer_asn, rtt_ms,
  tls_ok, nip11_supported_nips, req_ok, events_seen, error_class}`.
- Each worker writes its signed catalog to a CAR (`ipfs dag export`),
  `ipfs add`s it, and publishes a signed Nostr event carrying the root CID
  (kind 1064 + `["vantage", "<region>"]`, `["asmap-epoch", "<date>"]`).

### Phase B — deterministic merged snapshot
- A merge step (any node, not a privileged server) fetches all vantage CARs
  for an epoch, verifies each signature, and merges deterministically
  (sorted relay URL → per-vantage observation map).
- Emits:
  1. `crawl-snapshot.json` + `crawl-snapshot.car` (content-addressed).
  2. Full-Internet `asmap.raw` (Bitcoin Core binary format, already
     byte-compatible in `nostr/asmap.c`) built from a clean-room C MRT/VRP
     parser (`--refresh-asmap` fetching RouteViews/RIPE RIS or RPKI VRP).
  3. Cross-region health classification: `global-up`, `global-down`,
     `regional-block` (up in ≥1 ASN, unreachable in ≥1 other ASN),
     `shadow-drop` (accepts EVENT but readback REQ misses).

### Phase C — decentralized distribution
- Publish the merged snapshot root under a dedicated IPNS key
  (`/ipns/<crawler-key>`) and as a NIP-33 replaceable Nostr event
  (`kind 30078`, `d=c-ipfs-internet-snapshot`).
- Mirror `asmap.raw` + `crawl-snapshot.json` to GitHub Pages
  (`https://randymcmillan.github.io/c-ipfs/asmap/`) as a convenience; the
  CID + Nostr signature remain the source of truth.
- Feed `--healthy-set N` relay selection and swarm peer ASN-diversity
  scoring from the local `asmap.raw` trie.

**Gate:** `test/scripts/test_crawl_mr_snapshot.sh` runs two crawlers in
different network namespaces/regions, merges their CARs, verifies
byte-identical merged output on BPro and M1, and resolves the snapshot via
IPNS + Nostr readback.

## 3. Syndicating MM/MR benchmarks over Nostr + IPFS

Today `bench_fractal_vs_ipfs.sh`, MM gates, and CI print to stdout/logs;
`scripts/nostr_test_report.sh --publish` announces pass/fail counts but does
not anchor structured benchmark data in IPFS. Nothing yet publishes
comparable, signed, historical MM/MR measurements.

### Design: content-addressed result + signed Nostr pointer
1. **Schema (`c-ipfs/bench/v1`):** canonical JSON (sorted keys, no floats
   with locale drift) written per run:
   `{schema, commit, version, os, arch, provider, topology, netem,
   vantage_a, vantage_b, rtt_ms, protocol, payload_bytes, duration_ms,
   throughput_bps, round_trips, repair_ratio, sha256, gate_passed}`.
2. **IPFS anchor:** `ipfs add --cid-version=1 bench.json` (plus optional
   CAR of artifacts: netem config, per-chunk timings, `ipfs stats bw`).
   The JSON is self-verifying via its CID and `sha256` of the transferred
   payload.
3. **Nostr syndication (dogfooding `ipfs nostr publish` / `c-gnostr`):**
   - Signed **kind 1064** event per run with tags:
     `["r", "https://ipfs.io/ipfs/<cid>"]`, `["cid", "<cid>"]`,
     `["protocol", "fractal-xor|bitswap-1.2.0|car-nostr|git-remote"]`,
     `["arch", "darwin_arm64->linux_amd64"]`, `["t", "c-ipfs-bench"]`.
   - Signed **NIP-33 kind 30078** (`d=c-ipfs-bench-latest-<arch>-<protocol>`)
     so dashboards/subscribers always resolve the latest verified run.
   - Optional **Blossom (BUD-01/02)** upload of bulky artifacts with
     NIP-98 auth (`Authorization: Nostr <base64-kind-27235>`).
4. **Tooling:** `scripts/bench_publish.sh <bench.json>` (uses `./main/ipfs`
   or `cipfs`) wired as an opt-in `--publish` flag on `do-fleet.sh run` and
   `bench_fractal_vs_ipfs.sh`; a small static page under `docs/` fetches
   the latest NIP-33 events from our relay + resolves CIDs over the gateway
   to chart throughput/latency trends across releases.

**Gate:** `test/scripts/test_bench_syndication.sh` runs a loopback + MR
bench, publishes to `ws://209.38.92.146:7777`, fetches the event back from
an independent relay client, resolves the CID via Bitswap from a third
node, and verifies signature + payload SHA-256.

## 4. Shell completions + man pages

Both CLI surfaces have a single source of truth we can generate from, so
completions and man pages never drift:

- **Rust (`cipfs`, `cgnostr`, `cipfswatch`, `cipfs-tui`):** add
  `clap_complete` + `clap_mangen` and hidden/dev verbs:
  `cipfs completions <bash|zsh|fish|elvish|powershell>` and
  `cipfs man [output-dir]`. Also generate at release time in
  `.github/workflows/release.yml` and `Cargo.mk` (`make -C rust cli-docs`).
- **C (`c-ipfs`, `ipfswatch`, `c-gnostr`):** add
  `c-ipfs help completions <bash|zsh|fish>` and
  `c-ipfs help man [output-dir]`, generated by walking the existing
  `commands/command.c` registry (names, descriptions, options, arguments).
- **Install/package:** `make install` installs into
  `$(PREFIX)/share/bash-completion/completions/`,
  `$(PREFIX)/share/zsh/site-functions/`,
  `$(PREFIX)/share/fish/vendor_completions.d/`, and `$(PREFIX)/share/man/man1/`;
  release tarballs ship the same `share/` tree; Homebrew formula installs
  them via `bash_completion.install`, `zsh_completion.install`,
  `fish_completion.install`, and `man1.install`.
- **Gate:** `test/scripts/test_cli_completions.sh` sources the bash
  completion in a clean subshell, asserts top-level verbs match
  `c-ipfs help`, and checks `man -l share/man/man1/c-ipfs.1` renders.

## Build order

1. `do-fleet.sh --provider docker` + `--netem` + `--topology partition` (no
   new accounts needed; immediate protocol value).
2. `scripts/bench_publish.sh` + `c-ipfs/bench/v1` schema (uses existing
   Nostr + IPFS verbs).
3. Multi-vantage crawl CAR merge + IPNS/Nostr snapshot publish.
4. Shell completions + man pages (Rust first, then C registry walker).
5. Oracle Always Free ARM64 + Hetzner + Tailscale providers as accounts
   come online.

## Shakedown findings (2027-01-02, test_dynamic_churn.sh first full run)

- **Dynamic topology heals**: 7-phase churn (3→+3→+3→−2→+3→−5→+2) completed;
  swarm mesh re-formed after every mutation (peer counts 2–12 across up to 10
  regions), cross-region bitswap byte-exact at EVERY phase, nostr relay
  matrix green at every size. CI-visible twins: scripts/do-standing.sh +
  test/mmr-fleet.env + mmr-rendezvous.yml.
- **FINDING: fleet-originated pubsub does not propagate** — messages
  published via /api/v0/pubsub/pub ON a fleet node never reach other fleet
  nodes' subscribers, 7/7 phases, while an outside-dialed publisher's
  message DID deliver the same day. Direction/topology-dependent gossipsub
  forwarding bug; reproducible on demand with the churn script.
- **FINDING: WAN bitswap fetch via the standing fleet** — M1 (0.7.1, release)
  connected + identified to standing nodes with the block provably pinned:
  /cat returns empty/error. But churn-internal fleet↔fleet fetches are
  byte-exact. Open isolating variable: the standing nodes' RESERVED (anchor)
  IPs vs the churn nodes' direct IPs. Next probe: fetch a churn node over
  its direct IP from M1.
- **Cost incident**: do-fleet.sh `down` only destroys state-file entries —
  14 orphans accumulated across runs and were deleted via direct API. The
  churn script now tears down by tag; do-fleet.sh needs the same fix.
