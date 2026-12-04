#!/bin/sh
# ignore any user ~/.curlrc — gates must see stock curl behavior (a curlrc
# UA disguise gets 403d by kubo's CSRF guard; observed on the M1)
export CURL_HOME=${CURL_HOME:-/nonexistent}
curl() { command curl --disable "$@"; }
# Gate: /api/v0/pubsub HTTP surface, kubo 0.43.1 shape (#49 phase 2).
#   - pub: multipart body (part "file") with a multibase-u topic arg — the
#     exact shape gnostr-pool's transport sends — plus the legacy two-arg form
#   - sub: long-lived chunked NDJSON stream, one envelope per line:
#       {"from":"<peer>","data":"u<b64url>","seqno":"u<b64url>","topicIDs":["u<topic>"]}
#   - ls: reflects the node's own (local) subscriptions
#
# Payloads are fixed so the base64url forms are constants — no decoder needed:
#   "test-payload" -> dGVzdC1wYXlsb2Fk     "legacy-ok" -> bGVnYWN5LW9r
#   topic "pool-gate" -> ucG9vbC1nYXRl
#
# Binary-swap differential: pass kubo as $2 to prove the gate encodes kubo's
# real behavior (kubo needs Pubsub.Enabled=true; set below, c-ipfs tolerates
# the config write as a no-op key).
#   ./test/scripts/test_pubsub_http.sh
#   ./test/scripts/test_pubsub_http.sh ./main/ipfs /opt/homebrew/bin/ipfs
set -e
cd "$(dirname "$0")/../.."
CIPFS=${1:-./main/ipfs}
KUBO=${2:-}
REPO=${REPO:-/tmp/pubsub-http-gate}
PORT=${PORT:-5113}
API=http://127.0.0.1:$PORT/api/v0
T=ucG9vbC1nYXRl

cleanup() {
    [ -n "$DPID" ] && kill "$DPID" 2>/dev/null || true
    [ -n "$KPID" ] && kill "$KPID" 2>/dev/null || true
    rm -rf "$REPO" /tmp/pubsub-gate-kubo
    pkill -f "pubsub/sub?arg=$T" 2>/dev/null || true
}
trap cleanup EXIT

