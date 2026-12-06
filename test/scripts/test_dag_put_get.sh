#!/bin/bash
# dag put/get parity gate (#10) — the same JSON put through kubo's
# `dag put` and c-ipfs's `dag put` must produce the SAME CID (canonical
# dag-cbor: sorted map keys, float64, tag-42 links), and `dag get` must
# round-trip to semantically equal dag-json.
#
#   Test 1: unsorted keys        (canonical key order is the whole point)
#   Test 2: mixed scalars        (ints, negatives, floats, bool, null,
#                                 unicode + escapes)
#   Test 3: nesting              (objects/arrays, empty obj + empty array)
#   Test 4: links                (dag-json {"/":"<cid>"} -> tag-42, incl.
#                                 a CIDv0 Qm link and a nested link)
#   Test 5: floats + big ints    (0.1 round-trip, 1e3, 2^53+1)
#   Test 6: raw passthrough      (--input-enc raw --codec raw)
#   Test 7: dag get round-trip   (our get == kubo get, semantic JSON)
#
# Usage: test/scripts/test_dag_put_get.sh [c-ipfs-binary] [kubo-binary]
set -euo pipefail

CIPFS="${1:-./main/ipfs}"
KUBO="${2:-/Users/Shared/github/kubo/cmd/ipfs/ipfs}"

ROOT_K=$(mktemp -d /tmp/dagputk.XXXXXX)
ROOT_C=$(mktemp -d /tmp/dagputc.XXXXXX)
WORK=$(mktemp -d /tmp/dagputwork.XXXXXX)
PID_K=""

fail() {
    echo "FAIL: $1" >&2
    mkdir -p ci-fail-logs
    cp "$ROOT_K/daemon.log" ci-fail-logs/dagput-K.log 2>/dev/null || true
    exit 1
}

cleanup() {
    [ -n "$PID_K" ] && kill -9 "$PID_K" 2>/dev/null || true
}
trap cleanup EXIT

IPFS_PATH="$ROOT_K" "$KUBO" init >/dev/null 2>&1 || fail "K init"
IPFS_PATH="$ROOT_C" "$CIPFS" init >/dev/null 2>&1 || fail "C init"
IPFS_PATH="$ROOT_K" "$KUBO" config --json Bootstrap '[]' >/dev/null || fail "K bootstrap"
IPFS_PATH="$ROOT_K" "$KUBO" config --json Addresses.Swarm '["/ip4/127.0.0.1/tcp/4681"]' >/dev/null || fail "K swarm"
IPFS_PATH="$ROOT_K" "$KUBO" config Addresses.API /ip4/127.0.0.1/tcp/5681 >/dev/null || fail "K api"
IPFS_PATH="$ROOT_K" "$KUBO" config Addresses.Gateway /ip4/127.0.0.1/tcp/8681 >/dev/null || fail "K gw"

IPFS_PATH="$ROOT_K" "$KUBO" daemon >"$ROOT_K/daemon.log" 2>&1 & PID_K=$!
for i in $(seq 1 60); do
    IPFS_PATH="$ROOT_K" "$KUBO" id --api=/ip4/127.0.0.1/tcp/5681 >/dev/null 2>&1 && break
    sleep 0.5
done
IPFS_PATH="$ROOT_K" "$KUBO" id --api=/ip4/127.0.0.1/tcp/5681 >/dev/null 2>&1 || fail "K daemon up"

# parity: same file through both puts, CIDs must be identical strings
parity() {
    local name="$1" file="$2"
    local kcid ccid
    kcid=$(IPFS_PATH="$ROOT_K" "$KUBO" dag put --api=/ip4/127.0.0.1/tcp/5681 "$file")
    ccid=$(IPFS_PATH="$ROOT_C" "$CIPFS" dag put "$file" 2>/dev/null)
    [ -n "$kcid" ] || fail "$name: kubo put produced no CID"
    [ "$kcid" = "$ccid" ] || fail "$name: CID mismatch kubo=$kcid ours=$ccid"
    echo "PASS: $name $ccid"
    echo "$kcid"
}

