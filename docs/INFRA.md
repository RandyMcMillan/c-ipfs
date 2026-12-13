# Infrastructure — public node + DNS

State as of 2026-12-12. Everything here is drivable from this repo's scripts
plus two API credentials in the macOS keychain.

## Decentralization posture (standing policy)

DNS and the public node are **contained conveniences, not foundations**.
The rules that keep the centralizing force minimal:

1. **The name layer stays thin.** The Gandi zone holds only what humans and
   bootstrapping need: A/AAAA for `node`/`relay`, `_dnsaddr.node` (dial-by-
   name), `_dnslink` (content alias). Nothing else. No per-release DNS edits
   once the IPNS form lands (rule 4) — records change when infrastructure
   moves, not when content does.
2. **Canonical references are CIDs and IPNS names — never DNS names.**
   Release notes, `make selfhost` output, and the signed nostr kind-1064
   announcements cite CIDs. A DNS name is a convenience alias for humans; it
   may break, move, or be seized without affecting verification, because
   verification is content-addressed and signature-checked end to end.
3. **A CID is only DNS-published once it is multi-seeded.** `_dnslink` may
   point at a root only when at least the public node serves it (site-mirror
   cron); target N≥3 independent seeders (node + MBPro + M1 + CI). One
   seeder is a bottleneck; N seeders make the DNS record a pointer at a
   crowd, not at a machine.
