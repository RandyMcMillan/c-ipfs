#!/bin/bash
# CAR v1 interop: c-ipfs <-> kubo dag import/export.
#
# Direction A: kubo add -> kubo dag export -> c-ipfs dag import -> c-ipfs cat
# Direction B: c-ipfs add -> c-ipfs dag export -> kubo dag import -> kubo cat
#
# Byte-exact reassembly is the contract; produced-CID equality is the
# separate produce-side parity item (test_cid_parity.sh).
#
# Usage: test/scripts/test_kubo_car.sh [c-ipfs-binary] [kubo-binary]
set -euo pipefail

CIPFS="${1:-./main/ipfs}"
KUBO="${2:-/Users/Shared/github/kubo/cmd/ipfs/ipfs}"

[ -x "$CIPFS" ] || { echo "SKIP: c-ipfs binary $CIPFS not found"; exit 0; }
[ -x "$KUBO" ] || { echo "SKIP: kubo binary $KUBO not found"; exit 0; }

ROOT_K=$(mktemp -d /tmp/cark.XXXXXX)
ROOT_C=$(mktemp -d /tmp/carc.XXXXXX)
WORK=$(mktemp -d /tmp/carw.XXXXXX)
trap 'rm -rf "$ROOT_K" "$ROOT_C" "$WORK"' EXIT

fail() { echo "FAIL: $1" >&2; exit 1; }

IPFS_PATH="$ROOT_K" "$KUBO" init >/dev/null 2>&1 || fail "kubo init"
IPFS_PATH="$ROOT_C" "$CIPFS" init >/dev/null 2>&1 || fail "c-ipfs init"

# 1 MiB crosses the 256 KiB chunk boundary several times
head -c 1048576 /dev/urandom > "$WORK/blob.bin"

# --- Direction A: kubo -> CAR -> c-ipfs -----------------------------------
KCid=$(IPFS_PATH="$ROOT_K" "$KUBO" add -q "$WORK/blob.bin") || fail "kubo add"
IPFS_PATH="$ROOT_K" "$KUBO" dag export "$KCid" > "$WORK/kubo.car" || fail "kubo dag export"
[ -s "$WORK/kubo.car" ] || fail "kubo.car is empty"

IPFS_PATH="$ROOT_C" "$CIPFS" dag import "$WORK/kubo.car" > "$WORK/import.log" 2>&1 || fail "c-ipfs dag import (see $WORK/import.log)"
grep -q "Imported" "$WORK/import.log" || fail "c-ipfs import printed no summary"
IPFS_PATH="$ROOT_C" "$CIPFS" cat "$KCid" 2>/dev/null | cmp -s - "$WORK/blob.bin" \
    && echo "PASS: kubo CAR -> c-ipfs import -> cat byte-exact ($KCid)" \
    || fail "c-ipfs cat after kubo CAR import"

# --- Direction B: c-ipfs -> CAR -> kubo ------------------------------------
# c-ipfs prints the root first; later lines are chunk nodes
CCid=$(IPFS_PATH="$ROOT_C" "$CIPFS" add "$WORK/blob.bin" 2>/dev/null | head -1 | awk '{print $2}')
[ -n "$CCid" ] || fail "c-ipfs add produced no CID"
IPFS_PATH="$ROOT_C" "$CIPFS" dag export "$CCid" > "$WORK/cipfs.car" 2>/dev/null || fail "c-ipfs dag export"
[ -s "$WORK/cipfs.car" ] || fail "cipfs.car is empty"

IPFS_PATH="$ROOT_K" "$KUBO" dag import "$WORK/cipfs.car" >/dev/null 2>&1 || fail "kubo dag import of c-ipfs CAR"
IPFS_PATH="$ROOT_K" "$KUBO" cat "$CCid" 2>/dev/null | cmp -s - "$WORK/blob.bin" \
    && echo "PASS: c-ipfs CAR -> kubo import -> cat byte-exact ($CCid)" \
    || fail "kubo cat after c-ipfs CAR import"

# --- stdin/stdout plumbing --------------------------------------------------
IPFS_PATH="$ROOT_C" "$CIPFS" dag export "$KCid" 2>/dev/null | IPFS_PATH="$ROOT_C" "$CIPFS" dag import - >/dev/null 2>&1 \
    && echo "PASS: c-ipfs dag export | dag import - (pipe)" \
    || fail "c-ipfs pipe export|import"

echo "ALL KUBO CAR INTEROP TESTS PASS"
