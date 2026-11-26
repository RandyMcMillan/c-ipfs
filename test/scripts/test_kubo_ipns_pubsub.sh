#!/usr/bin/env bash
set -euo pipefail

KUBO_VERSION="${KUBO_VERSION:-v0.43.0}"
INTEROP_MODE="${INTEROP_MODE:-auto}"
VERBOSE="${VERBOSE:-false}"
# When true, tests whose c-ipfs CLI support is missing fail instead of skip.
REQUIRE_IPNS_PUBSUB="${REQUIRE_IPNS_PUBSUB:-false}"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/../.." && pwd)"

C_IPFS_BIN="${ROOT_DIR}/main/ipfs"
TMP_DIR="$(mktemp -d /tmp/c_ipfs_kubo_interop.XXXXXX)"
C_REPO="${TMP_DIR}/c_ipfs_repo"
K_REPO="${TMP_DIR}/kubo_repo"
KUBO_BIN="${KUBO_BIN:-}"

# Silence Kubo's one-time telemetry notice in CI and local harness runs.
export IPFS_TELEMETRY="${IPFS_TELEMETRY:-off}"
export DO_NOT_TRACK="${DO_NOT_TRACK:-1}"

if [ "${INTEROP_MODE}" = "auto" ]; then
    if [ "${ACT_CI:-}" = "true" ] || [ "${ACT:-}" = "true" ] || [ "${CI:-}" = "true" ]; then
        INTEROP_MODE="ci"
    else
        INTEROP_MODE="host"
    fi
fi

if [ "${INTEROP_MODE}" = "ci" ]; then
    API_WAIT_STEPS=360
else
    API_WAIT_STEPS=120
fi

if [ "${VERBOSE}" = "true" ]; then
    set -x
fi

pick_port() {
    python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1]); s.close()'
}

c_ipfs_pid=""
kubo_pid=""
sub_pid=""
TESTS_PASSED=0
TESTS_SKIPPED=0

banner() {
    echo "============================================================"
    local line
    for line in "$@"; do
        echo "  ${line}"
    done
    echo "============================================================"
}

dump_logs() {
    local f
    for f in "${TMP_DIR}/c_ipfs.log" "${TMP_DIR}/kubo.log" "${TMP_DIR}/pubsub_received.txt"; do
        if [ -f "${f}" ]; then
            echo "===== ${f} (last 200 lines) ====="
            tail -n 200 "${f}" || true
        fi
    done
}

fail() {
    banner "FAIL: $1" "${@:2}"
    dump_logs
    exit 1
}

# c-ipfs answers verbs it does not implement with "Error: unknown command."
# (main/main.c parse_arguments()); use that to gate tests on CLI support.
c_ipfs_has_command() {
    local out
    out="$(IPFS_PATH="${TMP_DIR}/probe_repo" timeout 15 "${C_IPFS_BIN}" "$1" 2>&1 || true)"
    case "${out}" in
        *"Error: unknown command."*) return 1 ;;
    esac
    return 0
}

skip_test() {
    local label="$1"
    shift
    if [ "${REQUIRE_IPNS_PUBSUB}" = "true" ]; then
        fail "${label}" "$@" "REQUIRE_IPNS_PUBSUB=true, so missing support is an error."
    fi
    banner "SKIP: ${label}" "$@" "Set REQUIRE_IPNS_PUBSUB=true to turn this skip into a failure."
    TESTS_SKIPPED=$((TESTS_SKIPPED + 1))
}

