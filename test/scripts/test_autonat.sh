#!/bin/bash
# AutoNAT v1 dial-back interop: a c-ipfs client asks a c-ipfs daemon (the
# AutoNAT server) to dial back an address, over /libp2p/autonat/1.0.0.
#
#   Test 1: dial-back of a live listener address -> OK + the dialed addr
#   Test 2: dial-back of an unreachable port -> E_DIAL_ERROR (100)
#
# NOTE: run against a FRESH server daemon — the 4th+ connection to one
# server process hits a session-initialization defect (PROTOCOL_GAPS
# c-libp2p workstream #0a); each script run starts its own server.
#
# Usage: test/scripts/test_relay_reserve.sh <c-ipfs-binary> <kubo-binary>
set -euo pipefail

CIPFS="${1:-./main/ipfs}"
CLIENT="$(dirname "$CIPFS")/../test/test_relay_client"
[ -x "$CLIENT" ] || CLIENT="./test/test_relay_client"

ROOT_C=$(mktemp -d /tmp/relayc.XXXXXX)
ROOT_CLI=$(mktemp -d /tmp/relaycli.XXXXXX)
LOG_C="$ROOT_C/daemon.log"
PID_C=""

fail() {
    echo "FAIL: $1" >&2
    echo "--- relay daemon log tail ---" >&2; tail -n 25 "$LOG_C" 2>/dev/null >&2 || true
    exit 1
}

cleanup() {
    [ -n "$PID_C" ] && kill "$PID_C" 2>/dev/null || true
}
trap cleanup EXIT

IPFS_PATH="$ROOT_C" "$CIPFS" init >/dev/null 2>&1 || fail "relay init"
IPFS_PATH="$ROOT_CLI" "$CIPFS" init >/dev/null 2>&1 || fail "client init"

python3 - "$ROOT_C/config" <<'EOF' || fail "relay config"
import json, sys
cfg = json.load(open(sys.argv[1]))
cfg["Bootstrap"] = []
cfg["Addresses"]["Swarm"] = ["/ip4/127.0.0.1/tcp/4001"]
json.dump(cfg, open(sys.argv[1], "w"), indent=2)
EOF

C_ID=$(IPFS_PATH="$ROOT_C" "$CIPFS" id 2>/dev/null | awk '/^ID/{print $2; exit}')
[ -n "$C_ID" ] || fail "relay peer id"

IPFS_PATH="$ROOT_C" "$CIPFS" daemon >"$LOG_C" 2>&1 & PID_C=$!
for i in $(seq 1 60); do grep -q "is ready on port" "$LOG_C" 2>/dev/null && break; sleep 0.5; done

echo "relay: $C_ID"
echo "== Test 3: autonat dial-back OK =="
ROOT_B=$(mktemp -d /tmp/autonatb.XXXXXX)
ROOT_REQ=$(mktemp -d /tmp/autonatreq.XXXXXX)
IPFS_PATH="$ROOT_B" "$CIPFS" init >/dev/null 2>&1 || fail "autonat B init"
IPFS_PATH="$ROOT_REQ" "$CIPFS" init >/dev/null 2>&1 || fail "autonat requester init"
python3 - "$ROOT_B/config" <<'EOF' || fail "autonat B config"
import json, sys
cfg = json.load(open(sys.argv[1]))
cfg["Bootstrap"] = []
cfg["Addresses"]["Swarm"] = ["/ip4/127.0.0.1/tcp/4114"]
cfg["Addresses"]["API"] = "/ip4/127.0.0.1/tcp/5114"
cfg["Addresses"]["Gateway"] = "/ip4/127.0.0.1/tcp/8194"
json.dump(cfg, open(sys.argv[1], "w"), indent=2)
EOF
B_ID=$(IPFS_PATH="$ROOT_B" "$CIPFS" id 2>/dev/null | awk '/^ID/{print $2; exit}')
[ -n "$B_ID" ] || fail "autonat B peer id"
IPFS_PATH="$ROOT_B" "$CIPFS" daemon >"$ROOT_B/daemon.log" 2>&1 & BPID=$!
for i in $(seq 1 60); do grep -q "is ready on port" "$ROOT_B/daemon.log" 2>/dev/null && break; sleep 0.5; done

AN_OUT=$(timeout 40 "$CLIENT" "$ROOT_REQ" "/ip4/127.0.0.1/tcp/4001/p2p/$C_ID" autonat \
         "/ip4/127.0.0.1/tcp/4114/p2p/$B_ID" 2>&1) || fail "autonat OK probe failed: $AN_OUT"
echo "$AN_OUT" | grep -q "status=0" || fail "autonat OK probe: $AN_OUT"
echo "$AN_OUT" | grep "status=0" | head -1
echo "PASS: autonat dial-back OK"

echo "== Test 4: autonat unreachable -> E_DIAL_ERROR =="
AN_OUT=$(timeout 40 "$CLIENT" "$ROOT_REQ" "/ip4/127.0.0.1/tcp/4001/p2p/$C_ID" autonat \
         "/ip4/127.0.0.1/tcp/49998/p2p/$B_ID" 2>&1) && fail "autonat negative probe unexpectedly succeeded: $AN_OUT"
echo "$AN_OUT" | grep -q "status=100" || fail "autonat negative probe: $AN_OUT"
echo "$AN_OUT" | grep "status=100" | head -1
echo "PASS: autonat reports E_DIAL_ERROR"

cleanup
trap - EXIT
echo "ALL RELAY TESTS PASS"
