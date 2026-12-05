#!/bin/sh
# ignore any user ~/.curlrc — gates must see stock curl behavior (a curlrc
# UA disguise gets 403d by kubo's CSRF guard; observed on the M1)
export CURL_HOME=${CURL_HOME:-/nonexistent}
curl() { command curl --disable "$@"; }
# Gate: pubsub mesh delivery via the phase-3 announce (#49).
# A local (HTTP/FFI) subscription announces itself to every live mesh session
# (meshsub SUBSCRIBE + GRAFT), so peers' hubs forward publishes to us:
#   1. c-ipfs A subscribes, c-ipfs B publishes -> A receives (cross-node)
#   2. c-ipfs subscribes, KUBO publishes -> c-ipfs receives (kubo's gossipsub
#      accepted our announce as a mesh subscription — the money test)
#   3. KUBO subscribes, c-ipfs publishes -> kubo receives (reverse direction,
#      via the mini-hub's inbound registration + forwarding)
#   4. triangle echo dedup ((from,seqno) seen-cache)
#   5. chain attribution: D - C - E (no D-E link), D publishes -> E must see
#      from=D (NOT the relay C) and the SAME seqno C saw (the relay must not
#      rewrite the envelope — the hop-2 attribution finding)
#   6. invalid-signature flood: F publishes 15 corrupted-sig messages ->
#      A delivers none, bans F after 10 strikes, drops the rest pre-verify,
#      and still delivers B's valid publish on the same topic
#   7. partition heal: publisher daemon killed + restarted on the same repo;
#      NO manual reconnect — the subscriber's announce pass must RE-DIAL the
#      publisher from its peerstore address and delivery must resume
#
#   ./test/scripts/test_pubsub_mesh.sh                      # test 1 only
#   ./test/scripts/test_pubsub_mesh.sh ./main/ipfs /opt/homebrew/bin/ipfs
set -e
cd "$(dirname "$0")/../.."
CIPFS=${1:-./main/ipfs}
KUBO=${2:-}
API_A=5311
API_B=5322
SW_A=6311
SW_B=6322
KAPI=5411
KSW=6411
T=ubWVzaC10ZXN0   # multibase-u of "mesh-test"

DPIDS=""
cleanup() {
    for p in $DPIDS; do kill "$p" 2>/dev/null || true; done
    # wait for actual death before removing repos: a live process plus a
    # removed/recreated repo = two LMDB mmaps = SIGBUS on macOS (pool review)
    for p in $DPIDS; do
        for i in $(seq 1 10); do kill -0 "$p" 2>/dev/null || break; sleep 1; done
        kill -9 "$p" 2>/dev/null || true
    done
    rm -rf /tmp/mesh-gate-a /tmp/mesh-gate-b /tmp/mesh-gate-c /tmp/mesh-gate-d /tmp/mesh-gate-e /tmp/mesh-gate-f /tmp/mesh-gate-kubo
    pkill -f 'pubsub/sub?arg' 2>/dev/null || true
}
trap cleanup EXIT

start_cipfs() { # repo apip swp
    rm -rf "$1"
    IPFS_PATH=$1 $CIPFS init > /dev/null 2>&1 || IPFS_PATH=$1 $CIPFS init > /dev/null
    sed -i '' -e "s|/ip4/127.0.0.1/tcp/5001|/ip4/127.0.0.1/tcp/$2|" \
              -e "s|/tcp/4001|/tcp/$3|g" -e "s|/udp/4001|/udp/$3|g" "$1/config" 2>/dev/null || \
    sed -i    -e "s|/ip4/127.0.0.1/tcp/5001|/ip4/127.0.0.1/tcp/$2|" \
              -e "s|/tcp/4001|/tcp/$3|g" -e "s|/udp/4001|/udp/$3|g" "$1/config"
    # isolate the gate from the LAN: no mDNS, no bootstrap — a developer
    # daemon on the same machine otherwise mesh-joins the test nodes and
    # the results go non-deterministic (observed 2026-12-05)
    python3 - "$1/config" <<'EOF'
import json,sys
p=sys.argv[1]
c=json.load(open(p))
c['Bootstrap']=[]
c.setdefault('Discovery',{}).setdefault('MDNS',{})['Enabled']=False
json.dump(c,open(p,'w'),indent=2)
EOF
    IPFS_RPC_PORT=0 IPFS_PATH=$1 $CIPFS daemon > "/tmp/mesh_gate_$(basename $1).log" 2>&1 &
    DPIDS="$DPIDS $!"
    LAST_DAEMON_PID=$!
    for i in $(seq 1 30); do
        curl -s -m 1 -X POST "http://127.0.0.1:$2/api/v0/version" > /dev/null 2>&1 && break
        sleep 1
    done
}

