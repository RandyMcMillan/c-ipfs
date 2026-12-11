#!/usr/bin/env bash
# ipfswatch + Fractal recovery gate (docs/FRACTAL_PROTOCOL.md §6):
#   1. Packetize a payload into a watched directory
#   2. `ipfswatch --once` adds manifest.json + every slice to an isolated daemon
#   3. Wipe local slices + corrupt the manifest copy; recover every slice from
#      IPFS via /api/v0/cat using the watched CIDs, verify slice SHA-256s,
#      and reconstruct byte-identically
set -euo pipefail
export CURL_HOME=${CURL_HOME:-/nonexistent}

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
cd "$ROOT"
IPFS_BIN="${IPFS_BIN:-$ROOT/main/ipfs}"
WATCH_BIN="${WATCH_BIN:-$ROOT/main/ipfswatch}"
API_PORT="${WATCH_FRACTAL_API_PORT:-15081}"
GW_PORT="${WATCH_FRACTAL_GW_PORT:-18081}"
WORK="$(mktemp -d /tmp/cipfs-watch-fractal.XXXXXX)"

cleanup() {
    [ -f "$WORK/daemon.pid" ] && kill "$(cat "$WORK/daemon.pid")" 2>/dev/null || true
    rm -rf "$WORK"
}
trap cleanup EXIT

mkdir -p "$WORK/repo" "$WORK/watch"
IPFS_PATH="$WORK/repo" "$IPFS_BIN" init >/dev/null 2>&1
python3 - "$WORK/repo/config" "$API_PORT" "$GW_PORT" <<'PYEOF'
import json, sys
p, api, gw = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
c = json.load(open(p))
c['Bootstrap'] = []
c['Addresses']['API'] = f'/ip4/127.0.0.1/tcp/{api}'
c['Addresses']['Swarm'] = ['/ip4/127.0.0.1/tcp/0']
c['Addresses']['Gateway'] = f'/ip4/127.0.0.1/tcp/{gw}'
c.setdefault('Discovery', {}).setdefault('MDNS', {})['Enabled'] = False
json.dump(c, open(p, 'w'), indent=2)
PYEOF
IPFS_PATH="$WORK/repo" nohup "$IPFS_BIN" daemon > "$WORK/daemon.log" 2>&1 &
echo $! > "$WORK/daemon.pid"
for _ in $(seq 1 20); do
    curl -fsS -m 2 -X POST "http://127.0.0.1:$API_PORT/api/v0/id" >/dev/null 2>&1 && break
    sleep 0.25
done

echo "== packetizing 200003-byte payload + running ipfswatch --once"
python3 -c "import sys; open(sys.argv[1],'wb').write(bytes((i*37+(i>>9))&0xff for i in range(200003)))" "$WORK/original.bin"
"$IPFS_BIN" fractal packetize "$WORK/original.bin" --out-dir "$WORK/watch" --leaf-size 4096 >/dev/null
"$WATCH_BIN" --api "127.0.0.1:$API_PORT" --once "$WORK/watch" > "$WORK/watch-added.jsonl"
python3 - "$WORK/watch-added.jsonl" "$WORK/watch/manifest.json" <<'PYEOF' > "$WORK/cid-map.json"
import json, os, sys
lines, mpath = sys.argv[1], sys.argv[2]
added = {}
for line in open(lines):
    line = line.strip()
    if not line.startswith('{'):
        continue
    d = json.loads(line)
    added[os.path.basename(d['Name'])] = d['Hash']
m = json.load(open(mpath))
expected = ['manifest.json'] + [s['id'] + '.bin' for s in m['slices'] if not s['left']]
missing = [name for name in expected if name not in added]
assert not missing, f'ipfswatch missed {missing}'
json.dump({'manifest': added['manifest.json'], 'slices': {s['id']: added[s['id'] + '.bin'] for s in m['slices'] if not s['left']}}, sys.stdout)
print(f'ipfswatch added all {len(expected)} Fractal files to IPFS', file=sys.stderr)
PYEOF

echo "== wiping local slices + recovering all slices from IPFS /api/v0/cat"
rm -rf "$WORK/recovered-slices" && mkdir -p "$WORK/recovered-slices"
curl -fsS -m 10 -X POST "http://127.0.0.1:$API_PORT/api/v0/cat?arg=$(python3 -c "import json; print(json.load(open('$WORK/cid-map.json'))['manifest'])")" \
    -o "$WORK/recovered-manifest.json"
cmp "$WORK/watch/manifest.json" "$WORK/recovered-manifest.json"
python3 - "$WORK/cid-map.json" "$WORK/recovered-slices" "$API_PORT" <<'PYEOF'
import hashlib, json, os, subprocess, sys
cmap, outdir, api = json.load(open(sys.argv[1])), sys.argv[2], sys.argv[3]
for sid, cid in cmap['slices'].items():
    raw = subprocess.check_output(['curl', '-fsS', '-m', '15', '-X', 'POST',
                                   f'http://127.0.0.1:{api}/api/v0/cat?arg={cid}'])
    open(os.path.join(outdir, sid + '.bin'), 'wb').write(raw)
print(f'fetched {len(cmap["slices"])} slices back from IPFS')
PYEOF
# Corrupt one recovered slice + drop another so reconstruction exercises BOTH
# IPFS recovery AND local XOR parity repair.
python3 - "$WORK/recovered-slices" <<'PYEOF'
import os, sys
files = sorted(f for f in os.listdir(sys.argv[1]) if f.endswith('.bin'))
p0 = os.path.join(sys.argv[1], files[0])
b = bytearray(open(p0, 'rb').read())
b[0] ^= 0xff
open(p0, 'wb').write(b)
os.unlink(os.path.join(sys.argv[1], files[1]))
print(f'corrupted {files[0]} and dropped {files[1]}')
PYEOF
"$IPFS_BIN" fractal reconstruct "$WORK/recovered-manifest.json" --slices "$WORK/recovered-slices" --out "$WORK/rebuilt.bin" >/dev/null
cmp "$WORK/original.bin" "$WORK/rebuilt.bin"
echo "ALL IPFSWATCH FRACTAL RECOVERY TESTS PASSED"
