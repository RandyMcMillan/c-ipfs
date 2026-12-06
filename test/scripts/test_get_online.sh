#!/bin/bash
# ipfs get ONLINE gate (#26): `c-ipfs get` against a daemon-backed repo must
# FETCH remote content over bitswap (previously get was offline-only and
# could not fetch at all), walking directories through the daemon's API.
#
#   K = kubo holding a directory tree (nested dirs + a 600KB chunked file)
#   C = c-ipfs daemon bootstrapped to K, EMPTY repo
#
#   Test 1: get <dircid> -o out — the CLI walks ls+cat via C's API; C
#           bitswap-fetches every block from K; tree must be byte-identical.
#   Test 2: get <filecid> — single file over the API from an empty repo.
#   Test 3: daemon stopped — the same get still works OFFLINE from C's now-
#           populated repo (the old path is preserved).
#
# Usage: test/scripts/test_get_online.sh [c-ipfs-binary] [kubo-binary]
set -euo pipefail

CIPFS="${1:-./main/ipfs}"
KUBO="${2:-/Users/Shared/github/kubo/cmd/ipfs/ipfs}"

ROOT_K=$(mktemp -d /tmp/getonK.XXXXXX)
ROOT_C=$(mktemp -d /tmp/getonC.XXXXXX)
WORK=$(mktemp -d /tmp/getonwork.XXXXXX)
LOG_K="$ROOT_K/daemon.log"; LOG_C="$ROOT_C/daemon.log"
PID_K=""; PID_C=""

fail() {
    echo "FAIL: $1" >&2
    echo "--- K tail ---" >&2; tail -n 6 "$LOG_K" 2>/dev/null >&2 || true
    echo "--- C tail ---" >&2; tail -n 10 "$LOG_C" 2>/dev/null >&2 || true
    mkdir -p ci-fail-logs
    cp "$LOG_K" ci-fail-logs/geton-K.log 2>/dev/null || true
    cp "$LOG_C" ci-fail-logs/geton-C.log 2>/dev/null || true
    exit 1
}

cleanup() {
    [ -n "$PID_K" ] && kill -9 "$PID_K" 2>/dev/null || true
    [ -n "$PID_C" ] && kill -9 "$PID_C" 2>/dev/null || true
}
trap cleanup EXIT

IPFS_PATH="$ROOT_K" "$KUBO" init >/dev/null 2>&1 || fail "K init"
IPFS_PATH="$ROOT_C" "$CIPFS" init >/dev/null 2>&1 || fail "C init"
IPFS_PATH="$ROOT_K" "$KUBO" config --json Bootstrap '[]' >/dev/null || fail "K bootstrap"
IPFS_PATH="$ROOT_K" "$KUBO" config --json Addresses.Swarm '["/ip4/127.0.0.1/tcp/4451"]' >/dev/null || fail "K swarm"
IPFS_PATH="$ROOT_K" "$KUBO" config Addresses.API /ip4/127.0.0.1/tcp/5551 >/dev/null || fail "K api"
IPFS_PATH="$ROOT_K" "$KUBO" config Addresses.Gateway /ip4/127.0.0.1/tcp/8451 >/dev/null || fail "K gw"

# the tree: nested dirs + a small file + a 600KB (chunked) file
mkdir -p "$WORK/tree/sub/deep"
printf 'top-level\n' > "$WORK/tree/top.txt"
printf 'nested\n' > "$WORK/tree/sub/mid.txt"
printf 'deep\n' > "$WORK/tree/sub/deep/leaf.txt"
head -c 614400 /dev/urandom > "$WORK/tree/big.bin"

IPFS_PATH="$ROOT_K" "$KUBO" daemon >"$LOG_K" 2>&1 & PID_K=$!
for i in $(seq 1 60); do
    IPFS_PATH="$ROOT_K" "$KUBO" id --api=/ip4/127.0.0.1/tcp/5551 >/dev/null 2>&1 && break
    sleep 0.5
done
K_ID=$(IPFS_PATH="$ROOT_K" "$KUBO" id --api=/ip4/127.0.0.1/tcp/5551 | python3 -c 'import sys,json;print(json.load(sys.stdin)["ID"])')
[ -n "$K_ID" ] || fail "K id"

DIRCID=$(IPFS_PATH="$ROOT_K" "$KUBO" add -r -q --api=/ip4/127.0.0.1/tcp/5551 "$WORK/tree" | tail -1)
FILECID=$(IPFS_PATH="$ROOT_K" "$KUBO" add -q --api=/ip4/127.0.0.1/tcp/5551 "$WORK/tree/top.txt")
[ -n "$DIRCID" ] && [ -n "$FILECID" ] || fail "kubo add"

python3 - "$ROOT_C/config" "$K_ID" <<'EOF' || fail "C config"
import json,sys
c=json.load(open(sys.argv[1]))
c["Bootstrap"]=["/ip4/127.0.0.1/tcp/4451/p2p/"+sys.argv[2]]
c["Addresses"]["API"]="/ip4/127.0.0.1/tcp/5552"
c["Addresses"]["Swarm"]=["/ip4/127.0.0.1/tcp/4452"]
c["Addresses"]["Gateway"]="/ip4/127.0.0.1/tcp/8452"
c.setdefault("Discovery",{}).setdefault("MDNS",{})["Enabled"]=False
json.dump(c,open(sys.argv[1],"w"),indent=2)
EOF
IPFS_RPC_PORT=0 IPFS_PATH="$ROOT_C" "$CIPFS" daemon >"$LOG_C" 2>&1 & PID_C=$!
sleep 4

echo "== Test 1: online directory get (empty repo, bitswap from kubo) =="
IPFS_PATH="$ROOT_C" "$CIPFS" get "$DIRCID" -o "$WORK/out1" >"$WORK/get1.out" 2>&1 \
    || fail "get dircid: $(cat "$WORK/get1.out")"
diff -r "$WORK/tree" "$WORK/out1" >/dev/null 2>&1 || fail "directory tree differs"
echo "PASS: directory tree byte-identical"

echo "== Test 2: online single-file get =="
IPFS_PATH="$ROOT_C" "$CIPFS" get "$FILECID" -o "$WORK/out2.txt" >"$WORK/get2.out" 2>&1 \
    || fail "get filecid: $(cat "$WORK/get2.out")"
cmp -s "$WORK/tree/top.txt" "$WORK/out2.txt" || fail "file bytes differ"
echo "PASS: single file byte-identical"

echo "== Test 3: offline get still works from the now-populated repo =="
kill -9 "$PID_C" 2>/dev/null || true
wait "$PID_C" 2>/dev/null || true
PID_C=""
sleep 1
IPFS_PATH="$ROOT_C" "$CIPFS" get "$DIRCID" -o "$WORK/out3" >"$WORK/get3.out" 2>&1 \
    || fail "offline get dircid: $(cat "$WORK/get3.out")"
diff -r "$WORK/tree" "$WORK/out3" >/dev/null 2>&1 || fail "offline directory tree differs"
echo "PASS: offline directory tree byte-identical"

echo "ALL ONLINE-GET TESTS PASSED"