4. **Every centralized convenience ships with its decentralized twin.**
   DNSLink ↔ IPNS (`name publish` + IPNS-over-pubsub, #11/#17c): the target
   end-state is `_dnslink = dnslink=/ipns/<key>` — a STATIC TXT (name→key
   binding set once) with all mutability flowing through IPNS, where our
   nodes, the DHT, and pubsub do the work. gh-pages origin ↔ CAR mirror on
   the node. Single relay ↔ the multi-relay nostr design (#37).
5. **The public node is cattle.** `scripts/do-public-node.sh` reproduces it
   from nothing in ~40 min; nothing on it is authoritative (the site mirror
   re-imports from the repo.car, content is re-fetchable by CID). Losing the
   droplet costs the peer id referenced in DNS/`DO_NAT_RELAY_PEER` — a
   documented re-provision event, not a disaster.
6. **Authenticity never depends on DNS.** A DNS attacker can redirect a
   name; they cannot forge content under a CID or a signature. Anything that
   must be trusted (releases) is verified by CID + nostr signature, with DNS
   entirely out of the trust path.

## Public node

`node.gnostr.org` — DigitalOcean droplet `626002492` (syd1, s-1vcpu-2gb,
ubuntu-24.04, IPv6):

- IPv4 `209.38.92.146`, IPv6 `2400:6180:10:200::fd5a:7000`
- swarm `/ip4/209.38.92.146/tcp/4001` (circuit-relay hop + DCUtR + identify)
- gateway `http://209.38.92.146:8080` (`/ipfs/`, incl. raw-CID fast path)
- NIP-01 nostr relay `ws://209.38.92.146:7777` (Nostr.Relay.Enabled)
- systemd unit `c-ipfs.service` (IPFS_PATH=/root/.c-ipfs, restart=always);
  since v0.1.56 the unit runs the RELEASE artifact via a drop-in
  (`/etc/systemd/system/c-ipfs.service.d/override.conf` →
  `/opt/c-ipfs/current/bin/c-ipfs daemon`, `current` symlinks the versioned
  `/opt/c-ipfs/c-ipfs_<ver>_linux_amd64/`). The old deploy cron (pull
  master → `make all` → restart) is retired — releases are the deploy unit
  now; the `/root/c-ipfs` checkout stays as the fallback/debug build tree.

  **Self-convergence (`/root/deploy.sh`, cron `*/15 * * * *`, log
  `/var/log/c-ipfs-deploy.log`):** queries the 10 newest GitHub releases and
  deploys the newest non-draft, non-prerelease release that actually carries
  `c-ipfs_<ver>_linux_amd64.tar.gz`. Releases whose `Release` workflow failed
  (e.g. unpushed `c-libp2p`/`c-multiaddr` submodule commits) have an empty
  asset list and are skipped, so a broken tag never wedges the droplet or
  flaps the service. On a version change it downloads the tarball into
  `/opt/c-ipfs/<ver>`, atomically retargets `/opt/c-ipfs/current`, and runs
  `systemctl restart c-ipfs`. Verify convergence after every release with:

  ```bash
  ssh root@209.38.92.146 'readlink -f /opt/c-ipfs/current; /opt/c-ipfs/current/bin/c-ipfs version | head -n1; systemctl is-active c-ipfs'
  ```

Lifecycle: `scripts/do-public-node.sh` (create/provision/verify/ssh/destroy;
TOKEN from keychain `digital-ocean-shared-api-key`). `provision` installs the
tracked ops bundle in `scripts/droplet/` via `scripts/droplet/install.sh`:

- `deploy.sh` → `/root/deploy.sh` (15-min release self-convergence)
- `site-mirror.sh` → `/root/site-mirror.sh` (hourly gh-pages `repo.car` import
  via `/opt/c-ipfs/current/bin/c-ipfs`)
- `relays.yml` → `/root/relays.yml` (hourly/daily `nostr crawl` seed set)
- `c-ipfs.service` + `c-ipfs-release-override.conf` → systemd unit + drop-in
- `crontab` → the four managed cron entries (merged without touching unrelated
  entries)

To converge a live droplet after editing those files, copy `scripts/droplet/`
to the host and run `bash install.sh` as root (idempotent; safe on `syd1`).

## DNS — gnostr.org

**Gandi is authoritative** (delegation fixed 2026-12-03: the domain had a
split delegation — 3 Gandi + 3 DigitalOcean nameservers with DIVERGED zones,
so names like `archive.gnostr.org` resolved only ~50% of the time). The zones
were merged into Gandi (superset: Gandi's mail/PKA/challenge records + the
DO-only CNAMEs `archive gnostr gnostr-web crud opendyslexic command
workspace`) and the registry delegation now lists only the three Gandi NS.

Key records:

- `node.gnostr.org` A/AAAA → the public node (replaced an old
  `node CNAME → webredir.gandi.net` that hijacked the name)
- `relay.gnostr.org` A/AAAA → the public node
- `_dnsaddr.node.gnostr.org` TXT → `dnsaddr=` multiaddrs (v4+v6) for
  `/dnsaddr/node.gnostr.org/p2p/<PEER>` dial-by-name
- `_dnslink.gnostr.org` TXT → `dnslink=/ipfs/<site-root>` — the gh-pages
  mirror root. Currently updated by hand on redeploys; target state per the
  posture rules: static `dnslink=/ipns/<key>` with IPNS carrying mutability
  (blocked on the name/publish DHT-blocking fix), plus a deploy-workflow
  step to automate whichever form is live
- `*.gnostr.org` site CNAMEs → `gnostr-org.github.io` (both the Gandi and
  the formerly-DO-only sets)

API access: keychain `gandi-api-key` (classic all-access Gandi API key,
`Authorization: Apikey`). NOTE: several stale 40-char PATs sit in the
keychain (`gandi-dns-api-key`, `gnostr-org-gandi-dns-api`,
`gnostr-org-gandi-full-access`, `randymcmillan-gandi-full-access`) — Gandi
returns 403 for unknown keys, so they are all dead; only `gandi-api-key`
works. The DigitalOcean zone still exists in the DO account but is inert
once the delegation propagates.

Dynamic DNS for the home machines (dynamic IP): the
`gandi-live-dns-rust` fork (../gandi-live-dns-rust) can maintain
per-machine names in this zone with the working key — not yet set up.

## Workflows

- `.github/workflows/nat-dcutr.yml` — nightly 06:41 UTC + dispatch. GH
  runner = NAT'd client → reserves on the public node → ephemeral kubo
  dialer droplet (`do-nat-test.sh dialtest`) circuit-dials it → DCUtR must
  upgrade to a direct connection. Needs `secrets.DO_API_TOKEN` (set) and
  `vars.DO_NAT_RELAY_IP` (set) / `vars.DO_NAT_RELAY_PEER` (set after the
  node's first verify).

## Multi-region (MR) test fleets

`scripts/do-fleet.sh` spins up tagged burst droplets across all 11
`s-1vcpu-1gb` regions (`nyc1,nyc2,nyc3,sfo2,tor1,lon1,ams3,fra1,syd1,sgp1,blr1`)
and runs scripts across them; `down` destroys by tag.

```bash
export TOKEN="$(security find-generic-password -s digital-ocean-shared-api-key -w)"
scripts/do-fleet.sh regions
scripts/do-fleet.sh up
scripts/do-fleet.sh deploy
scripts/do-fleet.sh down
```

Expansion plan (additional providers/accounts, `tc netem` + partition
topologies, distributed asmap/crawler snapshots, Nostr+IPFS benchmark
syndication, shell completions + man pages):
`docs/PLAN_MMMR_EXPANSION.md`.

## Self-hosted macOS runners (M1 + Intel, opt-in dispatch)

`.github/workflows/ci.yml` exposes two `workflow_dispatch` booleans —
`selfhosted_m1` (labels `self-hosted,macOS,ARM64,m1`) and
`selfhosted_intel` (labels `self-hosted,macOS,X64,intel`) — that run the
`HAS_LSQUIC=true` build, smoke test, and full C `test_ipfs` suite on the
local Macs. They are strictly dispatch-only: pushes and pull requests never
schedule work on local machines, so an asleep Mac never stalls CI.

One-time registration (from BPro; uses local `gh` auth to mint short-lived
registration tokens, verifies the `actions/runner` tarball SHA-256, installs
into `~/actions-runner-c-ipfs` on each Mac, and starts launchd or a detached
`run.sh`):

```bash
scripts/gh-runner-setup.sh all
```

Both runners (`DeepSpaceM1-c-ipfs` and `DeepSpaceX86-c-ipfs`, installed via
launchd in `~/actions-runner-c-ipfs`) are registered and online as of
2026-12-12.

Prerequisites on each Mac: Homebrew, `git`, `curl`, `python3` (Xcode Command
Line Tools). `install-build-deps` installs `libtool`, `autoconf`, `automake`,
`coreutils`, and `cmake` via `brew`.

Trigger a run with local runners (either flag can be used alone):

```bash
gh workflow run ci.yml -f selfhosted_m1=true -f selfhosted_intel=true
```

```bash
gh workflow run ci.yml -f macos_build=true -f selfhosted_m1=true
```

## Credentials map (keychain)

- `digital-ocean-shared-api-key` — DO API (droplets + the inert DO DNS zone)
- `gandi-api-key` — Gandi LiveDNS + registrar (works)
- the 40-char `*gandi*` PATs — dead, do not use
