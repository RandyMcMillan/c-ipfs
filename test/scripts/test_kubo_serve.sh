#!/bin/bash
# Kubo <-> c-ipfs interop: exercises c-ipfs v2 inbound dispatch against a
# well-behaved reference peer.
#
#   Test 1: Kubo connects to c-ipfs and cats a block only c-ipfs has
#           (c-ipfs inbound bitswap dispatch).
#   Test 2: c-ipfs cats a block only Kubo has (outbound fetch path).
#   Test 3: c-ipfs name publish -> Kubo name resolve (kad PUT_VALUE/GET_VALUE).
#
# Usage: test/scripts/test_kubo_serve.sh <c-ipfs-binary> <kubo-binary>
set -euo pipefail

CIPFS="${1:-./main/ipfs}"
KUBO="${2:-/Users/Shared/github/kubo/cmd/ipfs/ipfs}"

ROOT_C=$(mktemp -d /tmp/cipfs_k.XXXXXX)
ROOT_K=$(mktemp -d /tmp/kubo_c.XXXXXX)
LOG_C="$ROOT_C/daemon.log"
LOG_K="$ROOT_K/daemon.log"
PID_C=""; PID_K=""

fail() {
    echo "FAIL: $1" >&2
    echo "--- c-ipfs daemon log tail ---" >&2; tail -n 25 "$LOG_C" 2>/dev/null >&2 || true
    echo "--- kubo daemon log tail ---" >&2; tail -n 15 "$LOG_K" 2>/dev/null >&2 || true
    exit 1
}

cleanup() {
    [ -n "$PID_C" ] && kill "$PID_C" 2>/dev/null || true
    [ -n "$PID_K" ] && kill "$PID_K" 2>/dev/null || true
}
trap cleanup EXIT

echo "== init repos =="
IPFS_PATH="$ROOT_C" "$CIPFS" init >/dev/null 2>&1 || fail "c-ipfs init"
IPFS_PATH="$ROOT_K" "$KUBO" init >/dev/null 2>&1 || fail "kubo init"

python3 - "$ROOT_C/config" <<'EOF' || fail "c-ipfs config"
import json, sys
cfg = json.load(open(sys.argv[1]))
cfg["Bootstrap"] = []
cfg["Addresses"]["Swarm"] = ["/ip4/127.0.0.1/tcp/4001"]
if "API" in cfg["Addresses"]:
    cfg["Addresses"]["API"] = "/ip4/127.0.0.1/tcp/5001"
json.dump(cfg, open(sys.argv[1], "w"), indent=2)
EOF

IPFS_PATH="$ROOT_K" "$KUBO" config --json Bootstrap '[]' >/dev/null || fail "kubo bootstrap"
IPFS_PATH="$ROOT_K" "$KUBO" config --json Addresses.Swarm '["/ip4/127.0.0.1/tcp/4101"]' >/dev/null || fail "kubo swarm"
IPFS_PATH="$ROOT_K" "$KUBO" config Addresses.API /ip4/127.0.0.1/tcp/5101 >/dev/null || fail "kubo api"
IPFS_PATH="$ROOT_K" "$KUBO" config Addresses.Gateway /ip4/127.0.0.1/tcp/8181 >/dev/null || fail "kubo gateway"

C_ID=$(IPFS_PATH="$ROOT_C" "$CIPFS" id 2>/dev/null | awk '/^ID/{print $2; exit}')
[ -n "$C_ID" ] || fail "c-ipfs peer id"
K_ID=$(IPFS_PATH="$ROOT_K" "$KUBO" id --api=/ip4/127.0.0.1/tcp/5101 2>/dev/null | python3 -c 'import sys,json;print(json.load(sys.stdin)["ID"])' 2>/dev/null || true)
echo "c-ipfs: $C_ID"

echo "== start daemons =="
DEBUG_DHT_SERVE="${DEBUG_DHT_SERVE:-}" IPFS_PATH="$ROOT_C" "$CIPFS" daemon >"$LOG_C" 2>&1 &
PID_C=$!
GOLOG_LOG_LEVEL="${GOLOG_LOG_LEVEL:-}" IPFS_PATH="$ROOT_K" "$KUBO" daemon >"$LOG_K" 2>&1 &
PID_K=$!

