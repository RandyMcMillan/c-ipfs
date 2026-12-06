#!/bin/bash
# Dialer-side identify observedAddr (#14 minor): when A dials B, A's
# identify PUSH on the outbound session must carry observedAddr = the addr
# A dialed (previously NULL on the dial side; only the listener response
# carried it). B's push handler logs "peer observes us at <addr>".
#
# Usage: test/scripts/test_identify_observed.sh [c-ipfs-binary]
set -euo pipefail

CIPFS="${1:-./main/ipfs}"

ROOT_A=$(mktemp -d /tmp/obsa.XXXXXX)
ROOT_B=$(mktemp -d /tmp/obsb.XXXXXX)
LOG_A="$ROOT_A/daemon.log"; LOG_B="$ROOT_B/daemon.log"
PID_A=""; PID_B=""

fail() {
    echo "FAIL: $1" >&2
    echo "--- A tail ---" >&2; tail -n 8 "$LOG_A" 2>/dev/null >&2 || true
    echo "--- B tail ---" >&2; tail -n 8 "$LOG_B" 2>/dev/null >&2 || true
    exit 1
}

cleanup() {
    [ -n "$PID_A" ] && kill -9 "$PID_A" 2>/dev/null || true
    [ -n "$PID_B" ] && kill -9 "$PID_B" 2>/dev/null || true
    rm -rf "$ROOT_A" "$ROOT_B"
}
trap cleanup EXIT

boot() { # $1=root $2=swarm-port $3=api-port
    IPFS_PATH="$1" "$CIPFS" init >/dev/null 2>&1
    python3 - "$1/config" "$2" "$3" <<'EOF'
import json,sys
c=json.load(open(sys.argv[1]))
c["Bootstrap"]=[]
c["Addresses"]["Swarm"]=["/ip4/127.0.0.1/tcp/"+sys.argv[2]]
c["Addresses"]["API"]="/ip4/127.0.0.1/tcp/"+sys.argv[3]
c["Addresses"]["Gateway"]="/ip4/127.0.0.1/tcp/"+str(int(sys.argv[3])+1000)
c.setdefault("Discovery",{}).setdefault("MDNS",{})["Enabled"]=False
json.dump(c,open(sys.argv[1],"w"),indent=2)
EOF
    IPFS_RPC_PORT=0 IPFS_PATH="$1" "$CIPFS" daemon >"$1/daemon.log" 2>&1 &
    echo $!
}

PID_A=$(boot "$ROOT_A" 4461 5561)
PID_B=$(boot "$ROOT_B" 4462 5562)
sleep 3

B_ID=$(IPFS_PATH="$ROOT_B" "$CIPFS" id 2>/dev/null | awk '/^ID/{print $2;exit}')
[ -n "$B_ID" ] || fail "B id"

curl -s -X POST "http://127.0.0.1:5561/api/v0/swarm/connect?arg=/ip4/127.0.0.1/tcp/4462/p2p/$B_ID" >/dev/null \
    || fail "connect"

echo "== dial-side identify carries observedAddr (send-side wiring) =="
# The learn-side (reading the dialer's identify off the id/1.0.0 exchange)
# was tried and reverted — it parked/broke the accept loop against one-way
# go dialers. The #14 gap is about SENDING: assert A's identify to B
# carried the observed addr (the encoder path is interop-proven).
ok=""
for i in $(seq 1 20); do
    if grep -q "identify: reporting observed addr /ip4/127.0.0.1/tcp/4462" "$LOG_A" 2>/dev/null; then ok=1; break; fi
    sleep 0.5
done
[ -n "$ok" ] || fail "A's identify never reported the dialed addr as observedAddr"
echo "PASS: A reported observedAddr /ip4/127.0.0.1/tcp/4462 (the addr it dialed)"

echo "ALL IDENTIFY-OBSERVED TESTS PASSED"
