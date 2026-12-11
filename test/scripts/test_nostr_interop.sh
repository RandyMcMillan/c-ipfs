#!/bin/bash
# c-ipfs (c-libnostr) <-> JS nostr-tools NIP-01 interop, no network needed:
#
#   Test 1: C signs -> JS verifies (BIP-340 schnorr + NIP-01 id hash agree)
#   Test 2: JS signs -> C verifies, and both sides derive the SAME event id
#           for identical fields (fixed created_at -> deterministic id), an
#           exact NIP-01 serialization cross-check
#   Test 3: negative — tampered content must be rejected by BOTH verifiers
#
# C half:  test/nostr/test_nostr_interop_probe.c (c-libnostr)
# JS half: helia/nostr-interop.js (nostr-tools, pinned in helia/package.json)
#
# Usage: test/scripts/test_nostr_interop.sh [helia-dir]
set -euo pipefail

HELIA_DIR="${1:-./helia}"
PROBE="./test/test_nostr_interop_probe"

# Fixed TEST-ONLY key (RFC 8032 test scalar, arbitrary valid secp256k1 scalar)
# and timestamp so the event id is deterministic across runs.
PRIV="9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60"
KIND=1
TS=1735689600
CONTENT="c-ipfs <-> nostr-tools interop check"

fail() { echo "FAIL: $1" >&2; exit 1; }

command -v node >/dev/null || fail "node not found (need >= 22)"
[ -f "$HELIA_DIR/nostr-interop.js" ] || fail "nostr-interop.js not found in $HELIA_DIR"

if [ ! -d "$HELIA_DIR/node_modules" ]; then
    echo "== installing helia deps (npm ci) =="
    (cd "$HELIA_DIR" && npm ci --no-audit --no-fund) || fail "npm ci in $HELIA_DIR"
fi

echo "== building $PROBE =="
make -C test HAS_LSQUIC="${HAS_LSQUIC:-true}" test_nostr_interop_probe >/dev/null || fail "build test_nostr_interop_probe"

json_get() { python3 -c "import sys,json;print(json.load(sys.stdin)['$1'])"; }

echo "== Test 1: C signs -> JS verifies =="
C_OUT=$("$PROBE" sign "$PRIV" "$KIND" "$TS" "$CONTENT") || fail "C probe sign"
C_ID=$(echo "$C_OUT" | sed -n 's/^id=//p')
C_PUB=$(echo "$C_OUT" | sed -n 's/^pubkey=//p')
C_SIG=$(echo "$C_OUT" | sed -n 's/^sig=//p')
[ -n "$C_ID" ] && [ -n "$C_PUB" ] && [ -n "$C_SIG" ] || fail "C probe output malformed: $C_OUT"

C_JSON=$(python3 - "$C_ID" "$C_PUB" "$TS" "$KIND" "$CONTENT" "$C_SIG" <<'EOF'
import json,sys
print(json.dumps({"id":sys.argv[1],"pubkey":sys.argv[2],"created_at":int(sys.argv[3]),
                  "kind":int(sys.argv[4]),"tags":[],"content":sys.argv[5],"sig":sys.argv[6]}))
EOF
)
echo "$C_JSON" | node "$HELIA_DIR/nostr-interop.js" verify || fail "JS (nostr-tools) rejected the c-libnostr event"
echo "PASS: nostr-tools verified a c-libnostr-signed event (id $C_ID)"

echo "== Test 2: JS signs -> C verifies, ids must match =="
JS_JSON=$(node "$HELIA_DIR/nostr-interop.js" sign "$PRIV" "$KIND" "$TS" "$CONTENT") || fail "JS sign"
JS_ID=$(echo "$JS_JSON" | json_get id)
JS_PUB=$(echo "$JS_JSON" | json_get pubkey)
JS_SIG=$(echo "$JS_JSON" | json_get sig)
[ "$JS_ID" = "$C_ID" ] || fail "event id mismatch: C=$C_ID JS=$JS_ID (NIP-01 serialization differs)"
[ "$JS_PUB" = "$C_PUB" ] || fail "pubkey mismatch: C=$C_PUB JS=$JS_PUB"
"$PROBE" verify "$JS_PUB" "$JS_ID" "$JS_SIG" "$KIND" "$TS" "$CONTENT" || fail "c-libnostr rejected the nostr-tools event"
echo "PASS: c-libnostr verified a nostr-tools-signed event; ids match"

echo "== Test 3: tampered content rejected by both =="
TAMPERED="tampered content"
if "$PROBE" verify "$JS_PUB" "$JS_ID" "$JS_SIG" "$KIND" "$TS" "$TAMPERED" 2>/dev/null; then
    fail "c-libnostr accepted a tampered event"
fi
TAMPER_JSON=$(echo "$JS_JSON" | python3 -c "import sys,json;e=json.load(sys.stdin);e['content']='$TAMPERED';print(json.dumps(e))")
if echo "$TAMPER_JSON" | node "$HELIA_DIR/nostr-interop.js" verify 2>/dev/null; then
    fail "nostr-tools accepted a tampered event"
fi
echo "PASS: both verifiers reject tampered content"

echo "ALL NOSTR INTEROP TESTS PASS"
