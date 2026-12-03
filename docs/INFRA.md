# Infrastructure — public node + DNS

State as of 2026-12-03. Everything here is drivable from this repo's scripts
plus two API credentials in the macOS keychain.

## Public node

`node.gnostr.org` — DigitalOcean droplet `626002492` (syd1, s-1vcpu-2gb,
ubuntu-24.04, IPv6):

- IPv4 `209.38.92.146`, IPv6 `2400:6180:10:200::fd5a:7000`
- swarm `/ip4/209.38.92.146/tcp/4001` (circuit-relay hop + DCUtR + identify)
- gateway `http://209.38.92.146:8080` (`/ipfs/`, incl. raw-CID fast path)
- NIP-01 nostr relay `ws://209.38.92.146:7777` (Nostr.Relay.Enabled)
- systemd unit `c-ipfs.service` (IPFS_PATH=/root/.c-ipfs, restart=always)
- deploy cron every 15 min: pull master → serial `make all` (the -j8
  nostril/sha256.o race) → restart on change; log `/var/log/c-ipfs-deploy.log`

Lifecycle: `scripts/do-public-node.sh` (create/provision/verify/ssh/destroy;
TOKEN from keychain `digital-ocean-shared-api-key`).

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

## Credentials map (keychain)

- `digital-ocean-shared-api-key` — DO API (droplets + the inert DO DNS zone)
- `gandi-api-key` — Gandi LiveDNS + registrar (works)
- the 40-char `*gandi*` PATs — dead, do not use
