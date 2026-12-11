#!/bin/bash
# ignore any user ~/.curlrc — gates must see stock curl behavior (a curlrc
# UA disguise gets 403d by kubo's CSRF guard; observed on the M1)
export CURL_HOME=${CURL_HOME:-/nonexistent}
curl() { command curl --disable "$@"; }
# c-ipfs <-> Helia (JS libp2p) interoperability end-to-end:
#
#   H = Helia headless relay (helia/server.js, NO_BOOTSTRAP=1, isolated ports)
#
#   Test 1: v2-stack dial probe (test/test_v2_kubo) dials H directly ->
#           verifies noise handshake + yamux + multistream from c-libp2p's v2
#           stack without a full daemon.
#   Test 2: c-ipfs daemon with Swarm.RelayClient.StaticRelays=[H] autorelays:
#           must log "autorelay: RESERVED on <H id>" (circuit relay v2 client,
#           exercises the yamux SYN-ACK interop path) and H's /api/relay must
#           report the reservation.
#   Test 3: connection persistence — polls /api/relay for the daemon's peer id
#           for PERSIST_MIN_SECS after the reserve. This is the regression
#           gate for the yamux WINDOW_UPDATE+FIN bug (js-yamux FINs streams on
#           WINDOW_UPDATE frames; missing them let @libp2p/ping's second
#           interval ping abort the whole connection ~10-14s in — see
#           docs/INTEROP.md). 25s covers two 10s ping intervals.
#
# Usage: test/scripts/test_helia_interop.sh [c-ipfs-binary] [helia-dir]
# Env:   PERSIST_MIN_SECS (default 25)
set -euo pipefail

CIPFS="${1:-./main/ipfs}"
HELIA_DIR="${2:-./helia}"
V2_PROBE="./test/test_v2_kubo"
PERSIST_MIN_SECS="${PERSIST_MIN_SECS:-25}"

# Isolated ports: never collide with a developer's running helia (4501/4502/8080),
# IPFS Desktop (4001/4002), or the kubo interop scripts (44xx/5xxx/8xxx).
H_TCP=4611; H_WS=4612; H_HTTP=4613
A_API=4614; A_SWARM=4615; A_GW=4616

ROOT_H_LOG=$(mktemp /tmp/helia-interop-hlog.XXXXXX)
ROOT_A=$(mktemp -d /tmp/helia-interop-A.XXXXXX)
LOG_A="$ROOT_A/daemon.log"
PID_H=""; PID_A=""; PID_B=""
ROOT_B=$(mktemp -d /tmp/helia-interop-B.XXXXXX)
LOG_B="$ROOT_B/daemon.log"

fail() {
    echo "FAIL: $1" >&2
    echo "--- H (helia) tail ---" >&2; tail -n 15 "$ROOT_H_LOG" 2>/dev/null >&2 || true
    echo "--- A (c-ipfs) tail ---" >&2; tail -n 15 "$LOG_A" 2>/dev/null >&2 || true
    exit 1
}

cleanup() {
    [ -n "$PID_H" ] && kill "$PID_H" 2>/dev/null || true
    [ -n "$PID_A" ] && kill -9 "$PID_A" 2>/dev/null || true
    [ -n "$PID_B" ] && kill -9 "$PID_B" 2>/dev/null || true
}
trap cleanup EXIT

command -v node >/dev/null || fail "node not found (need >= 22)"
command -v curl >/dev/null || fail "curl not found"
[ -f "$HELIA_DIR/server.js" ] || fail "helia harness not found at $HELIA_DIR"

# Helia deps: reproducible install from the committed lockfile.
if [ ! -d "$HELIA_DIR/node_modules" ]; then
    echo "== installing helia deps (npm ci) =="
    (cd "$HELIA_DIR" && npm ci --no-audit --no-fund) || fail "npm ci in $HELIA_DIR"
fi

# The v2 dial probe (links c-libp2p's v2 stack directly). Always run make:
# it is not part of the default test build, and a stale binary silently
# predates v2 fixes (make relinks only when the v2 objects are newer).
echo "== building $V2_PROBE =="
make -C test HAS_LSQUIC="${HAS_LSQUIC:-true}" test_v2_kubo >/dev/null || fail "build test_v2_kubo"

