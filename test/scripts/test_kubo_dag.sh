#!/bin/bash
# Data-layer e2e — c-ipfs fetches kubo-produced content over bitswap and
# must reproduce it byte-for-byte:
#
#   Test 1: single file        (CIDv0, DAG-PB, UnixFS, sha2-256)
#   Test 2: nested directory   (UnixFS dir nodes, DAG-PB links, recursive get)
#   Test 3: 1 MiB random file  (chunked UnixFS, multi-link DAG-PB)
#   Test 4: DAG-CBOR via dag put (CIDv1 base32 parse + cbor block bytes match)
#
# Usage: test/scripts/test_kubo_dag.sh [c-ipfs-binary] [kubo-binary]
set -euo pipefail

CIPFS="${1:-./main/ipfs}"
KUBO="${2:-/Users/Shared/github/kubo/cmd/ipfs/ipfs}"

ROOT_K=$(mktemp -d /tmp/dagk.XXXXXX)
ROOT_C=$(mktemp -d /tmp/dagc.XXXXXX)
WORK=$(mktemp -d /tmp/dagwork.XXXXXX)
PID_K=""; PID_C=""

fail() {
    echo "FAIL: $1" >&2
    mkdir -p ci-fail-logs
    cp "$ROOT_K/daemon.log" ci-fail-logs/dag-K.log 2>/dev/null || true
    cp "$ROOT_C/daemon.log" ci-fail-logs/dag-C.log 2>/dev/null || true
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
IPFS_PATH="$ROOT_K" "$KUBO" config --json Addresses.Swarm '["/ip4/127.0.0.1/tcp/4671"]' >/dev/null || fail "K swarm"
IPFS_PATH="$ROOT_K" "$KUBO" config Addresses.API /ip4/127.0.0.1/tcp/5671 >/dev/null || fail "K api"
IPFS_PATH="$ROOT_K" "$KUBO" config Addresses.Gateway /ip4/127.0.0.1/tcp/8671 >/dev/null || fail "K gw"

IPFS_PATH="$ROOT_K" "$KUBO" daemon >"$ROOT_K/daemon.log" 2>&1 & PID_K=$!
for i in $(seq 1 60); do
    IPFS_PATH="$ROOT_K" "$KUBO" id --api=/ip4/127.0.0.1/tcp/5671 >/dev/null 2>&1 && break
    sleep 0.5
done
K_ID=$(IPFS_PATH="$ROOT_K" "$KUBO" id --api=/ip4/127.0.0.1/tcp/5671 | python3 -c 'import sys,json;print(json.load(sys.stdin)["ID"])')
[ -n "$K_ID" ] || fail "K id"

python3 - "$ROOT_C/config" "$K_ID" <<'EOF' || fail "C config"
import json,sys
c=json.load(open(sys.argv[1]))
c["Bootstrap"]=["/ip4/127.0.0.1/tcp/4671/p2p/"+sys.argv[2]]
c["Addresses"]["API"]="/ip4/127.0.0.1/tcp/5672"
c["Addresses"]["Swarm"]=["/ip4/127.0.0.1/tcp/4672"]
c["Addresses"]["Gateway"]="/ip4/127.0.0.1/tcp/8672"
# LAN daemons (the dev box runs one) mesh-join via mDNS and poison provider
# selection — the moving-failure-point flake. Same cure as the mesh gate.
c.setdefault("Discovery",{}).setdefault("MDNS",{})["Enabled"]=False
json.dump(c,open(sys.argv[1],"w"),indent=2)
EOF
IPFS_PATH="$ROOT_C" "$CIPFS" daemon >"$ROOT_C/daemon.log" 2>&1 & PID_C=$!
sleep 4

echo "== Test 1: single file (CIDv0 / DAG-PB / UnixFS) =="
printf 'kubo-data-payload\n' > "$WORK/file.txt"
FCID=$(IPFS_PATH="$ROOT_K" "$KUBO" add -q --api=/ip4/127.0.0.1/tcp/5671 "$WORK/file.txt")
IPFS_PATH="$ROOT_C" "$CIPFS" cat "$FCID" > "$WORK/file.out" 2>/dev/null || fail "cat $FCID"
cmp -s "$WORK/file.txt" "$WORK/file.out" || fail "file bytes differ"
echo "PASS: $FCID"

echo "== Test 2: directory children (dir-node links -> per-file fetch) =="
# NOTE: c-ipfs `get` is offline-only and does not walk directories yet
# (PROTOCOL_GAPS quick-ref); validate the directory by fetching each child
# file CID (from kubo's ls of the dir node) over bitswap.
mkdir -p "$WORK/dir/sub"
printf 'alpha\n' > "$WORK/dir/a.txt"
printf 'beta\n'  > "$WORK/dir/sub/b.txt"
DCID=$(IPFS_PATH="$ROOT_K" "$KUBO" add -rq --api=/ip4/127.0.0.1/tcp/5671 "$WORK/dir" | tail -1)
ACID=$(IPFS_PATH="$ROOT_K" "$KUBO" ls --api=/ip4/127.0.0.1/tcp/5671 "$DCID" | awk '$3=="a.txt"{print $1}')
[ -n "$ACID" ] || fail "kubo ls of $DCID"
IPFS_PATH="$ROOT_C" "$CIPFS" cat "$ACID" > "$WORK/a.out" 2>/dev/null || fail "cat a.txt ($ACID)"
cmp -s "$WORK/dir/a.txt" "$WORK/a.out" || fail "dir a.txt differs"
SUBCID=$(IPFS_PATH="$ROOT_K" "$KUBO" ls --api=/ip4/127.0.0.1/tcp/5671 "$DCID" | awk '$3=="sub/"{print $1}')
BCID2=$(IPFS_PATH="$ROOT_K" "$KUBO" ls --api=/ip4/127.0.0.1/tcp/5671 "$SUBCID" | awk '$3=="b.txt"{print $1}')
IPFS_PATH="$ROOT_C" "$CIPFS" cat "$BCID2" > "$WORK/b.out" 2>/dev/null || fail "cat sub/b.txt ($BCID2)"
cmp -s "$WORK/dir/sub/b.txt" "$WORK/b.out" || fail "dir sub/b.txt differs"
echo "PASS: $DCID (children fetched by CID)"

echo "== Test 3: 1 MiB random file (chunked) =="
head -c 1048576 /dev/urandom > "$WORK/big.bin"
BCID=$(IPFS_PATH="$ROOT_K" "$KUBO" add -q --api=/ip4/127.0.0.1/tcp/5671 "$WORK/big.bin")
BIGOK=""
for attempt in 1 2 3; do
    if IPFS_PATH="$ROOT_C" "$CIPFS" cat "$BCID" > "$WORK/big.out" 2>"$WORK/big.err" && cmp -s "$WORK/big.bin" "$WORK/big.out"; then
        BIGOK=1
        break
    fi
    echo "  attempt $attempt failed (rc=$?), retrying..."
    sleep 2
done
[ -n "$BIGOK" ] || fail "cat $BCID (3 attempts): $(tail -2 "$WORK/big.err" 2>/dev/null)"
echo "PASS: $BCID"

echo "== Test 4: DAG-CBOR (CIDv1) =="
printf '{"zeta":[1,2,3],"alpha":"cbor-check"}' > "$WORK/doc.json"
CCID=$(IPFS_PATH="$ROOT_K" "$KUBO" dag put --input-codec json --store-codec dag-cbor \
       --api=/ip4/127.0.0.1/tcp/5671 < "$WORK/doc.json")
IPFS_PATH="$ROOT_K" "$KUBO" block get --api=/ip4/127.0.0.1/tcp/5671 "$CCID" > "$WORK/doc.cbor.kubo"
IPFS_PATH="$ROOT_C" "$CIPFS" cat "$CCID" > "$WORK/doc.cbor.cipfs" 2>/dev/null || fail "cat $CCID"
cmp -s "$WORK/doc.cbor.kubo" "$WORK/doc.cbor.cipfs" || fail "dag-cbor block bytes differ"
echo "PASS: $CCID"

cleanup
trap - EXIT
echo "ALL DATA-LAYER INTEROP TESTS PASS"
