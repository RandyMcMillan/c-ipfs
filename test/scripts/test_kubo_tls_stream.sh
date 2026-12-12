#!/bin/bash
# Kubo 0.43.0 <-> c-ipfs native /tls/1.0.0 over TCP acceptance gate.
#
# Direction 1: Kubo dials c-ipfs (Kubo proposes /tls/1.0.0 first) and c-ipfs
#              must log Inbound /tls/1.0.0 session established (no "na").
# Direction 2: c-ipfs dials Kubo over /tls/1.0.0 (Outbound /tls/1.0.0 session
#              established) and fetches a 256 KiB block from Kubo via Bitswap
#              (/api/v0/cat) through the TLS + yamux session, SHA-256 verified.
#
# Usage: test/scripts/test_kubo_tls_stream.sh [c-ipfs-binary] [kubo-binary]
export CURL_HOME=${CURL_HOME:-/nonexistent}
curl() { command curl --disable "$@"; }
set -euo pipefail

CIPFS="${1:-./main/ipfs}"
KUBO="${2:-${KUBO_BIN:-/tmp/kubo-0.43.0-test/kubo/ipfs}}"

[ -x "$CIPFS" ] || { echo "FAIL: c-ipfs binary not found: $CIPFS" >&2; exit 1; }
[ -x "$KUBO" ] || { echo "SKIP: kubo binary not found: $KUBO" >&2; exit 0; }

RC=$(mktemp -d /tmp/tlsc.XXXXXX)
RK=$(mktemp -d /tmp/tlsk.XXXXXX)
PIDS=""

fail() {
    echo "FAIL: $1" >&2
    echo "--- c-ipfs tail ---" >&2
    tail -20 "$RC/daemon.log" 2>/dev/null | cat -v >&2 || true
    echo "--- kubo tail ---" >&2
    tail -20 "$RK/daemon.log" 2>/dev/null | cat -v >&2 || true
    exit 1
}

cleanup() {
    for p in $PIDS; do kill -9 "$p" 2>/dev/null || true; done
    rm -rf "$RC" "$RK"
}
trap cleanup EXIT

# Allocate 6 distinct free loopback ports (parallel test runs must not collide).
read -r C_SWARM_PORT C_API_PORT C_GW_PORT K_SWARM_PORT K_API_PORT K_GW_PORT < <(python3 - <<'PYEOF'
import socket
socks = [socket.socket(socket.AF_INET, socket.SOCK_STREAM) for _ in range(6)]
for s in socks:
    s.bind(("127.0.0.1", 0))
print(" ".join(str(s.getsockname()[1]) for s in socks))
for s in socks:
    s.close()
PYEOF
)

IPFS_PATH="$RC" "$CIPFS" init >/dev/null 2>&1 || fail "c-ipfs init"
python3 - "$RC" "$C_SWARM_PORT" "$C_API_PORT" "$C_GW_PORT" <<'PYEOF'
import json, sys
p = sys.argv[1] + '/config'
c = json.load(open(p))
c['Bootstrap'] = []
c['Addresses']['API'] = '/ip4/127.0.0.1/tcp/' + sys.argv[3]
c['Addresses']['Gateway'] = '/ip4/127.0.0.1/tcp/' + sys.argv[4]
c['Addresses']['Swarm'] = ['/ip4/127.0.0.1/tcp/' + sys.argv[2]]
c.setdefault('Discovery', {}).setdefault('MDNS', {})['Enabled'] = False
json.dump(c, open(p, 'w'), indent=2)
PYEOF

IPFS_PATH="$RK" "$KUBO" init >/dev/null 2>&1 || fail "kubo init"
IPFS_PATH="$RK" "$KUBO" config Addresses.API "/ip4/127.0.0.1/tcp/$K_API_PORT" >/dev/null
IPFS_PATH="$RK" "$KUBO" config Addresses.Gateway "/ip4/127.0.0.1/tcp/$K_GW_PORT" >/dev/null
IPFS_PATH="$RK" "$KUBO" config Addresses.Swarm --json "[\"/ip4/127.0.0.1/tcp/$K_SWARM_PORT\"]" >/dev/null
IPFS_PATH="$RK" "$KUBO" config Bootstrap --json '[]' >/dev/null
IPFS_PATH="$RK" "$KUBO" config Discovery.MDNS.Enabled --json 'false' >/dev/null