echo "== starting Helia (NO_BOOTSTRAP=1, tcp:$H_TCP http:$H_HTTP) =="
for p in $H_TCP $H_WS $H_HTTP; do
    if lsof -nP -iTCP:$p -sTCP:LISTEN >/dev/null 2>&1; then
        fail "port $p already in use (stray helia from an earlier run?)"
    fi
done
# Start node directly (no subshell) so PID_H is node's own pid and the
# cleanup trap really kills it.
NO_BOOTSTRAP=1 LIBP2P_TCP_PORT=$H_TCP LIBP2P_WS_PORT=$H_WS PORT=$H_HTTP \
    node "$HELIA_DIR/server.js" >"$ROOT_H_LOG" 2>&1 & PID_H=$!
H_ID=""
for i in $(seq 1 60); do
    H_ID=$(awk '/peer id:/{print $3;exit}' "$ROOT_H_LOG" 2>/dev/null || true)
    [ -n "$H_ID" ] && break
    kill -0 "$PID_H" 2>/dev/null || fail "helia exited during startup"
    sleep 0.5
done
[ -n "$H_ID" ] || fail "helia did not report a peer id"
H_ADDR="/ip4/127.0.0.1/tcp/$H_TCP/p2p/$H_ID"
echo "H: $H_ID"

echo "== Test 1: v2-stack dial probe -> Helia =="
IPFS_PATH="$ROOT_A" "$CIPFS" init >/dev/null 2>&1 || fail "A init"
PROBE_OUT=$(IPFS_PATH="$ROOT_A" "$V2_PROBE" "$ROOT_A" "$H_ADDR" 2>&1) || fail "v2 dial probe: $PROBE_OUT"
echo "$PROBE_OUT" | grep -q "v2 dial succeeded" || fail "v2 dial probe did not succeed: $PROBE_OUT"
echo "PASS: v2 stack (noise+yamux+multistream) dialed Helia"

echo "== Test 2: c-ipfs autorelay RESERVE on Helia =="
python3 - "$ROOT_A/config" "$H_ADDR" "$A_API" "$A_SWARM" "$A_GW" <<'EOF' || fail "A config"
import json,sys
c=json.load(open(sys.argv[1])); c["Bootstrap"]=[]
c["Swarm"]["RelayClient"]={"Enabled":True,"StaticRelays":[sys.argv[2]]}
c["Addresses"]["API"]="/ip4/127.0.0.1/tcp/"+sys.argv[3]
c["Addresses"]["Swarm"]=["/ip4/127.0.0.1/tcp/"+sys.argv[4]]
c["Addresses"]["Gateway"]="/ip4/127.0.0.1/tcp/"+sys.argv[5]
json.dump(c,open(sys.argv[1],"w"),indent=2)
EOF
A_ID=$(IPFS_PATH="$ROOT_A" "$CIPFS" id 2>/dev/null | awk '/^ID/{print $2;exit}')
[ -n "$A_ID" ] || fail "A peer id"
echo "A: $A_ID"

IPFS_PATH="$ROOT_A" DEBUG_relay=true "$CIPFS" daemon >"$LOG_A" 2>&1 & PID_A=$!
RESERVED=""
for i in $(seq 1 60); do
    if grep -q "autorelay: RESERVED on $H_ID" "$LOG_A" 2>/dev/null; then RESERVED=1; break; fi
    kill -0 "$PID_A" 2>/dev/null || fail "A daemon exited"
    sleep 0.5
done
[ -n "$RESERVED" ] || fail "A did not reserve on Helia (autorelay)"

api() { curl -s "http://127.0.0.1:$H_HTTP/api/relay"; }
RESV=$(api | python3 -c 'import sys,json;print(json.load(sys.stdin)["reservations"])' 2>/dev/null || echo 0)
[ "$RESV" -ge 1 ] || fail "Helia /api/relay shows no reservation (got $RESV)"
echo "PASS: c-ipfs reserved on Helia relay (reservations=$RESV)"