for i in $(seq 1 60); do grep -q "is ready on port" "$LOG_C" 2>/dev/null && break; sleep 0.5; done
for i in $(seq 1 90); do
    K_ID=$(IPFS_PATH="$ROOT_K" "$KUBO" id --api=/ip4/127.0.0.1/tcp/5101 2>/dev/null | python3 -c 'import sys,json;print(json.load(sys.stdin)["ID"])' 2>/dev/null || true)
    [ -n "$K_ID" ] && break
    sleep 0.5
done
[ -n "$K_ID" ] || fail "kubo daemon did not come up"
echo "kubo: $K_ID"

echo "== Test 1: Kubo fetches a block from c-ipfs (inbound dispatch) =="
CONTENT="kubo fetch from c-ipfs $(date +%s)"
echo "$CONTENT" > "$ROOT_C/payload.txt"
CID_C=$(IPFS_PATH="$ROOT_C" "$CIPFS" add "$ROOT_C/payload.txt" 2>/dev/null | awk '/^added/{print $2; exit}')
[ -n "$CID_C" ] || fail "c-ipfs add"
echo "CID at c-ipfs: $CID_C"

# NOTE: Kubo dials TCP with /tls/1.0.0 first, which c-ipfs does not yet
# speak; but a go-libp2p listener accepts /noise when the DIALER proposes it.
# So c-ipfs dials out, and Kubo reuses the existing connection for bitswap.
IPFS_PATH="$ROOT_C" "$CIPFS" swarm connect "/ip4/127.0.0.1/tcp/4101/p2p/$K_ID" >/dev/null 2>&1 || fail "c-ipfs swarm connect kubo"
sleep 1
GOT=$(IPFS_PATH="$ROOT_K" "$KUBO" cat --api=/ip4/127.0.0.1/tcp/5101 "$CID_C" 2>&1) || fail "kubo cat $CID_C: $GOT"
[ "$GOT" = "$CONTENT" ] || fail "kubo got wrong content: '$GOT'"
echo "PASS: kubo fetched '$GOT' from c-ipfs"

echo "== Test 2: c-ipfs fetches a block from Kubo =="
CONTENT2="c-ipfs fetch from kubo $(date +%s)"
echo "$CONTENT2" > "$ROOT_K/payload.txt"
CID_K=$(IPFS_PATH="$ROOT_K" "$KUBO" add --api=/ip4/127.0.0.1/tcp/5101 "$ROOT_K/payload.txt" 2>/dev/null | awk '{print $2; exit}')
[ -n "$CID_K" ] || fail "kubo add"
echo "CID at kubo: $CID_K"
GOT2=$(IPFS_PATH="$ROOT_C" "$CIPFS" cat "$CID_K" 2>&1) || fail "c-ipfs cat $CID_K: $GOT2"
[ "$GOT2" = "$CONTENT2" ] || fail "c-ipfs got wrong content: '$GOT2'"
echo "PASS: c-ipfs fetched '$GOT2' from kubo"

echo "== Test 3: c-ipfs name publish -> Kubo name resolve (kad round trip) =="
PUB=$(IPFS_PATH="$ROOT_C" "$CIPFS" name publish "/ipfs/$CID_C" 2>&1) || fail "c-ipfs name publish: $PUB"
sleep 2
RES=$(IPFS_PATH="$ROOT_K" "$KUBO" name resolve --api=/ip4/127.0.0.1/tcp/5101 --timeout=20s "$C_ID" 2>&1) || fail "kubo name resolve: $RES"
echo "kubo resolved: $RES"
echo "$RES" | grep -q "$CID_C" || fail "resolved name missing $CID_C: $RES"
echo "PASS: kad PUT_VALUE/GET_VALUE round trip"

echo "== Test 4: /ipfs/ping/1.0.0 both directions =="
KP=$(IPFS_PATH="$ROOT_K" "$KUBO" ping --api=/ip4/127.0.0.1/tcp/5101 -n 2 "/ip4/127.0.0.1/tcp/4001/p2p/$C_ID" 2>&1) || fail "kubo ping c-ipfs: $KP"
echo "$KP" | grep -qi "pong" || fail "kubo ping produced no pong: $KP"
echo "$KP" | head -2
CP=$(IPFS_PATH="$ROOT_C" "$CIPFS" ping "/ip4/127.0.0.1/tcp/4101/p2p/$K_ID" 2>&1) || fail "c-ipfs ping kubo: $CP"
echo "$CP" | grep -qi "pong" || fail "c-ipfs ping produced no pong: $CP"
echo "$CP" | grep -i pong | head -2
echo "PASS: ping round trip"

cleanup
trap - EXIT
echo "ALL PASS"
