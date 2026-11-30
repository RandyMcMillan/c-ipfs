# Real-NAT / Two-Machine DCUtR Testing

The full NAT-traversal chain — autorelay RESERVE, circuit dial, DCUtR hole
punch, upgrade to a direct connection — cannot be fully tested on one machine:

- **kubo only registers `/libp2p/dcutr` once it has a public address.**
  go-libp2p's holepunch service waits for a globally-routable listen or
  identify-observed address before installing the handler
  (`p2p/protocol/holepunch/svc.go` `waitForPublicAddr` →
  `addrsManager.HolePunchAddrs()` filters with `manet.IsPublicAddr`).
  On localhost or a LAN, kubo answers `na` to the `/libp2p/dcutr` proposal —
  observed 2026-11-30; not a c-ipfs bug.
- c-ipfs has no such gate: its auto-trigger fires on any relayed connection
  (`core/dcutr.c`), so c-ipfs↔c-ipfs exercises DCUtR on a LAN.

Local coverage that already exists: the DCUtR handshake against a purpose-built
go-libp2p holepunch probe (PROTOCOL_GAPS #24), and autorelay/persistence
against Helia (`test/scripts/test_helia_interop.sh`). What remains is what this
document covers: real sockets, real NAT.

## Topology 1 — LAN, two machines (no VPS needed)

Machine 1 runs the relay (Helia headless), machine 2 runs the c-ipfs client A;
the dialer B is **kubo** — c-ipfs has no circuit-dial (hop CONNECT) client yet
(PROTOCOL_GAPS #13). The one-script wrapper is `scripts/nat-test.sh`
(`make nat-test` for usage). On a plain IPv4 LAN, kubo will not attempt DCUtR
(public-addr gate above) and the expected outcome is RESERVE + circuit
connect + ping over the relayed path. **If the LAN hands out globally
routable IPv6** (`ifconfig | grep inet6` shows a non-fe80 addr), run the dial
with PUBLIC=1: kubo gets real v4+v6 listeners, the IsPublicAddr gate passes,
and the **full DCUtR upgrade completes on the LAN** — verified 2026-11-30
against kubo 0.43.0 (c-ipfs auto-trigger → CONNECT/SYNC → simultaneous dial →
`UPGRADED TO DIRECT`).

On machine 1 (relay + dialer B):

```bash
git clone --recursive https://github.com/RandyMcMillan/c-ipfs.git
```

```bash
cd c-ipfs && make all && make helia
```

```bash
make helia-serve
```

Note the printed `peer id` and the LAN listen addr, e.g.
`/ip4/192.168.1.10/tcp/4501/p2p/<H_ID>`.

On machine 2 (client A, this is the node that autorelays):

```bash
cd c-ipfs && make all
```

```bash
IPFS_PATH=/tmp/nat_a ./main/ipfs init
```

Edit `/tmp/nat_a/config`: set `"Swarm": {"RelayClient": {"Enabled": true,
"StaticRelays": ["/ip4/192.168.1.10/tcp/4501/p2p/<H_ID>"]}}`, then:

```bash
IPFS_PATH=/tmp/nat_a DEBUG_relay=true DEBUG_dcutr=true ./main/ipfs daemon
```

Wait for `autorelay: RESERVED on <H_ID>`.

Back on machine 1 (dialer B, kubo), dial A through the relay:

```bash
KUBO=/path/to/kubo/ipfs ./scripts/nat-test.sh dial /ip4/192.168.1.10/tcp/4501/p2p/<H_ID>/p2p-circuit/p2p/<A_ID>
```

With the IPv6 upgrade path:

```bash
PUBLIC=1 KUBO=/path/to/kubo/ipfs ./scripts/nat-test.sh dial /ip4/192.168.1.10/tcp/4501/p2p/<H_ID>/p2p-circuit/p2p/<A_ID>
```

Success markers in the daemons' logs (either side may initiate):

```text
dcutr: CONNECT from <peer> with N observed addr(s)
dcutr: hole punch: direct connection to <peer> established
```

## Topology 2 — real NAT with a public relay (the production scenario)

- Machine R: any VPS with a public IP — runs the Helia relay (same
  `make helia-serve` as above). Use `/ip4/<R_PUBLIC_IP>/tcp/4501/p2p/<H_ID>`.
- Machine A: c-ipfs behind your home NAT — identical setup to Topology 1's
  machine 2, pointing StaticRelays at R's public addr.
- Machine B: **kubo** (v0.43.x), ideally on a public addr too (second VPS) for
  the highest-success path. kubo with default config has hole punching on; on
  a public machine its `/libp2p/dcutr` handler registers immediately.

On machine B, dial A through the circuit:

```bash
ipfs swarm connect /ip4/<R_PUBLIC_IP>/tcp/4501/p2p/<H_ID>/p2p-circuit/p2p/<A_ID>
```

Watch the connection upgrade from relayed to direct:

```bash
ipfs swarm peers | grep <A_ID>
```

Initially it shows `.../p2p/<H_ID>/p2p-circuit/p2p/<A_ID>`; after a successful
punch (a few seconds) it shows a direct `/ip4/<addr>/tcp/<port>/p2p/<A_ID>`.
Confirm traffic flows over the direct path:

```bash
ipfs ping <A_ID>
```

On machine A, success looks like:

```text
dcutr: CONNECT from <B_ID> with N observed addr(s)
dcutr: hole punch: direct connection to <B_ID> established
```

## What to collect if it does not upgrade

- Machine A daemon log with `DEBUG_relay=true DEBUG_dcutr=true` (add
  `DEBUG_yamux=true` if the connection drops).
- Machine B: `ipfs swarm peers` output over ~30 s, and
  `GOLOG_LOG_LEVEL=debug ipfs daemon` output filtered to `holepunch`.
- Both nodes' `id` output (protocols list — check `/libp2p/dcutr` is present
  on the kubo side; if absent, kubo has no public addr yet — see the gate
  above).

## Known limitations going in

- c-ipfs advertises its configured listen addrs in DCUtR CONNECT, not yet its
  identify-observed public addr (PROTOCOL_GAPS #24 "still to build"). Behind
  NAT, the addrs c-ipfs sends are LAN addrs — undialable from outside — so the
  punch succeeds when the OTHER side's addrs are dialable and c-ipfs performs
  the outbound dial. Prefer kubo-on-public (Topology 2 as written).
- c-ipfs does not yet drop the relayed connection after the upgrade (#24);
  both connections coexist. Verify the direct one exists and carries pings.
- Both-behind-NAT (symmetric NAT on either side) may legitimately fail — that
  is expected DCUtR behavior, not a bug; fall back to the relay.
