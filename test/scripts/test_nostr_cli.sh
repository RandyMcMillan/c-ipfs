#!/usr/bin/env bash
# Offline gate for the `ipfs nostr` CLI event surface (dogfood path for the
# release announce job): note --kind/--tag, repo --clone/--web/--description,
# multi-value relays tag, multi-relay publish, and stdout purity (the event
# JSON must be the ONLY stdout line even when relay dials fail — the v2
# logger is routed to stderr by the nostr verb).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
SECRET="0000000000000000000000000000000000000000000000000000000000000001"
IPFS_BIN="${REPO_ROOT}/main/ipfs"

export IPFS_PATH="$(mktemp -d)/repo"
trap 'rm -rf "$(dirname "$IPFS_PATH")"' EXIT

[ -x "$IPFS_BIN" ] || { echo "error: $IPFS_BIN not built"; exit 1; }

FAILURES=0
check() {  # check <name> <python-assert-expr over event dict e>
    local name="$1" expr="$2" json="$3"
    if python3 -c "
import json, sys
e = json.loads(sys.stdin.read())
assert $expr, 'assertion failed'
" <<< "$json"; then
        echo "ok: $name"
    else
        echo "FAIL: $name"
        FAILURES=$((FAILURES + 1))
    fi
}

# 1. kind-1 note with --tag
NOTE="$("$IPFS_BIN" nostr note --seckey "$SECRET" --content "gate note" \
    --tag t=c-ipfs --tag "r=https://example.invalid/repo" 2>/dev/null)"
check "note kind 1" "e['kind'] == 1" "$NOTE"
check "note tags" "['t','c-ipfs'] in e['tags'] and ['r','https://example.invalid/repo'] in e['tags']" "$NOTE"

# 2. note --kind 30618: spec NIP-34 repo state shape
STATE="$("$IPFS_BIN" nostr note --seckey "$SECRET" --kind 30618 --content "" \
    --tag d=c-ipfs --tag "refs/heads/master=abc123" --tag "refs/tags/v9.9.9=def456" \
    --tag "HEAD=ref: refs/heads/master" 2>/dev/null)"
check "state kind 30618" "e['kind'] == 30618" "$STATE"
check "state ref tags" "['refs/heads/master','abc123'] in e['tags'] and ['refs/tags/v9.9.9','def456'] in e['tags'] and ['HEAD','ref: refs/heads/master'] in e['tags']" "$STATE"

# 3. repo with --clone/--web/--description + two (unroutable) relays:
#    30617 carries the multi-value relays tag, and stdout stays ONE line
#    even though both dials fail (v2 logger -> stderr).
REPO_OUT="$("$IPFS_BIN" nostr repo --seckey "$SECRET" --id c-ipfs --name c-ipfs \
    --description "gate repo" --web "https://example.invalid/web" \
    --clone "https://example.invalid/repo.git" --topic ipfs \
    --relay wss://127.0.0.1:1 --relay wss://127.0.0.1:2 2>/dev/null)"
LINES=$(printf '%s\n' "$REPO_OUT" | wc -l | tr -d ' ')
if [ "$LINES" = "1" ]; then
    echo "ok: repo stdout purity (1 line with failing relays)"
else
    echo "FAIL: repo stdout purity ($LINES lines, want 1)"
    FAILURES=$((FAILURES + 1))
fi
check "repo kind 30617" "e['kind'] == 30617" "$REPO_OUT"
check "repo clone/web/description" "['clone','https://example.invalid/repo.git'] in e['tags'] and ['web','https://example.invalid/web'] in e['tags'] and ['description','gate repo'] in e['tags']" "$REPO_OUT"
check "repo relays multi-value tag" "['relays','wss://127.0.0.1:1','wss://127.0.0.1:2'] in e['tags']" "$REPO_OUT"

# 4. legacy repo --cid path still announces ipfs:// clone
REPO_CID="$("$IPFS_BIN" nostr repo --seckey "$SECRET" --id c-ipfs --name c-ipfs \
    --cid QmcU2zj1b5wdGrWGaCv6Ck3Qimg446WoVan3x99sgENVn1 2>/dev/null)"
check "repo --cid ipfs clone" "['clone','ipfs://QmcU2zj1b5wdGrWGaCv6Ck3Qimg446WoVan3x99sgENVn1'] in e['tags']" "$REPO_CID"

# 5. signatures verify through our own weak-verify
for name_json in "note:$NOTE" "state:$STATE" "repo:$REPO_OUT"; do
    name="${name_json%%:*}"; json="${name_json#*:}"
    if "$IPFS_BIN" nostr verify --event "$json" 2>/dev/null | grep -q "signature valid"; then
        echo "ok: $name signature valid"
    else
        echo "FAIL: $name signature"
        FAILURES=$((FAILURES + 1))
    fi
done

# 6. malformed --tag is rejected
if "$IPFS_BIN" nostr note --seckey "$SECRET" --content x --tag noequalsign >/dev/null 2>&1; then
    echo "FAIL: malformed --tag accepted"
    FAILURES=$((FAILURES + 1))
else
    echo "ok: malformed --tag rejected"
fi

if [ "$FAILURES" -gt 0 ]; then
    echo "test_nostr_cli: $FAILURES failure(s)"
    exit 1
fi
echo "test_nostr_cli: all checks passed"
