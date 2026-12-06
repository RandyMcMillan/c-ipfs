#!/bin/bash
# c-ipfs circuit-dial (hop CONNECT client) end-to-end — no kubo, no node:
#
#   R = c-ipfs relay (hop/stop server)
#   A = c-ipfs reserver (autorelay on R; /p2p-circuit listener)
#   B = c-ipfs dialer: swarm connect /ip4/.../p2p/R/p2p-circuit/p2p/A
#       -> hop CONNECT via R, then a full noise+yamux handshake over the
#          relayed stream (ipfs_relay_circuit_dial)
#
# Assertions:
#   1. B's swarm connect exits 0 and logs the circuit-dial success
#   2. A handled the inbound relayed connection (/p2p-circuit listener)
#   3. the DCUtR auto-trigger upgrades the relayed connection to a DIRECT
#      one (both ends are c-ipfs: no public-addr gate, loopback addrs are
#      dialable) — "hole punch: direct connection" on the initiating side
#
# Usage: test/scripts/test_cipfs_circuit_dial.sh [c-ipfs-binary]
set -euo pipefail

CIPFS="${1:-./main/ipfs}"

ROOT_R=$(mktemp -d /tmp/circdialR.XXXXXX)
ROOT_A=$(mktemp -d /tmp/circdialA.XXXXXX)
ROOT_B=$(mktemp -d /tmp/circdialB.XXXXXX)
LOG_R="$ROOT_R/daemon.log"; LOG_A="$ROOT_A/daemon.log"; LOG_B="$ROOT_B/daemon.log"
PID_R=""; PID_A=""; PID_B=""

fail() {
    echo "FAIL: $1" >&2
    mkdir -p ci-fail-logs
    cp "$LOG_R" ci-fail-logs/circdial-R.log 2>/dev/null || true
    cp "$LOG_A" ci-fail-logs/circdial-A.log 2>/dev/null || true
    cp "$LOG_B" ci-fail-logs/circdial-B.log 2>/dev/null || true
    for f in "$LOG_R" "$LOG_A" "$LOG_B"; do
        echo "--- $f (tail) ---"
        grep -aE "relay|circuit|dcutr|ERROR" "$f" 2>/dev/null | tail -12 | cat -v
    done
    exit 1
}

cleanup() {
    [ -n "$PID_R" ] && kill -9 "$PID_R" 2>/dev/null || true
    [ -n "$PID_A" ] && kill -9 "$PID_A" 2>/dev/null || true
    [ -n "$PID_B" ] && kill -9 "$PID_B" 2>/dev/null || true
}
trap cleanup EXIT

cfg() { # repo api swarm gateway
    python3 - "$1/config" "$2" "$3" "$4" <<'EOF'
import json,sys
c=json.load(open(sys.argv[1])); c["Bootstrap"]=[]
c["Addresses"]["API"]="/ip4/127.0.0.1/tcp/"+sys.argv[2]
c["Addresses"]["Swarm"]=["/ip4/127.0.0.1/tcp/"+sys.argv[3]]
c["Addresses"]["Gateway"]="/ip4/127.0.0.1/tcp/"+sys.argv[4]
json.dump(c,open(sys.argv[1],"w"),indent=2)
EOF
}

IPFS_PATH="$ROOT_R" "$CIPFS" init >/dev/null 2>&1 || fail "R init"
IPFS_PATH="$ROOT_A" "$CIPFS" init >/dev/null 2>&1 || fail "A init"
IPFS_PATH="$ROOT_B" "$CIPFS" init >/dev/null 2>&1 || fail "B init"
cfg "$ROOT_R" 5521 4415 8421
cfg "$ROOT_A" 5522 4416 8422
cfg "$ROOT_B" 5523 4417 8423

R_ID=$(IPFS_PATH="$ROOT_R" "$CIPFS" id 2>/dev/null | awk '/^ID/{print $2;exit}')
A_ID=$(IPFS_PATH="$ROOT_A" "$CIPFS" id 2>/dev/null | awk '/^ID/{print $2;exit}')
[ -n "$R_ID" ] && [ -n "$A_ID" ] || fail "peer ids"
echo "R: $R_ID"; echo "A: $A_ID"

R_ADDR="/ip4/127.0.0.1/tcp/4415/p2p/$R_ID"
python3 - "$ROOT_A/config" "$R_ADDR" <<'EOF' || fail "A relay config"
import json,sys
c=json.load(open(sys.argv[1]))
c.setdefault("Swarm",{})["RelayClient"]={"Enabled":True,"StaticRelays":[sys.argv[2]]}
json.dump(c,open(sys.argv[1],"w"),indent=2)
EOF

IPFS_PATH="$ROOT_R" "$CIPFS" daemon >"$LOG_R" 2>&1 & PID_R=$!
for i in $(seq 1 60); do grep -q "is ready on port" "$LOG_R" 2>/dev/null && break; sleep 0.5; done
IPFS_PATH="$ROOT_A" DEBUG_relay=true DEBUG_dcutr=true "$CIPFS" daemon >"$LOG_A" 2>&1 & PID_A=$!
IPFS_PATH="$ROOT_B" DEBUG_relay=true DEBUG_dcutr=true "$CIPFS" daemon >"$LOG_B" 2>&1 & PID_B=$!
for i in $(seq 1 60); do grep -q "is ready on port" "$LOG_B" 2>/dev/null && break; sleep 0.5; done

RESERVED=""
for i in $(seq 1 40); do
    grep -q "autorelay: RESERVED on $R_ID" "$LOG_A" 2>/dev/null && { RESERVED=1; break; }
    sleep 0.5
done
[ -n "$RESERVED" ] || fail "A did not reserve on R"
echo "PASS: A reserved on R"

echo "== B circuit-dials A through R =="
CIRC="$R_ADDR/p2p-circuit/p2p/$A_ID"
IPFS_PATH="$ROOT_B" "$CIPFS" swarm connect "$CIRC" >"$ROOT_B/connect.out" 2>&1 \
    || fail "swarm connect exited non-zero: $(cat "$ROOT_B/connect.out")"
grep -aq "circuit dial: connected to $A_ID through the relay" "$LOG_B" \
    || fail "B log missing circuit-dial success"
echo "PASS: B connected to A through the relay circuit"

grep -aq "stop CONNECT accepted" "$LOG_A" \
    || fail "A did not handle the inbound relayed connection"
echo "PASS: A handled the inbound relayed connection"

echo "== #24 follow-up: the INBOUND stop-accepted stream spawns A's DCUtR auto-trigger =="
TRIG=""
for i in $(seq 1 20); do
    if grep -aq "auto-trigger: initiating DCUtR" "$LOG_A" 2>/dev/null; then TRIG=1; break; fi
    sleep 0.5
done
[ -n "$TRIG" ] || fail "A's inbound stop path never spawned the DCUtR auto-trigger"
echo "PASS: inbound stop-accepted stream spawned the auto-trigger on A"

echo "== waiting for the DCUtR upgrade (c-ipfs <-> c-ipfs) =="
UP=""
for i in $(seq 1 30); do
    if grep -aq "hole punch: direct connection" "$LOG_A" "$LOG_B" 2>/dev/null; then UP=1; break; fi
    sleep 0.5
done
[ -n "$UP" ] || fail "DCUtR did not upgrade the relayed connection"
grep -ah "hole punch: direct connection" "$LOG_A" "$LOG_B" | head -1 | cat -v
echo "PASS: relayed connection upgraded to a direct connection"

cleanup
trap - EXIT
echo "ALL C-IPFS CIRCUIT-DIAL TESTS PASS"
