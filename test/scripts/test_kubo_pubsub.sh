#!/bin/bash
# Gossipsub (/meshsub/1.1.0) e2e — c-ipfs <-> kubo, both directions:
#
#   Test A: c-ipfs publishes (SIGNED — kubo enforces strict signature
#           policy) -> kubo's `ipfs pubsub sub` prints the payload.
#   Test B: kubo publishes -> c-ipfs `ipfs pubsub sub` prints the payload.
#
# kubo's pubsub requires Pubsub.Enabled=true in the daemon config.
#
# Usage: test/scripts/test_kubo_pubsub.sh [c-ipfs-binary] [kubo-binary]
set -euo pipefail

CIPFS="${1:-./main/ipfs}"
KUBO="${2:-/Users/Shared/github/kubo/cmd/ipfs/ipfs}"

ROOT_K=$(mktemp -d /tmp/pskubo.XXXXXX)
ROOT_C=$(mktemp -d /tmp/pscipfs.XXXXXX)
LOG_K="$ROOT_K/daemon.log"
PID_K=""

fail() {
    echo "FAIL: $1" >&2
    echo "--- K (kubo) tail ---" >&2; tail -10 "$LOG_K" 2>/dev/null | cat -v >&2 || true
    exit 1
}

cleanup() {
    [ -n "$PID_K" ] && kill -9 "$PID_K" 2>/dev/null || true
}
trap cleanup EXIT

IPFS_PATH="$ROOT_K" "$KUBO" init >/dev/null 2>&1 || fail "K init"
IPFS_PATH="$ROOT_C" "$CIPFS" init >/dev/null 2>&1 || fail "C init"
IPFS_PATH="$ROOT_K" "$KUBO" config --json Bootstrap '[]' >/dev/null || fail "K bootstrap"
IPFS_PATH="$ROOT_K" "$KUBO" config --json Addresses.Swarm '["/ip4/127.0.0.1/tcp/4651"]' >/dev/null || fail "K swarm"
IPFS_PATH="$ROOT_K" "$KUBO" config Addresses.API /ip4/127.0.0.1/tcp/5651 >/dev/null || fail "K api"
IPFS_PATH="$ROOT_K" "$KUBO" config Addresses.Gateway /ip4/127.0.0.1/tcp/8651 >/dev/null || fail "K gw"
IPFS_PATH="$ROOT_K" "$KUBO" config --json Pubsub.Enabled true >/dev/null || fail "K pubsub enable"

K_ID=$(IPFS_PATH="$ROOT_K" "$KUBO" id 2>/dev/null | python3 -c 'import sys,json;print(json.load(sys.stdin)["ID"])')
[ -n "$K_ID" ] || fail "K id"
echo "K: $K_ID"
K_ADDR="/ip4/127.0.0.1/tcp/4651/p2p/$K_ID"

IPFS_PATH="$ROOT_K" "$KUBO" daemon >"$LOG_K" 2>&1 & PID_K=$!
for i in $(seq 1 90); do
    IPFS_PATH="$ROOT_K" "$KUBO" id --api=/ip4/127.0.0.1/tcp/5651 >/dev/null 2>&1 && break
    sleep 0.5
done

echo "== Test A: c-ipfs pub -> kubo sub =="
IPFS_PATH="$ROOT_K" "$KUBO" pubsub sub --api=/ip4/127.0.0.1/tcp/5651 /cipfs-e2e-a >"$ROOT_K/sub_a.out" 2>&1 &
SUB_A=$!
sleep 3
IPFS_PATH="$ROOT_C" "$CIPFS" pubsub pub "$K_ADDR" /cipfs-e2e-a "hello-from-cipfs" \
    || fail "c-ipfs pubsub pub failed"
GOT=""
for i in $(seq 1 20); do
    grep -q "hello-from-cipfs" "$ROOT_K/sub_a.out" 2>/dev/null && { GOT=1; break; }
    sleep 0.5
done
kill $SUB_A 2>/dev/null || true
[ -n "$GOT" ] || fail "kubo subscriber did not receive the c-ipfs publish (signed): $(cat "$ROOT_K/sub_a.out")"
echo "PASS: kubo received the signed c-ipfs publish"

echo "== Test B: kubo pub -> c-ipfs sub =="
IPFS_PATH="$ROOT_C" "$CIPFS" pubsub sub "$K_ADDR" /cipfs-e2e-b 20 >"$ROOT_C/sub_b.out" 2>&1 &
SUB_B=$!
sleep 4
echo "hello-from-kubo" | IPFS_PATH="$ROOT_K" "$KUBO" pubsub pub --api=/ip4/127.0.0.1/tcp/5651 /cipfs-e2e-b >/dev/null 2>&1 \
    || fail "kubo pubsub pub failed"
GOT=""
for i in $(seq 1 24); do
    grep -q "hello-from-kubo" "$ROOT_C/sub_b.out" 2>/dev/null && { GOT=1; break; }
    sleep 0.5
done
kill $SUB_B 2>/dev/null || true
[ -n "$GOT" ] || fail "c-ipfs subscriber did not receive the kubo publish: $(cat "$ROOT_C/sub_b.out")"
echo "PASS: c-ipfs received the kubo publish"

cleanup
trap - EXIT
echo "ALL PUBSUB INTEROP TESTS PASS"
