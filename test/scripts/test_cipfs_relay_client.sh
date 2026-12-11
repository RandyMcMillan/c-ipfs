#!/bin/bash
# c-ipfs as a relay CLIENT (reserver) end-to-end:
#
#   R = c-ipfs relay (hop/stop server)
#   A = c-ipfs daemon with IPFS_RELAY_STATIC=R -> autorelay: reserves on R and
#       keeps a persistent session; R's inbound stop streams are handled by A's
#       /p2p-circuit listener (relayed connection -> real swarm connection)
#   B = kubo, dials A THROUGH R's circuit -> identify/ping must work
#
# This is the mirror of test_kubo_relay.sh (where c-ipfs was the relay and kubo
# the reserver). Here c-ipfs is the reserver, exercising the autorelay client +
# the /p2p-circuit listener.
#
# Usage: test/scripts/test_cipfs_relay_client.sh <c-ipfs-binary> <kubo-binary>
set -euo pipefail

CIPFS="${1:-./main/ipfs}"
KUBO="${2:-/Users/Shared/github/kubo/cmd/ipfs/ipfs}"

ROOT_R=$(mktemp -d /tmp/cipfsrelyR.XXXXXX)
ROOT_A=$(mktemp -d /tmp/cipfsrelyA.XXXXXX)
ROOT_B=$(mktemp -d /tmp/cipfsrelyB.XXXXXX)
LOG_R="$ROOT_R/daemon.log"; LOG_A="$ROOT_A/daemon.log"; LOG_B="$ROOT_B/daemon.log"
PID_R=""; PID_A=""; PID_B=""

fail() {
    echo "FAIL: $1" >&2
    echo "--- R (relay) log tail (raw) ---" >&2; tail -n 30 "$LOG_R" 2>/dev/null >&2 || true
    echo "--- A (c-ipfs reserver) log tail (raw) ---" >&2; tail -n 40 "$LOG_A" 2>/dev/null >&2 || true
    echo "--- B (kubo dialer) log tail (raw) ---" >&2; tail -n 15 "$LOG_B" 2>/dev/null >&2 || true
    exit 1
}

wait_swarm_port() { # port, label
    local port="$1" label="$2" i
    for i in $(seq 1 60); do
        if python3 -c "import socket; s=socket.create_connection(('127.0.0.1', $port), 0.5); s.close()" 2>/dev/null; then
            return 0
        fi
        sleep 0.25
    done
    fail "$label swarm port $port did not accept TCP within 15s"
}

cleanup() {
    [ -n "$PID_R" ] && kill -9 "$PID_R" 2>/dev/null || true
    [ -n "$PID_A" ] && kill -9 "$PID_A" 2>/dev/null || true
    [ -n "$PID_B" ] && kill -9 "$PID_B" 2>/dev/null || true
}
trap cleanup EXIT

IPFS_PATH="$ROOT_R" "$CIPFS" init >/dev/null 2>&1 || fail "R init"
IPFS_PATH="$ROOT_A" "$CIPFS" init >/dev/null 2>&1 || fail "A init"
IPFS_PATH="$ROOT_B" "$KUBO" init >/dev/null 2>&1 || fail "B init"

python3 - "$ROOT_R/config" <<'EOF' || fail "R config"
import json,sys
c=json.load(open(sys.argv[1])); c["Bootstrap"]=[]
c["Addresses"]["Swarm"]=["/ip4/127.0.0.1/tcp/4405"]
c["Addresses"]["API"]="/ip4/127.0.0.1/tcp/5511"
c["Addresses"]["Gateway"]="/ip4/127.0.0.1/tcp/8391"
json.dump(c,open(sys.argv[1],"w"),indent=2)
EOF
python3 - "$ROOT_A/config" <<'EOF' || fail "A config"
import json,sys
c=json.load(open(sys.argv[1])); c["Bootstrap"]=[]
c["Addresses"]["Swarm"]=["/ip4/127.0.0.1/tcp/4406"]
c["Addresses"]["API"]="/ip4/127.0.0.1/tcp/5512"
c["Addresses"]["Gateway"]="/ip4/127.0.0.1/tcp/8392"
json.dump(c,open(sys.argv[1],"w"),indent=2)
EOF

