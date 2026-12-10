#!/bin/bash
# Ignore rules for add (#35): .ipfsignore convention + --ignore-rules-path
# parity against kubo, plus c-ipfs-only git-alignment cases.
#
#  1. root .ipfsignore        -> CID identical to kubo --ignore-rules-path
#  2. --ignore-rules-path=    -> CID identical to kubo (*/**,!,** patterns)
#  3. .ipfsignore is never added (kubo special-cases it) — plain-add parity
#  4. global ~/.config/c-ipfs/ignore applies (c-ipfs extension)
#  5. trailing-/ dir-only rules (c-ipfs git alignment; kubo's matcher
#     treats trailing-/ as INERT — probe-verified 2026-12-04 — so parity
#     cases must not use it)
#  6. [...] character classes (c-ipfs git alignment)
#  7. escaped leading markers \# and \! (c-ipfs git alignment)
#  8. whitelist style: * + !**/ + !*.c (c-ipfs git alignment)
#  9. nested per-directory .ipfsignore: deeper files override shallower
#     (git semantics), rules files never added at any depth
#
# Usage: test/scripts/test_ipfsignore.sh [c-ipfs-binary] [kubo-binary]
set -euo pipefail

CIPFS="${1:-./main/ipfs}"
KUBO="${2:-/Users/Shared/github/kubo/cmd/ipfs/ipfs}"

[ -x "$CIPFS" ] || { echo "SKIP: c-ipfs binary $CIPFS not found"; exit 0; }
[ -x "$KUBO" ] || { echo "SKIP: kubo binary $KUBO not found"; exit 0; }
# Absolutize: Case 10 cds into relative watch roots before invoking $CIPFS.
CIPFS="$(cd "$(dirname "$CIPFS")" && pwd)/$(basename "$CIPFS")"
KUBO="$(cd "$(dirname "$KUBO")" && pwd)/$(basename "$KUBO")"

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
printf '*.tmp\nskipme/**\n' > "$WORK/tree/.ipfsignore"
printf '*.tmp\nskipme/**\n' > "$WORK/rules.txt"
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

echo "== Case 5: trailing-/ dir-only (c-ipfs git alignment; kubo treats as inert) =="
mkdir -p "$WORK/t5/logs"
echo a > "$WORK/t5/logs/a.txt"; echo b > "$WORK/t5/logs.txt"; echo c > "$WORK/t5/keep.txt"
printf 'logs/\n' > "$WORK/t5/.ipfsignore"
C5=$(IPFS_PATH="$RC" "$CIPFS" add -r "$WORK/t5" 2>/dev/null | awk -v d=t5 '$1=="added" && $3==d {print $2; exit}')
[ -n "$C5" ] || fail "case 5: no root CID"
LIST=$(IPFS_PATH="$RC" "$CIPFS" object get "$C5" 2>/dev/null || true)
echo "$LIST" | grep -q '"logs"' && fail "case 5: logs/ dir not excluded by dir-only rule"
echo "$LIST" | grep -q 'logs\.txt' || fail "case 5: logs.txt file must survive a dir-only rule"
echo "$LIST" | grep -q 'keep\.txt' || fail "case 5: keep.txt missing"
echo "PASS: trailing-/ excludes the dir, not the same-named file"

echo "== Case 6: [...] character classes (c-ipfs git alignment) =="
mkdir -p "$WORK/t6"
echo a > "$WORK/t6/a.log"; echo b > "$WORK/t6/b.lag"; echo c > "$WORK/t6/c.lug"; echo d > "$WORK/t6/keep.txt"
printf '*.l[oa]g\n' > "$WORK/t6/.ipfsignore"
C6=$(IPFS_PATH="$RC" "$CIPFS" add -r "$WORK/t6" 2>/dev/null | awk -v d=t6 '$1=="added" && $3==d {print $2; exit}')
[ -n "$C6" ] || fail "case 6: no root CID"
LIST=$(IPFS_PATH="$RC" "$CIPFS" object get "$C6" 2>/dev/null || true)
echo "$LIST" | grep -q 'a\.log' && fail "case 6: a.log not excluded by [oa] class"
echo "$LIST" | grep -q 'b\.lag' && fail "case 6: b.lag not excluded by [oa] class"
echo "$LIST" | grep -q 'c\.lug' || fail "case 6: c.lug must survive ([oa] does not match u)"
echo "$LIST" | grep -q 'keep\.txt' || fail "case 6: keep.txt missing"
echo "PASS: character classes match git semantics"

