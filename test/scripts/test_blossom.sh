#!/bin/bash
# ignore any user ~/.curlrc — gates must see stock curl behavior (a curlrc
# UA disguise gets 403d by kubo's CSRF guard; observed on the M1)
export CURL_HOME=${CURL_HOME:-/nonexistent}
curl() { command curl --disable "$@"; }
# Blossom (BUD-01/02/03/04/06) gate (#39): PUT/GET/list/DELETE against a live
# daemon's gateway port, small blob (raw block path) + large blob (unixfs
# path), kubo-style /ipfs/<cid> fetch of the same blob, upload-requirements/
# status/health, mirror guards (positive via MIRROR_ORIGIN_URL), and auth negatives.
set -u

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$ROOT"

PORT_GW=18080
PORT_API=17914
PORT_SWARM=14014
REPO=/tmp/blossom_gate
LOG=/tmp/blossom_gate_daemon.log

fail() { echo "FAIL: $1"; [ -n "${DAEMON_PID:-}" ] && kill -9 "$DAEMON_PID" 2>/dev/null; exit 1; }

echo "== building test_nostr_event_gen =="
make -C test HAS_LSQUIC="${HAS_LSQUIC:-true}" test_nostr_event_gen >/tmp/test_nostr_event_gen.build.log 2>&1 || { cat /tmp/test_nostr_event_gen.build.log >&2; fail "build event gen"; }

# stale daemons hold ports across runs (env vars are not in cmdlines, so
# pkill -f IPFS_PATH=... never matches — kill by port instead)
for p in $PORT_GW $PORT_API $PORT_SWARM; do lsof -ti tcp:$p 2>/dev/null | xargs kill -9 2>/dev/null; done
rm -rf "$REPO"
IPFS_PATH=$REPO main/ipfs init >/dev/null 2>&1 || fail "init"

python3 - "$REPO/config" "$PORT_GW" "$PORT_API" "$PORT_SWARM" <<'EOF' || fail "config"
import json, sys
path, gw, api, swarm = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4])
with open(path) as f:
    c = json.load(f)
c["Addresses"]["Gateway"] = "/ip4/127.0.0.1/tcp/%d" % gw
c["Addresses"]["API"] = "/ip4/127.0.0.1/tcp/%d" % api
c["Addresses"]["Swarm"] = ["/ip4/127.0.0.1/tcp/%d" % swarm]
c["Bootstrap"] = []
c.setdefault("Discovery", {}).setdefault("MDNS", {})["Enabled"] = False
with open(path, "w") as f:
    json.dump(c, f, indent=1)
EOF

IPFS_PATH=$REPO main/ipfs daemon > "$LOG" 2>&1 &
DAEMON_PID=$!
for i in $(seq 1 30); do
    grep -q "is ready" "$LOG" 2>/dev/null && break
    sleep 0.5
done
grep -q "is ready" "$LOG" || fail "daemon did not start (see $LOG)"

GW="http://127.0.0.1:$PORT_GW"

upload_one() { # $1=file -> echoes the sha256 on success
    local f="$1"
    local sha
    sha=$(shasum -a 256 "$f" | cut -d' ' -f1)
    local auth b64 code
    auth=$(NOSTR_SK=$SK test/test_nostr_event_gen blossom upload "$sha" "$GW" "$GW/upload" PUT) || return 1
    b64=$(printf %s "$auth" | base64 | tr -d '\n')
    code=$(curl -s -o /tmp/blossom_resp.json -w '%{http_code}' -X PUT \
        -H "Authorization: Nostr $b64" -H "Content-Type: application/octet-stream" \
        --data-binary @"$f" "$GW/upload")
    [ "$code" = "201" ] || { echo "PUT $f -> $code: $(cat /tmp/blossom_resp.json)" >&2; return 1; }
    python3 -c "
import json
d = json.load(open('/tmp/blossom_resp.json'))
assert d['sha256'] == '$sha', 'descriptor sha mismatch'
assert d['size'] == $(wc -c < "$f" | tr -d '[:space:]'), 'descriptor size mismatch'
" || return 1
    echo "$sha"
}

SK=$(python3 -c "import secrets; print(secrets.token_hex(32))")
PUBKEY=$(NOSTR_SK=$SK test/test_nostr_event_gen blossom upload 0000000000000000000000000000000000000000000000000000000000000000 "$GW" "$GW/upload" PUT | \
         python3 -c "import json,sys; print(json.load(sys.stdin)['pubkey'])")

echo "== small blob (raw block path) =="
head -c 100000 /dev/urandom > /tmp/blossom_small.bin
SMALL_SHA=$(upload_one /tmp/blossom_small.bin) || fail "small upload"
echo "PASS: PUT /upload small ($SMALL_SHA)"

