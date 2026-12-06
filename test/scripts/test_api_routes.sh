#!/bin/bash
# ignore any user ~/.curlrc — gates must see stock curl behavior (a curlrc
# UA disguise gets 403d by kubo's CSRF guard; observed on the M1)
export CURL_HOME=${CURL_HOME:-/nonexistent}
curl() { command curl --disable "$@"; }
# HTTP API routes (#27): refs, ping, routing alias, dns — kubo-compat shapes.
#
#  1. refs: direct + recursive on a multi-chunk file; cross-checked against
#     kubo's refs of the SAME dag (carried over via CAR export/import).
#  2. ping: kubo JSON-lines shape, real pongs between two c-ipfs daemons.
#  3. routing: alias of dht (findprovs response shape).
#  4. dns: real DNSLink resolution (skipped without internet DNS).
#
# Usage: test/scripts/test_api_routes.sh [c-ipfs-binary] [kubo-binary]
set -euo pipefail

CIPFS="${1:-./main/ipfs}"
KUBO="${2:-/Users/Shared/github/kubo/cmd/ipfs/ipfs}"

[ -x "$CIPFS" ] || { echo "SKIP: c-ipfs binary $CIPFS not found"; exit 0; }

RA=$(mktemp -d /tmp/apia.XXXXXX)
RB=$(mktemp -d /tmp/apib.XXXXXX)
WORK=$(mktemp -d /tmp/apiw.XXXXXX)
PIDS=""
fail() { echo "FAIL: $1" >&2; exit 1; }
cleanup() { for p in $PIDS; do kill -9 "$p" 2>/dev/null || true; done; }
trap cleanup EXIT

setup_node() { # repo, swarm_port, api_port
    local repo="$1" sport="$2" api="$3"
    IPFS_PATH="$repo" "$CIPFS" init >/dev/null 2>&1 || fail "init $repo"
    python3 - "$repo" "$sport" "$api" <<'PYEOF'
import json, sys
repo, sport, api = sys.argv[1], sys.argv[2], sys.argv[3]
p = repo + '/config'
c = json.load(open(p))
c['Bootstrap'] = []
c['Addresses']['API'] = '/ip4/127.0.0.1/tcp/' + api
c['Addresses']['Swarm'] = ['/ip4/0.0.0.0/tcp/' + sport]
c.setdefault('Discovery', {}).setdefault('MDNS', {})['Enabled'] = False
json.dump(c, open(p, 'w'), indent=2)
PYEOF
}

setup_node "$RA" 4795 5795
setup_node "$RB" 4796 5796

# multi-chunk file so refs has links to list
head -c 614400 /dev/urandom > "$WORK/blob.bin"
CID=$(IPFS_PATH="$RA" "$CIPFS" add "$WORK/blob.bin" 2>/dev/null | head -1 | awk '{print $2}')
[ -n "$CID" ] || fail "add"
echo "CID: $CID"

IPFS_PATH="$RA" "$CIPFS" daemon > "$RA/daemon.log" 2>&1 & PIDS="$PIDS $!"
IPFS_PATH="$RB" "$CIPFS" daemon > "$RB/daemon.log" 2>&1 & PIDS="$PIDS $!"
sleep 5
B_ID=$(grep -m1 "Daemon for" "$RB/daemon.log" | sed 's/.*Daemon for \([^ ]*\) is ready.*/\1/')
[ -n "$B_ID" ] || fail "B id"

API_A="http://127.0.0.1:5795/api/v0"

echo "== refs: direct =="
DIRECT=$(curl -sf -X POST "$API_A/refs?arg=$CID" --max-time 15) || fail "refs request"
NL=$(echo "$DIRECT" | grep -c '"Ref"')
[ "$NL" = "3" ] || fail "expected 3 direct refs, got $NL: $DIRECT"
echo "$DIRECT" | grep -q '^{"Ref":"Qm[1-9A-HJ-NP-Za-km-z]*"}$' || fail "refs line shape"
echo "PASS: refs direct (3 refs, kubo line shape)"

echo "== refs: recursive =="
REC=$(curl -sf -X POST "$API_A/refs?arg=$CID&r=true" --max-time 15) || fail "refs -r request"
NRL=$(echo "$REC" | grep -c '"Ref"')
[ "$NRL" -ge 3 ] || fail "recursive refs < direct"
echo "PASS: refs recursive ($NRL refs)"

