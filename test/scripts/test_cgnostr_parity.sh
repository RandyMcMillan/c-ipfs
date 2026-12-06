#!/usr/bin/env bash
# c-gnostr <-> upstream nostril parity gate (PLAN_CGNOSTR phase 2).
#
# Identical inputs (fixed --sec/--created-at/kind/tags/content) must yield
# IDENTICAL event ids from both binaries; signatures verify through
# c-ipfs's own verifier; DM structure matches and our NIP-04 ciphertext
# decrypts under nak (cross-implementation, random-IV so bytes differ);
# PoW ids meet the difficulty with nostril's ["nonce","N",""] tag shape.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
CG="${CGNOSTR:-${REPO_ROOT}/cmd/c-gnostr/c-gnostr}"
IPFS_BIN="${REPO_ROOT}/main/ipfs"
SEC1=0000000000000000000000000000000000000000000000000000000000000001
SEC2=0000000000000000000000000000000000000000000000000000000000000002

FAILURES=0
ok()   { echo "ok: $1"; }
bad()  { echo "FAIL: $1"; FAILURES=$((FAILURES+1)); }

[ -x "$CG" ] || { echo "error: $CG not built (make -C cmd/c-gnostr)"; exit 1; }
UPSTREAM="$(bash "${SCRIPT_DIR}/nostril_upstream.sh")"
NAK="${NAK:-$(command -v nak || true)}"
WORK_GW="$(mktemp -d)"
trap 'rm -rf "$WORK_GW"' EXIT

jid() { python3 -c "import json,sys; print(json.load(sys.stdin)['$2'])" <<<"$1"; }

# 1. id parity across kinds/tags/content
for spec in \
  "--kind 1 --tag t parity --tag r https://example.com --content hello-parity" \
  "--kind 30023 --content long-form --tagn 3 a b c -t hash -e evt123" \
  "--kind 0 --content '{\"name\":\"x\"}'" \
  "--kind 1617 --tag a 30617:abc:repo --tag subject s --content diff"; do
  A=$("$UPSTREAM" --sec "$SEC1" --created-at 1700000000 $spec 2>/dev/null | python3 -c "import json,sys;print(json.load(sys.stdin)['id'])")
  B=$("$CG"        --sec "$SEC1" --created-at 1700000000 $spec 2>/dev/null | python3 -c "import json,sys;print(json.load(sys.stdin)['id'])")
  [ "$A" = "$B" ] && ok "id parity: $spec" || bad "id mismatch ($spec): $A vs $B"
done

# 2. raw --tags JSON parity
A=$("$UPSTREAM" --sec "$SEC1" --created-at 1700000004 --tags '[["t","raw"],["e","abc","wss://r"]]' --content raw 2>/dev/null | python3 -c "import json,sys;print(json.load(sys.stdin)['id'])")
B=$("$CG"        --sec "$SEC1" --created-at 1700000004 --tags '[["t","raw"],["e","abc","wss://r"]]' --content raw 2>/dev/null | python3 -c "import json,sys;print(json.load(sys.stdin)['id'])")
[ "$A" = "$B" ] && ok "raw --tags parity" || bad "raw --tags mismatch"

# 3. our signature verifies through c-ipfs
EV=$("$CG" --sec "$SEC1" --created-at 1700000005 --content sigcheck 2>/dev/null)
"$IPFS_BIN" nostr verify --event "$EV" 2>/dev/null | grep -q "signature valid" \
  && ok "signature verifies (ipfs nostr verify)" || bad "signature invalid"

# 4. envelope shape
"$CG" --sec "$SEC1" --created-at 1700000006 --content env --envelope 2>/dev/null \
  | python3 -c "import json,sys; e=json.load(sys.stdin); assert e[0]=='EVENT' and e[1]['kind']==1" \
  && ok "envelope shape" || bad "envelope shape"