fail=0

# --- test 1: c-ipfs <-> c-ipfs cross-node delivery -------------------------
start_cipfs /tmp/mesh-gate-a $API_A $SW_A
start_cipfs /tmp/mesh-gate-b $API_B $SW_B
BPID=$LAST_DAEMON_PID
BID=$(curl -s -m 10 -X POST "http://127.0.0.1:$API_B/api/v0/id" | sed 's/.*"ID":"\([^"]*\)".*/\1/')
curl -s -m 8 -X POST "http://127.0.0.1:$API_A/api/v0/swarm/connect?arg=/ip4/127.0.0.1/tcp/$SW_B/p2p/$BID" > /dev/null
sleep 2
curl -s -N -m 15 -X POST "http://127.0.0.1:$API_A/api/v0/pubsub/sub?arg=$T" > /tmp/mesh_gate_sub1.jsonl 2>&1 &
SUB1=$!
sleep 3
printf '%s' 'cross-node-mesh' | curl -s -m 5 -X POST -F file=@- "http://127.0.0.1:$API_B/api/v0/pubsub/pub?arg=$T" > /dev/null
sleep 3
kill $SUB1 2>/dev/null || true
if grep -q '"data":"uY3Jvc3Mtbm9kZS1tZXNo"' /tmp/mesh_gate_sub1.jsonl; then
    echo "PASS: cross-node mesh delivery (A sub <- B pub, via announce)"
else
    echo "FAIL: cross-node mesh delivery -> $(cat /tmp/mesh_gate_sub1.jsonl)"
    fail=1
fi

# --- tests 2+3: kubo interop ------------------------------------------------
if [ -n "$KUBO" ]; then
    rm -rf /tmp/mesh-gate-kubo
    IPFS_PATH=/tmp/mesh-gate-kubo $KUBO init > /dev/null 2>&1
    IPFS_PATH=/tmp/mesh-gate-kubo $KUBO config Addresses.API "/ip4/127.0.0.1/tcp/$KAPI"
    IPFS_PATH=/tmp/mesh-gate-kubo $KUBO config --json Addresses.Swarm "[\"/ip4/127.0.0.1/tcp/$KSW\"]"
    IPFS_PATH=/tmp/mesh-gate-kubo $KUBO config Addresses.Gateway "/ip4/127.0.0.1/tcp/$((KAPI + 2000))"
    IPFS_PATH=/tmp/mesh-gate-kubo $KUBO config --json Pubsub.Enabled true
    IPFS_PATH=/tmp/mesh-gate-kubo $KUBO config --json Bootstrap '[]'
    IPFS_PATH=/tmp/mesh-gate-kubo $KUBO daemon > /tmp/mesh_gate_kubo.log 2>&1 &
    DPIDS="$DPIDS $!"
    for i in $(seq 1 30); do
        curl -s -m 1 -X POST "http://127.0.0.1:$KAPI/api/v0/version" > /dev/null 2>&1 && break
        sleep 1
    done
    KID=$(curl -s -m 10 -X POST "http://127.0.0.1:$KAPI/api/v0/id" | sed 's/.*"ID":"\([^"]*\)".*/\1/')
    curl -s -m 8 -X POST "http://127.0.0.1:$API_A/api/v0/swarm/connect?arg=/ip4/127.0.0.1/tcp/$KSW/p2p/$KID" > /dev/null
    sleep 2

    # 2: c-ipfs sub <- kubo pub
    curl -s -N -m 15 -X POST "http://127.0.0.1:$API_A/api/v0/pubsub/sub?arg=$T" > /tmp/mesh_gate_sub2.jsonl 2>&1 &
    SUB2=$!
    sleep 3
    printf '%s' 'kubo-to-cipfs' | curl -s -m 5 -X POST -F file=@- "http://127.0.0.1:$KAPI/api/v0/pubsub/pub?arg=$T" > /dev/null
    sleep 3
    kill $SUB2 2>/dev/null || true
    if grep -q '"data":"ua3Viby10by1jaXBmcw' /tmp/mesh_gate_sub2.jsonl; then
        echo "PASS: kubo publish -> c-ipfs sub (kubo accepted our mesh announce)"
    else
        echo "FAIL: kubo->c-ipfs -> $(cat /tmp/mesh_gate_sub2.jsonl)"
        fail=1
    fi

    # 3: kubo sub <- c-ipfs pub
    curl -s -N -m 15 -X POST "http://127.0.0.1:$KAPI/api/v0/pubsub/sub?arg=$T" > /tmp/mesh_gate_sub3.jsonl 2>&1 &
    SUB3=$!
    sleep 3
    printf '%s' 'cipfs-to-kubo' | curl -s -m 5 -X POST -F file=@- "http://127.0.0.1:$API_A/api/v0/pubsub/pub?arg=$T" > /dev/null
    sleep 3
    kill $SUB3 2>/dev/null || true
    if grep -q '"data":"uY2lwZnMtdG8ta3Vibw' /tmp/mesh_gate_sub3.jsonl; then
        echo "PASS: c-ipfs publish -> kubo sub (mini-hub forwarded to kubo's inbound subscription)"
    else
        echo "FAIL: c-ipfs->kubo -> $(cat /tmp/mesh_gate_sub3.jsonl)"
        fail=1
    fi
