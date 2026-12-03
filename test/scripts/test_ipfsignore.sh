#!/bin/bash
# Ignore rules for add (#35): .ipfsignore convention + --ignore-rules-path
# parity against kubo, plus the global rules file.
#
#  1. root .ipfsignore        -> CID identical to kubo --ignore-rules-path
#  2. --ignore-rules-path=    -> CID identical to kubo (*/**,!,** patterns)
#  3. .ipfsignore is never added (kubo special-cases it) — plain-add parity
#  4. global ~/.config/c-ipfs/ignore applies (c-ipfs extension)
#
# Usage: test/scripts/test_ipfsignore.sh [c-ipfs-binary] [kubo-binary]
set -euo pipefail

CIPFS="${1:-./main/ipfs}"
KUBO="${2:-/Users/Shared/github/kubo/cmd/ipfs/ipfs}"

[ -x "$CIPFS" ] || { echo "SKIP: c-ipfs binary $CIPFS not found"; exit 0; }
[ -x "$KUBO" ] || { echo "SKIP: kubo binary $KUBO not found"; exit 0; }

WORK=$(mktemp -d /tmp/ignw.XXXXXX)
RC=$(mktemp -d /tmp/ignc.XXXXXX)
RK=$(mktemp -d /tmp/ignk.XXXXXX)
trap 'rm -rf "$WORK" "$RC" "$RK"' EXIT
fail() { echo "FAIL: $1" >&2; exit 1; }

IPFS_PATH="$RC" "$CIPFS" init >/dev/null 2>&1 || fail "c-ipfs init"
IPFS_PATH="$RK" "$KUBO" init >/dev/null 2>&1 || fail "kubo init"

c_root() { # add-args... ; prints the root CID of the added dir named 'tree'
    IPFS_PATH="$RC" "$CIPFS" add -r "$@" 2>/dev/null | awk -v d=tree '$1=="added" && $3==d {print $2; exit}'
}
k_root() {
    IPFS_PATH="$RK" "$KUBO" add -r -q "$@" 2>/dev/null | tail -1
}

echo "== Case 1: root .ipfsignore vs kubo --ignore-rules-path =="
mkdir -p "$WORK/tree/keep" "$WORK/tree/skipme" "$WORK/tree/logs"
echo a > "$WORK/tree/keep/a.txt"; echo b > "$WORK/tree/skipme/b.tmp"
echo c > "$WORK/tree/logs/c.log"; echo d > "$WORK/tree/root.tmp"
printf '*.tmp\nskipme/\n' > "$WORK/tree/.ipfsignore"
printf '*.tmp\nskipme/\n' > "$WORK/rules.txt"
CC=$(c_root "$WORK/tree"); KC=$(k_root --ignore-rules-path="$WORK/rules.txt" "$WORK/tree")
[ -n "$CC" ] && [ "$CC" = "$KC" ] || fail "case 1: c-ipfs=$CC kubo=$KC"
echo "PASS: .ipfsignore parity -> $CC"

echo "== Case 2: --ignore-rules-path with *, **, ! patterns =="
mkdir -p "$WORK/t2/src" "$WORK/t2/docs" "$WORK/t2/build"
echo a > "$WORK/t2/src/main.c"; echo b > "$WORK/t2/src/main.o"
echo c > "$WORK/t2/docs/x.md"; echo d > "$WORK/t2/build/out.bin"; echo e > "$WORK/t2/README.md"
printf '*.o\nbuild/**\n!README.md\n' > "$WORK/rules2.txt"
CC=$(IPFS_PATH="$RC" "$CIPFS" add -r --ignore-rules-path="$WORK/rules2.txt" "$WORK/t2" 2>/dev/null | awk -v d=t2 '$1=="added" && $3==d {print $2; exit}')
KC=$(IPFS_PATH="$RK" "$KUBO" add -r -q --ignore-rules-path="$WORK/rules2.txt" "$WORK/t2" 2>/dev/null | tail -1)
[ -n "$CC" ] && [ "$CC" = "$KC" ] || fail "case 2: c-ipfs=$CC kubo=$KC"
echo "PASS: --ignore-rules-path parity -> $CC"

echo "== Case 3: .ipfsignore excluded from plain adds (both impls) =="
mkdir -p "$WORK/t3/sub"
echo a > "$WORK/t3/sub/f.txt"; echo i > "$WORK/t3/.ipfsignore"
CC=$(c_root "$WORK/t3" 2>/dev/null); CC=$(IPFS_PATH="$RC" "$CIPFS" add -r "$WORK/t3" 2>/dev/null | awk -v d=t3 '$1=="added" && $3==d {print $2; exit}')
KC=$(IPFS_PATH="$RK" "$KUBO" add -r -q "$WORK/t3" 2>/dev/null | tail -1)
[ -n "$CC" ] && [ "$CC" = "$KC" ] || fail "case 3: c-ipfs=$CC kubo=$KC"
echo "PASS: .ipfsignore never added -> $CC"

echo "== Case 4: global ~/.config/c-ipfs/ignore =="
FAKEHOME=$(mktemp -d /tmp/ignh.XXXXXX)
mkdir -p "$FAKEHOME/.config/c-ipfs"
printf '*.secret\n' > "$FAKEHOME/.config/c-ipfs/ignore"
mkdir -p "$WORK/t4"
echo a > "$WORK/t4/keep.txt"; echo s > "$WORK/t4/creds.secret"
CC_G=$(HOME="$FAKEHOME" IPFS_PATH="$RC" "$CIPFS" add -r "$WORK/t4" 2>/dev/null | awk -v d=t4 '$1=="added" && $3==d {print $2; exit}')
[ -n "$CC_G" ] || fail "case 4: no root CID"
LIST=$(IPFS_PATH="$RC" "$CIPFS" object get "$CC_G" 2>/dev/null || true)
echo "$LIST" | grep -q "keep.txt" || fail "case 4: keep.txt missing ($(echo "$LIST" | head -c 120))"
echo "$LIST" | grep -q "creds.secret" && fail "case 4: .secret not excluded"
echo "PASS: global ignore rules applied"
rm -rf "$FAKEHOME"

echo "ALL IGNORE-RULES TESTS PASS"
