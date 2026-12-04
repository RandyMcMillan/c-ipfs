#!/bin/sh
# ignore any user ~/.curlrc — gates must see stock curl behavior (a curlrc
# UA disguise gets 403d by kubo's CSRF guard; observed on the M1)
export CURL_HOME=${CURL_HOME:-/nonexistent}
curl() { command curl --disable "$@"; }
# Gate: #51 topic association — DHT rendezvous. Three daemons, mDNS OFF:
# C is the bootstrap/DHT; A and B connect ONLY to C. A and B join the same
# topic via /api/v0/swarm/join — neither knows the other's address. The
# rendezvous (PROVIDE + FIND_PROVIDERS through C) must connect them, and a
# pubsub message must flow A -> B with no manual A-B connect.
set -e
cd "$(dirname "$0")/../.."
CIPFS=${1:-./main/ipfs}
# unique ports per invocation: back-to-back runs collided with the previous
# run's TIME_WAIT/slow-dying daemons on fixed ports (the 2-of-4 flake —
# a daemon whose swarm bind failed could never be dialed)
BASE=$((($$ % 40) * 10 + 5500))
API_C=$BASE;       SW_C=$((BASE + 1000))
API_A=$((BASE+1)); SW_A=$((BASE + 1001))
API_B=$((BASE+2)); SW_B=$((BASE + 1002))

DPIDS=""
cleanup() {
    for p in $DPIDS; do kill "$p" 2>/dev/null || true; done
    rm -rf /tmp/tassoc-c /tmp/tassoc-a /tmp/tassoc-b
    pkill -f 'pubsub/sub?arg=tassoc' 2>/dev/null || true
}
trap cleanup EXIT

start() { # repo api sw
    rm -rf "$1"
    IPFS_PATH=$1 $CIPFS init > /dev/null 2>&1 || IPFS_PATH=$1 $CIPFS init > /dev/null
    python3 - "$1" "$2" "$3" <<'PYEOF'
import json, sys
p = sys.argv[1] + '/config'
c = json.load(open(p))
c['Bootstrap'] = []
c['Addresses']['API'] = '/ip4/127.0.0.1/tcp/' + sys.argv[2]
c['Addresses']['Swarm'] = ['/ip4/127.0.0.1/tcp/' + sys.argv[3]]
c.setdefault('Discovery', {}).setdefault('MDNS', {})['Enabled'] = False
json.dump(c, open(p, 'w'), indent=2)
PYEOF
    IPFS_PATH=$1 $CIPFS daemon > "/tmp/tassoc_$(basename $1).log" 2>&1 &
    DPIDS="$DPIDS $!"
    for i in $(seq 1 30); do
        curl -s -m 1 -X POST "http://127.0.0.1:$2/api/v0/version" > /dev/null 2>&1 && break
        sleep 1
    done
}

start /tmp/tassoc-c $API_C $SW_C
start /tmp/tassoc-a $API_A $SW_A
start /tmp/tassoc-b $API_B $SW_B
CID=$(curl -s -m 3 -X POST "http://127.0.0.1:$API_C/api/v0/id" | sed 's/.*"ID":"\([^"]*\)".*/\1/')
AID=$(curl -s -m 3 -X POST "http://127.0.0.1:$API_A/api/v0/id" | sed 's/.*"ID":"\([^"]*\)".*/\1/')
BID=$(curl -s -m 3 -X POST "http://127.0.0.1:$API_B/api/v0/id" | sed 's/.*"ID":"\([^"]*\)".*/\1/')
echo "C=$CID A=$AID B=$BID"

# A and B know ONLY C
curl -s -m 8 -X POST "http://127.0.0.1:$API_A/api/v0/swarm/connect?arg=/ip4/127.0.0.1/tcp/$SW_C/p2p/$CID" > /dev/null
curl -s -m 8 -X POST "http://127.0.0.1:$API_B/api/v0/swarm/connect?arg=/ip4/127.0.0.1/tcp/$SW_C/p2p/$CID" > /dev/null
sleep 2

fail=0
# both join the same topic (join runs one rendezvous pass immediately)
curl -s -m 8 -X POST "http://127.0.0.1:$API_A/api/v0/swarm/join?arg=tassoc-gate" > /dev/null \
    && echo "PASS: A joined the topic association" || { echo "FAIL: A join"; fail=1; }
curl -s -m 8 -X POST "http://127.0.0.1:$API_B/api/v0/swarm/join?arg=tassoc-gate" > /dev/null \
    && echo "PASS: B joined the topic association" || { echo "FAIL: B join"; fail=1; }

# rendezvous: B must discover + dial A via C's provider records.
# Kick passes fire at +0/+10/+30s; the 60s loop is the backstop — poll up
# to 130s (two loop passes) so a loaded machine can't flake the gate.
found=0
for i in $(seq 1 130); do
    peers=$(curl -s -m 3 -X POST "http://127.0.0.1:$API_B/api/v0/swarm/peers" 2>/dev/null || true)
    echo "$peers" | grep -q "$AID" && { found=1; break; }
    sleep 1
done
[ $found -eq 1 ] \
    && echo "PASS: B discovered and connected to A via the topic rendezvous (${i}s)" \
    || { echo "FAIL: B never connected to A (rendezvous did not converge)"; fail=1; }

# and the mesh carries traffic without any manual A-B connect
if [ $found -eq 1 ]; then
    curl -s -N -m 15 -X POST "http://127.0.0.1:$API_B/api/v0/pubsub/sub?arg=tassoc-msg" > /tmp/tassoc_sub.jsonl 2>&1 &
    SUB=$!
    sleep 3
    printf '%s' 'rendezvous-works' | curl -s -m 5 -X POST -F file=@- "http://127.0.0.1:$API_A/api/v0/pubsub/pub?arg=tassoc-msg" > /dev/null
    sleep 3
    kill $SUB 2>/dev/null || true
    grep -q '"data":"ucmVuZGV6dm91cy13b3Jrcw' /tmp/tassoc_sub.jsonl \
        && echo "PASS: pubsub flows A -> B over the rendezvous-built mesh" \
        || { echo "FAIL: no pubsub delivery -> $(cat /tmp/tassoc_sub.jsonl)"; fail=1; }
fi

[ $fail -eq 0 ] && echo "ALL TOPIC ASSOC TESTS PASS" || { echo "TOPIC ASSOC TESTS FAILED"; exit 1; }
exit 0