_api_ready() {
    local port="$1"
    local label="$2"

    # Fast path: verify the TCP port is accepting connections.
    # If the port is not open yet, fail immediately without blocking.
    if ! (echo >"/dev/tcp/127.0.0.1/${port}") >/dev/null 2>&1; then
        return 1
    fi

    # Port is open. Try to confirm the API is actually responsive.
    # Use timeout-wrapped checks so a slow/hanging CLI doesn't stall the loop.
    if [ "${label}" = "c-ipfs" ] && [ -n "${C_IPFS_BIN}" ]; then
        IPFS_PATH="${C_REPO}" "${C_IPFS_BIN}" id >/dev/null 2>&1 && return 0
    fi
    if [ "${label}" = "Kubo" ] && [ -n "${KUBO_BIN}" ]; then
        IPFS_PATH="${K_REPO}" "${KUBO_BIN}" id >/dev/null 2>&1 && return 0
    fi
    if command -v curl >/dev/null 2>&1; then
        curl -fsS --connect-timeout 2 --max-time 2 "http://127.0.0.1:${port}/api/v0/version" >/dev/null 2>&1 && return 0
    fi
    if command -v wget >/dev/null 2>&1; then
        wget -qO- --timeout=2 "http://127.0.0.1:${port}/api/v0/version" >/dev/null 2>&1 && return 0
    fi

    # If we reach here the port is open but we couldn't verify the API.
    # That's good enough to proceed; the daemon may still be initializing.
    return 0
}

wait_for_api() {
    local pid="$1"
    local port="$2"
    local label="$3"
    local log_file="$4"
    for _ in $(seq 1 "${API_WAIT_STEPS}"); do
        if ! kill -0 "${pid}" 2>/dev/null; then
            echo "${label} daemon exited before the API became ready"
            tail -n 50 "${log_file}" || true
            return 1
        fi
        if _api_ready "${port}" "${label}"; then
            return 0
        fi
        sleep 0.5
    done
    echo "Timed out waiting for ${label} API on port ${port}"
    tail -n 50 "${log_file}" || true
    return 1
}

wait_for_port() {
    local port="$1"
    local label="$2"
    for _ in $(seq 1 "${API_WAIT_STEPS}"); do
        if (echo >"/dev/tcp/127.0.0.1/${port}") >/dev/null 2>&1; then
            return 0
        fi
        sleep 0.5
    done
    echo "Timed out waiting for ${label} port ${port}"
    return 1
}

cleanup() {
    if [ -n "${sub_pid}" ] && kill -0 "${sub_pid}" 2>/dev/null; then
        kill -9 "${sub_pid}" 2>/dev/null || true
    fi
    if [ -n "${c_ipfs_pid}" ] && kill -0 "${c_ipfs_pid}" 2>/dev/null; then
        kill -9 "${c_ipfs_pid}" 2>/dev/null || true
    fi
    if [ -n "${kubo_pid}" ] && kill -0 "${kubo_pid}" 2>/dev/null; then
        kill -9 "${kubo_pid}" 2>/dev/null || true
    fi
    rm -rf "${TMP_DIR}"
}
trap cleanup EXIT

if [ ! -x "${C_IPFS_BIN}" ]; then
    fail "c-ipfs binary not found at ${C_IPFS_BIN}" "Build it first with: make all"
fi

banner "IPNS & PubSub interop: probing c-ipfs CLI capabilities"
RUN_IPNS=true
RUN_PUBSUB=true
if c_ipfs_has_command key; then
    echo "c-ipfs 'key' command: available"
else
    echo "c-ipfs 'key' command: NOT implemented"
    RUN_IPNS=false
    skip_test "IPNS record resolution (c-ipfs name publish -> Kubo name resolve)" \
        "c-ipfs has no 'key' command, so 'key gen' / 'name publish --key' cannot run." \
        "See GAPS.md (IPNS over PubSub) and PROTOCOL_GAPS.md #10."
fi
if c_ipfs_has_command pubsub; then
    echo "c-ipfs 'pubsub' command: available"
else
    echo "c-ipfs 'pubsub' command: NOT implemented"
    RUN_PUBSUB=false
    skip_test "PubSub message relaying (c-ipfs pubsub pub -> Kubo pubsub sub)" \
        "c-ipfs has no 'pubsub' command; GossipSub is still a scaffold." \
        "See PROTOCOL_GAPS.md #13 (GossipSub / PubSub)."
fi

if [ "${RUN_IPNS}" = "false" ] && [ "${RUN_PUBSUB}" = "false" ]; then
    banner "IPNS & PubSub interop: 0 passed, ${TESTS_SKIPPED} skipped" \
        "Nothing to run until c-ipfs implements the 'key' or 'pubsub' commands."
    exit 0
