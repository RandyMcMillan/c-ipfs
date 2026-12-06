#!/bin/sh
# Differential harness (#49 phase 6): the gnostr-pool binding list linked
# against OUR libipfs.a and — as control — their vendored kubo Go FFI,
# running the same behavior sequence. Catches missing symbols, shape
# mismatches (a their-shaped call against a wrong-shaped ours crashes or
# misbehaves), and behavior drift.
#
#   ./test/scripts/test_pool_differential.sh [path-to-gnostr-pool]
#
# Needs: our libipfs.a (built if missing), Go >= 1.21 for the control
# archive (skipped with a note when absent — ours-only mode still runs the
# full sequence).
set -e
cd "$(dirname "$0")/../.."
POOL=${1:-../gnostr-pool}
WORK=/tmp/pool-differential
LIBRS="$POOL/src/lib.rs"

[ -f "$LIBRS" ] || { echo "SKIP: no pool checkout at $POOL (pass its path)"; exit 0; }

rm -rf "$WORK"
mkdir -p "$WORK"
# leftover repos from interrupted runs (harness mkdtemp dirs)
rm -rf /tmp/pooldiff-a-* /tmp/pooldiff-b-* /tmp/pooldiff-static-*

# run_harness <binary> <log> <steps> <timeout-s> — a hung harness must fail
# the gate fast, not stall it (run 9 hung 74min on an HTTP keep-alive read)
run_harness() {
    POOL_DIFF_STEPS="$3" "$1" > "$2" 2>&1 &
    pid=$!
    ( sleep "$4"; kill -9 "$pid" 2>/dev/null ) &
    wd=$!
    wait "$pid" 2>/dev/null
    rc=$?
    kill "$wd" 2>/dev/null
    wait "$wd" 2>/dev/null
    if [ "$rc" -eq 137 ]; then
        echo "harness TIMEOUT after $4s: $1"
        return 1
    fi
    return 0
}

echo "== building libipfs.a (ours) =="
[ -f libipfs.a ] || make libipfs.a > "$WORK/build.log" 2>&1

# Link line mirrors docs/EMBEDDING.md: since the HAS_LSQUIC merge fix the
# archive carries BoringSSL C++ (needs -lc++/-lstdc++); -lssl/-lcrypto cover
# OpenSSL-flavor local archives and are inert against boringssl-flavored
# release archives.
SYS_LIBS="-lpthread -lresolv -lm -lcurl -lz"
if [ "$(uname -s)" = "Darwin" ]; then
    SYS_LIBS="$SYS_LIBS -L/opt/homebrew/opt/openssl@3/lib -lssl -lcrypto -lc++ -framework SystemConfiguration -framework CoreFoundation -framework Security"
else
    SYS_LIBS="$SYS_LIBS -lssl -lcrypto -lstdc++"
fi
# normal linking only: the fat archive intentionally carries same-named
# objects from different layers (c-ipfs util/thread_pool.o vs c-libp2p's),
# so whole-archive would duplicate-symbol. The generator emits calls only
# for symbols present in the archive, so no weak/whole tricks are needed.

echo "== generate + link + run: ours (libipfs.a) =="
python3 test/scripts/gen_pool_differential.py "$LIBRS" libipfs.a "$WORK/harness-ours.c"
gcc -O0 -Iinclude -o "$WORK/harness-ours" "$WORK/harness-ours.c" \
    libipfs.a $SYS_LIBS 2> "$WORK/link-ours.err" || {
        echo "LINK FAIL (ours):"; head -20 "$WORK/link-ours.err"; exit 1; }
run_harness "$WORK/harness-ours" "$WORK/ours.txt" "$WORK/ours.steps" 180 || true
cat "$WORK/ours.steps"

if command -v go > /dev/null 2>&1 && [ -d "$POOL/ipfs/ffi" ]; then
    echo "== building control (their vendored kubo Go FFI) =="
    # cache the control archive across runs (the Go build is the slow part)
    if [ -f /tmp/libkubo_ffi-cache.a ]; then
        cp /tmp/libkubo_ffi-cache.a "$WORK/libkubo_ffi.a"
    fi
    if [ -f "$WORK/libkubo_ffi.a" ] || ( cd "$POOL/ipfs/ffi" && GOTOOLCHAIN=local go build -buildmode=c-archive -o "$WORK/libkubo_ffi.a" . ) > "$WORK/go-build.log" 2>&1; then
        cp "$WORK/libkubo_ffi.a" /tmp/libkubo_ffi-cache.a 2>/dev/null || true
    fi
    if [ ! -f "$WORK/libkubo_ffi.a" ]; then
        echo "control build failed (see $WORK/go-build.log) — ours-only mode"
    else
        echo "== generate + link + run: control (kubo FFI) =="
        python3 test/scripts/gen_pool_differential.py "$LIBRS" "$WORK/libkubo_ffi.a" "$WORK/harness-kubo.c"
        gcc -O0 -o "$WORK/harness-kubo" "$WORK/harness-kubo.c" \
            "$WORK/libkubo_ffi.a" $SYS_LIBS 2> "$WORK/link-kubo.err" || {
                echo "LINK FAIL (control):"; head -20 "$WORK/link-kubo.err"; exit 1; }
        run_harness "$WORK/harness-kubo" "$WORK/kubo.txt" "$WORK/kubo.steps" 180 || true

        echo "== DIFF (kubo control vs ours) =="
        if diff -u "$WORK/kubo.steps" "$WORK/ours.steps" > "$WORK/diff.txt" 2>&1; then
            echo "IDENTICAL behavior"
        else
            cat "$WORK/diff.txt"
        fi
    fi
else
    echo "== control skipped (no go or no $POOL/ipfs/ffi) — ours-only mode =="
fi

# gate: our run must complete the sequence with no core absences/failures
grep -q "HARNESS DONE" "$WORK/ours.steps" || { echo "GATE FAIL: our run did not complete"; exit 1; }
grep -q "ABSENT CORE" "$WORK/ours.steps" && { echo "GATE FAIL: core symbols missing in ours"; exit 1; }
grep -qE "FAIL|CONNECT-FAIL" "$WORK/ours.steps" && { echo "GATE FAIL: failures in our run"; exit 1; }
echo "POOL DIFFERENTIAL GATE PASS"