echo "== Test 1: unsorted keys (canonical order) =="
printf '{"b":1,"a":2,"aa":3,"ab":4,"z":0}' > "$WORK/t1.json"
parity "t1" "$WORK/t1.json" >/dev/null

echo "== Test 2: mixed scalars =="
printf '{"name":"c-ipfs","n":42,"neg":-7,"pi":3.5,"ok":true,"nil":null,"esc":"q\\"bs\\\\nl\\n","uni":"h\\u00e9llo \\u2192"}' > "$WORK/t2.json"
parity "t2" "$WORK/t2.json" >/dev/null

echo "== Test 3: nesting + empty containers =="
printf '{"outer":{"inner":[1,2,{"x":"y"}],"e":{},"ea":[]},"aa":"zz","b":[[]]}' > "$WORK/t3.json"
parity "t3" "$WORK/t3.json" >/dev/null

echo "== Test 4: links (tag-42) =="
printf 'link-target\n' > "$WORK/target.txt"
TCID=$(IPFS_PATH="$ROOT_K" "$KUBO" add -q --api=/ip4/127.0.0.1/tcp/5681 "$WORK/target.txt")
printf '{"/":"%s"}' "$TCID" > "$WORK/t4a.json"
parity "t4a-rootlink" "$WORK/t4a.json" >/dev/null
printf '{"l":{"/":"%s"},"z":1}' "$TCID" > "$WORK/t4b.json"
parity "t4b-nestedlink" "$WORK/t4b.json" >/dev/null

echo "== Test 5: floats + big ints =="
printf '{"tenth":0.1,"exp":1e3,"big":9007199254740993,"pi":3.141592653589793}' > "$WORK/t5.json"
parity "t5" "$WORK/t5.json" >/dev/null

echo "== Test 6: raw passthrough =="
printf 'raw-block-bytes\not json at all' > "$WORK/t6.bin"
K6=$(IPFS_PATH="$ROOT_K" "$KUBO" dag put --input-codec raw --store-codec raw --api=/ip4/127.0.0.1/tcp/5681 "$WORK/t6.bin")
C6=$(IPFS_PATH="$ROOT_C" "$CIPFS" dag put --input-enc raw --codec raw "$WORK/t6.bin" 2>/dev/null)
[ "$K6" = "$C6" ] || fail "t6 raw: CID mismatch kubo=$K6 ours=$C6"
echo "PASS: t6 $C6"

echo "== Test 7: dag get round-trip (our get vs kubo get, semantic) =="
for f in t1 t2 t3 t5; do
    KCID=$(IPFS_PATH="$ROOT_K" "$KUBO" dag put --api=/ip4/127.0.0.1/tcp/5681 "$WORK/$f.json")
    IPFS_PATH="$ROOT_C" "$CIPFS" dag get "$KCID" > "$WORK/$f.ours.json" 2>/dev/null || fail "$f: our dag get"
    IPFS_PATH="$ROOT_K" "$KUBO" dag get --api=/ip4/127.0.0.1/tcp/5681 "$KCID" > "$WORK/$f.kubo.json" || fail "$f: kubo dag get"
    python3 - "$WORK/$f.ours.json" "$WORK/$f.kubo.json" <<'EOF' || fail "$f: dag get JSON differs"
import json, sys
a = json.load(open(sys.argv[1]))
b = json.load(open(sys.argv[2]))
sys.exit(0 if a == b else 1)
EOF
done
# link-bearing get: our renderer must reproduce the {"/": cid} form
IPFS_PATH="$ROOT_C" "$CIPFS" dag get "$(IPFS_PATH="$ROOT_C" "$CIPFS" dag put "$WORK/t4b.json" 2>/dev/null)" \
    | python3 -c 'import sys,json; d=json.load(sys.stdin); assert d["l"]["/"].startswith("Qm"), d; assert d["z"]==1' \
    || fail "t4 get: link form"
echo "PASS: dag get round-trips match kubo"

echo "ALL DAG PUT/GET PARITY TESTS PASSED"
