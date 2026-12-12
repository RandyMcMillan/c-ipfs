#!/bin/bash
# ignore any user ~/.curlrc — gates must see stock curl behavior (a curlrc
# UA disguise gets 403d by kubo's CSRF guard; observed on the M1)
export CURL_HOME=${CURL_HOME:-/nonexistent}
curl() { command curl --disable "$@"; }
# DHT iterative-lookup acceptance test: 3-node chain.
#
#   A <---> B <---> C        (A and C are NOT connected)
#
# C provides a CID (reprovide interval shortened to seconds); B stores the
# provider record. A asks its only peer B for providers and must iterate to
# C: FindProviders returns C, bitswap dials the stranger C, bytes come back.
# Pre-dial-on-demand this fails: A only ever queried connected peers (B),
# whose "closer peers" were unreachable without a session.
#
# Usage: test/scripts/test_dht_chain.sh [c-ipfs-binary]
set -euo pipefail

CIPFS="${1:-./main/ipfs}"

RA=$(mktemp -d /tmp/dhta.XXXXXX)
RB=$(mktemp -d /tmp/dhtb.XXXXXX)
RC=$(mktemp -d /tmp/dhtc.XXXXXX)
PIDS=""

fail() {
    echo "FAIL: $1" >&2
    for n in A B C; do
        eval "d=\$R$n"
        echo "--- $n tail ---" >&2
        tail -8 "$d/daemon.log" 2>/dev/null | cat -v >&2 || true
    done
    exit 1
}

cleanup() {
    for p in $PIDS; do kill -9 "$p" 2>/dev/null || true; done
}
trap cleanup EXIT

setup_node() { # repo, swarm_port, api_port, extra_config_fn
    local repo="$1" sport="$2" api="$3"
    IPFS_PATH="$repo" "$CIPFS" init >/dev/null 2>&1 || fail "init $repo"
    python3 - "$repo" "$sport" "$api" <<'PYEOF'
import json, sys
repo, sport, api = sys.argv[1], sys.argv[2], sys.argv[3]
p = repo + '/config'
c = json.load(open(p))
c['Bootstrap'] = []
c['Addresses']['API'] = '/ip4/127.0.0.1/tcp/' + api
c['Addresses']['Swarm'] = ['/ip4/127.0.0.1/tcp/' + sport]
c.setdefault('Reprovider', {})['Interval'] = '5'
# mDNS auto-connect would collapse the A->B->C isolation this test asserts
c.setdefault('Discovery', {}).setdefault('MDNS', {})['Enabled'] = False
json.dump(c, open(p, 'w'), indent=2)
PYEOF
}

# Allocate 6 distinct free loopback ports (parallel test runs must not collide).
read -r PA_S PA_A PB_S PB_A PC_S PC_A < <(python3 - <<'PYEOF'
import socket
socks = [socket.socket(socket.AF_INET, socket.SOCK_STREAM) for _ in range(6)]
for s in socks:
    s.bind(("127.0.0.1", 0))
print(" ".join(str(s.getsockname()[1]) for s in socks))
for s in socks:
    s.close()
PYEOF
)

setup_node "$RA" "$PA_S" "$PA_A"
setup_node "$RB" "$PB_S" "$PB_A"
setup_node "$RC" "$PC_S" "$PC_A"

echo "== starting C (provider) =="
echo "dht-chain-payload-$(date +%s)" > "$RC/payload.txt"
CID=$(IPFS_PATH="$RC" "$CIPFS" add "$RC/payload.txt" 2>/dev/null | awk '{print $2}' | head -1)
[ -n "$CID" ] || fail "add on C"
echo "CID: $CID"
IPFS_PATH="$RC" "$CIPFS" daemon > "$RC/daemon.log" 2>&1 & PIDS="$PIDS $!"
sleep 3
C_ID=$(grep -m1 "Daemon for" "$RC/daemon.log" | sed 's/.*Daemon for \([^ ]*\) is ready.*/\1/')
[ -n "$C_ID" ] || fail "C id"
echo "C: $C_ID"

echo "== starting B (middle) =="
IPFS_PATH="$RB" "$CIPFS" daemon > "$RB/daemon.log" 2>&1 & PIDS="$PIDS $!"
sleep 3
B_ID=$(grep -m1 "Daemon for" "$RB/daemon.log" | sed 's/.*Daemon for \([^ ]*\) is ready.*/\1/')
[ -n "$B_ID" ] || fail "B id"
# C dials B (not B->C): Provide announces to peers in C's peerstore with
# addresses, which inbound-only connections do not populate yet.
IPFS_PATH="$RC" "$CIPFS" swarm connect "/ip4/127.0.0.1/tcp/$PB_S/p2p/$B_ID" >/dev/null 2>&1 || fail "C connect B"
echo "C <-> B connected"

echo "== starting A (requester) =="
IPFS_PATH="$RA" "$CIPFS" daemon > "$RA/daemon.log" 2>&1 & PIDS="$PIDS $!"
sleep 3
B_ID=$(grep -m1 "Daemon for" "$RB/daemon.log" | sed 's/.*Daemon for \([^ ]*\) is ready.*/\1/')
[ -n "$B_ID" ] || fail "B id"
IPFS_PATH="$RA" "$CIPFS" swarm connect "/ip4/127.0.0.1/tcp/$PB_S/p2p/$B_ID" >/dev/null 2>&1 || fail "A connect B"
echo "A <-> B connected (A and C NOT connected)"

# The CLI add ran offline (no routing); announce now that B is connected so
# the ADD_PROVIDER reaches it.
curl -fsS -X POST "http://127.0.0.1:$PC_A/api/v0/dht/provide?arg=$CID" >/dev/null 2>&1 \
    || echo "WARN: dht/provide call failed; relying on reprovide"

echo "== waiting for C's provider record to reach B =="
sleep 5

echo "== A: cat $CID (must iterate A->B->C and fetch from stranger C) =="
GOT=""
for i in $(seq 1 24); do
    if IPFS_PATH="$RA" timeout 10 "$CIPFS" cat "$CID" > "$RA/got.txt" 2>/dev/null && [ -s "$RA/got.txt" ]; then
        GOT=1
        break
    fi
    sleep 2
done
[ -n "$GOT" ] || fail "A could not fetch $CID through the chain"
cmp -s "$RC/payload.txt" "$RA/got.txt" || fail "bytes differ"
echo "PASS: A fetched the CID provided only by stranger C (DHT iteration + dial-on-demand + bitswap)"

cleanup
trap - EXIT
echo "ALL DHT CHAIN TESTS PASS"