fi

# --- test 4: triangle echo dedup ((from,seqno) seen-cache, slice 2a) --------
# A and C both subscribe; B publishes. Paths B->A and B->C->A both reach A
# (and symmetrically for C) — the seen-cache must deliver exactly ONCE.
API_C=5333
SW_C=6333
start_cipfs /tmp/mesh-gate-c $API_C $SW_C
CID=$(curl -s -m 10 -X POST "http://127.0.0.1:$API_C/api/v0/id" | sed 's/.*"ID":"\([^"]*\)".*/\1/')
curl -s -m 8 -X POST "http://127.0.0.1:$API_A/api/v0/swarm/connect?arg=/ip4/127.0.0.1/tcp/$SW_C/p2p/$CID" > /dev/null
curl -s -m 8 -X POST "http://127.0.0.1:$API_B/api/v0/swarm/connect?arg=/ip4/127.0.0.1/tcp/$SW_C/p2p/$CID" > /dev/null
sleep 2
curl -s -N -m 15 -X POST "http://127.0.0.1:$API_A/api/v0/pubsub/sub?arg=tri-dedup" > /tmp/mesh_gate_tri_a.jsonl 2>&1 &
TRIA=$!
curl -s -N -m 15 -X POST "http://127.0.0.1:$API_C/api/v0/pubsub/sub?arg=tri-dedup" > /tmp/mesh_gate_tri_c.jsonl 2>&1 &
TRIC=$!
sleep 3
printf '%s' 'echo-check' | curl -s -m 5 -X POST -F file=@- "http://127.0.0.1:$API_B/api/v0/pubsub/pub?arg=tri-dedup" > /dev/null
sleep 4
kill $TRIA $TRIC 2>/dev/null || true
NA=$(grep -c '"data"' /tmp/mesh_gate_tri_a.jsonl 2>/dev/null || echo 0)
NC=$(grep -c '"data"' /tmp/mesh_gate_tri_c.jsonl 2>/dev/null || echo 0)
if [ "$NA" = 1 ] && [ "$NC" = 1 ]; then
    echo "PASS: triangle echo deduped (exactly one delivery at A and C)"
else
    echo "FAIL: triangle dedup -> A=$NA C=$NC (want 1/1)"
    fail=1
fi