echo "== Test 3: connection persistence after reserve =="
SURVIVED=0
for i in $(seq 1 "$PERSIST_MIN_SECS"); do
    if api | python3 -c "import sys,json;d=json.load(sys.stdin);exit(0 if '$A_ID' in d['peers'] else 1)" 2>/dev/null; then
        SURVIVED=$i
    else
        break
    fi
    sleep 1
done
if [ "$SURVIVED" -ge "$PERSIST_MIN_SECS" ]; then
    echo "PASS: connection to Helia alive ${SURVIVED}s after reserve"
else
    fail "connection to Helia dropped ~${SURVIVED}s after reserve (must survive ${PERSIST_MIN_SECS}s — yamux FIN regression? see docs/INTEROP.md)"
fi

echo "== Test 4: c-ipfs ping -> Helia (JS ping responder) =="
PONG=$(IPFS_PATH="$ROOT_A" timeout 20 "$CIPFS" ping "$H_ADDR" 2>&1) || fail "ping CLI failed: $PONG"
echo "$PONG" | grep -qi "pong\|round-trip\|time=" || fail "no pong from Helia: $PONG"
echo "PASS: c-ipfs pinged Helia over the direct connection"

echo "== Test 5: c-ipfs circuit-dial through the Helia relay =="
# B (c-ipfs) -> hop CONNECT via Helia's JS relay -> A (c-ipfs). Exercises
# the circuit-dial client against a JS relay server, then the DCUtR
# auto-trigger should upgrade the relayed connection (both ends c-ipfs).
IPFS_PATH="$ROOT_B" "$CIPFS" init >/dev/null 2>&1 || fail "B init"
python3 - "$ROOT_B/config" <<'EOF' || fail "B config"
import json,sys
c=json.load(open(sys.argv[1])); c["Bootstrap"]=[]
c["Addresses"]["API"]="/ip4/127.0.0.1/tcp/4617"
c["Addresses"]["Swarm"]=["/ip4/127.0.0.1/tcp/4618"]
c["Addresses"]["Gateway"]="/ip4/127.0.0.1/tcp/4619"
json.dump(c,open(sys.argv[1],"w"),indent=2)
EOF
IPFS_PATH="$ROOT_B" DEBUG_relay=true DEBUG_dcutr=true "$CIPFS" daemon >"$LOG_B" 2>&1 & PID_B=$!
for i in $(seq 1 60); do grep -q "is ready on port" "$LOG_B" 2>/dev/null && break; sleep 0.5; done
CIRC="$H_ADDR/p2p-circuit/p2p/$A_ID"
IPFS_PATH="$ROOT_B" "$CIPFS" swarm connect "$CIRC" >"$ROOT_B/connect.out" 2>&1     || fail "circuit dial via Helia failed: $(cat "$ROOT_B/connect.out")"
grep -aq "circuit dial: connected to $A_ID through the relay" "$LOG_B"     || fail "B log missing circuit-dial success via Helia"
echo "PASS: c-ipfs circuit-dialed through the Helia (JS) relay"
UP=""
for i in $(seq 1 30); do
    if grep -aq "hole punch: direct connection" "$LOG_A" "$LOG_B" 2>/dev/null; then UP=1; break; fi
    sleep 0.5
done
if [ -n "$UP" ]; then
    echo "PASS: relayed connection via Helia upgraded to direct (DCUtR)"
else
    echo "WARN: no DCUtR upgrade observed via Helia relay (relayed path still verified)"
fi

echo "== Test 6: libp2p-js subsystem compat suite vs c-libp2p =="
# JS-driven explicit checks: identify fields, ping x3, a 25-stream
# FIN-storm (regression gate for the yamux FIN-on-WINDOW_UPDATE fix),
# 10-way concurrent mux, connection survival.
COMPAT=$(cd "$HELIA_DIR" && node compat-suite.js "/ip4/127.0.0.1/tcp/4615/p2p/$A_ID" 2>&1) || { echo "$COMPAT"; fail "compat suite failed"; }
echo "$COMPAT" | grep -c "^PASS" | xargs echo "  compat checks passed:"
echo "$COMPAT" | grep -q "^FAIL" && { echo "$COMPAT"; fail "compat suite reported FAIL"; }
echo "PASS: libp2p-js subsystem compat suite"

cleanup
trap - EXIT
echo "ALL HELIA INTEROP TESTS PASS"