fi

KUBO_SOURCE="${KUBO_SOURCE:-release}"

if [ "${INTEROP_MODE}" = "ci" ] && [ ! -x "${KUBO_BIN:-}" ]; then
    if [ "${KUBO_SOURCE}" = "source" ]; then
        echo "=== Setup: Building Kubo from source for IPNS & PubSub Tests ==="
        REF="${KUBO_REF:-}"
        if [ -z "${REF}" ]; then
            REF="${KUBO_VERSION}"
        fi
        if ! git clone --depth 1 --branch "${REF}" https://github.com/ipfs/kubo.git "${TMP_DIR}/kubo_src" 2>/dev/null; then
            git clone https://github.com/ipfs/kubo.git "${TMP_DIR}/kubo_src"
            (cd "${TMP_DIR}/kubo_src" && git checkout "${REF}")
        fi
        (cd "${TMP_DIR}/kubo_src" && (make build || go build -o cmd/ipfs/ipfs ./cmd/ipfs))
        if [ -x "${TMP_DIR}/kubo_src/cmd/ipfs/ipfs" ]; then
            KUBO_BIN="${TMP_DIR}/kubo_src/cmd/ipfs/ipfs"
        elif [ -x "${TMP_DIR}/kubo_src/ipfs" ]; then
            KUBO_BIN="${TMP_DIR}/kubo_src/ipfs"
        else
            KUBO_BIN="$(find "${TMP_DIR}/kubo_src" -type f -name ipfs -perm -111 | head -n1)"
        fi
        if [ -z "${KUBO_BIN}" ] || [ ! -x "${KUBO_BIN}" ]; then
            echo "Failed to build Kubo from source"
            exit 1
        fi
    else
        echo "=== Setup: Preparing Environment for IPNS & PubSub Tests ==="
        mkdir -p "${TMP_DIR}/kubo_bin"
        ARCH="$(uname -m)"
        OS="$(uname -s | tr '[:upper:]' '[:lower:]')"
        case "${ARCH}" in
            x86_64) GOARCH="amd64" ;;
            arm64|aarch64) GOARCH="arm64" ;;
            *) echo "Unsupported architecture: ${ARCH}"; exit 1 ;;
        esac

        KUBO_TAR="kubo_${KUBO_VERSION}_${OS}-${GOARCH}.tar.gz"
        KUBO_URL="https://github.com/ipfs/kubo/releases/download/${KUBO_VERSION}/${KUBO_TAR}"

        curl -fsSL "${KUBO_URL}" | tar -xz -C "${TMP_DIR}/kubo_bin" --strip-components=1
        KUBO_BIN="${TMP_DIR}/kubo_bin/ipfs"
    fi
else
    if [ -z "${KUBO_BIN}" ]; then
        echo "Host mode requires KUBO_BIN to point to an installed Kubo binary."
        exit 1
    fi
fi

if [ -n "${KUBO_BIN_CACHE:-}" ] && [ -x "${KUBO_BIN:-}" ] && [ "${INTEROP_MODE}" = "ci" ]; then
    mkdir -p "${KUBO_BIN_CACHE}"
    if [ "${KUBO_BIN}" != "${KUBO_BIN_CACHE}/ipfs" ]; then
        cp -f "${KUBO_BIN}" "${KUBO_BIN_CACHE}/ipfs"
    fi
    KUBO_BIN="${KUBO_BIN_CACHE}/ipfs"
fi

echo "=== Initializing test repositories ==="
IPFS_PATH="${C_REPO}" "${C_IPFS_BIN}" init
IPFS_PATH="${K_REPO}" "${KUBO_BIN}" init --profile=test

C_API_PORT=$(pick_port)
C_SWARM_PORT=$(pick_port)
C_GW_PORT=$(pick_port)
python3 - "${C_REPO}" "${C_API_PORT}" "${C_GW_PORT}" "${C_SWARM_PORT}" <<'PY'
import json, os, sys
cfg_path = os.path.join(sys.argv[1], 'config')
with open(cfg_path, 'r') as f:
    cfg = json.load(f)