run_gate() {
    BIN=$1
    LABEL=$2
    R=$3
    P=$4
    A=http://127.0.0.1:$P/api/v0
    rm -rf "$R"
    IPFS_PATH=$R $BIN init > /dev/null 2>&1 || IPFS_PATH=$R $BIN init > /dev/null
    sed -i '' -e "s|/ip4/127.0.0.1/tcp/5001|/ip4/127.0.0.1/tcp/$P|" \
              -e "s|/ip4/127.0.0.1/tcp/8080|/ip4/127.0.0.1/tcp/$((P + 1000))|" \
              -e "s|/tcp/4001|/tcp/$((P + 2000))|g" -e "s|/udp/4001|/udp/$((P + 2000))|g" "$R/config" 2>/dev/null || \
    sed -i    -e "s|/ip4/127.0.0.1/tcp/5001|/ip4/127.0.0.1/tcp/$P|" \
              -e "s|/ip4/127.0.0.1/tcp/8080|/ip4/127.0.0.1/tcp/$((P + 1000))|" \
              -e "s|/tcp/4001|/tcp/$((P + 2000))|g" -e "s|/udp/4001|/udp/$((P + 2000))|g" "$R/config"
    # kubo 0.43.1: pubsub is gated on this config (the CLI flag is dead);
    # c-ipfs stores unknown keys harmlessly
    IPFS_PATH=$R $BIN config --json Pubsub.Enabled true > /dev/null 2>&1 || true
    IPFS_PATH=$R $BIN daemon > /tmp/pubsub_gate_daemon_$LABEL.log 2>&1 &
    DPID=$!
    for i in $(seq 1 30); do
        curl -s -m 1 -X POST "$A/version" > /dev/null 2>&1 && break
        sleep 1
    done

    fail=0
    # streaming sub first (curl -N), then two pubs
    curl -s -N -m 12 -X POST "$A/pubsub/sub?arg=$T" > /tmp/pubsub_gate_sub_$LABEL.jsonl 2>&1 &
    SUBPID=$!
    sleep 1

    code=$(printf '%s' 'test-payload' | curl -s -m 5 -o /dev/null -w '%{http_code}' -X POST -F file=@- "$A/pubsub/pub?arg=$T")
    [ "$code" = 200 ] && echo "PASS($LABEL): multipart pub (kubo shape) -> 200" || { echo "FAIL($LABEL): multipart pub -> $code"; fail=1; }

    # legacy two-arg pub is OUR lenient extension — kubo 0.43.1 answers 400
    # ("file argument 'data' is required"), proven by the kubo control run
    if [ "$LABEL" = cipfs ]; then
        code=$(curl -s -m 5 -o /dev/null -w '%{http_code}' -X POST "$A/pubsub/pub?arg=$T&arg=legacy-ok")
        [ "$code" = 200 ] && echo "PASS($LABEL): two-arg pub (legacy shape, c-ipfs extension) -> 200" || { echo "FAIL($LABEL): two-arg pub -> $code"; fail=1; }
    fi

    sleep 2
    # ls while the sub is ACTIVE (kubo drops the topic when the stream ends)
    ls=$(curl -s -m 5 -X POST "$A/pubsub/ls")
    kill $SUBPID 2>/dev/null || true
    SUB=$(cat /tmp/pubsub_gate_sub_$LABEL.jsonl)

    echo "$SUB" | grep -q '"data":"udGVzdC1wYXlsb2Fk"' \
        && echo "PASS($LABEL): sub stream received multipart payload (envelope data field)" \
        || { echo "FAIL($LABEL): sub stream missing multipart payload -> $SUB"; fail=1; }
    if [ "$LABEL" = cipfs ]; then
        echo "$SUB" | grep -q '"data":"ubGVnYWN5LW9r"' \
            && echo "PASS($LABEL): sub stream received legacy payload" \
            || { echo "FAIL($LABEL): sub stream missing legacy payload -> $SUB"; fail=1; }
    fi
    echo "$SUB" | grep -q '"topicIDs":\["ucG9vbC1nYXRl"\]' \
        && echo "PASS($LABEL): envelope topicIDs carries the multibase topic" \
        || { echo "FAIL($LABEL): envelope topicIDs wrong -> $SUB"; fail=1; }
    echo "$SUB" | grep -q '"from":"' \
        && echo "PASS($LABEL): envelope has from (peer id)" \
        || { echo "FAIL($LABEL): envelope missing from -> $SUB"; fail=1; }
    echo "$SUB" | grep -q '"seqno":"u' \
        && echo "PASS($LABEL): envelope has multibase seqno" \
        || { echo "FAIL($LABEL): envelope missing seqno -> $SUB"; fail=1; }

    # kubo re-encodes topics as multibase-u in ls output (urlArgsEncoder)
    echo "$ls" | grep -q "$T" \
        && echo "PASS($LABEL): pubsub/ls lists the subscription (multibase form)" \
        || { echo "FAIL($LABEL): pubsub/ls -> $ls"; fail=1; }

    kill $DPID 2>/dev/null || true
    wait $DPID 2>/dev/null || true
    DPID=""
    return $fail
}

fail=0
run_gate "$CIPFS" cipfs "$REPO" "$PORT" || fail=1
if [ -n "$KUBO" ]; then
    run_gate "$KUBO" kubo /tmp/pubsub-gate-kubo $((PORT + 7)) || fail=1
fi

[ $fail -eq 0 ] && echo "ALL PUBSUB HTTP TESTS PASS" || { echo "PUBSUB HTTP TESTS FAILED"; exit 1; }
exit 0
