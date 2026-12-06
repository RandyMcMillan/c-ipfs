#!/bin/bash
# Yamux keepalive + GO_AWAY-on-shutdown gate (#6):
#
#   Test 1: keepalive keeps an IDLE session alive — with a 200ms interval,
#           A<->B stay peered across 10+ ping cycles with no traffic.
#   Test 2: keepalive failure reaps a dead peer — B is kill -9'd (no FIN,
#           a black hole); A's keepalive ping times out and the session is
#           torn down (B disappears from A's swarm peers) instead of
#           lingering as a zombie.
#   Test 3: graceful shutdown sends GO_AWAY — `ipfs shutdown` on A closes
#           the session cleanly and B drops A from its peer list.
#
# Usage: test/scripts/test_yamux_keepalive.sh [c-ipfs-binary]
set -euo pipefail

CIPFS="${1:-./main/ipfs}"
export IPFS_YAMUX_KEEPALIVE_MS=200

ROOT_A=$(mktemp -d /tmp/ka-a.XXXXXX)
ROOT_B=$(mktemp -d /tmp/ka-b.XXXXXX)
PID_A=""; PID_B=""

fail() {
    echo "FAIL: $1" >&2
    mkdir -p ci-fail-logs
    cp "$ROOT_A/daemon.log" ci-fail-logs/keepalive-A.log 2>/dev/null || true
    cp "$ROOT_B/daemon.log" ci-fail-logs/keepalive-B.log 2>/dev/null || true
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

peers_of() { # $1=api-port -> peer count
    curl -s -X POST "http://127.0.0.1:$1/api/v0/swarm/peers" 2>/dev/null \
        | python3 -c 'import sys,json
try:
    print(len(json.load(sys.stdin).get("Peers") or []))
except Exception:
    print(0)'
}

PID_A=$(boot "$ROOT_A" 4691 5691)
PID_B=$(boot "$ROOT_B" 4692 5692)
sleep 3

B_ID=$(IPFS_PATH="$ROOT_B" "$CIPFS" id 2>/dev/null | awk '/^ID/{print $2}')
[ -n "$B_ID" ] || fail "B id"

curl -s -X POST "http://127.0.0.1:5691/api/v0/swarm/connect?arg=/ip4/127.0.0.1/tcp/4692/p2p/$B_ID" >/dev/null || fail "connect"
sleep 1
[ "$(peers_of 5691)" -ge 1 ] || fail "A sees B after connect"

echo "== Test 1: idle session survives 10+ keepalive cycles =="
sleep 3   # 15 intervals at 200ms
[ "$(peers_of 5691)" -ge 1 ] || fail "session dropped despite keepalives (A side)"
[ "$(peers_of 5692)" -ge 1 ] || fail "session dropped despite keepalives (B side)"
echo "PASS: idle session alive after 15 keepalive cycles"

echo "== Test 2: keepalive reaps a black-holed peer =="
# kill -STOP freezes B: the kernel keeps ACKing TCP so writes succeed, but
# no yamux PING-ACK ever comes back — the true NAT-drop black hole. (A
# kill -9 would send FIN and the reader would reap the session without the
# keepalive ever being exercised.)
kill -STOP "$PID_B" 2>/dev/null || fail "STOP B"
# 200ms interval + 10s ping timeout: allow 20s for the reap
gone=0
for i in $(seq 1 40); do
    [ "$(peers_of 5691)" -eq 0 ] && { gone=1; break; }
    sleep 0.5
done
kill -9 "$PID_B" 2>/dev/null || true
wait "$PID_B" 2>/dev/null || true
PID_B=""
[ "$gone" -eq 1 ] || fail "frozen peer still listed after 20s (keepalive did not reap)"
echo "PASS: black-holed (STOPped) peer reaped by keepalive"

echo "== Test 3: graceful shutdown sends GO_AWAY =="
PID_B=$(boot "$ROOT_B" 4692 5692)
sleep 3
B_ID=$(IPFS_PATH="$ROOT_B" "$CIPFS" id 2>/dev/null | awk '/^ID/{print $2}')
curl -s -X POST "http://127.0.0.1:5691/api/v0/swarm/connect?arg=/ip4/127.0.0.1/tcp/4692/p2p/$B_ID" >/dev/null || fail "reconnect"
sleep 1
[ "$(peers_of 5692)" -ge 1 ] || fail "B sees A after reconnect"
# graceful: the API shutdown drives the daemon's exit path (goaway-all)
curl -s -X POST "http://127.0.0.1:5691/api/v0/shutdown" >/dev/null 2>&1 || true
gone=0
for i in $(seq 1 20); do
    [ "$(peers_of 5692)" -eq 0 ] && { gone=1; break; }
    sleep 0.5
done
[ "$gone" -eq 1 ] || fail "B still lists A 10s after A's graceful shutdown (no GO_AWAY?)"
echo "PASS: graceful shutdown dropped the session on the peer"

echo "ALL YAMUX KEEPALIVE TESTS PASSED"