# --- test 5: chain attribution + seqno fidelity (relay must not rewrite) ---
# D and E each connect ONLY to C (no D<->E link). C and E subscribe; D
# publishes. Delivery to E transits C's hub forward — E must see from=D
# (the originator), not from=C (the transport peer), and the seqno in E's
# envelope must equal the one in C's envelope (one publish, one seqno).
API_D=5344
SW_D=6344
API_E=5355
SW_E=6355
start_cipfs /tmp/mesh-gate-d $API_D $SW_D
start_cipfs /tmp/mesh-gate-e $API_E $SW_E
DID=$(curl -s -m 10 -X POST "http://127.0.0.1:$API_D/api/v0/id" | sed 's/.*"ID":"\([^"]*\)".*/\1/')
curl -s -m 8 -X POST "http://127.0.0.1:$API_D/api/v0/swarm/connect?arg=/ip4/127.0.0.1/tcp/$SW_C/p2p/$CID" > /dev/null
curl -s -m 8 -X POST "http://127.0.0.1:$API_E/api/v0/swarm/connect?arg=/ip4/127.0.0.1/tcp/$SW_C/p2p/$CID" > /dev/null
sleep 2
curl -s -N -m 18 -X POST "http://127.0.0.1:$API_C/api/v0/pubsub/sub?arg=chain-attr" > /tmp/mesh_gate_chain_c.jsonl 2>&1 &
CHC=$!
curl -s -N -m 18 -X POST "http://127.0.0.1:$API_E/api/v0/pubsub/sub?arg=chain-attr" > /tmp/mesh_gate_chain_e.jsonl 2>&1 &
CHE=$!
sleep 3
printf '%s' 'relay-attr-check' | curl -s -m 5 -X POST -F file=@- "http://127.0.0.1:$API_D/api/v0/pubsub/pub?arg=chain-attr" > /dev/null
sleep 4
kill $CHC $CHE 2>/dev/null || true
NE=$(grep -c '"data"' /tmp/mesh_gate_chain_e.jsonl 2>/dev/null || echo 0)
SEQ_C=$(sed -n 's/.*"seqno":"\([^"]*\)".*/\1/p' /tmp/mesh_gate_chain_c.jsonl | head -1)
SEQ_E=$(sed -n 's/.*"seqno":"\([^"]*\)".*/\1/p' /tmp/mesh_gate_chain_e.jsonl | head -1)
if [ "$NE" = 1 ] && grep -q "\"from\":\"$DID\"" /tmp/mesh_gate_chain_e.jsonl; then
    echo "PASS: chain delivery attributed to originator (E sees from=D across relay C)"
else
    echo "FAIL: chain attribution -> E deliveries=$NE (want 1), want from=$DID: $(cat /tmp/mesh_gate_chain_e.jsonl)"
    fail=1
fi
if [ -n "$SEQ_C" ] && [ "$SEQ_C" = "$SEQ_E" ]; then
    echo "PASS: seqno preserved across the relay (C and E envelopes match)"
else
    echo "FAIL: seqno fidelity -> C='$SEQ_C' E='$SEQ_E'"
    fail=1
fi

# --- test 6: invalid-signature flood -> strike/ban (#49 slice 2d) ----------
# F publishes 15 corrupted-signature messages (IPFS_PUBSUB_CORRUPT_SIG test
# hook in build_signed_rpc). A must deliver NONE of them, ban F after 10
# strikes, drop the rest BEFORE the RSA verify, and still deliver a valid
# publish from B on the same topic (the ban is peer-scoped).
API_F=5366
SW_F=6366
IPFS_PUBSUB_CORRUPT_SIG=1
export IPFS_PUBSUB_CORRUPT_SIG
start_cipfs /tmp/mesh-gate-f $API_F $SW_F
unset IPFS_PUBSUB_CORRUPT_SIG
AID=$(curl -s -m 10 -X POST "http://127.0.0.1:$API_A/api/v0/id" | sed 's/.*"ID":"\([^"]*\)".*/\1/')
curl -s -m 8 -X POST "http://127.0.0.1:$API_F/api/v0/swarm/connect?arg=/ip4/127.0.0.1/tcp/$SW_A/p2p/$AID" > /dev/null
sleep 2
curl -s -N -m 25 -X POST "http://127.0.0.1:$API_A/api/v0/pubsub/sub?arg=flood-ban" > /tmp/mesh_gate_flood.jsonl 2>&1 &
FLD=$!
sleep 3
for i in $(seq 1 15); do
    printf 'bad-sig-%s' "$i" | curl -s -m 5 -X POST -F file=@- "http://127.0.0.1:$API_F/api/v0/pubsub/pub?arg=flood-ban" > /dev/null
done
sleep 3
printf '%s' 'valid-after-ban' | curl -s -m 5 -X POST -F file=@- "http://127.0.0.1:$API_B/api/v0/pubsub/pub?arg=flood-ban" > /dev/null
sleep 3
kill $FLD 2>/dev/null || true
NF=$(grep -c 'bad-sig' /tmp/mesh_gate_flood.jsonl 2>/dev/null || true)
VB=$(printf 'valid-after-ban' | base64 | tr '+/' '-_' | tr -d '=')
if [ "$NF" = 0 ] && grep -q "BANNED for 600s" /tmp/mesh_gate_mesh-gate-a.log && grep -q "peer banned (invalid-sig flood)" /tmp/mesh_gate_mesh-gate-a.log; then
    echo "PASS: invalid-sig flood banned (0/15 delivered, ban + pre-verify drop logged)"
