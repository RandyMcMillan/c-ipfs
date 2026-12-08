#!/usr/bin/env bash
# Cross-node cat regression test (loopback two-node setup).
#
# Regression for the 2026-12-08 transport deadlock: Noise caps each record
# at 65519 plaintext bytes, and yamux's single-call payload write truncated
# 65535-byte DATA frames by 16 bytes, deadlocking the peer's reader mid-frame
# (answer sent in 1s, received after 39s, body corrupt). Any block bigger
# than ~64KB on a v2 stream triggers it.
#
# Two daemons, no bootstrap, mDNS off: A adds a 1.5MB file (multi-leaf DAG),
# B swarm-connects and cats the ROOT cid over the v2 session. Pass = sha256
# match. Also guards the importer's add output (the cid printed on the FIRST
# "added" line must be the root, and chunk links must not appear as spurious
# "added" lines — a tail-1 parser used to fetch the last leaf).
set -u
CIPFS=${CIPFS:-$(cd "$(dirname "$0")/../.." && pwd)/main/ipfs}
A=/tmp/xncatA
B=/tmp/xncatB
LOGA=/tmp/xncatA.log
LOGB=/tmp/xncatB.log
OUT=/tmp/xncat_out.bin
PAYLOAD=/tmp/xncat_payload.bin

cleanup() {
  [ -n "${DPID_A:-}" ] && kill "$DPID_A" 2>/dev/null
  [ -n "${DPID_B:-}" ] && kill "$DPID_B" 2>/dev/null
}
trap cleanup EXIT

say() { printf '== %s\n' "$*"; }
fail() { printf 'FAIL: %s\n' "$*" >&2; exit 1; }

rm -rf "$A" "$B" "$LOGA" "$LOGB" "$OUT" "$PAYLOAD"
export IPFS_PATH=$A; "$CIPFS" init >/dev/null 2>&1 || fail "A init"
export IPFS_PATH=$B; "$CIPFS" init >/dev/null 2>&1 || fail "B init"

python3 - "$A" "$B" <<'EOF'
import json, sys
for p, api, swarm in [(sys.argv[1], 15101, 14101), (sys.argv[2], 15102, 14102)]:
    c = json.load(open(p + "/config"))
    c["Bootstrap"] = []
    c["Discovery"]["MDNS"]["Enabled"] = False
    c["Addresses"]["API"] = "/ip4/127.0.0.1/tcp/%d" % api
    c["Addresses"]["Swarm"] = ["/ip4/0.0.0.0/tcp/%d" % swarm]
    json.dump(c, open(p + "/config", "w"))
EOF

export IPFS_PATH=$A
nohup "$CIPFS" daemon > "$LOGA" 2>&1 < /dev/null &
DPID_A=$!
export IPFS_PATH=$B
nohup "$CIPFS" daemon > "$LOGB" 2>&1 < /dev/null &
DPID_B=$!
for i in $(seq 1 60); do grep -q "HTTP RPC" "$LOGA" 2>/dev/null && grep -q "HTTP RPC" "$LOGB" 2>/dev/null && break; sleep 0.5; done

head -c 1500000 /dev/urandom > "$PAYLOAD"
SHA=$(shasum -a 256 "$PAYLOAD" | awk '{print $1}')
export IPFS_PATH=$A
# FIRST added line carries the root cid (kubo parity; chunk links are unnamed
# and must not be echoed — see importer/ipfs_import_print_node_results).
CID=$("$CIPFS" add "$PAYLOAD" 2>/dev/null | awk '$1=="added"{print $2; exit}')
[ -n "$CID" ] || fail "add produced no cid"
ADDED_LINES=$("$CIPFS" add -q "$PAYLOAD" 2>/dev/null | wc -l | tr -d ' ')
say "A added CID=$CID (add output lines: $ADDED_LINES)"
[ "$ADDED_LINES" = "1" ] || fail "add echoed unnamed chunk links ($ADDED_LINES lines)"

APID=$("$CIPFS" id 2>/dev/null | awk '/^ID/{print $2}' | head -1)
export IPFS_PATH=$B
"$CIPFS" swarm connect "/ip4/127.0.0.1/tcp/14101/p2p/$APID" >/dev/null 2>&1 || fail "swarm connect"

START=$(date +%s)
CODE=$(curl -sS -X POST "http://127.0.0.1:15102/api/v0/cat?arg=$CID" -o "$OUT" -w '%{http_code}' --max-time 120 2>&1)
ELAPSED=$(( $(date +%s) - START ))
[ "$CODE" = "200" ] || fail "cat http=$CODE"
GOT=$(shasum -a 256 "$OUT" | awk '{print $1}')
[ "$GOT" = "$SHA" ] || fail "sha256 mismatch (got $(wc -c < "$OUT" | tr -d ' ') bytes, want 1500000)"
say "PASS: cross-node cat $CID sha256-verified in ${ELAPSED}s"