curl -s -o /tmp/blossom_small.out "$GW/$SMALL_SHA" || fail "small GET"
cmp -s /tmp/blossom_small.bin /tmp/blossom_small.out || fail "small round-trip bytes"
echo "PASS: GET /<sha256> small round-trip"

# ordinary-IPFS proof: the raw block is servable through /ipfs/<cidv1>
SMALL_CID=$(python3 - "$REPO" "$SMALL_SHA" <<'EOF'
import json, sys
repo, sha = sys.argv[1], sys.argv[2]
for line in open(repo + "/nostr/blossom-map.jsonl"):
    d = json.loads(line)
    if d.get("sha256") == sha and "cid" in d:
        print(d["cid"])
EOF
)
[ -n "$SMALL_CID" ] || fail "no cid in map"
code=$(curl -s -o /tmp/blossom_small_ipfs.out -w '%{http_code}' "$GW/ipfs/$SMALL_CID")
if [ "$code" = "200" ] && cmp -s /tmp/blossom_small.bin /tmp/blossom_small_ipfs.out; then
    echo "PASS: /ipfs/$SMALL_CID serves the same blob"
else
    fail "/ipfs/<cid> fetch of blossom blob (code=$code)"
fi

echo "== large blob (unixfs path, 300000 bytes) =="
head -c 300000 /dev/urandom > /tmp/blossom_large.bin
LARGE_SHA=$(upload_one /tmp/blossom_large.bin) || fail "large upload"
echo "PASS: PUT /upload large ($LARGE_SHA)"

curl -s -o /tmp/blossom_large.out "$GW/$LARGE_SHA" || fail "large GET"
cmp -s /tmp/blossom_large.bin /tmp/blossom_large.out || fail "large round-trip bytes"
echo "PASS: GET /<sha256> large round-trip (unixfs)"

echo "== list + delete =="
LIST=$(curl -s "$GW/list/$PUBKEY")
echo "$LIST" | grep -q "$SMALL_SHA" || fail "list missing small blob: $LIST"
echo "$LIST" | grep -q "$LARGE_SHA" || fail "list missing large blob: $LIST"
echo "PASS: GET /list/<pubkey> (both blobs)"

# delete by a DIFFERENT key -> 404 (not the uploader)
OTHER_AUTH=$(test/test_nostr_event_gen blossom delete "$SMALL_SHA" "$GW" "$GW/$SMALL_SHA" DELETE)
B64=$(printf %s "$OTHER_AUTH" | base64 | tr -d '\n')
code=$(curl -s -o /dev/null -w '%{http_code}' -X DELETE -H "Authorization: Nostr $B64" "$GW/$SMALL_SHA")
[ "$code" = "404" ] || fail "delete by non-uploader should 404, got $code"
echo "PASS: DELETE by non-uploader rejected (404)"

# delete by the uploader -> 200, then GET -> 404
DEL_AUTH=$(NOSTR_SK=$SK test/test_nostr_event_gen blossom delete "$SMALL_SHA" "$GW" "$GW/$SMALL_SHA" DELETE)
B64=$(printf %s "$DEL_AUTH" | base64 | tr -d '\n')
code=$(curl -s -o /dev/null -w '%{http_code}' -X DELETE -H "Authorization: Nostr $B64" "$GW/$SMALL_SHA")
[ "$code" = "200" ] || fail "delete by uploader should 200, got $code"
code=$(curl -s -o /dev/null -w '%{http_code}' "$GW/$SMALL_SHA")
[ "$code" = "404" ] || fail "deleted blob should 404, got $code"
echo "PASS: DELETE by uploader -> GET 404"

echo "== ops endpoints (BUD-06 / status / health) =="
REQS=$(curl -s "$GW/upload-requirements") || fail "upload-requirements GET"
echo "$REQS" | python3 -c "
import json, sys
d = json.load(sys.stdin)
assert d['max_size'] == 64 * 1024 * 1024, 'max_size: %r' % d
assert d['allowed_types'] == [], 'allowed_types: %r' % d
assert d['require_auth'] is True, 'require_auth: %r' % d
" || fail "upload-requirements shape: $REQS"
echo "PASS: GET /upload-requirements shape"

code=$(curl -s -o /dev/null -w '%{http_code}' "$GW/health")
[ "$code" = "200" ] || fail "/health should 200, got $code"
echo "PASS: GET /health -> 200"

