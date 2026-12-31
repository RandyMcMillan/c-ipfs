#!/bin/sh
# make test-all — run the full maintained test surface with one command.
#
# Curated list (the CI-exercised gates + the local gates from PROTOCOL_GAPS);
# the older test_N.sh / debug_* helpers in this directory are intentionally
# not included. Add a suite by appending a run_suite line.
#
# Capability detection (suites skip cleanly when a dependency is missing):
#   kubo    KUBO=<path> or /opt/homebrew/bin/ipfs (must not be c-ipfs itself)
#   node    node >= 22 on PATH
#   helia   helia/node_modules present (npm ci in ./helia)
#   lsquic  HAS_LSQUIC=true in the environment (QUIC-enabled build)
#   network NETWORK=1 opts into suites that touch the public internet
#           (webui CAR fetch, gh-pages site, public CAR ingest)
#
# Every suite logs to /tmp/c-ipfs-test-all/<name>.log; the run ends with a
# summary table and exits non-zero if anything FAILED.
set -u
cd "$(dirname "$0")/../.."
ROOT=$(pwd)
LOGS=/tmp/c-ipfs-test-all
mkdir -p "$LOGS"
PASS=0; FAIL=0; SKIP=0
SUMMARY=""

KUBO=${KUBO:-/opt/homebrew/bin/ipfs}
HAVE_KUBO=0
if [ -x "$KUBO" ] && [ "$(realpath "$KUBO" 2>/dev/null)" != "$(realpath ./main/ipfs 2>/dev/null)" ]; then
    HAVE_KUBO=1
fi
HAVE_NODE=0; command -v node > /dev/null && HAVE_NODE=1
HAVE_HELIA=0; [ -d helia/node_modules/@multiformats ] && HAVE_HELIA=1
HAVE_LSQUIC=0; [ "${HAS_LSQUIC:-}" = "true" ] && HAVE_LSQUIC=1
HAVE_NET=0; [ "${NETWORK:-}" = "1" ] && HAVE_NET=1

run_suite() {
    name=$1; needs=$2; shift 2
    case "$needs" in
        kubo)    [ $HAVE_KUBO = 1 ]    || { SUMMARY="$SUMMARY\nSKIP  $name (no kubo; set KUBO=)"; SKIP=$((SKIP+1)); return; } ;;
        node)    [ $HAVE_NODE = 1 ]    || { SUMMARY="$SUMMARY\nSKIP  $name (no node)"; SKIP=$((SKIP+1)); return; } ;;
        helia)   [ $HAVE_HELIA = 1 ]   || { SUMMARY="$SUMMARY\nSKIP  $name (no helia/node_modules)"; SKIP=$((SKIP+1)); return; } ;;
        lsquic)  [ $HAVE_LSQUIC = 1 ]  || { SUMMARY="$SUMMARY\nSKIP  $name (no HAS_LSQUIC build)"; SKIP=$((SKIP+1)); return; } ;;
        network) [ $HAVE_NET = 1 ]     || { SUMMARY="$SUMMARY\nSKIP  $name (network; NETWORK=1 opts in)"; SKIP=$((SKIP+1)); return; } ;;
        kubonode) { [ $HAVE_KUBO = 1 ] && [ $HAVE_NODE = 1 ]; } || { SUMMARY="$SUMMARY\nSKIP  $name (needs kubo+node)"; SKIP=$((SKIP+1)); return; } ;;
    esac
    printf '== %-28s ' "$name"
    start=$(date +%s)
    if "$@" > "$LOGS/$name.log" 2>&1; then
        dur=$(( $(date +%s) - start ))
        printf 'PASS (%ds)\n' "$dur"
        SUMMARY="$SUMMARY\nPASS  $name (${dur}s)"
        PASS=$((PASS+1))
    else
        dur=$(( $(date +%s) - start ))
        printf 'FAIL (%ds) — %s\n' "$dur" "$LOGS/$name.log"
        SUMMARY="$SUMMARY\nFAIL  $name (${dur}s) — $LOGS/$name.log"
        FAIL=$((FAIL+1))
    fi
}

echo "capabilities: kubo=$HAVE_KUBO node=$HAVE_NODE helia=$HAVE_HELIA lsquic=$HAVE_LSQUIC network=$HAVE_NET"
echo "logs: $LOGS/"

