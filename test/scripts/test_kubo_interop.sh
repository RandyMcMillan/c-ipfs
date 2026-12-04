#!/usr/bin/env bash
# ignore any user ~/.curlrc — gates must see stock curl behavior (a curlrc
# UA disguise gets 403d by kubo's CSRF guard; observed on the M1)
export CURL_HOME=${CURL_HOME:-/nonexistent}
curl() { command curl --disable "$@"; }
set -euo pipefail

KUBO_VERSION="${KUBO_VERSION:-v0.43.0}"
INTEROP_MODE="${INTEROP_MODE:-auto}"
VERBOSE="${VERBOSE:-false}"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/../.." && pwd)"

C_IPFS_BIN="${ROOT_DIR}/main/ipfs"
MANIFEST="${ROOT_DIR}/test/kubo_interop_vectors.json"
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
    CONNECT_WAIT_STEPS=20
    API_WAIT_STEPS=360
else
    CONNECT_WAIT_STEPS=40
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
    local rc=$?
    if [ "${rc}" -ne 0 ]; then
        for f in c_ipfs.log kubo.log; do
            echo "===== ${f} (last 2000 lines) ====="
            tail -n 2000 "${TMP_DIR}/${f}" 2>/dev/null || true
        done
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

if [ ! -f "${MANIFEST}" ]; then
    echo "Missing interop manifest: ${MANIFEST}"
    exit 1
fi

KUBO_SOURCE="${KUBO_SOURCE:-release}"

if [ "${INTEROP_MODE}" = "ci" ] && [ ! -x "${KUBO_BIN:-}" ]; then
    if [ "${KUBO_SOURCE}" = "source" ]; then
        echo "=== Setup: Building Kubo from source ==="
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
        echo "=== Setup: Installing Kubo ${KUBO_VERSION} ==="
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

echo "=== Starting c-ipfs daemon ==="
IPFS_PATH="${C_REPO}" stdbuf -oL -eL "${C_IPFS_BIN}" daemon > "${TMP_DIR}/c_ipfs.log" 2>&1 &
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

echo "=== Starting Kubo daemon ==="
IPFS_PATH="${K_REPO}" "${KUBO_BIN}" daemon > "${TMP_DIR}/kubo.log" 2>&1 &
kubo_pid=$!

echo "Waiting for Kubo daemon API on ${K_API_PORT}..."
wait_for_api "${kubo_pid}" "${K_API_PORT}" "Kubo" "${TMP_DIR}/kubo.log" || exit 1
if ! wait_for_port "${K_SWARM_PORT}" "Kubo swarm"; then
    echo "===== Kubo log tail ====="
    tail -n 80 "${TMP_DIR}/kubo.log" || true
    exit 1
fi
KUBO_ID=$(IPFS_PATH="${K_REPO}" "${KUBO_BIN}" id -f="<id>")
# c-libp2p's multiaddress parser uses the legacy "ipfs" protocol name.
KUBO_ADDR="/ip4/127.0.0.1/tcp/${K_SWARM_PORT}/ipfs/${KUBO_ID}"
echo "Kubo Multiaddr: ${KUBO_ADDR}"
echo "=== Test 1: Swarm connect c-ipfs <-> Kubo ==="
if [ "${VERBOSE}" = "true" ]; then
    echo "c-ipfs peer: ${C_ID}"
    echo "c-ipfs address: ${C_PEER_ADDR}"
    echo "Kubo peer: ${KUBO_ID}"
    echo "Kubo address: ${KUBO_ADDR}"
fi
CONNECTED=0
for attempt in $(seq 1 "${CONNECT_WAIT_STEPS}"); do
    if [ "${VERBOSE}" = "true" ]; then
        echo "connect attempt ${attempt}/${CONNECT_WAIT_STEPS}"
    fi
    if IPFS_PATH="${C_REPO}" "${C_IPFS_BIN}" swarm connect "${KUBO_ADDR}"; then
        CONNECTED=1
        break
    fi
    if [ "${VERBOSE}" = "true" ]; then
        echo "current Kubo swarm peers:"
        IPFS_PATH="${K_REPO}" "${KUBO_BIN}" swarm peers || true
        echo "current c-ipfs swarm peers:"
        IPFS_PATH="${C_REPO}" "${C_IPFS_BIN}" swarm peers || true
    fi
    sleep 0.5
done
if [ "${CONNECTED}" -ne 1 ]; then
    echo "Failed to connect c-ipfs to Kubo after ${CONNECT_WAIT_STEPS} attempts"
    exit 1
fi

for _ in $(seq 1 20); do
    if IPFS_PATH="${K_REPO}" "${KUBO_BIN}" swarm peers 2>/dev/null | grep -q "${C_ID}"; then
        break
    fi
    sleep 0.5
done

echo "=== Test 2: Vector 001 - c-ipfs add -> Kubo cat ==="
TEST_FILE="${TMP_DIR}/vector1.txt"
echo "Interoperability payload from c-ipfs $(date +%s)" > "${TEST_FILE}"
CID=$(IPFS_PATH="${C_REPO}" "${C_IPFS_BIN}" add "${TEST_FILE}" | awk '/^added / {print $2; exit}')
if [ -z "${CID}" ]; then
    echo "Failed to parse CID from c-ipfs add output"
    exit 1
fi

FETCHED_FILE="${TMP_DIR}/fetched_kubo.txt"
if ! IPFS_PATH="${K_REPO}" timeout 60 "${KUBO_BIN}" cat "${CID}" > "${FETCHED_FILE}"; then
    echo "FAIL: Kubo cat of c-ipfs block ${CID} failed or timed out after 60s"
    exit 1
fi
diff -q "${TEST_FILE}" "${FETCHED_FILE}"

echo "=== Test 3: Vector 002 - Kubo add -> c-ipfs cat ==="
K_TEST_FILE="${TMP_DIR}/vector2.txt"
echo "Kubo generated vector $(date +%s)" > "${K_TEST_FILE}"
K_CID=$(IPFS_PATH="${K_REPO}" "${KUBO_BIN}" add "${K_TEST_FILE}" | awk '/^added / {print $2; exit}')
if [ -z "${K_CID}" ]; then
    echo "Failed to parse CID from Kubo add output"
    exit 1
fi

C_FETCHED_FILE="${TMP_DIR}/fetched_c_ipfs.txt"
# `c-ipfs cat` opens its own offline node, so it cannot reach Kubo. Fetch through
# the running daemon's gateway so the block is requested over Bitswap.
if ! curl -fsS -m 60 "http://127.0.0.1:${C_API_PORT}/ipfs/${K_CID}" > "${C_FETCHED_FILE}"; then
    echo "FAIL: c-ipfs cat of Kubo block ${K_CID} failed or timed out after 60s"
    exit 1
fi
diff -q "${K_TEST_FILE}" "${C_FETCHED_FILE}"

echo "=== Test 4: Vector 003 - local DAG-CBOR vector validation ==="
python3 "${ROOT_DIR}/test/scripts/test_dag_cbor_vectors.py"

echo "=== Interoperability smoke test complete ==="