R_ID=$(IPFS_PATH="$ROOT_R" "$CIPFS" id 2>/dev/null | awk '/^ID/{print $2;exit}')
A_ID=$(IPFS_PATH="$ROOT_A" "$CIPFS" id 2>/dev/null | awk '/^ID/{print $2;exit}')
[ -n "$R_ID" ] && [ -n "$A_ID" ] || fail "c-ipfs peer ids"
echo "R: $R_ID"; echo "A: $A_ID"

IPFS_PATH="$ROOT_B" "$KUBO" config --json Bootstrap '[]' >/dev/null || fail "B bootstrap"
IPFS_PATH="$ROOT_B" "$KUBO" config --json Addresses.Swarm '["/ip4/127.0.0.1/tcp/4407"]' >/dev/null || fail "B swarm"
IPFS_PATH="$ROOT_B" "$KUBO" config Addresses.API /ip4/127.0.0.1/tcp/5119 >/dev/null || fail "B api"
IPFS_PATH="$ROOT_B" "$KUBO" config Addresses.Gateway /ip4/127.0.0.1/tcp/8399 >/dev/null || fail "B gateway"

R_ADDR="/ip4/127.0.0.1/tcp/4405/p2p/$R_ID"

# A: configure Swarm.RelayClient.StaticRelays = [R] (the kubo-compatible config
# path for autorelay; the daemon reads it at startup).
python3 - "$ROOT_A/config" "$R_ADDR" <<'EOF' || fail "A static relay config"
import json,sys
c=json.load(open(sys.argv[1]))
c.setdefault("Swarm",{})["RelayClient"]={"Enabled":True,"StaticRelays":[sys.argv[2]]}
json.dump(c,open(sys.argv[1],"w"),indent=2)
EOF

IPFS_PATH="$ROOT_R" "$CIPFS" daemon >"$LOG_R" 2>&1 & PID_R=$!
for i in $(seq 1 60); do grep -q "is ready on port" "$LOG_R" 2>/dev/null && break; sleep 0.5; done
wait_swarm_port 4405 "R"

# A: c-ipfs reserver; autorelay reserves on R (from config) at startup.
IPFS_PATH="$ROOT_A" DEBUG_relay=true "$CIPFS" daemon >"$LOG_A" 2>&1 & PID_A=$!
for i in $(seq 1 60); do grep -q "is ready on port" "$LOG_A" 2>/dev/null && break; sleep 0.5; done
wait_swarm_port 4406 "A"

IPFS_PATH="$ROOT_B" "$KUBO" daemon >"$LOG_B" 2>&1 & PID_B=$!
for i in $(seq 1 90); do
    B_ID=$(IPFS_PATH="$ROOT_B" "$KUBO" id --api=/ip4/127.0.0.1/tcp/5119 2>/dev/null \
           | python3 -c 'import sys,json;print(json.load(sys.stdin)["ID"])' 2>/dev/null || true)
    [ -n "$B_ID" ] && break; sleep 0.5
done
[ -n "$B_ID" ] || fail "kubo B did not come up"
echo "B: $B_ID"

echo "== Test 1: c-ipfs A autorelays (reserves on R) =="
RESERVED=""
for i in $(seq 1 40); do
    if grep -q "autorelay: RESERVED on $R_ID" "$LOG_A" 2>/dev/null; then RESERVED=1; break; fi
    sleep 0.5
done
[ -n "$RESERVED" ] || fail "A did not reserve on R (autorelay)"
echo "PASS: c-ipfs A reserved on R via autorelay"

echo "== Test 2: kubo B dials c-ipfs A through the circuit =="
CIRC_ADDR="/ip4/127.0.0.1/tcp/4405/p2p/$R_ID/p2p-circuit/p2p/$A_ID"
IPFS_PATH="$ROOT_B" "$KUBO" swarm connect --api=/ip4/127.0.0.1/tcp/5119 "$CIRC_ADDR" >/dev/null 2>&1 || fail "B circuit dial to A"
sleep 2
PONG=$(IPFS_PATH="$ROOT_B" "$KUBO" ping --api=/ip4/127.0.0.1/tcp/5119 -n 1 "$A_ID" 2>&1) || fail "B ping A: $PONG"
echo "$PONG" | grep -q "Pong" || fail "no pong from A through relay: $PONG"
echo "$PONG" | head -2
echo "PASS: kubo dialed c-ipfs through the relay and pinged it"

cleanup
trap - EXIT
echo "ALL C-IPFS RELAY-CLIENT TESTS PASS"