if [ -x "$KUBO" ]; then
    echo "== refs: kubo cross-check (same DAG via CAR) =="
    RK=$(mktemp -d /tmp/apik.XXXXXX)
    IPFS_PATH="$RK" "$KUBO" init >/dev/null 2>&1 || fail "kubo init"
    IPFS_PATH="$RA" "$CIPFS" dag export "$CID" 2>/dev/null > "$WORK/x.car" || fail "car export"
    IPFS_PATH="$RK" "$KUBO" dag import "$WORK/x.car" >/dev/null 2>&1 || fail "kubo car import"
    KREFS=$(IPFS_PATH="$RK" "$KUBO" refs "$CID" 2>/dev/null | sort)
    CREFS=$(echo "$DIRECT" | python3 -c "import json,sys
for l in sys.stdin: print(json.loads(l)['Ref'])" | sort)
    [ "$KREFS" = "$CREFS" ] || fail "refs mismatch vs kubo: kubo=[$KREFS] c-ipfs=[$CREFS]"
    echo "PASS: refs identical to kubo for the same DAG"
else
    echo "SKIP: kubo cross-check (no kubo binary)"
fi

echo "== ping =="
PONG=$(curl -sf -X POST "$API_A/ping?arg=/ip4/127.0.0.1/tcp/4796/p2p/$B_ID&count=3" --max-time 30) || fail "ping request"
NOK=$(echo "$PONG" | grep -c '"Success":true')
[ "$NOK" = "3" ] || fail "expected 3 pongs, got: $PONG"
echo "$PONG" | grep -q '"Time":[0-9]' || fail "ping Time field missing"
echo "PASS: ping (3 pongs, kubo JSON shape)"

echo "== routing alias =="
ROUT=$(curl -sf -X POST "$API_A/routing/findprovs?arg=$CID" --max-time 15) || fail "routing request"
echo "$ROUT" | grep -q '"Responses"' || fail "routing shape: $ROUT"
echo "PASS: routing alias (dht findprovs shape)"

echo "== dns =="
if curl -sf --max-time 5 "https://example.com" -o /dev/null 2>&1; then
    DNS=$(curl -sf -X POST "$API_A/dns?arg=ipfs.tech" --max-time 20) || fail "dns request"
    echo "$DNS" | grep -q '"Path":"/ipfs/' || fail "dns shape: $DNS"
    echo "PASS: dns (DNSLink -> $(echo "$DNS" | python3 -c 'import json,sys; print(json.load(sys.stdin)["Path"][:40])')...)"
else
    echo "SKIP: dns (no internet)"
fi

echo "== pubsub pub/ls/peers (via the daemon hub) =="
SUB_OUT="$WORK/pubsub-sub.out"
IPFS_PATH="$RB" "$CIPFS" pubsub sub "/ip4/127.0.0.1/tcp/4795/p2p/$(grep -m1 'Daemon for' "$RA/daemon.log" | sed 's/.*Daemon for \([^ ]*\) is ready.*/\1/')" apitest 20 > "$SUB_OUT" 2>/dev/null & PIDS="$PIDS $!"
sleep 3
LS=$(curl -sf -X POST "$API_A/pubsub/ls" --max-time 10) || fail "pubsub ls"
# #49: ls re-encodes topics multibase-u (kubo's urlArgsEncoder) — accept
# both the plain and the canonical form ("apitest" -> "uYXBpdGVzdA")
echo "$LS" | grep -qE '"apitest"|"uYXBpdGVzdA"' || fail "pubsub ls missing topic: $LS"
PEERS=$(curl -sf -X POST "$API_A/pubsub/peers" --max-time 10) || fail "pubsub peers"
echo "$PEERS" | grep -qE '"apitest"|"uYXBpdGVzdA"' || fail "pubsub peers missing topic: $PEERS"
curl -sf -X POST "$API_A/pubsub/pub?arg=apitest&arg=api-route-hello" --max-time 10 >/dev/null || fail "pubsub pub"
FOUND=0
for i in $(seq 1 10); do
    grep -q "api-route-hello" "$SUB_OUT" 2>/dev/null && { FOUND=1; break; }
    sleep 1
done
[ "$FOUND" = "1" ] || fail "subscriber did not receive the API publish"
echo "PASS: pubsub pub/ls/peers (publish delivered through the hub)"

echo "ALL API ROUTE TESTS PASS"
