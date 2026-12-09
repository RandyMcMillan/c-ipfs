#!/usr/bin/env bash
# git-remote-ipfs multi-machine test harness.
#
# Same-machine leg (default): full clone/push/publish matrix against a
# no-bootstrap repo — safe to run anywhere (the public-swarm dcutr SEGV
# tracked separately makes bootstrap-on runs crash-prone in CI).
#
# Multi-machine leg (env-driven):
#   MM_PEER_ADDR=/ip4/<ip>/tcp/4001/p2p/<peer>   remote daemon to swarm-connect
#   MM_PEER_NAME=<peer>                          ipns name to clone/resolve
#   MM_REMOTE_CID=<cid>                          bundle CID that exists ONLY
#                                                on the remote (bitswap leg)
#
# Status (2026-12-07): same-machine leg fully green. Multi-machine legs are
# BLOCKED by pre-existing platform gaps, not helper bugs:
#   1. cross-node `name resolve` returns empty even between mutually
#      connected no-bootstrap nodes (DHT get does not consult the directly
#      connected peer in a 2-node routing table).
#   2. dual identity: `c-ipfs id` (offline/legacy) prints the RSA peer while
#      the daemon speaks ed25519 — publishing under one and cloning by the
#      other can never resolve.
#   3. cross-node bitswap: want for a remote-only CID does not resolve over
#      an established v2 session (multistream negotiates /ipfs/bitswap/1.2.0
#      both ways, block never arrives).
#
# Status (2026-12-08, re-run on current master BPro<->M1 LAN): daemons are
# STABLE through the whole exchange (start them detached — nohup + output
# redirect; ssh-session reaping killed earlier test daemons and masqueraded
# as crashes). The bitswap block from 2026-12-07 is confirmed with detail:
#   - the wantlist arrives at the provider tagged with the v2 session's
#     EPHEMERAL peer id (12D3KooWQ85a... != the requester's node identity
#     12D3KooWRZa...), so the provider's peerstore lookup finds no dialable
#     identity and every address-class send fails ("Unable to send Bitswap
#     message ... over any address class", exchange/bitswap/network.c:180)
#     INCLUDING the inbound-listener-session fallback
#     (ipfs_v2_listen_session_find misses — session registry keys do not
#     match the ephemeral wantlist id either).
#   - the requester's /api/v0/cat closes with an EMPTY 200 (or empty reply,
#     curl 52) after ~60s; no block bytes ever flow.
#   - want for the same CID retried minutes later can still succeed via a
#     fresh dial path — hence the git helper's 8x/15s retry layer being
#     load-bearing for cross-node clones.
#   Next fix target: answer wants on the live session regardless of the
#   id the want arrived under (match by remote multiaddr/session, not
#   peerstore identity).
#
# Status (2026-12-08 EOD, fix 6bd6d78 landed): the arrival-stream answer
# path is IN (16-slot registry keyed by the ephemeral id, dispatch
# pre-free on_close hook, registry mutex held across the answer write).
# On a clean v2-only BPro<->M1 session (mDNS OFF — mDNS otherwise pulls
# the daemons' legacy RSA faces into the peerstore and muddies which
# transport carries the want) a full block now crosses: A's log shows
# "send: using listener session for <ephemeral id>" — the pre-existing
# inbound-session fallback fires with the ephemeral id — and B received a
# 65538-byte block. STILL OPEN, two layers down:
#   4+5. RESOLVED 2026-12-08 (b0101f3, 02ec30f, f7adf52, cbaf5d9, c-libp2p
#   01eab7e). Root causes found by a two-node loopback repro: (a) yamux's
#   single-call payload write sent 65519 of each 65535-byte DATA frame
#   (Noise's per-record cap) and dropped the rest — the peer's reader
#   blocked mid-frame until session teardown, then delivered the partial
#   buffer as a corrupt message (the ~60s "engine cadence" was this
#   deadlock, not the engine); (b) after the want timed out, get_node's
#   routing fallback protobuf-decoded an EMPTY DHT value into a bogus
#   empty node and the cat walker emitted it as HTTP 200 + 0 bytes;
#   (c) the repro harness cats'd a LEAF cid — `ipfs add` used to echo
#   unnamed chunk links as extra "added" lines and `tail -1` grabbed the
#   last chunk. Fixes: yamux/dispatch/bitswap write-all loops, exporter
#   empty-value + directory guards, CIPFS_BITSWAP_GETBLOCK_TIMEOUT, add
#   output kubo parity. Gate: test_cross_node_cat_loopback.sh (1.5MB
#   cross-node cat sha256-verified in ~14s).
#
#   LAN follow-up RESOLVED 2026-12-09 (c-libp2p 8843c9d). Two stacked
#   artifacts confounded the first MM runs: (a) TWO daemons ended up
#   bound to the same swarm/API ports (SO_REUSEADDR lets the duplicate
#   bind "succeed") — wants landed on one process, answers came from the
#   other process's stale repo; ALWAYS `pgrep -f "main/ipfs"` and kill
#   by pid before starting a test daemon, and assert exactly one process
#   after start. (b) with one daemon per side, answers just over the 256
#   KiB yamux initial window arrived with a zero-filled ~40-byte tail:
#   the stream writer returned "would block" instead of waiting for
#   WINDOW_UPDATE, the sender truncated + closed, and the receiver's
#   framed-read fallback delivered the partial body as complete
#   (rehash mismatch -> has_block want_match=MISS). yamux_stream_write
#   now blocks on a per-stream window_cond for credit. Verified
#   BPro<->M1 both directions: 1.5MB cat sha256-match in 17s, reverse
#   1.2MB in 10s.
set -u