cfg['Addresses']['API'] = f'/ip4/127.0.0.1/tcp/{sys.argv[2]}'
cfg['Addresses']['Gateway'] = f'/ip4/127.0.0.1/tcp/{sys.argv[3]}'
cfg['Addresses']['Swarm'] = [f'/ip4/127.0.0.1/tcp/{sys.argv[4]}']
cfg['Bootstrap'] = []
with open(cfg_path, 'w') as f:
    json.dump(cfg, f, indent=1)
PY

K_API_PORT=$(pick_port)
K_SWARM_PORT=$(pick_port)
K_GW_PORT=$(pick_port)
IPFS_PATH="${K_REPO}" "${KUBO_BIN}" config Addresses.Swarm --json "[\"/ip4/127.0.0.1/tcp/${K_SWARM_PORT}\"]"
IPFS_PATH="${K_REPO}" "${KUBO_BIN}" config Addresses.API "/ip4/127.0.0.1/tcp/${K_API_PORT}"
IPFS_PATH="${K_REPO}" "${KUBO_BIN}" config Addresses.Gateway "/ip4/127.0.0.1/tcp/${K_GW_PORT}"
IPFS_PATH="${K_REPO}" "${KUBO_BIN}" config --json Discovery.MDNS.Enabled false
IPFS_PATH="${K_REPO}" "${KUBO_BIN}" config --json Bootstrap '[]'
IPFS_PATH="${K_REPO}" "${KUBO_BIN}" config --json Pubsub.Enabled true

echo "=== Starting c-ipfs daemon ==="
IPFS_PATH="${C_REPO}" "${C_IPFS_BIN}" daemon > "${TMP_DIR}/c_ipfs.log" 2>&1 &
c_ipfs_pid=$!

echo "Waiting for c-ipfs daemon API on ${C_API_PORT}..."
wait_for_api "${c_ipfs_pid}" "${C_API_PORT}" "c-ipfs" "${TMP_DIR}/c_ipfs.log" || exit 1
wait_for_port "${C_SWARM_PORT}" "c-ipfs swarm" || exit 1

C_ID=$(IPFS_PATH="${C_REPO}" "${C_IPFS_BIN}" id | awk '/^ID/ {print $2; exit}')
if [ -z "${C_ID}" ]; then
    echo "Failed to read c-ipfs peer ID"
    exit 1
fi
C_PEER_ADDR="/ip4/127.0.0.1/tcp/${C_SWARM_PORT}/p2p/${C_ID}"

echo "=== Starting Kubo daemon with PubSub enabled ==="
IPFS_PATH="${K_REPO}" "${KUBO_BIN}" daemon --enable-pubsub-experiment > "${TMP_DIR}/kubo.log" 2>&1 &
kubo_pid=$!

echo "Waiting for Kubo daemon API on ${K_API_PORT}..."
wait_for_api "${kubo_pid}" "${K_API_PORT}" "Kubo" "${TMP_DIR}/kubo.log" || exit 1
if ! wait_for_port "${K_SWARM_PORT}" "Kubo swarm"; then
    echo "===== Kubo log tail ====="
    tail -n 80 "${TMP_DIR}/kubo.log" || true
    exit 1
fi
KUBO_ID=$(IPFS_PATH="${K_REPO}" "${KUBO_BIN}" id -f="<id>")
KUBO_ADDR="/ip4/127.0.0.1/tcp/${K_SWARM_PORT}/p2p/${KUBO_ID}"
for _ in $(seq 1 20); do
    if IPFS_PATH="${K_REPO}" "${KUBO_BIN}" swarm connect "${C_PEER_ADDR}" >/dev/null 2>&1; then
        break
    fi
    sleep 0.5
done

for _ in $(seq 1 20); do
    if IPFS_PATH="${K_REPO}" "${KUBO_BIN}" swarm peers 2>/dev/null | grep -q "${C_ID}"; then
        break
    fi
    sleep 0.5
done