STATUS=$(curl -s "$GW/status") || fail "status GET"
echo "$STATUS" | python3 -c "
import json, sys
d = json.load(sys.stdin)
assert d['blobs'] >= 1, 'blobs: %r' % d
assert d['total_bytes'] > 0, 'total_bytes: %r' % d
assert d['uploads'] >= 1, 'uploads: %r' % d
assert d['users'] >= 1, 'users: %r' % d
" || fail "status shape: $STATUS"
echo "PASS: GET /status shape"

echo "== mirror (BUD-04) =="
# Guard negatives (these are also blossom-rs's own mirror test surface:
# denial before outbound, auth required, bad URL, private source). A
# positive round-trip needs a NON-blocked origin — every local address is
# in the blocked ranges by design — so it runs only when MIRROR_ORIGIN_URL
# points at a public http origin (see the droplet seeding step).
NEG_AUTH=$(NOSTR_SK=$SK test/test_nostr_event_gen blossom mirror - "$GW" "$GW/mirror" PUT)
NEG_B64=$(printf %s "$NEG_AUTH" | base64 | tr -d '\n')
code=$(curl -s -o /tmp/blossom_mirror_neg.json -w '%{http_code}' -X PUT \
    -H "Authorization: Nostr $NEG_B64" \
    -d '{"url":"http://127.0.0.1:18099/blob.bin"}' "$GW/mirror")
[ "$code" = "400" ] || fail "loopback mirror should 400 (SSRF guard), got $code: $(cat /tmp/blossom_mirror_neg.json)"
echo "PASS: mirror loopback rejected (SSRF guard)"
code=$(curl -s -o /tmp/blossom_mirror_neg.json -w '%{http_code}' -X PUT \
    -H "Authorization: Nostr $NEG_B64" \
    -d '{"url":"http://user:pass@203.0.113.7/blob.bin"}' "$GW/mirror")
[ "$code" = "400" ] || fail "credentials mirror should 400, got $code: $(cat /tmp/blossom_mirror_neg.json)"
echo "PASS: mirror credentials rejected"
code=$(curl -s -o /tmp/blossom_mirror_neg.json -w '%{http_code}' -X PUT \
    -H "Authorization: Nostr $NEG_B64" \
    -d '{"url":"ftp://203.0.113.7/blob.bin"}' "$GW/mirror")
[ "$code" = "400" ] || fail "non-http(s) mirror should 400, got $code: $(cat /tmp/blossom_mirror_neg.json)"
echo "PASS: mirror non-http(s) scheme rejected"
code=$(curl -s -o /dev/null -w '%{http_code}' -X PUT \
    -d '{"url":"http://203.0.113.7/blob.bin"}' "$GW/mirror")
[ "$code" = "401" ] || fail "unauthenticated mirror should 401, got $code"
echo "PASS: mirror requires auth"

if [ -n "${MIRROR_ORIGIN_URL:-}" ]; then
    MIR_AUTH=$(NOSTR_SK=$SK test/test_nostr_event_gen blossom mirror - "$GW" "$GW/mirror" PUT)
    MIR_B64=$(printf %s "$MIR_AUTH" | base64 | tr -d '\n')
    code=$(curl -s -o /tmp/blossom_mirror.json -w '%{http_code}' -X PUT \
        -H "Authorization: Nostr $MIR_B64" \
        -d "{\"url\":\"$MIRROR_ORIGIN_URL\"}" "$GW/mirror")
    [ "$code" = "200" ] || fail "mirror should 200, got $code: $(cat /tmp/blossom_mirror.json)"
    MIRROR_SHA=$(python3 -c "import json; print(json.load(open('/tmp/blossom_mirror.json'))['sha256'])")
    curl -s -o /tmp/blossom_mirror.out "$GW/$MIRROR_SHA" || fail "mirror GET"
    curl -s -o /tmp/blossom_mirror.orig "$MIRROR_ORIGIN_URL" || fail "origin GET"
    cmp -s /tmp/blossom_mirror.orig /tmp/blossom_mirror.out || fail "mirror round-trip bytes"
    echo "PASS: PUT /mirror round-trip from $MIRROR_ORIGIN_URL ($MIRROR_SHA)"
else
    echo "SKIP: mirror positive round-trip (set MIRROR_ORIGIN_URL to a public http origin; local addresses are SSRF-blocked by design)"
fi

# bogus auth negative
code=$(curl -s -o /dev/null -w '%{http_code}' -X PUT -H "Authorization: Nostr aGVsbG8=" \
    --data-binary 'x' "$GW/upload")
[ "$code" = "401" ] || fail "bogus auth should 401, got $code"
echo "PASS: bogus auth rejected (401)"

kill -9 "$DAEMON_PID" 2>/dev/null
wait "$DAEMON_PID" 2>/dev/null

echo "ALL BLOSSOM TESTS PASS"
