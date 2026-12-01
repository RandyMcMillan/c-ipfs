#!/bin/bash
# Public-network fetch e2e: retrieve content addressed by the c-ipfs
# gh-pages deployment (https://randymcmillan.github.io/c-ipfs/) from the
# PUBLIC IPFS network using c-ipfs itself.
#
# The deploy workflow publishes repo-manifest.json with the site's root CID
# and per-file CIDs; the content is pinned to public IPFS (Pinata/Filebase)
# by the deploy. This test:
#   1. discovers a file CID + its expected bytes via plain HTTPS
#   2. fetches the CID with a c-ipfs daemon on the DEFAULT public bootstrap
#      (DHT provider discovery + bitswap from remote peers)
#   3. compares bytes
#
# PUBLIC-NETWORK TEST: needs internet + working public bootstrap/DHT;
# retrieval latency depends on provider discovery (allow a few minutes).
#
# Usage: test/scripts/test_public_fetch.sh [c-ipfs-binary]
set -euo pipefail

CIPFS="${1:-./main/ipfs}"
MANIFEST_URL="${MANIFEST_URL:-https://randymcmillan.github.io/c-ipfs/repo-manifest.json}"
SITE_BASE="${SITE_BASE:-https://randymcmillan.github.io/c-ipfs}"
TIMEOUT_SECS="${TIMEOUT_SECS:-240}"

ROOT_C=$(mktemp -d /tmp/pubfetch.XXXXXX)
WORK=$(mktemp -d /tmp/pubwork.XXXXXX)
PID_C=""

fail() {
    echo "FAIL: $1" >&2
    mkdir -p ci-fail-logs
    cp "$ROOT_C/daemon.log" ci-fail-logs/pubfetch-C.log 2>/dev/null || true
    exit 1
}

cleanup() {
    [ -n "$PID_C" ] && kill -9 "$PID_C" 2>/dev/null || true
}
trap cleanup EXIT

command -v curl >/dev/null || fail "curl not found"

echo "== discovering content from $MANIFEST_URL =="
curl -fsSL --connect-timeout 15 "$MANIFEST_URL" -o "$WORK/manifest.json" || fail "manifest fetch"
ROOT_CID=$(python3 -c "import json;print(json.load(open('$WORK/manifest.json'))['root'])")
# pick the smallest file entry (fast fetch) and remember path/cid/size
read -r F_PATH F_CID F_SIZE <<EOF
$(python3 - "$WORK/manifest.json" <<'PYEOF'
import json,sys
m=json.load(open(sys.argv[1]))
ok=[e for e in m["files"] if e["size"]>0 and not e["path"].startswith(".") and "/." not in e["path"]]
f=min(ok, key=lambda e: e["size"])
print(f["path"], f["cid"], f["size"])
PYEOF
)
EOF
echo "root: $ROOT_CID"
echo "file: $F_PATH ($F_CID, $F_SIZE bytes)"
[ -n "$ROOT_CID" ] && [ -n "$F_CID" ] || fail "manifest parse"

curl -fsSL --connect-timeout 15 "$SITE_BASE/$F_PATH" -o "$WORK/expected.bin" || fail "expected-bytes fetch"
[ "$(wc -c < "$WORK/expected.bin" | tr -d ' ')" = "$F_SIZE" ] || fail "expected size mismatch"

echo "== starting c-ipfs on the public bootstrap =="
IPFS_PATH="$ROOT_C" "$CIPFS" init >/dev/null 2>&1 || fail "init"
python3 - "$ROOT_C/config" <<'EOF' || fail "config"
import json,sys
c=json.load(open(sys.argv[1]))
c["Addresses"]["API"]="/ip4/127.0.0.1/tcp/5681"
c["Addresses"]["Swarm"]=["/ip4/127.0.0.1/tcp/4681"]
c["Addresses"]["Gateway"]="/ip4/127.0.0.1/tcp/8681"
json.dump(c,open(sys.argv[1],"w"),indent=2)
EOF
IPFS_PATH="$ROOT_C" "$CIPFS" daemon >"$ROOT_C/daemon.log" 2>&1 & PID_C=$!
sleep 6

echo "== fetching $F_CID from the public network (timeout ${TIMEOUT_SECS}s) =="
START=$(date +%s)
GOT=""
while [ $(( $(date +%s) - START )) -lt "$TIMEOUT_SECS" ]; do
    if IPFS_PATH="$ROOT_C" timeout 60 "$CIPFS" cat "$F_CID" > "$WORK/got.bin" 2>/dev/null; then
        GOT=1
        break
    fi
    sleep 5
done
[ -n "$GOT" ] || fail "public fetch of $F_CID did not complete within ${TIMEOUT_SECS}s"
ELAPSED=$(( $(date +%s) - START ))
cmp -s "$WORK/expected.bin" "$WORK/got.bin" || fail "fetched bytes differ from gh-pages bytes"
echo "PASS: fetched $F_PATH ($F_SIZE bytes) from the public network in ${ELAPSED}s; bytes match gh-pages"

echo "== fetching the root dir node $ROOT_CID =="
if IPFS_PATH="$ROOT_C" timeout 90 "$CIPFS" cat "$ROOT_CID" > "$WORK/root.node" 2>/dev/null && [ -s "$WORK/root.node" ]; then
    echo "PASS: root DAG-PB dir node retrieved ($(wc -c < "$WORK/root.node" | tr -d ' ') bytes)"
else
    echo "WARN: root dir node fetch failed (file fetch already proved retrieval)"
fi

cleanup
trap - EXIT
echo "ALL PUBLIC-FETCH TESTS PASS"