# 5. PoW: difficulty met + nostril nonce-tag shape
"$CG" --sec "$SEC1" --content pow --pow 12 2>/dev/null | python3 -c "
import json,sys
e=json.load(sys.stdin)
i=int(e['id'],16); bits=0
for k in range(256):
    if i >> (255-k) & 1: break
    bits+=1
assert bits>=12, bits
assert any(t[0]=='nonce' and len(t)==3 for t in e['tags'])
" && ok "pow difficulty + nonce tag" || bad "pow"

# 6. DM: structure parity + cross-decrypt (random IV -> bytes differ)
if [ -n "$NAK" ]; then
  PUB2=$("$NAK" key public "$SEC2" </dev/null)
  PUB1=$("$NAK" key public "$SEC1" </dev/null)
  DM=$("$CG" --sec "$SEC1" --dm "$PUB2" --content "dm parity" --created-at 1700000007 2>/dev/null)
  UDM=$("$UPSTREAM" --sec "$SEC1" --dm "$PUB2" --content "dm parity" --created-at 1700000007 2>/dev/null)
  python3 - "$DM" "$UDM" <<'PY' && ok "dm structure parity (kind+tags)" || bad "dm structure"
import json,sys
a,b=json.loads(sys.argv[1]),json.loads(sys.argv[2])
assert a['kind']==4==b['kind'] and a['tags']==b['tags'], (a['kind'],a['tags'],b['tags'])
PY
  CT=$(jid "$DM" content)
  [ "$("$NAK" decrypt --sec "$SEC2" --sender-pubkey "$PUB1" --nip04 "$CT" </dev/null 2>/dev/null)" = "dm parity" ] \
    && ok "nip04 cross-decrypt (nak)" || bad "nip04 cross-decrypt"
else
  echo "skip: nak not found — dm decrypt leg skipped"
fi

# 7. giftwrap: NIP-59 layered cross-decrypt parity — nak peels BOTH
# implementations to identical plaintext layers (ciphertexts differ:
# random nip44 nonces + ephemeral keys).
if [ -n "$NAK" ]; then
  PUB2=$("$NAK" key public "$SEC2" </dev/null)
  PUB1=$("$NAK" key public "$SEC1" </dev/null)
  W="$WORK_GW"; mkdir -p "$W"
  "$CG" --sec "$SEC1" --giftwrap-to "$PUB2" --kind 1 --content "gift parity" --created-at 1700000009 2>/dev/null > "$W/ours.json"
  "$UPSTREAM" --sec "$SEC1" --giftwrap-to "$PUB2" --kind 1 --content "gift parity" --created-at 1700000009 2>/dev/null > "$W/upstream.json"
  peel() {
    python3 - "$1" "$NAK" "$SEC2" "$PUB1" <<'PY'
import json,subprocess,sys
gw=json.load(open(sys.argv[1])); nak,sec2,pub1=sys.argv[2],sys.argv[3],sys.argv[4]
d=lambda s,p: subprocess.run([nak,"decrypt","--sec",sec2,"--sender-pubkey",p,s],capture_output=True,text=True).stdout.strip()
seal=json.loads(d(gw["content"],gw["pubkey"]))
rumor=json.loads(d(seal["content"],seal["pubkey"]))
assert gw["kind"]==1059
print(seal["kind"], seal["pubkey"]==pub1, rumor["kind"], repr(rumor["content"]), "sig" in rumor, rumor["created_at"], rumor["pubkey"][:8], sorted(t[0] for t in rumor.get("tags",[])))
PY
  }
  O=$(peel "$W/ours.json" 2>/dev/null); B=$(peel "$W/upstream.json" 2>/dev/null)
  [ -n "$O" ] && [ "$O" = "$B" ] && ok "giftwrap layered cross-decrypt parity" || bad "giftwrap layers: ours=[$O] upstream=[$B]"
  rm -rf "$W"
else
  echo "skip: nak not found — giftwrap leg skipped"
fi

if [ "$FAILURES" -gt 0 ]; then
  echo "test_cgnostr_parity: $FAILURES failure(s)"
  exit 1
fi
echo "test_cgnostr_parity: all checks passed"
