#!/bin/bash
# QUIC (quic-v1) interop: c-ipfs built with HAS_LSQUIC vs Kubo v0.43.1.
#
#   Test 1: kubo dials c-ipfs's QUIC listener, then pings over the reused
#           connection (inbound QUIC serving).
#   Test 2: c-ipfs dials kubo's QUIC address via the v2 bridge (outbound).
#   Test 3: bitswap fetch from c-ipfs over QUIC.
#
# Usage: test/scripts/test_quic_interop.sh <c-ipfs-binary> <kubo-binary>
set -euo pipefail

CIPFS="${1:-./main/ipfs}"
KUBO="${2:-/Users/Shared/github/kubo/cmd/ipfs/ipfs}"

ROOT_C=$(mktemp -d /tmp/quicc.XXXXXX)
ROOT_K=$(mktemp -d /tmp/quick.XXXXXX)
LOG_C="$ROOT_C/daemon.log"
LOG_K="$ROOT_K/daemon.log"
PID_C=""; PID_K=""

fail() {
    echo "FAIL: $1" >&2
    echo "--- c-ipfs log tail ---" >&2; tail -n 20 "$LOG_C" 2>/dev/null >&2 || true
    echo "--- kubo log tail ---" >&2; tail -n 10 "$LOG_K" 2>/dev/null >&2 || true
    exit 1
}

cleanup() {
    [ -n "$PID_C" ] && kill "$PID_C" 2>/dev/null || true
    [ -n "$PID_K" ] && kill "$PID_K" 2>/dev/null || true
}
trap cleanup EXIT

IPFS_PATH="$ROOT_C" "$CIPFS" init >/dev/null 2>&1 || fail "c-ipfs init"
IPFS_PATH="$ROOT_K" "$KUBO" init >/dev/null 2>&1 || fail "kubo init"

python3 - "$ROOT_C/config" <<'EOF' || fail "c-ipfs config"
import json, sys
cfg = json.load(open(sys.argv[1]))
cfg["Bootstrap"] = []
cfg["Addresses"]["Swarm"] = ["/ip4/127.0.0.1/tcp/4001",
                             "/ip4/127.0.0.1/udp/4001/quic-v1"]
json.dump(cfg, open(sys.argv[1], "w"), indent=2)
EOF

IPFS_PATH="$ROOT_K" "$KUBO" config --json Bootstrap '[]' >/dev/null || fail "kubo bootstrap"
# Ports 4112/4113/5113/8193: a local docker daemon holds udp/4103, so the
# usual 4102/4103 pair is unavailable; gnostr-po owns 4101/5101.
IPFS_PATH="$ROOT_K" "$KUBO" config --json Addresses.Swarm \
  '["/ip4/127.0.0.1/tcp/4112","/ip4/127.0.0.1/udp/4113/quic-v1"]' >/dev/null || fail "kubo swarm"
IPFS_PATH="$ROOT_K" "$KUBO" config Addresses.API /ip4/127.0.0.1/tcp/5113 >/dev/null || fail "kubo api"
IPFS_PATH="$ROOT_K" "$KUBO" config Addresses.Gateway /ip4/127.0.0.1/tcp/8193 >/dev/null || fail "kubo gateway"

C_ID=$(IPFS_PATH="$ROOT_C" "$CIPFS" id 2>/dev/null | awk '/^ID/{print $2; exit}')
[ -n "$C_ID" ] || fail "c-ipfs peer id"

IPFS_PATH="$ROOT_C" "$CIPFS" daemon >"$LOG_C" 2>&1 &
PID_C=$!
IPFS_PATH="$ROOT_K" "$KUBO" daemon >"$LOG_K" 2>&1 &
PID_K=$!

for i in $(seq 1 60); do grep -q "is ready on port" "$LOG_C" 2>/dev/null && break; sleep 0.5; done
for i in $(seq 1 90); do
    K_ID=$(IPFS_PATH="$ROOT_K" "$KUBO" id --api=/ip4/127.0.0.1/tcp/5113 2>/dev/null \
           | python3 -c 'import sys,json;print(json.load(sys.stdin)["ID"])' 2>/dev/null || true)
    [ -n "$K_ID" ] && break
    sleep 0.5
done
[ -n "$K_ID" ] || fail "kubo did not come up"
echo "c-ipfs: $C_ID"; echo "kubo: $K_ID"

if ! lsof -nP -iUDP:4001 2>/dev/null | grep -q "$PID_C"; then
    echo "WARN: c-ipfs QUIC listener not visible on udp/4001"
fi

echo "== Test 1: kubo dials c-ipfs over QUIC, then pings (reuse) =="
IPFS_PATH="$ROOT_K" "$KUBO" swarm connect --api=/ip4/127.0.0.1/tcp/5113 \
    "/ip4/127.0.0.1/udp/4001/quic-v1/p2p/$C_ID" >/dev/null 2>&1 || fail "kubo quic connect"
sleep 1
KP=$(IPFS_PATH="$ROOT_K" "$KUBO" ping --api=/ip4/127.0.0.1/tcp/5113 -n 2 \
     "/ip4/127.0.0.1/udp/4001/quic-v1/p2p/$C_ID" 2>&1) || fail "kubo quic ping: $KP"
echo "$KP" | grep -q "Pong" || fail "no pong over QUIC: $KP"
echo "$KP" | head -2
echo "PASS: QUIC inbound + ping"

echo "== Test 2: c-ipfs dials kubo over QUIC (v2 bridge) =="
IPFS_PATH="$ROOT_C" "$CIPFS" swarm connect "/ip4/127.0.0.1/udp/4113/quic-v1/p2p/$K_ID" \
    >/dev/null 2>&1 || fail "c-ipfs quic connect"
echo "PASS: QUIC outbound dial"

echo "== Test 3: kubo fetches a block from c-ipfs over QUIC =="
CONTENT="quic bitswap $(date +%s)"
echo "$CONTENT" > "$ROOT_C/payload.txt"
CID_C=$(IPFS_PATH="$ROOT_C" "$CIPFS" add "$ROOT_C/payload.txt" 2>/dev/null | awk '/^added/{print $2; exit}')
[ -n "$CID_C" ] || fail "c-ipfs add"
GOT=$(timeout 40 env IPFS_PATH="$ROOT_K" "$KUBO" cat --api=/ip4/127.0.0.1/tcp/5113 "$CID_C" 2>&1) || fail "kubo quic cat: $GOT"
[ "$GOT" = "$CONTENT" ] || fail "content mismatch: '$GOT'"
echo "PASS: QUIC bitswap ($GOT)"

cleanup
trap - EXIT
echo "ALL QUIC TESTS PASS"