if [ "${RUN_IPNS}" = "true" ]; then
    banner "Test 1: IPNS record resolution (c-ipfs name publish -> Kubo name resolve)"
    IPNS_TEST_FILE="${TMP_DIR}/ipns_target.txt"
    echo "IPNS Target Content Payload" > "${IPNS_TEST_FILE}"
    TARGET_CID=$(IPFS_PATH="${C_REPO}" "${C_IPFS_BIN}" add "${IPNS_TEST_FILE}" | awk '/^added / {print $2; exit}') || true
    if [ -z "${TARGET_CID}" ]; then
        fail "Failed to parse CID from c-ipfs add output"
    fi
    echo "c-ipfs added IPNS target: ${TARGET_CID}"

    C_KEY_NAME="interop-ipns-key"
    IPFS_PATH="${C_REPO}" "${C_IPFS_BIN}" key gen "${C_KEY_NAME}" --type=ed25519 \
        || fail "c-ipfs key gen ${C_KEY_NAME} failed"
    KEY_ID=$(IPFS_PATH="${C_REPO}" "${C_IPFS_BIN}" key list -l | grep "${C_KEY_NAME}" | awk '{print $1; exit}') || true
    if [ -z "${KEY_ID}" ]; then
        fail "c-ipfs key list -l did not report key ${C_KEY_NAME}"
    fi
    echo "c-ipfs key ${C_KEY_NAME}: ${KEY_ID}"

    IPFS_PATH="${C_REPO}" "${C_IPFS_BIN}" name publish --key="${C_KEY_NAME}" "${TARGET_CID}" \
        || fail "c-ipfs name publish --key=${C_KEY_NAME} ${TARGET_CID} failed"
    RESOLVED_PATH=$(IPFS_PATH="${K_REPO}" timeout 120 "${KUBO_BIN}" name resolve "${KEY_ID}" 2>&1) \
        || fail "Kubo name resolve ${KEY_ID} failed or timed out" "${RESOLVED_PATH}"

    if [ "${RESOLVED_PATH}" != "/ipfs/${TARGET_CID}" ]; then
        fail "IPNS Resolution Mismatch" "Expected: /ipfs/${TARGET_CID}" "Got:      ${RESOLVED_PATH}"
    fi
    banner "PASS: Kubo resolved c-ipfs IPNS name ${KEY_ID} -> ${RESOLVED_PATH}"
    TESTS_PASSED=$((TESTS_PASSED + 1))
fi

if [ "${RUN_PUBSUB}" = "true" ]; then
    banner "Test 2: PubSub message relaying (c-ipfs pubsub pub -> Kubo pubsub sub)"
    PUBSUB_TOPIC="/c-ipfs/interop/1.0.0"
    PUBSUB_MSG="ping_payload_$(date +%s)"
    RECEIVED_MSG_FILE="${TMP_DIR}/pubsub_received.txt"

    IPFS_PATH="${K_REPO}" "${KUBO_BIN}" pubsub sub "${PUBSUB_TOPIC}" > "${RECEIVED_MSG_FILE}" 2>&1 &
    sub_pid=$!
    sleep 1

    IPFS_PATH="${C_REPO}" "${C_IPFS_BIN}" pubsub pub "${PUBSUB_TOPIC}" "${PUBSUB_MSG}" \
        || fail "c-ipfs pubsub pub ${PUBSUB_TOPIC} failed"

    received=false
    for _ in $(seq 1 20); do
        if grep -q "${PUBSUB_MSG}" "${RECEIVED_MSG_FILE}" 2>/dev/null; then
            received=true
            break
        fi
        sleep 0.5
    done
    kill "${sub_pid}" 2>/dev/null || true

    if [ "${received}" != "true" ]; then
        fail "Kubo subscriber did not receive '${PUBSUB_MSG}' on ${PUBSUB_TOPIC}"
    fi
    banner "PASS: Kubo received c-ipfs PubSub message on ${PUBSUB_TOPIC}"
    TESTS_PASSED=$((TESTS_PASSED + 1))
fi

banner "IPNS & PubSub interop: ${TESTS_PASSED} passed, ${TESTS_SKIPPED} skipped"