python3 -c 'import os,sys; open(sys.argv[1],"wb").write(os.urandom(256*1024))' "$RK/payload.bin"
KCID=$(IPFS_PATH="$RK" "$KUBO" add -Q "$RK/payload.bin" 2>/dev/null | tr -d '\r\n')
[ -n "$KCID" ] || fail "kubo add"
WANT_SHA=$(shasum -a 256 "$RK/payload.bin" | awk '{print $1}')
echo "kubo payload CID: $KCID"
echo "kubo payload SHA-256: $WANT_SHA"

IPFS_PATH="$RK" "$KUBO" daemon > "$RK/daemon.log" 2>&1 & PIDS="$PIDS $!"
IPFS_PATH="$RC" "$CIPFS" daemon > "$RC/daemon.log" 2>&1 & PIDS="$PIDS $!"

KID=""
CID_PEER=""
for _ in $(seq 1 40); do
    [ -z "$KID" ] && KID=$(IPFS_PATH="$RK" "$KUBO" id -f '<id>' 2>/dev/null || true)
    [ -z "$CID_PEER" ] && CID_PEER=$(grep -m1 "Daemon for" "$RC/daemon.log" 2>/dev/null | sed 's/.*Daemon for \([^ ]*\) is ready.*/\1/' || true)
    [ -n "$KID" ] && [ -n "$CID_PEER" ] && break
    sleep 0.25
done
[ -n "$KID" ] || fail "kubo id"
[ -n "$CID_PEER" ] || fail "c-ipfs id"
echo "kubo peer: $KID"
echo "c-ipfs peer: $CID_PEER"

echo "== 1. Kubo -> c-ipfs (/tls/1.0.0 inbound) =="
IPFS_PATH="$RK" "$KUBO" swarm connect "/ip4/127.0.0.1/tcp/$C_SWARM_PORT/p2p/$CID_PEER" >/dev/null 2>&1 \
    || fail "kubo swarm connect to c-ipfs"
ok=0
for _ in $(seq 1 20); do
    if grep -q "Inbound /tls/1.0.0 session established (peer $KID)" "$RC/daemon.log"; then
        ok=1
        break
    fi
    sleep 0.25
done
[ "$ok" = "1" ] || fail "c-ipfs did not establish inbound /tls/1.0.0 with $KID"
echo "PASS: inbound /tls/1.0.0 from $KID"

echo "== 2. c-ipfs -> Kubo Bitswap cat over TLS session (256 KiB) =="
curl -fsS -m 30 -X POST "http://127.0.0.1:$C_API_PORT/api/v0/cat?arg=$KCID" -o "$RC/fetched.bin" \
    || fail "cat $KCID from kubo over TLS"
GOT_SHA=$(shasum -a 256 "$RC/fetched.bin" | awk '{print $1}')
[ "$GOT_SHA" = "$WANT_SHA" ] || fail "SHA-256 mismatch: got $GOT_SHA want $WANT_SHA"
echo "PASS: 256 KiB fetched over /tls/1.0.0 + yamux, SHA-256 verified"

echo "== 3. c-ipfs -> Kubo (/tls/1.0.0 outbound) =="
curl -fsS -m 15 -X POST "http://127.0.0.1:$C_API_PORT/api/v0/swarm/connect?arg=/ip4/127.0.0.1/tcp/$K_SWARM_PORT/p2p/$KID" >/dev/null \
    || fail "c-ipfs swarm connect to kubo"
ok=0
for _ in $(seq 1 20); do
    if grep -q "Outbound /tls/1.0.0 session established" "$RC/daemon.log"; then
        ok=1
        break
    fi
    sleep 0.25
done
[ "$ok" = "1" ] || fail "c-ipfs did not establish outbound /tls/1.0.0 to $KID"
echo "PASS: outbound /tls/1.0.0 to $KID"

echo "ALL KUBO TLS STREAM INTEROP CHECKS PASSED"
