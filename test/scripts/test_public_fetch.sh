#!/bin/bash
# ignore any user ~/.curlrc — gates must see stock curl behavior (a curlrc
# UA disguise gets 403d by kubo's CSRF guard; observed on the M1)
export CURL_HOME=${CURL_HOME:-/nonexistent}
curl() { command curl --disable "$@"; }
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

# Expected digest comes from the CID itself (self-verifying): decode the
# base32 CIDv1 -> multihash sha2-256 digest. (gh-pages does not serve every
# manifest path, so byte-comparison against the site is unreliable.)
python3 - "$F_CID" > "$WORK/expected.sha" <<'CIDPY'
import sys, base64
cid = sys.argv[1]
assert cid.startswith("b"), "expected base32 CIDv1"
b32 = cid[1:].upper()
b32 += "=" * ((8 - len(b32) % 8) % 8)
raw = base64.b32decode(b32)
def varint(b, i):
    v = sh = 0
    while True:
        v |= (b[i] & 0x7f) << sh
        i += 1
        if not (b[i-1] & 0x80):
            return v, i
        sh += 7
ver, i = varint(raw, 0)
codec, i = varint(raw, i)
mh_code, i = varint(raw, i)
mh_len, i = varint(raw, i)
assert mh_code == 0x12 and mh_len == 32, "expected sha2-256"
print(raw[i:i+32].hex())
CIDPY
[ -s "$WORK/expected.sha" ] || fail "CID digest decode"

echo "== starting c-ipfs on the public bootstrap =="
IPFS_PATH="$ROOT_C" "$CIPFS" init >/dev/null 2>&1 || fail "init"
# LAN peers must not satisfy the fetch — the PUBLIC network is under test
python3 - "$ROOT_C" <<'PYEOF'
import json, sys
p = sys.argv[1] + '/config'
c = json.load(open(p))
c.setdefault('Discovery', {}).setdefault('MDNS', {})['Enabled'] = False
json.dump(c, open(p, 'w'), indent=2)
PYEOF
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
[ "$(wc -c < "$WORK/got.bin" | tr -d ' ')" = "$F_SIZE" ] || fail "fetched size differs from manifest"
GOT_SHA=$(shasum -a 256 "$WORK/got.bin" 2>/dev/null | awk '{print $1}')
[ -n "$GOT_SHA" ] || GOT_SHA=$(sha256sum "$WORK/got.bin" | awk '{print $1}')
[ "$GOT_SHA" = "$(cat "$WORK/expected.sha")" ] || fail "sha256 mismatch: got $GOT_SHA want $(cat "$WORK/expected.sha")"
echo "PASS: fetched $F_PATH ($F_SIZE bytes) from the public network in ${ELAPSED}s; sha256 matches the CID"

echo "== fetching the root dir node $ROOT_CID =="
if IPFS_PATH="$ROOT_C" timeout 90 "$CIPFS" cat "$ROOT_CID" > "$WORK/root.node" 2>/dev/null && [ -s "$WORK/root.node" ]; then
    echo "PASS: root DAG-PB dir node retrieved ($(wc -c < "$WORK/root.node" | tr -d ' ') bytes)"
else
    echo "WARN: root dir node fetch failed (file fetch already proved retrieval)"
fi

cleanup
trap - EXIT
echo "ALL PUBLIC-FETCH TESTS PASS"
