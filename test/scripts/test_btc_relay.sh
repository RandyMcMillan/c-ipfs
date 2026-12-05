#!/bin/bash
# Gate: #53b — the bitcoin cadence relay. Daemon A (IPFS_BTC_RELAY=1) polls
# mainnet and publishes the PoW-verified tip on btc-cadence/v1; daemon B
# (IPFS_BTC_CADENCE=1) subscribes over the c-ipfs pubsub mesh, re-verifies
# the header window's proof-of-work, and adopts the height. Asserts both
# daemons converge on the same (Height, TipHash) and that B's source is
# the mesh, not its own poll.
#
# NETWORK-DEPENDENT (bitcoin seeds on tcp/8333): skips cleanly (rc 0 with
# SKIP note) when A cannot reach a seed, like the btc-cadence gate.
#
# Usage: test/scripts/test_btc_relay.sh [path-to-ipfs-binary]
set -euo pipefail

BIN="${1:-./main/ipfs}"

ROOT_A=$(mktemp -d /tmp/btcrelay_a.XXXXXX)
ROOT_B=$(mktemp -d /tmp/btcrelay_b.XXXXXX)
LOG_A="$ROOT_A/daemon.log"
LOG_B="$ROOT_B/daemon.log"
PID_A=""; PID_B=""

fail() {
    echo "FAIL: $1" >&2
    echo "--- daemon A log tail ---" >&2
    tail -n 30 "$LOG_A" 2>/dev/null >&2 || true
    echo "--- daemon B log tail ---" >&2
    tail -n 30 "$LOG_B" 2>/dev/null >&2 || true
    exit 1
}

cleanup() {
    [ -n "$PID_A" ] && kill "$PID_A" 2>/dev/null || true
    [ -n "$PID_B" ] && kill "$PID_B" 2>/dev/null || true
}
trap cleanup EXIT

wait_for_log() {
    local log="$1" pattern="$2" what="$3" i
    for i in $(seq 1 60); do
        if grep -qE "$pattern" "$log" 2>/dev/null; then
            return 0
        fi
        sleep 0.5
    done
    fail "timed out waiting for $what (pattern: $pattern)"
}

cadence() { # cadence <api-port> -> JSON or empty
    curl -sq --max-time 5 "http://127.0.0.1:$1/api/v0/cadence" 2>/dev/null || true
}

echo "== init two repos =="
IPFS_PATH="$ROOT_A" "$BIN" init >/dev/null 2>&1 || fail "init A"
IPFS_PATH="$ROOT_B" "$BIN" init >/dev/null 2>&1 || fail "init B"

python3 - "$ROOT_A/config" "$ROOT_B/config" <<'EOF' || fail "bootstrap clear"
import json, sys
for p in sys.argv[1:]:
    cfg = json.load(open(p))
    cfg["Bootstrap"] = []
    json.dump(cfg, open(p, "w"), indent=2)
EOF
python3 - "$ROOT_B/config" <<'EOF' || fail "config B"
import json, sys
p = sys.argv[1]
cfg = json.load(open(p))
addrs = cfg.setdefault("Addresses", {})
addrs["Swarm"] = ["/ip4/127.0.0.1/tcp/4002"]
key = "API" if "API" in addrs else "Api"
addrs[key] = "/ip4/127.0.0.1/tcp/5002"
json.dump(cfg, open(p, "w"), indent=2)
EOF

A_ID=$(IPFS_PATH="$ROOT_A" "$BIN" id 2>/dev/null | awk '/^ID/{print $2; exit}')
[ -n "$A_ID" ] || fail "could not read A peer id"
echo "A peer id: $A_ID"

echo "== start daemons (A relays, B subscribes) =="
IPFS_PATH="$ROOT_A" IPFS_BTC_RELAY=1 IPFS_BTC_POLL_SECS=20 "$BIN" daemon >"$LOG_A" 2>&1 &
PID_A=$!
IPFS_PATH="$ROOT_B" IPFS_BTC_CADENCE=1 "$BIN" daemon >"$LOG_B" 2>&1 &
PID_B=$!

wait_for_log "$LOG_B" "is ready on port" "daemon B startup"
wait_for_log "$LOG_A" "is ready on port" "daemon A startup"
echo "daemons up (A pid $PID_A, B pid $PID_B)"

echo "== B connects to A =="
IPFS_PATH="$ROOT_B" "$BIN" swarm connect "/ip4/127.0.0.1/tcp/4001/p2p/$A_ID" >/dev/null \
    || fail "swarm connect B->A"

echo "== waiting for A's first bitcoin poll (live, up to 120s) =="
A_JSON=""
poll_ok=0
for i in $(seq 1 60); do
    A_JSON=$(cadence 5001)
    if echo "$A_JSON" | grep -q '"Source":"poll"'; then
        poll_ok=1
        break
    fi
    sleep 2
done
if [ "$poll_ok" != 1 ]; then
    echo "SKIP: A never adopted a polled cadence (bitcoin seeds unreachable?) — BTC RELAY GATE SKIPPED (offline)"
    exit 0
fi
echo "A: $A_JSON"
echo "$A_JSON" | grep -q '"Weeble"' || fail "A cadence JSON missing Weeble"

echo "== waiting for B to adopt the cadence over the mesh (up to 120s) =="
converged=0
for i in $(seq 1 60); do
    A_JSON=$(cadence 5001)
    B_JSON=$(cadence 5002)
    A_PAIR=$(echo "$A_JSON" | sed -n 's/.*"Height":\([0-9]*\),"TipHash":"\([0-9a-f]*\)".*/\1 \2/p')
    B_PAIR=$(echo "$B_JSON" | sed -n 's/.*"Height":\([0-9]*\),"TipHash":"\([0-9a-f]*\)".*/\1 \2/p')
    if [ -n "$B_PAIR" ] && [ "$A_PAIR" = "$B_PAIR" ] && [ "${B_PAIR%% *}" != "0" ]; then
        converged=1
        break
    fi
    sleep 2
done
[ "$converged" = 1 ] || fail "B never converged on A's cadence (A: $A_JSON B: $B_JSON)"
echo "B: $B_JSON"
echo "$B_JSON" | grep -q '"Source":"mesh"' || fail "B source is not the mesh: $B_JSON"
echo "converged: height ${A_PAIR%% *} tip ${A_PAIR#* }"

cleanup
trap - EXIT
echo "PASS: bitcoin cadence relay (poll -> publish -> mesh verify -> adopt)"
exit 0
