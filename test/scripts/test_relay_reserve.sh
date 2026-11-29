#!/bin/bash
# Circuit relay v2 interop: a c-ipfs client reserves on a c-ipfs relay daemon
# via /libp2p/circuit/relay/0.2.0/hop, using the v2 stack end to end.
#
# Kubo's relay client only dials static relays after an AutoNAT reachability
# verdict (private), so this test uses test/test_relay_client (a raw v2 hop
# client) to verify the hop handler wire-for-wire. Kubo E2E reservation
# follows once the AutoNAT server exists (next in the NAT chain).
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
echo "== Test 1: hop RESERVE via v2 client =="
timeout 30 "$CLIENT" "$ROOT_CLI" "/ip4/127.0.0.1/tcp/4001/p2p/$C_ID" 2>&1 | tee /tmp/relay_client_out.$$ \
    || { rm -f /tmp/relay_client_out.$$; fail "hop reserve client failed"; }
grep -q "RESERVE OK with circuit addrs" /tmp/relay_client_out.$$ || { rm -f /tmp/relay_client_out.$$; fail "no RESERVE OK"; }
rm -f /tmp/relay_client_out.$$

grep -q "RESERVE ok for" "$LOG_C" || fail "relay daemon did not log the reservation"
echo "PASS: hop RESERVE accepted with circuit addrs"

echo "== Test 2: CONNECT + relayed byte echo =="
ROOT_S=$(mktemp -d /tmp/relaysrv.XXXXXX)
ROOT_D=$(mktemp -d /tmp/relaydial.XXXXXX)
IPFS_PATH="$ROOT_S" "$CIPFS" init >/dev/null 2>&1 || fail "serve init"
IPFS_PATH="$ROOT_D" "$CIPFS" init >/dev/null 2>&1 || fail "dialer init"
S_ID=$(IPFS_PATH="$ROOT_S" "$CIPFS" id 2>/dev/null | awk '/^ID/{print $2; exit}')
[ -n "$S_ID" ] || fail "serve peer id"

timeout 60 "$CLIENT" "$ROOT_S" "/ip4/127.0.0.1/tcp/4001/p2p/$C_ID" serve >/tmp/relay_serve_out.$$ 2>&1 &
SERVE_PID=$!
for i in $(seq 1 30); do grep -q "serve: reserved" /tmp/relay_serve_out.$$ 2>/dev/null && break; sleep 0.5; done
grep -q "serve: reserved" /tmp/relay_serve_out.$$ || { cat /tmp/relay_serve_out.$$; fail "serve did not reserve"; }

timeout 40 "$CLIENT" "$ROOT_D" "/ip4/127.0.0.1/tcp/4001/p2p/$C_ID" connect "$S_ID" 2>&1 | tee /tmp/relay_dial_out.$$ \
    || { cat /tmp/relay_serve_out.$$; rm -f /tmp/relay_dial_out.$$ /tmp/relay_serve_out.$$; fail "connect client failed"; }
grep -q "CONNECT OK" /tmp/relay_dial_out.$$ || { cat /tmp/relay_serve_out.$$; fail "no CONNECT OK"; }
grep -q "ECHO OK" /tmp/relay_dial_out.$$ || { cat /tmp/relay_serve_out.$$; fail "no ECHO OK"; }
grep -q "serve: stop CONNECT accepted" /tmp/relay_serve_out.$$ || fail "serve did not see the stop stream"
rm -f /tmp/relay_dial_out.$$ /tmp/relay_serve_out.$$
kill -9 "$SERVE_PID" 2>/dev/null || true
wait "$SERVE_PID" 2>/dev/null || true
sleep 1
echo "PASS: CONNECT bridged and echoed through the relay"

cleanup
trap - EXIT
echo "ALL RELAY TESTS PASS"cleanup
trap - EXIT
echo "ALL RELAY TESTS PASS"