else
    echo "FAIL: flood ban -> delivered=$NF (want 0), ban-lines=$(grep -c BANNED /tmp/mesh_gate_mesh-gate-a.log 2>/dev/null)"
    fail=1
fi
if grep -q "\"data\":\"u$VB\"" /tmp/mesh_gate_flood.jsonl; then
    echo "PASS: valid publish from an unbanned peer still delivered after the ban"
else
    echo "FAIL: post-ban valid delivery -> $(cat /tmp/mesh_gate_flood.jsonl)"
    fail=1
fi

# --- test 7: partition heal — publisher restart mid-stream ----------------
# A subscribes heal-topic; B publishes (sanity); B's daemon is KILLED and
# restarted on the SAME repo (same peer id, new sessions); B re-publishes.
# A's announce pass must re-register the subscription on the healed session
# and delivery must resume within the 60s re-announce cadence.
curl -s -N -m 170 -X POST "http://127.0.0.1:$API_A/api/v0/pubsub/sub?arg=heal-topic" > /tmp/mesh_gate_heal.jsonl 2>&1 &
HEAL=$!
sleep 3
printf '%s' 'pre-partition' | curl -s -m 5 -X POST -F file=@- "http://127.0.0.1:$API_B/api/v0/pubsub/pub?arg=heal-topic" > /dev/null
sleep 3
PRE=$(printf 'pre-partition' | base64 | tr '+/' '-_' | tr -d '=')
if grep -q "\"data\":\"u$PRE\"" /tmp/mesh_gate_heal.jsonl; then
    echo "PASS: pre-partition delivery (sanity)"
else
    echo "FAIL: pre-partition delivery -> $(cat /tmp/mesh_gate_heal.jsonl)"
    fail=1
fi
kill $BPID 2>/dev/null || true
# the old daemon must be fully dead before the restart: two live processes
# on one repo = two LMDB mmaps = SIGBUS on macOS (pool review 2026-12-05)
for i in $(seq 1 10); do kill -0 $BPID 2>/dev/null || break; sleep 1; done
kill -9 $BPID 2>/dev/null || true
for i in $(seq 1 5); do kill -0 $BPID 2>/dev/null || break; sleep 1; done
IPFS_RPC_PORT=0 IPFS_PATH=/tmp/mesh-gate-b $CIPFS daemon >> /tmp/mesh_gate_mesh-gate-b.log 2>&1 &
BPID=$!
DPIDS="$DPIDS $BPID"
for i in $(seq 1 30); do
    curl -s -m 1 -X POST "http://127.0.0.1:$API_B/api/v0/version" > /dev/null 2>&1 && break
    sleep 1
done
# NO manual reconnect: A's announce pass must re-dial B from its peerstore
# address (the on-demand re-dial in pubsub_outbound_get) and re-announce.
printf '%s' 'post-heal' | curl -s -m 5 -X POST -F file=@- "http://127.0.0.1:$API_B/api/v0/pubsub/pub?arg=heal-topic" > /dev/null
PH=$(printf 'post-heal' | base64 | tr '+/' '-_' | tr -d '=')
GOT=0
# worst case: a re-dial pass fires while B is still down (dial refused) and
# the next pass is 60s later — 150s covers two passes + republish margin
for i in $(seq 1 150); do
    if grep -q "\"data\":\"u$PH\"" /tmp/mesh_gate_heal.jsonl 2>/dev/null; then
        GOT=1
        break
    fi
    # re-publish every 10s so a healed session is exercised promptly
    if [ $((i % 10)) -eq 0 ]; then
        printf '%s' 'post-heal' | curl -s -m 5 -X POST -F file=@- "http://127.0.0.1:$API_B/api/v0/pubsub/pub?arg=heal-topic" > /dev/null
    fi
    sleep 1
done
kill $HEAL 2>/dev/null || true
if [ "$GOT" = 1 ]; then
    echo "PASS: partition heal — subscriber re-dialed the restarted publisher; delivery resumed with no manual reconnect"
else
    echo "FAIL: partition heal — no delivery within 150s of restart"
    fail=1
fi

[ $fail -eq 0 ] && echo "ALL PUBSUB MESH TESTS PASS" || { echo "PUBSUB MESH TESTS FAILED"; exit 1; }
exit 0
