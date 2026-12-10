#!/usr/bin/env bash
# Multi-machine comms gate — proves the three agent channels END TO END and
# logs its own progress onto the channels themselves (the ops bus).
#
#   1. nostr note:  ./main/ipfs nostr note --relay wss://... -> independent
#      read-back with nak (open relay: offchain.pub — damus/primal/nos.lol
#      shadow-drop fresh pubkeys: they answer OK:true but never serve the
#      events; verified 2026-12-06).
#   2. nostr DM:    nostril --dm (NIP-04) -> nak decrypt with the receiver
#      key (cross-implementation crypto proof).
#   3. libp2p chat: pubsub over a real WAN — local daemon <-> DROPLET_SSH
#      daemon, BOTH directions (gossipsub mesh settle needs retries).
#
# Every milestone is ALSO published as a nostr note tagged t=c-ipfs-ops and
# (once the mesh is up) as a pubsub message on topic cipfs-ops, so progress
# is observable live from any nostr client or any mesh peer. This is the
# "logging propagation we actually use" convention for multi-machine runs.
#
# Set PIPE_DEBUG=1 to also tail the local daemon's raw debug log onto
# gossipsub topic cipfs-ops-debug during channel 3 (watch live with:
#   API=127.0.0.1:5511 ./scripts/log-gossip.sh follow cipfs-ops-debug
# ).
#
# Needs: network, nak (NAK env or PATH), ssh access to DROPLET_SSH running a
# c-ipfs daemon with the API on its loopback:5011. Not hermetic — manual /
# multi-machine runs only, not CI.
set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
IPFS_BIN="${IPFS_BIN:-${REPO_ROOT}/main/ipfs}"
# nostril submodule removed; the DM leg uses pinned upstream jb55/nostril
NOSTRIL="${NOSTRIL:-$(bash "${SCRIPT_DIR}/nostril_upstream.sh" 2>/dev/null || true)}"
DROPLET_SSH="${DROPLET_SSH:-root@209.38.92.146}"
DROPLET_API="${DROPLET_API:-localhost:5011}"
RELAY="${COMMS_RELAY:-wss://offchain.pub}"
# Per-run throwaway identities: fresh keys dodge per-pubkey relay
# throttles (offchain.pub rate-limits chatty repeat publishers — the
# channel-1 flake that survived every retry-width bump).
KEY1=$(openssl rand -hex 32)
KEY2=$(openssl rand -hex 32)
NAK="${NAK:-$(command -v nak || true)}"

FAILURES=0
WORK="$(mktemp -d)"
SUB_PID=""
DAEMON_STARTED=""
DEBUG_PIPE_PID=""
PIPE_DEBUG="${PIPE_DEBUG:-0}"

say() { echo "== $*"; }

bus_log() {  # mirror a milestone onto the buses (best-effort, never fails the gate)
    local msg="c-ipfs comms gate: $* ($(date +%s))"
    "$IPFS_BIN" nostr note --seckey "$KEY1" --content "$msg" --tag t=c-ipfs-ops \
        --relay "$RELAY" >/dev/null 2>&1 || true
    if [ -n "$DAEMON_STARTED" ]; then
        printf '%s' "$msg" > "$WORK/busmsg.txt"
        curl -s -X POST -F "data=@$WORK/busmsg.txt" \
            "localhost:5511/api/v0/pubsub/pub?arg=cipfs-ops" >/dev/null 2>&1 || true
    fi
}

check() {  # check <name> <0-or-1>
    if [ "$2" = "1" ]; then echo "ok: $1"; bus_log "PASS $1"; else echo "FAIL: $1"; FAILURES=$((FAILURES+1)); bus_log "FAIL $1"; fi
}

cleanup() {
    [ -n "$SUB_PID" ] && kill "$SUB_PID" 2>/dev/null
    if [ -n "$DEBUG_PIPE_PID" ]; then
        pkill -P "$DEBUG_PIPE_PID" 2>/dev/null
        kill "$DEBUG_PIPE_PID" 2>/dev/null
    fi
    [ -n "$DAEMON_STARTED" ] && curl -s -X POST "localhost:5511/api/v0/shutdown" >/dev/null 2>&1
    rm -rf "$WORK"
}
trap cleanup EXIT

export IPFS_PATH="$WORK/repo"

[ -x "$IPFS_BIN" ] || { echo "error: $IPFS_BIN not built"; exit 1; }
[ -n "$NAK" ] || { echo "error: nak not found (set NAK=)"; exit 1; }
PUB1=$("$NAK" key public "$KEY1" </dev/null 2>/dev/null)
[ -n "$PUB1" ] || { echo "error: could not derive pubkey"; exit 1; }

# --- channel 1: nostr note, publish + independent read-back ---------------
say "channel 1: nostr note via $RELAY"
TS=$(date +%s)
PUB_OK=1
for _ in 1 2 3; do   # open relays rate-limit rapid reconnects; retry gently
    "$IPFS_BIN" nostr note --seckey "$KEY1" --content "c-ipfs comms gate probe $TS" \
        --tag t=c-ipfs-ops --relay "$RELAY" > "$WORK/pub.out" 2>&1
    if grep -q "published (relay OK)" "$WORK/pub.out"; then
        PUB_OK=0; break
    fi
    sleep 5
