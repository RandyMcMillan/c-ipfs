#!/bin/bash
# IPNS-over-DHT interop gate (#11): c-ipfs publishes an IPNS record to the
# DHT; KUBO (dhtserver mode) must accept the PUT_VALUE (key + record
# validation) and `kubo name resolve <peer>` must return the published CID.
#
# This gates the six-bug chain fixed on 2026-12-06:
#   1. publisher's DHT leg rode the dead legacy dialer (now the v2 announce)
#   2. KademliaMessage field numbers (go: key=2 record=3 closer=8 providers=9)
#   3. message-level key never set ("handlePutValue but no key was provided")
#   4. IPNS routing key must be BINARY "/ipns/"+raw multihash (IDFromBytes)
#   5. TTL required in the signed V2 CBOR data (kubo cross-check)
#   6. validity must be RFC3339Nano "…Z" (the "…Z00:00" form is rejected)
# Plus: kubo's auto-mode DHT on loopback serves NOTHING (client mode) — the
# gate pins K to dhtserver, and our kad client falls back to
# /ipfs/lan/kad/1.0.0 for LAN-mode kubo peers.
#
# Usage: test/scripts/test_kubo_ipns_dht.sh [c-ipfs-binary] [kubo-binary]
set -euo pipefail

CIPFS="${1:-./main/ipfs}"
KUBO="${2:-/Users/Shared/github/kubo/cmd/ipfs/ipfs}"

ROOT_K=$(mktemp -d /tmp/ipnsdhtK.XXXXXX)
ROOT_C=$(mktemp -d /tmp/ipnsdhtC.XXXXXX)
LOG_K="$ROOT_K/daemon.log"; LOG_C="$ROOT_C/daemon.log"
PID_K=""; PID_C=""

fail() {
    echo "FAIL: $1" >&2
    echo "--- K tail ---" >&2; grep -aiE "dht|ipns|error" "$LOG_K" 2>/dev/null | tail -8 >&2 || true
    echo "--- C tail ---" >&2; tail -n 8 "$LOG_C" 2>/dev/null >&2 || true
    mkdir -p ci-fail-logs
    cp "$LOG_K" ci-fail-logs/ipnsdht-K.log 2>/dev/null || true
    cp "$LOG_C" ci-fail-logs/ipnsdht-C.log 2>/dev/null || true
    exit 1
}

cleanup() {
    [ -n "$PID_K" ] && kill -9 "$PID_K" 2>/dev/null || true
    [ -n "$PID_C" ] && kill -9 "$PID_C" 2>/dev/null || true
    rm -rf "$ROOT_K" "$ROOT_C"
}
trap cleanup EXIT

IPFS_PATH="$ROOT_K" "$KUBO" init >/dev/null 2>&1 || fail "K init"
IPFS_PATH="$ROOT_C" "$CIPFS" init >/dev/null 2>&1 || fail "C init"
IPFS_PATH="$ROOT_K" "$KUBO" config --json Bootstrap '[]' >/dev/null || fail "K bootstrap"
IPFS_PATH="$ROOT_K" "$KUBO" config --json Addresses.Swarm '["/ip4/127.0.0.1/tcp/4471"]' >/dev/null || fail "K swarm"
IPFS_PATH="$ROOT_K" "$KUBO" config Addresses.API /ip4/127.0.0.1/tcp/5571 >/dev/null || fail "K api"
IPFS_PATH="$ROOT_K" "$KUBO" config Addresses.Gateway /ip4/127.0.0.1/tcp/8471 >/dev/null || fail "K gw"
# loopback auto-mode kubo runs a CLIENT DHT (serves nothing); the gate needs
# a serving DHT for the PUT_VALUE to land on
IPFS_PATH="$ROOT_K" "$KUBO" config Routing.Type dhtserver >/dev/null || fail "K dhtserver"

IPFS_PATH="$ROOT_K" "$KUBO" daemon >"$LOG_K" 2>&1 & PID_K=$!
for i in $(seq 1 60); do
    IPFS_PATH="$ROOT_K" "$KUBO" id --api=/ip4/127.0.0.1/tcp/5571 >/dev/null 2>&1 && break
    sleep 0.5
done
K_ID=$(IPFS_PATH="$ROOT_K" "$KUBO" id --api=/ip4/127.0.0.1/tcp/5571 | python3 -c 'import sys,json;print(json.load(sys.stdin)["ID"])')
[ -n "$K_ID" ] || fail "K id"

python3 - "$ROOT_C/config" "$K_ID" <<'EOF' || fail "C config"
import json,sys
c=json.load(open(sys.argv[1]))
c["Bootstrap"]=["/ip4/127.0.0.1/tcp/4471/p2p/"+sys.argv[2]]
c["Addresses"]["API"]="/ip4/127.0.0.1/tcp/5572"
c["Addresses"]["Swarm"]=["/ip4/127.0.0.1/tcp/4472"]
c["Addresses"]["Gateway"]="/ip4/127.0.0.1/tcp/8472"
c.setdefault("Discovery",{}).setdefault("MDNS",{})["Enabled"]=False
json.dump(c,open(sys.argv[1],"w"),indent=2)
EOF
IPFS_RPC_PORT=0 IPFS_PATH="$ROOT_C" "$CIPFS" daemon >"$LOG_C" 2>&1 & PID_C=$!
sleep 5

printf 'ipns-dht-gate\n' > "$ROOT_C/payload.txt"
CID=$(IPFS_PATH="$ROOT_C" "$CIPFS" add -q "$ROOT_C/payload.txt" 2>/dev/null | grep -o "Qm[A-Za-z0-9]\{44\}" | head -1)
[ -n "$CID" ] || fail "C add"
C_ID=$(IPFS_PATH="$ROOT_C" "$CIPFS" id 2>/dev/null | awk '/^ID/{print $2;exit}')
[ -n "$C_ID" ] || fail "C id"

echo "== C publishes IPNS to the DHT =="
IPFS_PATH="$ROOT_C" "$CIPFS" name publish "$CID" >/dev/null 2>&1 || fail "name publish"
# the PUT rides a background thread; give it a moment to land on K
sleep 3

echo "== K resolves C's name =="
RESOLVED=""
for i in $(seq 1 20); do
    OUT=$(IPFS_PATH="$ROOT_K" "$KUBO" name resolve --api=/ip4/127.0.0.1/tcp/5571 "$C_ID" 2>/dev/null || true)
    if [ "$OUT" = "/ipfs/$CID" ]; then RESOLVED=1; break; fi
    sleep 1
done
[ -n "$RESOLVED" ] || fail "kubo name resolve did not return /ipfs/$CID"
echo "PASS: kubo resolved $C_ID -> /ipfs/$CID"

echo "ALL IPNS-DHT INTEROP TESTS PASSED"
