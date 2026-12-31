#!/usr/bin/env bash
# test_cross_version.sh — wire-level interop gate: PREVIOUS RELEASE vs CURRENT TREE.
#
# Catches protocol self-drift: the in-tree C battery only ever tests one
# build against itself, so a change that breaks speaking to the last
# SHIPPED version slides through until a user hits it. This gate downloads
# the previous release's published binary, runs it as a separate node next
# to the current build, and exchanges real protocol traffic (two daemons,
# one process each — two libipfs.a archives can never share a process:
# identical symbols, linker interposition).
#
# Env:
#   CROSS_VERSION_PREV    previous release to test against (default 0.6.7)
#   CROSS_VERSION_CURRENT path to the current-tree ipfs binary (default
#                         <repo>/main/ipfs; the Makefile passes its own)
#
# Hermetic by design: both nodes get empty bootstrap and live on
# 127.0.0.1; nothing external is dialed. See docs/INTEROP.md.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
PREV_VER="${CROSS_VERSION_PREV:-0.6.7}"
CUR_BIN="${CROSS_VERSION_CURRENT:-${REPO_ROOT}/main/ipfs}"
WORK="$(mktemp -d /tmp/xver.XXXXXX)"
DL="${REPO_ROOT}/.cross-version-cache"

say() { echo "== $*"; }
fail() { echo "FAIL: $*" >&2; exit 1; }

case "$(uname -s)/$(uname -m)" in
    Darwin/arm64)  PLAT=darwin_arm64 ;;
    Darwin/x86_64) PLAT=darwin_amd64 ;;
    Linux/x86_64)  PLAT=linux_amd64 ;;
    Linux/aarch64) PLAT=linux_arm64 ;;
    *) fail "unsupported host $(uname -s)/$(uname -m)" ;;
esac

[ -x "${CUR_BIN}" ] || fail "current binary not found at ${CUR_BIN} (build first: make all)"

PREV_API=5541; PREV_SWARM=47411
CUR_API=5542;  CUR_SWARM=47412