done
[ "$PUB_OK" = 0 ] || { echo "last publish output:"; tail -3 "$WORK/pub.out"; }
READ_OK=1
for _ in 1 2 3 4 5 6; do
    sleep 3
    if "$NAK" req -k 1 -a "$PUB1" -l 10 "$RELAY" </dev/null 2>/dev/null | grep -q "comms gate probe $TS"; then
        READ_OK=0; break
    fi
done
[ $PUB_OK = 0 ] && [ $READ_OK = 0 ] && R=1 || R=0
check "nostr note publish + read-back" "$R"

# --- channel 2: NIP-04 DM, cross-implementation decrypt -------------------
say "channel 2: nostr DM (NIP-04) nostril -> nak decrypt"
PUB2=$("$NAK" key public "$KEY2" </dev/null 2>/dev/null)
DM=$("$NOSTRIL" --sec "$KEY1" --dm "$PUB2" --content "dm probe $TS" 2>/dev/null)
CT=$(printf '%s' "$DM" | python3 -c "import json,sys; print(json.load(sys.stdin)['content'])" 2>/dev/null)
PLAIN=$(printf '%s' "$CT" | "$NAK" decrypt --sec "$KEY2" --sender-pubkey "$PUB1" --nip04 "$(cat)" </dev/null 2>/dev/null)
[ "$PLAIN" = "dm probe $TS" ] && R=1 || R=0
check "NIP-04 DM encrypt(nostril)/decrypt(nak)" "$R"

# --- channel 3: libp2p pubsub over WAN, duplex -----------------------------
say "channel 3: libp2p pubsub local <-> $DROPLET_SSH"
"$IPFS_BIN" init >/dev/null 2>&1
python3 - "$IPFS_PATH/config" <<'EOF'
import json, sys
c = json.load(open(sys.argv[1]))
c['Addresses']['API'] = '/ip4/127.0.0.1/tcp/5511'
c['Addresses']['Gateway'] = '/ip4/127.0.0.1/tcp/8581'
c['Addresses']['Swarm'] = ['/ip4/127.0.0.1/tcp/4511']
c['Discovery']['MDNS']['Enabled'] = False
c['Bootstrap'] = []
json.dump(c, open(sys.argv[1], 'w'), indent=2)
EOF
"$IPFS_BIN" daemon > "$WORK/daemon.log" 2>&1 &
DAEMON_STARTED=1
sleep 5
if [ "$PIPE_DEBUG" = "1" ]; then
    say "piping local daemon.log -> gossipsub topic cipfs-ops-debug (watch: API=127.0.0.1:5511 ./scripts/log-gossip.sh follow cipfs-ops-debug)"
    API=127.0.0.1:5511 bash "${REPO_ROOT}/scripts/log-gossip.sh" publish cipfs-ops-debug "$WORK/daemon.log" >/dev/null 2>&1 &
    DEBUG_PIPE_PID=$!
fi
DID=$(ssh -o ConnectTimeout=8 "$DROPLET_SSH" "curl -s -X POST $DROPLET_API/api/v0/id" 2>/dev/null | python3 -c "import json,sys; print(json.load(sys.stdin)['ID'])" 2>/dev/null)
[ -n "$DID" ] && R=1 || R=0
check "droplet identity via ssh" "$R"

curl -s -X POST "localhost:5511/api/v0/swarm/connect?arg=/ip4/209.38.92.146/tcp/4001/p2p/$DID" | grep -q "$DID"
check "swarm connect local -> droplet" "$([ $? = 0 ] && echo 1 || echo 0)"

# forward: local pub -> droplet sub
timeout 60 ssh "$DROPLET_SSH" "timeout 50 curl -sN -X POST \"$DROPLET_API/api/v0/pubsub/sub?arg=cipfs-ops\"" > "$WORK/droplet-sub.log" 2>&1 &
SUB_PID=$!
sleep 6
for i in 1 2 3; do
    echo "comms-gate fwd $i $TS" > "$WORK/msg.txt"
    curl -s -X POST -F "data=@$WORK/msg.txt" "localhost:5511/api/v0/pubsub/pub?arg=cipfs-ops" >/dev/null
    sleep 4
done
sleep 4
grep -q "Y29tbXMtZ2F0ZSBmd2Q" "$WORK/droplet-sub.log" && R=1 || R=0   # base64url("comms-gate fwd") — prefix-aligned
check "pubsub forward (local -> droplet)" "$R"
kill "$SUB_PID" 2>/dev/null; SUB_PID=""

# reverse: droplet pub -> local sub
timeout 60 curl -sN -X POST "localhost:5511/api/v0/pubsub/sub?arg=cipfs-ops" > "$WORK/local-sub.log" 2>&1 &
SUB_PID=$!
sleep 6
ssh "$DROPLET_SSH" 'for i in 1 2 3; do echo "comms-gate rev '$TS' $i" > /tmp/cg-msg.txt; curl -s -X POST -F "data=@/tmp/cg-msg.txt" "'$DROPLET_API'/api/v0/pubsub/pub?arg=cipfs-ops" >/dev/null; sleep 4; done'
sleep 4
grep -q "Y29tbXMtZ2F0ZSByZXY" "$WORK/local-sub.log" && R=1 || R=0   # base64url("comms-gate rev") — prefix-aligned
check "pubsub reverse (droplet -> local)" "$R"
kill "$SUB_PID" 2>/dev/null; SUB_PID=""

bus_log "gate complete: $FAILURES failures"
if [ "$FAILURES" -gt 0 ]; then
    echo "test_multimachine_comms: $FAILURES failure(s)"
    exit 1
fi
echo "test_multimachine_comms: all channels confirmed"