echo "== Case 7: escaped leading markers (c-ipfs git alignment) =="
mkdir -p "$WORK/t7"
echo a > "$WORK/t7/#tag"; echo b > "$WORK/t7/!imp"; echo c > "$WORK/t7/keep.txt"
printf '\\#tag\n\\!imp\n# a real comment\n' > "$WORK/t7/.ipfsignore"
C7=$(IPFS_PATH="$RC" "$CIPFS" add -r "$WORK/t7" 2>/dev/null | awk -v d=t7 '$1=="added" && $3==d {print $2; exit}')
[ -n "$C7" ] || fail "case 7: no root CID"
LIST=$(IPFS_PATH="$RC" "$CIPFS" object get "$C7" 2>/dev/null || true)
echo "$LIST" | grep -q '#tag' && fail "case 7: \\#tag escape did not exclude the literal file"
echo "$LIST" | grep -q '!imp' && fail "case 7: \\!imp escape did not exclude the literal file"
echo "$LIST" | grep -q 'keep\.txt' || fail "case 7: keep.txt missing (a comment line must match nothing)"
echo "PASS: \\# and \\! escapes produce literal patterns"

echo "== Case 8: whitelist style (* + !**/ + !*.c) (c-ipfs git alignment) =="
mkdir -p "$WORK/t8/sub"
echo a > "$WORK/t8/keep.c"; echo b > "$WORK/t8/note.txt"
echo c > "$WORK/t8/sub/deep.c"; echo d > "$WORK/t8/sub/skip.md"
printf '*\n!**/\n!*.c\n' > "$WORK/t8/.ipfsignore"
C8=$(IPFS_PATH="$RC" "$CIPFS" add -r "$WORK/t8" 2>/dev/null | awk -v d=t8 '$1=="added" && $3==d {print $2; exit}')
[ -n "$C8" ] || fail "case 8: no root CID"
LIST=$(IPFS_PATH="$RC" "$CIPFS" object get "$C8" 2>/dev/null || true)
echo "$LIST" | grep -q 'keep\.c' || fail "case 8: keep.c must be re-included"
echo "$LIST" | grep -q 'note\.txt' && fail "case 8: note.txt must stay excluded"
# object get has no CID/path traversal — resolve the subdir link by name
SUBCID=$(echo "$LIST" | grep -o '"Name":"sub","Hash":"[^"]*' | grep -o 'Qm[^"]*')
[ -n "$SUBCID" ] || fail "case 8: sub/ dir must be re-included by !**/"
LIST2=$(IPFS_PATH="$RC" "$CIPFS" object get "$SUBCID" 2>/dev/null || true)
echo "$LIST2" | grep -q 'deep\.c' || fail "case 8: sub/deep.c must survive the whitelist"
echo "$LIST2" | grep -q 'skip\.md' && fail "case 8: sub/skip.md must stay excluded"
echo "PASS: whitelist style re-includes dirs and selected files"