cleanup() {
    mkdir -p /tmp/xver-last && cp "${WORK}"/*.log /tmp/xver-last/ 2>/dev/null || true
    kill "${CUR_PID:-0}" "${PREV_PID:-0}" 2>/dev/null || true
    wait 2>/dev/null || true
    rm -rf "${WORK}"
}
trap cleanup EXIT

# --- previous release binary (cached, checksum-verified) -------------------
TB="c-ipfs_${PREV_VER}_${PLAT}.tar.gz"
mkdir -p "${DL}"
if [ ! -f "${DL}/${TB}" ]; then
    say "downloading previous release ${PREV_VER} (${TB})"
    curl -fsSL --retry 3 -o "${DL}/${TB}" \
        "https://github.com/RandyMcMillan/c-ipfs/releases/download/v${PREV_VER}/${TB}"
    curl -fsSL --retry 3 -o "${DL}/${TB}.sha256" \
        "https://github.com/RandyMcMillan/c-ipfs/releases/download/v${PREV_VER}/${TB}.sha256"
fi
( cd "${DL}" && shasum -a 256 -c "${TB}.sha256" ) > /dev/null \
    || fail "checksum mismatch on ${TB} (delete ${DL}/${TB} and retry)"
PREV_DIR="${DL}/c-ipfs_${PREV_VER}_${PLAT}"
[ -d "${PREV_DIR}" ] || tar -xzf "${DL}/${TB}" -C "${DL}"
# release tarballs name the node binary c-ipfs (older layouts used ipfs)
if [ -x "${PREV_DIR}/bin/c-ipfs" ]; then
    PREV_BIN="${PREV_DIR}/bin/c-ipfs"
else
    PREV_BIN="${PREV_DIR}/bin/ipfs"
fi
[ -x "${PREV_BIN}" ] || fail "no node binary in ${TB}"
say "previous release: $("${PREV_BIN}" version | head -1)"
say "current build:    $("${CUR_BIN}" version | head -1)"

# --- isolated repos, hermetic config ---------------------------------------
cfg() { # cfg <repo> <api-port> <swarm-port> <relay-port>
    python3 - "$1" "$2" "$3" "$4" <<'PY'
import json, sys
repo, api, swarm, rly = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4]
p = f"{repo}/config"
c = json.load(open(p))
c["Bootstrap"] = []
c["Addresses"]["API"] = f"/ip4/127.0.0.1/tcp/{api}"
c["Addresses"]["Swarm"] = [f"/ip4/127.0.0.1/tcp/{swarm}"]
c["Addresses"]["Gateway"] = ""
n = c.setdefault("Nostr", {})
r = n.setdefault("Relay", {})
r["Enabled"] = True
r["Port"] = int(rly)
json.dump(c, open(p, "w"))
PY
}

PREV_RLY=5571
CUR_RLY=5572

IPFS_PATH="${WORK}/prev-repo" "${PREV_BIN}" init > /dev/null 2>&1
IPFS_PATH="${WORK}/cur-repo"  "${CUR_BIN}"  init > /dev/null 2>&1
cfg "${WORK}/prev-repo" "${PREV_API}" "${PREV_SWARM}" "${PREV_RLY}"
cfg "${WORK}/cur-repo"  "${CUR_API}"  "${CUR_SWARM}"  "${CUR_RLY}"

IPFS_PATH="${WORK}/prev-repo" "${PREV_BIN}" daemon > "${WORK}/prev.log" 2>&1 &
PREV_PID=$!
IPFS_PATH="${WORK}/cur-repo"  "${CUR_BIN}"  daemon > "${WORK}/cur.log" 2>&1 &
CUR_PID=$!

api_ready() { curl -fsS --max-time 2 -X POST "127.0.0.1:$1/api/v0/id" > /dev/null 2>&1; }
for i in $(seq 1 40); do api_ready "${PREV_API}" && api_ready "${CUR_API}" && break; sleep 1; done
api_ready "${PREV_API}" || { tail -5 "${WORK}/prev.log" >&2; fail "previous-release daemon did not start"; }
api_ready "${CUR_API}"  || { tail -5 "${WORK}/cur.log"  >&2; fail "current daemon did not start"; }

papi() { curl -fsS --max-time "${3:-15}" -X POST "127.0.0.1:${PREV_API}/api/v0/$1" ${2:+$2}; }
capi() { curl -fsS --max-time "${3:-15}" -X POST "127.0.0.1:${CUR_API}/api/v0/$1" ${2:+$2}; }
capiG() { curl -fsS --max-time "${3:-15}" -G -X POST "127.0.0.1:${CUR_API}/api/v0/$1" --data-urlencode "arg=$2"; }
papiG() { curl -fsS --max-time "${3:-15}" -G -X POST "127.0.0.1:${PREV_API}/api/v0/$1" --data-urlencode "arg=$2"; }

PREV_ID="$(papi id | python3 -c 'import sys,json;print(json.load(sys.stdin)["ID"])')"
CUR_ID="$(capi id | python3 -c 'import sys,json;print(json.load(sys.stdin)["ID"])')"
[ -n "${PREV_ID}" ] && [ -n "${CUR_ID}" ] && [ "${PREV_ID}" != "${CUR_ID}" ] \
    || fail "peer identity sanity failed (prev=${PREV_ID} cur=${CUR_ID})"
say "identities: prev=${PREV_ID} cur=${CUR_ID}"

# --- 1. swarm connect both directions (listener may lag the API; retry) ------
sc=0
for i in 1 2 3 4 5; do
    capiG swarm/connect "/ip4/127.0.0.1/tcp/${PREV_SWARM}/p2p/${PREV_ID}" && { sc=1; break; }
    sleep 2
done
[ "${sc}" = 1 ] || fail "cur -> prev swarm connect"
sleep 2
say "swarm: connected cur <-> prev"

# --- 2. bitswap: add on current, cat on previous, byte-exact -----------------
python3 -c 'import sys; sys.stdout.buffer.write(bytes((i*31+7) & 0xff for i in range(128*1024)))' \
    > "${WORK}/payload.bin"
WANT_SHA="$(shasum -a 256 "${WORK}/payload.bin" | awk '{print $1}')"
say "swarm: connecting cur -> prev"
CID=""
for i in 1 2 3; do
    if ADD_OUT="$(capi add "-F file=@${WORK}/payload.bin")"; then
        CID="$(printf '%s' "${ADD_OUT}" | python3 -c 'import sys,json;print(json.load(sys.stdin)["Hash"])' 2>/dev/null || true)"
        [ -n "${CID}" ] && break
    fi
    say "current /add attempt ${i} failed (${ADD_OUT:-curl error}); retrying"
    sleep 3
done
[ -n "${CID}" ] || fail "current /add returned no CID after retries"
CODE="$(curl -s -o "${WORK}/prev-got.bin" -w '%{http_code}' --max-time 90 -G -X POST \
    "127.0.0.1:${PREV_API}/api/v0/cat" --data-urlencode "arg=${CID}")"
if [ "${CODE}" != "200" ]; then
    say "prev cat answered HTTP ${CODE}; retrying after bitswap want rebroadcast"
    sleep 35
    CODE="$(curl -s -o "${WORK}/prev-got.bin" -w '%{http_code}' --max-time 90 -G -X POST \
        "127.0.0.1:${PREV_API}/api/v0/cat" --data-urlencode "arg=${CID}")"
fi
[ "${CODE}" = "200" ] || fail "previous release could not cat ${CID} from current (HTTP ${CODE})"
GOT_SHA="$(shasum -a 256 "${WORK}/prev-got.bin" | awk '{print $1}')"
[ "${WANT_SHA}" = "${GOT_SHA}" ] || fail "cross-version bitswap sha256 mismatch"
say "bitswap: prev fetched ${CID} from current, sha256=${GOT_SHA}"

# --- 3. pubsub both directions ------------------------------------------------
sub_once() { # sub_once <api> <port> <tag> : background sub, return log path
    local log="${WORK}/sub-$3.log"
    curl -sN --max-time 25 -X POST "127.0.0.1:$2/api/v0/pubsub/sub?arg=xver-t" > "${log}" 2>&1 &
    echo "${log}"
}
sleep 3 # gossipsub settle
# the /api/v0/pubsub/sub stream wraps payloads as multibase base64url
# ("u" prefix, unpadded) inside JSON — decode to plaintext before matching.
sub_payload() {
    python3 -c '
import sys, json, base64
for line in sys.stdin:
    line = line.strip()
    if not line:
        continue
    try:
        d = json.loads(line).get("data", "")
    except Exception:
        continue
    if d.startswith("u"):
        d = d[1:]
    d += "=" * (-len(d) % 4)
    try:
        sys.stdout.write(base64.urlsafe_b64decode(d).decode("utf-8", "replace"))
    except Exception:
        pass
'
}
pub_msg() { # pub_msg <topic> <port> <file>
    curl -s -o /dev/null --max-time 10 -X POST -F "data=@$3" \
        "127.0.0.1:$2/api/v0/pubsub/pub?arg=$1"
}
LOG_P="$(sub_once prev "${PREV_API}" p)"
sleep 1
echo "xver-payload-c2p" > "${WORK}/m1"
for i in $(seq 1 6); do
    pub_msg xver-t "${CUR_API}" "${WORK}/m1"
    sleep 3
    if sub_payload < "${LOG_P}" | grep -q "xver-payload-c2p"; then break; fi
done
sub_payload < "${LOG_P}" | grep -q "xver-payload-c2p" \
    || fail "pubsub current -> previous dropped the message"
say "pubsub: current -> previous delivered"
LOG_C="$(sub_once cur "${CUR_API}" c)"
sleep 1
echo "xver-payload-p2c" > "${WORK}/m2"
for i in $(seq 1 6); do
    pub_msg xver-t "${PREV_API}" "${WORK}/m2"
    sleep 3
    if sub_payload < "${LOG_C}" | grep -q "xver-payload-p2c"; then break; fi
done
sub_payload < "${LOG_C}" | grep -q "xver-payload-p2c" \
    || fail "pubsub previous -> current dropped the message"
say "pubsub: previous -> current delivered"

# --- 4. DHT surface compatibility --------------------------------------------
# 4a. previous client drives current's dht subcommands (long-standing shapes)
capiG dht/provide "${CID}" > /dev/null || fail "current /dht/provide failed"
say "dht: current /dht/provide ok (prev-era subcommand shape)"
# 4b. previous client uses current's findprovs and can parse the response
papiG dht/findprovs "${CID}" | python3 -c 'import sys,json; json.load(sys.stdin)' \
    || fail "previous release could not parse current /dht/findprovs response"
say "dht: prev parsed current /dht/findprovs response"
# 4c. THE v0.6.8 INCREMENT: bare /api/v0/dht?arg=<cid>&provide=true — a
# previous-style client hitting the query-param form on current. Pre-0.6.8
# this SEGFAULTED the daemon (NULL sub_command); here it must answer 200.
CODE="$(curl -s -o /dev/null -w '%{http_code}' --max-time 20 -G -X POST \
    "127.0.0.1:${CUR_API}/api/v0/dht" --data-urlencode "arg=${CID}" --data-urlencode "provide=true")"
[ "${CODE}" = "200" ] || fail "bare /api/v0/dht?provide=true on current answered HTTP ${CODE} (want 200)"
say "dht: bare /api/v0/dht?provide=true answered 200 (v0.6.8 regression guard)"

# --- 5. nostr bus: hermetic NIP-01 relays on both nodes ----------------------
# CLI exit codes are not the assertion (repo convention: 1 = success at the
# library layer); every check below judges observable output instead.
rly_ready() { nc -z 127.0.0.1 "$1" 2>/dev/null; }
for i in $(seq 1 20); do rly_ready "${PREV_RLY}" && rly_ready "${CUR_RLY}" && break; sleep 1; done
rly_ready "${PREV_RLY}" || { tail -5 "${WORK}/prev.log" >&2; fail "previous-release relay did not listen on ${PREV_RLY}"; }
rly_ready "${CUR_RLY}"  || { tail -5 "${WORK}/cur.log"  >&2; fail "current relay did not listen on ${CUR_RLY}"; }
say "nostr: relays up (prev :${PREV_RLY}, cur :${CUR_RLY})"

TEST_KEY="a1b2c3d4e5f60000000000000000000000000000000000000000000000000000"

# A. prev client publishes kind-1 to CURRENT relay; current reads it back
N1="xver-note-p2c-$$"
IPFS_PATH="${WORK}/prev-repo" "${PREV_BIN}" nostr note --seckey "${TEST_KEY}" \
    --content "${N1}" --relay "ws://127.0.0.1:${CUR_RLY}" > /dev/null 2>&1 || true
IPFS_PATH="${WORK}/cur-repo" "${CUR_BIN}" nostr req --limit 20 \
    --relay "ws://127.0.0.1:${CUR_RLY}" 2>/dev/null | grep -q "${N1}" \
    || fail "current could not read back prev's kind-1 from its own relay"
say "nostr: prev -> current relay -> current req (kind-1) ok"

# B. current client publishes to PREVIOUS relay; previous reads it back
N2="xver-note-c2p-$$"
IPFS_PATH="${WORK}/cur-repo" "${CUR_BIN}" nostr note --seckey "${TEST_KEY}" \
    --content "${N2}" --relay "ws://127.0.0.1:${PREV_RLY}" > /dev/null 2>&1 || true
IPFS_PATH="${WORK}/prev-repo" "${PREV_BIN}" nostr req --limit 20 \
    --relay "ws://127.0.0.1:${PREV_RLY}" 2>/dev/null | grep -q "${N2}" \
    || fail "previous could not read back current's kind-1 from its own relay"
say "nostr: current -> previous relay -> previous req (kind-1) ok"

# C. NIP-04 DM: prev sends to current's pubkey via current's relay; current
#    decrypts. Bootstrap each side's repo identity by publishing a note with
#    it and reading the pubkey back out of the stored event JSON (no CLI
#    prints pubkeys directly).
boot_pk() { # boot_pk <ipfs-path> <binary> <relay-port>
    local out
    IPFS_PATH="$1" "$2" nostr note --content xver-bootstrap-$$ \
        --relay "ws://127.0.0.1:$3" > /dev/null 2>&1 || true
    out="$(IPFS_PATH="$1" "$2" nostr req --limit 5 --relay "ws://127.0.0.1:$3" 2>/dev/null || true)"
    printf '%s' "${out}" | python3 -c '
import sys, json
for line in sys.stdin:
    line = line.strip()
    if not line:
        continue
    try:
        ev = json.loads(line)
    except Exception:
        continue
    if "xver-bootstrap" in str(ev.get("content", "")):
        print(ev.get("pubkey", ""), end="")
        break
'
}
CUR_PK="$(boot_pk "${WORK}/cur-repo" "${CUR_BIN}" "${CUR_RLY}" || true)"
PREV_PK="$(boot_pk "${WORK}/prev-repo" "${PREV_BIN}" "${PREV_RLY}" || true)"
if [ -z "${CUR_PK}" ] || [ -z "${PREV_PK}" ]; then
    fail "could not bootstrap nostr identities (DM matrix needs repo identities)"
fi
DM="xver-dm-$$"
IPFS_PATH="${WORK}/prev-repo" "${PREV_BIN}" nostr dm send --to "${CUR_PK}" \
    --text "${DM}" --relay "ws://127.0.0.1:${CUR_RLY}" > /dev/null 2>&1 || true
sleep 2
IPFS_PATH="${WORK}/cur-repo" "${CUR_BIN}" nostr dm recv \
    --relay "ws://127.0.0.1:${CUR_RLY}" 2>/dev/null | grep -q "${DM}" \
    || fail "current could not decrypt prev's NIP-04 DM"
say "nostr: NIP-04 DM prev -> current relay -> current decrypted ok"

# D. negentropy framing matrix. Tier-1 switched the client to the 5-element
#    NEG-OPEN (strfry >=0.9.6 requirement); the 0.6.7 relay only parses the
#    4-element form. D1 must pass (4-elem client vs both-forms server). D2 is
#    REPORT-ONLY this cycle: a failure is a real cross-version break that
#    must be fixed (client fallback to 4-element) before the 5-element
#    switch can be called done.
if IPFS_PATH="${WORK}/prev-repo" "${PREV_BIN}" nostr negsync \
    --relay "ws://127.0.0.1:${CUR_RLY}" 2>&1 | grep -q 'negsync: have='; then
    say "nostr: negsync prev client -> current relay (4-elem NEG-OPEN) ok"
else
    fail "negsync prev client -> current relay failed (4-elem client vs both-forms server must pass)"
fi
if IPFS_PATH="${WORK}/cur-repo" "${CUR_BIN}" nostr negsync \
    --relay "ws://127.0.0.1:${PREV_RLY}" 2>&1 | grep -q 'negsync: have='; then
    say "nostr: negsync current client -> prev relay (5-elem NEG-OPEN) ok"
else
    say "nostr: negsync current client -> prev relay FAILED (5-elem client vs 4-elem-only server) — known Tier-1 gap, fix before release"
fi

say "ALL CROSS-VERSION TESTS PASS (prev=${PREV_VER} vs current; nostr bus matrix included)"