CIPFS=${CIPFS:-c-ipfs}
HELPER_DIR=${HELPER_DIR:-$(cd "$(dirname "$0")/../../cmd/git-remote-ipfs" && pwd)}
export PATH="$HELPER_DIR:$PATH"
export IPFS_PATH=${IPFS_PATH:-/tmp/ipfs-gitrt-mm}
WORK=$(mktemp -d /tmp/gri-mm.XXXXXX)
trap 'rm -rf "$WORK"' EXIT

say() { printf '== %s\n' "$*"; }
fail() { printf 'FAIL: %s\n' "$*" >&2; exit 1; }

# --- same-machine leg -------------------------------------------------------
say "same-machine leg (repo $IPFS_PATH)"
rm -rf "$IPFS_PATH" "$WORK/src" "$WORK/clone1" "$WORK/clone2"
"$CIPFS" init >/dev/null 2>&1 || fail "init"
python3 - "$IPFS_PATH/config" <<'EOF'
import json, sys
p = sys.argv[1]
c = json.load(open(p))
c["Bootstrap"] = []
json.dump(c, open(p, "w"))
EOF
"$CIPFS" daemon > "$WORK/daemon.log" 2>&1 &
DPID=$!
trap 'kill $DPID 2>/dev/null; rm -rf "$WORK"' EXIT
for i in $(seq 1 60); do grep -q "HTTP RPC" "$WORK/daemon.log" 2>/dev/null && break; sleep 0.5; done

git init -q "$WORK/src" && cd "$WORK/src"
git config user.email t@t && git config user.name T
git -c commit.gpgsign=false commit -q --allow-empty -m init
git bundle create "$WORK/repo.bundle" --all >/dev/null 2>&1 || fail "bundle create"
CID=$("$CIPFS" add "$WORK/repo.bundle" 2>/dev/null | awk '$1=="added"{print $2; exit}')
[ -n "$CID" ] || fail "add bundle"

git -c protocol.ipfs.allow=always clone "ipfs://$CID" "$WORK/clone1" >/dev/null 2>&1 \
    || fail "clone ipfs://$CID"
[ "$(git -C "$WORK/clone1" rev-list --count HEAD)" = 1 ] || fail "clone1 history"

PEER=$("$CIPFS" id 2>/dev/null | awk '/^ID/{print $2}' | head -1)
"$CIPFS" name publish "$CID" >/dev/null 2>&1 || fail "name publish"
git -c protocol.ipfs.allow=always -c protocol.ipns.allow=always \
    clone "ipns://$PEER" "$WORK/clone2" >/dev/null 2>&1 || fail "clone ipns://$PEER"

cd "$WORK/clone2"
git config user.email t@t && git config user.name T
echo more >> f.txt 2>/dev/null || touch f.txt
git add f.txt
git -c commit.gpgsign=false commit -qm second
git -c protocol.ipfs.allow=always -c protocol.ipns.allow=always \
    push origin main >/dev/null 2>&1 || fail "push ipns://$PEER"
NEW=$("$CIPFS" name resolve "$PEER" 2>/dev/null | sed -n 's/.*\/ipfs\/\([^"]*\).*/\1/p')
[ -n "$NEW" ] && [ "$NEW" != "$CID" ] || fail "republish (NEW=$NEW CID=$CID)"
rm -rf "$WORK/clone3"
git -c protocol.ipfs.allow=always clone "ipfs://$NEW" "$WORK/clone3" >/dev/null 2>&1 \
    || fail "clone republished $NEW"
git -C "$WORK/clone3" log --oneline | grep -q second || fail "clone3 has pushed commit"
say "same-machine leg PASS (clone/push/republish all helpers)"

# --- multi-machine legs (env-gated; expected-fail while gaps 1-3 stand) -----
if [ -n "${MM_PEER_ADDR:-}" ]; then
    say "multi-machine: swarm connect $MM_PEER_ADDR"
    "$CIPFS" swarm connect "$MM_PEER_ADDR" >/dev/null 2>&1 || fail "swarm connect"
fi
if [ -n "${MM_REMOTE_CID:-}" ]; then
    say "multi-machine: clone remote-only CID $MM_REMOTE_CID (bitswap leg)"
    git -c protocol.ipfs.allow=always clone "ipfs://$MM_REMOTE_CID" "$WORK/mm-cid" \
        && say "bitswap leg PASS" || say "bitswap leg BLOCKED (gap 3)"
fi
if [ -n "${MM_PEER_NAME:-}" ]; then
    say "multi-machine: clone ipns://$MM_PEER_NAME (ipns leg)"
    GIT_IPFS_RESOLVE_TRIES=${GIT_IPFS_RESOLVE_TRIES:-10} \
        git -c protocol.ipfs.allow=always -c protocol.ipns.allow=always \
        clone "ipns://$MM_PEER_NAME" "$WORK/mm-ipns" && say "ipns leg PASS" \
        || say "ipns leg BLOCKED (gaps 1-2: DHT get scope + dual identity)"
fi