echo "== Case 9: nested .ipfsignore — deeper files override shallower (git semantics) =="
mkdir -p "$WORK/t9/sub"
echo a > "$WORK/t9/keep.log"; echo b > "$WORK/t9/plain.txt"
echo c > "$WORK/t9/sub/keep.log"; echo d > "$WORK/t9/sub/other.log"; echo e > "$WORK/t9/sub/plain.txt"
printf '*.log\n' > "$WORK/t9/.ipfsignore"
printf '!keep.log\n' > "$WORK/t9/sub/.ipfsignore"
C9=$(IPFS_PATH="$RC" "$CIPFS" add -r "$WORK/t9" 2>/dev/null | awk -v d=t9 '$1=="added" && $3==d {print $2; exit}')
[ -n "$C9" ] || fail "case 9: no root CID"
LIST=$(IPFS_PATH="$RC" "$CIPFS" object get "$C9" 2>/dev/null || true)
echo "$LIST" | grep -q '"keep\.log"' && fail "case 9: root keep.log must stay excluded by the root rule"
echo "$LIST" | grep -q 'plain\.txt' || fail "case 9: root plain.txt missing"
SUBCID=$(echo "$LIST" | grep -o '"Name":"sub","Hash":"[^"]*' | grep -o 'Qm[^"]*')
[ -n "$SUBCID" ] || fail "case 9: sub/ missing"
LIST2=$(IPFS_PATH="$RC" "$CIPFS" object get "$SUBCID" 2>/dev/null || true)
echo "$LIST2" | grep -q 'keep\.log' || fail "case 9: sub/keep.log must be re-included by the deeper file"
echo "$LIST2" | grep -q 'other\.log' && fail "case 9: sub/other.log must stay excluded by the root rule"
echo "$LIST2" | grep -q 'plain\.txt' || fail "case 9: sub/plain.txt missing"
echo "$LIST2" | grep -q 'ipfsignore' && fail "case 9: nested .ipfsignore must never be added"
echo "PASS: nested rules override with depth; rules files never added"

echo "== Case 10: relative, trailing-slash, dot-dot, and symlink roots match canonical CID =="
# Case 3 reused $CC; recompute tree's content-addressed root from Case 1.
TREE_CID=$(c_root "$WORK/tree")
ln -s "$WORK/tree" "$WORK/tree-link"
# c-ipfs prints leaf lines after the root line; match the root line by its
# printed name ("" for a trailing-slash root, "." / "tree" / ".." / link;
# split_filename strips a leading "./").
qadd_root() { IPFS_PATH="$RC" "$CIPFS" add -r "$1" 2>/dev/null | awk -v n="$2" '$1=="added" {p=$3; sub(/^\.\//,"",p); if (p==n) {print $2; exit}}'; }
C_DOT=$(cd "$WORK/tree" && qadd_root . .)
C_REL=$(cd "$WORK" && qadd_root ./tree tree)
C_SLASH=$(cd "$WORK" && qadd_root ./tree/ "")
C_DOTSLASH=$(cd "$WORK" && qadd_root ./tree/. .)
C_DOTDOT=$(cd "$WORK" && qadd_root tree/keep/.. ..)
C_LINK=$(qadd_root "$WORK/tree-link" tree-link)
for pair in "dot:$C_DOT" "rel:$C_REL" "slash:$C_SLASH" "dotslash:$C_DOTSLASH" "dotdot:$C_DOTDOT" "symlink:$C_LINK"; do
    got=${pair#*:}
    [ -n "$got" ] && [ "$got" = "$TREE_CID" ] || fail "case 10 (${pair%%:*}): got $got want $TREE_CID"
done
echo "PASS: all relative/canonical/symlink forms produce $TREE_CID"

echo "== Case 11: --no-ignore toggle disables rules but still skips .ipfsignore =="
C_NOIGN=$(IPFS_PATH="$RC" "$CIPFS" add -r --no-ignore "$WORK/tree" 2>/dev/null | awk -v d=tree '$1=="added" && $3==d {print $2; exit}')
[ -n "$C_NOIGN" ] || fail "case 11: no root CID"
[ "$C_NOIGN" != "$TREE_CID" ] || fail "case 11: --no-ignore CID must differ (ignored files included)"
LIST=$(IPFS_PATH="$RC" "$CIPFS" object get "$C_NOIGN" 2>/dev/null || true)
echo "$LIST" | grep -q 'root\.tmp' || fail "case 11: root.tmp must be included under --no-ignore"
echo "$LIST" | grep -q '"skipme"' || fail "case 11: skipme/ must be included under --no-ignore"
echo "$LIST" | grep -q 'ipfsignore' && fail "case 11: .ipfsignore itself must still be excluded"
echo "PASS: --no-ignore includes ignored files and still excludes .ipfsignore"

echo "ALL IGNORE-RULES TESTS PASS"