# Several suites start daemons whose CLIs delegate to whatever answers on the
# repo's configured API port — a FOREIGN daemon already on 5001 (e.g. a dev
# daemon) silently receives those calls (wrong repo/identity) and fails the
# suite (kubo-ipns-ps publish, seen 2026-12-03). Warn loudly.
if command -v lsof > /dev/null && [ -n "$(lsof -nP -iTCP:5001 -sTCP:LISTEN 2>/dev/null | tail -n +2)" ]; then
    echo "WARNING: something is already listening on :5001 — suites that start"
    echo "         their own daemons may delegate to it and fail. Stop it first."
    echo
fi
echo

# --- core (no external deps) ------------------------------------------------
run_suite battery        none  sh -c 'cd test && make all > /dev/null 2>&1 && ./test_ipfs'
run_suite sync           none  ./test/scripts/test_sync.sh
run_suite commit-dag     none  ./test/scripts/test_commit.sh
run_suite tui            none  ./test/scripts/test_tui.sh
run_suite nostr-relay    none  ./test/scripts/test_nostr_relay.sh
run_suite nostr-stream   none  ./test/scripts/test_nostr_stream.sh
run_suite blossom        none  ./test/scripts/test_blossom.sh
run_suite ipfsignore     none  ./test/scripts/test_ipfsignore.sh
run_suite ipfswatch      none  ./test/scripts/test_ipfswatch.sh
run_suite cid-parity     none  ./test/scripts/test_cid_parity.sh
run_suite webui-api      none  ./test/scripts/test_webui_api.sh

# --- kubo interop -----------------------------------------------------------
run_suite kubo-noise     kubo  ./test/scripts/test_kubo_noise_handshake.sh "$KUBO"
run_suite kubo-swarm     kubo  ./test/scripts/test_kubo_swarm_connect.sh "$KUBO"
run_suite kubo-relay     kubo  ./test/scripts/test_kubo_relay.sh ./main/ipfs "$KUBO"
run_suite kubo-ipns-ps   kubo  ./test/scripts/test_kubo_ipns_pubsub.sh ./main/ipfs "$KUBO"
run_suite pubsub-http    none  ./test/scripts/test_pubsub_http.sh ./main/ipfs
run_suite pubsub-http-kubo kubo ./test/scripts/test_pubsub_http.sh ./main/ipfs "$KUBO"
run_suite pubsub-mesh    kubo  ./test/scripts/test_pubsub_mesh.sh ./main/ipfs "$KUBO"
run_suite topic-assoc    none  ./test/scripts/test_topic_assoc.sh
run_suite scenario       none  ./test/scripts/test_scenario.sh
run_suite btc-cadence    none  ./test/scripts/test_btc_cadence.sh
run_suite btc-relay      none  ./test/scripts/test_btc_relay.sh
run_suite webui-api-kubo kubo  env REPO=/tmp/webui-api-gate-kubo ./test/scripts/test_webui_api.sh "$KUBO" 5099
run_suite nat-triangle   kubonode ./test/scripts/test_nat_triangle.sh "$KUBO"

# --- helia interop ----------------------------------------------------------
run_suite helia-interop  helia ./test/scripts/test_helia_interop.sh
run_suite nostr-interop  helia ./test/scripts/test_nostr_interop.sh

# --- cross-version + fractal-over-nostr (self-drift + transport gates) ------
run_suite cross-version  network env CROSS_VERSION_PREV=0.6.7 ./test/scripts/test_cross_version.sh
run_suite fractal-nostr  network env NOSTR_RELAY=${NOSTR_RELAY:-wss://offchain.pub} ./test/scripts/test_fractal_binary_nostr.sh

# --- QUIC (build-dependent) -------------------------------------------------
run_suite kubo-quic      lsquic ./test/scripts/test_kubo_quic_dial.sh "$KUBO"

# --- public network (opt-in: NETWORK=1) --------------------------------------
run_suite webui-full     network ./test/scripts/test_webui_full.sh
run_suite ghpages-site   network ./test/scripts/test_ghpages_site.sh
run_suite public-car     network ./test/scripts/test_public_car.sh ./main/ipfs

echo
echo "================ summary ================"
printf '%b\n' "$SUMMARY" | sed '/^$/d'
echo "-----------------------------------------"
echo "PASS=$PASS FAIL=$FAIL SKIP=$SKIP"
[ $FAIL -eq 0 ] || exit 1
echo "ALL SUITES PASS"
