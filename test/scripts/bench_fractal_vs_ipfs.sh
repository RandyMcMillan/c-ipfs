#!/usr/bin/env bash
# MM/MR large-folder benchmark: plain IPFS gateway vs Fractal XOR-parity slices.
#
# Topology: syd1 (Sydney, Linux x86_64) hosts a deterministic 32 MiB folder
# (64 x 512 KiB files in 8 subdirs) and serves it on :18091. BPro (arm64)
# fetches over WAN:
#   A. IPFS baseline: recursive `add -r` on syd1 + 64 file GETs via /ipfs/<root>/...
#   B. Fractal: packetize the folder tar on syd1 (64 KiB leaves). Withhold 1
#      leaf in 2/3 of sibling pairs (1/3 of all leaves) and store the minimal
#      repairing set via /api/v0/block/put: (sibling + parity) for damaged
#      pairs, (left + right) for intact pairs. BPro fetches those frames over
#      WAN (exact same 32 MiB payload as IPFS — XOR parity buys availability
#      under missing blocks, not compression) and XOR-repairs the missing 1/3
#      locally in 0 network RTTs (exact SHA-256).
#   C. Missing-block behavior: IPFS GET of a valid absent CID (bounded 8s
#      wait) vs Fractal local rebuild of 1/3 missing leaves (0 network RTTs).
set -euo pipefail
export CURL_HOME=${CURL_HOME:-/nonexistent}

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
cd "$ROOT"
IPFS_BIN="${IPFS_BIN:-$ROOT/main/ipfs}"
DROPLET_SSH="${DROPLET_SSH:-root@209.38.92.146}"
DROPLET_HOST="${DROPLET_HOST:-209.38.92.146}"
REMOTE_CIPFS="${REMOTE_CIPFS:-/opt/c-ipfs/current/bin/c-ipfs}"
API_PORT="${BENCH_API_PORT:-15091}"
GW_PORT="${BENCH_GW_PORT:-18091}"
SWARM_PORT="${BENCH_SWARM_PORT:-14091}"
WORK="$(mktemp -d /tmp/cipfs-bench-fractal.XXXXXX)"
REMOTE_DIR="/tmp/cipfs-bench-fractal-$$"

cleanup() {
    ssh -o ConnectTimeout=5 "$DROPLET_SSH" \
        "if [ -f '$REMOTE_DIR/daemon.pid' ]; then kill \$(cat '$REMOTE_DIR/daemon.pid') 2>/dev/null; fi; rm -rf '$REMOTE_DIR'" >/dev/null 2>&1 || true
    rm -rf "$WORK"
}
trap cleanup EXIT

now_ms() { python3 -c 'import time; print(int(time.time()*1000))'; }

echo "== generating deterministic 32 MiB folder locally and on $DROPLET_SSH (no 64 MiB WAN upload)"
cat > "$WORK/gen_tree.py" <<'PYEOF'
import io, os, random, sys, tarfile
root, tar_path = sys.argv[1], sys.argv[2]
for d in range(8):
    sub = os.path.join(root, f'dir_{d:02d}')
    os.makedirs(sub, exist_ok=True)
    for f in range(8):
        rng = random.Random(1000 + d * 16 + f)
        with open(os.path.join(sub, f'file_{f:02d}.bin'), 'wb') as out:
            out.write(rng.randbytes(512 * 1024))
with tarfile.open(tar_path, 'w', format=tarfile.USTAR_FORMAT) as tf:
    for d in range(8):
        rel_dir = f'dir_{d:02d}'
        di = tarfile.TarInfo(rel_dir)
        di.type, di.mode, di.mtime = tarfile.DIRTYPE, 0o755, 0
        tf.addfile(di)
        for f in range(8):
            name = f'file_{f:02d}.bin'
            data = open(os.path.join(root, rel_dir, name), 'rb').read()
            ti = tarfile.TarInfo(f'{rel_dir}/{name}')
            ti.size, ti.mode, ti.mtime = len(data), 0o644, 0
            tf.addfile(ti, io.BytesIO(data))
PYEOF
python3 "$WORK/gen_tree.py" "$WORK/tree" "$WORK/tree.tar"
WANT_TAR_SHA=$(shasum -a 256 "$WORK/tree.tar" | awk '{print $1}')

echo "== staging sources on $DROPLET_SSH (add -r + Fractal packetize + raw block/put of surviving slices)"
ssh -o ConnectTimeout=8 "$DROPLET_SSH" "rm -rf '$REMOTE_DIR' && mkdir -p '$REMOTE_DIR/repo' '$REMOTE_DIR/src/include/ipfs/ipld' '$REMOTE_DIR/src/include/ipfs/repo/fsrepo' '$REMOTE_DIR/src/include/libp2p/crypto' '$REMOTE_DIR/pack/slices'"
ssh -o ConnectTimeout=8 "$DROPLET_SSH" "cat > '$REMOTE_DIR/gen_tree.py'" < "$WORK/gen_tree.py"
REMOTE_TAR_SHA=$(ssh -o ConnectTimeout=30 "$DROPLET_SSH" "python3 '$REMOTE_DIR/gen_tree.py' '$REMOTE_DIR/tree' '$REMOTE_DIR/tree.tar' && sha256sum '$REMOTE_DIR/tree.tar' | awk '{print \$1}'")
[ "$REMOTE_TAR_SHA" = "$WANT_TAR_SHA" ] || { echo "FAIL: remote fixture sha256 $REMOTE_TAR_SHA != $WANT_TAR_SHA"; exit 1; }
for pair in "test/scripts/fractal_remote.c:fractal_remote.c" \
            "ipld/fractal.c:fractal.c" "include/ipfs/ipld/fractal.h:include/ipfs/ipld/fractal.h" \
            "repo/fsrepo/jsmn.c:jsmn.c" "include/ipfs/repo/fsrepo/jsmn.h:include/ipfs/repo/fsrepo/jsmn.h" \
            "c-libp2p/crypto/sha256.c:libp2p_sha256.c" "c-libp2p/include/libp2p/crypto/sha256.h:include/libp2p/crypto/sha256.h" \
            "c-libp2p/thirdparty/mbedtls/sha256.c:mbedtls_sha256.c"; do
    src="${pair%%:*}"; dst="${pair##*:}"
    ssh -o ConnectTimeout=8 "$DROPLET_SSH" "cat > '$REMOTE_DIR/src/$dst'" < "$src"
done
tar -cf - -C c-libp2p/include mbedtls | ssh -o ConnectTimeout=8 "$DROPLET_SSH" "tar -xf - -C '$REMOTE_DIR/src/include'"

ssh -o ConnectTimeout=20 "$DROPLET_SSH" "set -e
cd '$REMOTE_DIR/src'
gcc -O2 -std=gnu99 -Iinclude -I. fractal.c jsmn.c libp2p_sha256.c mbedtls_sha256.c fractal_remote.c -o '$REMOTE_DIR/packetize-remote'
export IPFS_PATH='$REMOTE_DIR/repo'
[ -f \"\$IPFS_PATH/config\" ] || '$REMOTE_CIPFS' init >/dev/null
python3 - \"\$IPFS_PATH/config\" '$API_PORT' '$SWARM_PORT' '$GW_PORT' <<'PYEOF'
import json, sys
p, api, sw, gw = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4])
c = json.load(open(p))
c['Bootstrap'] = []
c['Addresses']['API'] = f'/ip4/127.0.0.1/tcp/{api}'
c['Addresses']['Swarm'] = [f'/ip4/0.0.0.0/tcp/{sw}']
c['Addresses']['Gateway'] = f'/ip4/0.0.0.0/tcp/{gw}'
c.setdefault('Discovery', {}).setdefault('MDNS', {})['Enabled'] = False
json.dump(c, open(p, 'w'), indent=2)
PYEOF
nohup '$REMOTE_CIPFS' daemon > '$REMOTE_DIR/daemon.log' 2>&1 &
echo \$! > '$REMOTE_DIR/daemon.pid'
for _ in \$(seq 1 20); do curl -fsS -m 2 -X POST http://127.0.0.1:$API_PORT/api/v0/id >/dev/null 2>&1 && break; sleep 0.5; done
T0=\$(date +%s%3N)
ROOT=\$(IPFS_PATH='$REMOTE_DIR/repo' '$REMOTE_CIPFS' add -r '$REMOTE_DIR/tree' 2>&1 | awk '\$NF == \"tree\" {print \$2}' | tail -n 1)
T1=\$(date +%s%3N)
[ -n \"\$ROOT\" ] || { echo 'add -r failed' >&2; exit 1; }
echo \"\$ROOT \$((T1 - T0))\" > '$REMOTE_DIR/root.txt'
T2=\$(date +%s%3N)
'$REMOTE_DIR/packetize-remote' packetize '$REMOTE_DIR/tree.tar' --out-dir '$REMOTE_DIR/pack' --leaf-size 65536
T3=\$(date +%s%3N)
echo \$((T3 - T2)) > '$REMOTE_DIR/pack-ms.txt'
python3 - '$REMOTE_DIR/pack/manifest.json' '$REMOTE_DIR/pack/slices' '$API_PORT' '$REMOTE_DIR/stats.json' <<'PYEOF'
import concurrent.futures, json, os, subprocess, sys
mpath, sdir, api, stats_path = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4]
m = json.load(open(mpath))
by_id = {s['id']: s for s in m['slices']}
keep, skip = [], []
pair_idx = 0
for s in m['slices']:
    if not s['left']:
        continue
    l, r = by_id[s['left']], by_id[s['right']]
    if l['left'] or r['left']:
        continue
    if pair_idx % 3 != 1:
        skip.append(l)
        keep.extend([r, by_id[s['parity']]])
    else:
        keep.extend([l, r])
    pair_idx += 1
def put(s):
    p = os.path.join(sdir, s['id'] + '.bin')
    resp = subprocess.check_output(['curl', '-fsS', '-m', '15', '-X', 'POST', '--data-binary', '@' + p,
                                    f'http://127.0.0.1:{api}/api/v0/block/put'], text=True)
    assert json.loads(resp)['Key'], resp
t0 = __import__('time').time()
with concurrent.futures.ThreadPoolExecutor(max_workers=8) as ex:
    list(ex.map(put, keep))
put_ms = int((__import__('time').time() - t0) * 1000)
json.dump({'kept': [s['id'] for s in keep], 'skipped': [s['id'] for s in skip], 'put_ms': put_ms}, open(stats_path, 'w'))
print(f'syd1 stored {len(keep)} surviving raw slices via block/put in {put_ms} ms ({len(skip)} leaves withheld)')
PYEOF
"
read -r ROOT ADD_MS < <(ssh -o ConnectTimeout=8 "$DROPLET_SSH" "cat '$REMOTE_DIR/root.txt'")
PACK_MS=$(ssh -o ConnectTimeout=8 "$DROPLET_SSH" "cat '$REMOTE_DIR/pack-ms.txt'")
scp -q -o ConnectTimeout=8 "$DROPLET_SSH:$REMOTE_DIR/pack/manifest.json" "$WORK/manifest.json"
scp -q -o ConnectTimeout=8 "$DROPLET_SSH:$REMOTE_DIR/stats.json" "$WORK/stats.json"
echo "syd1 IPFS add -r: ${ADD_MS} ms (root $ROOT) | Fractal packetize: ${PACK_MS} ms"

echo "== A. IPFS gateway WAN fetch (64 files, 32 MiB)"
T0=$(now_ms)
python3 - "$ROOT" "$DROPLET_HOST" "$GW_PORT" "$WORK/ipfs-fetch" <<'PYEOF'
import concurrent.futures, os, subprocess, sys
root, host, port, outdir = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4]
os.makedirs(outdir, exist_ok=True)
def get_one(df):
    d, f = df
    rel = f'dir_{d:02d}/file_{f:02d}.bin'
    dst = os.path.join(outdir, rel)
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    subprocess.run(['curl', '-fsSL', '--max-time', '60', f'http://{host}:{port}/ipfs/{root}/{rel}', '-o', dst], check=True)
with concurrent.futures.ThreadPoolExecutor(max_workers=8) as ex:
    list(ex.map(get_one, [(d, f) for d in range(8) for f in range(8)]))
PYEOF
T1=$(now_ms)
IPFS_FETCH_MS=$((T1 - T0))
diff -rq "$WORK/tree" "$WORK/ipfs-fetch" >/dev/null || { echo "FAIL: IPFS fetched tree differs"; exit 1; }

echo "== B. Fractal surviving-slice WAN fetch + local XOR repair"
mkdir -p "$WORK/slices"
T0=$(now_ms)
python3 - "$WORK/manifest.json" "$WORK/stats.json" "$WORK/slices" "$DROPLET_HOST" "$GW_PORT" <<'PYEOF'
import base64, concurrent.futures, json, os, subprocess, sys
m, keep, outdir, host, port = json.load(open(sys.argv[1])), set(json.load(open(sys.argv[2]))['kept']), sys.argv[3], sys.argv[4], sys.argv[5]
def get_one(s):
    sid = s['id']
    mh = bytes([0x01, 0x55, 0x12, 0x20]) + bytes.fromhex(s['sha256'])
    cid = 'b' + base64.b32encode(mh).decode().lower().rstrip('=')
    dst = os.path.join(outdir, sid + '.bin')
    subprocess.run(['curl', '-fsSL', '--max-time', '60', f'http://{host}:{port}/ipfs/{cid}', '-o', dst], check=True)
leaves = [s for s in m['slices'] if not s['left'] and s['stored_length'] <= m['leaf_size'] and s['id'] in keep]
with concurrent.futures.ThreadPoolExecutor(max_workers=8) as ex:
    list(ex.map(get_one, leaves))
PYEOF
T1=$(now_ms)
FRACTAL_FETCH_MS=$((T1 - T0))
T0=$(now_ms)
"$IPFS_BIN" fractal reconstruct "$WORK/manifest.json" --slices "$WORK/slices" --out "$WORK/rebuilt.tar" >/dev/null
T1=$(now_ms)
FRACTAL_REPAIR_MS=$((T1 - T0))
GOT_TAR_SHA=$(shasum -a 256 "$WORK/rebuilt.tar" | awk '{print $1}')
[ "$GOT_TAR_SHA" = "$WANT_TAR_SHA" ] || { echo "FAIL: rebuilt tar sha256 mismatch"; exit 1; }

echo "== C. Missing-block comparison"
ABSENT_CID=$(python3 -c "import base64; print('b' + base64.b32encode(bytes([1,0x55,0x12,0x20]) + bytes(32)).decode().lower().rstrip('='))")
T0=$(now_ms)
curl -fsS -m 8 "http://$DROPLET_HOST:$GW_PORT/ipfs/$ABSENT_CID" -o /dev/null 2>/dev/null || true
T1=$(now_ms)
MISSING_IPFS_MS=$((T1 - T0))

TOTAL_SLICES=$(python3 -c "import json; m=json.load(open('$WORK/manifest.json')); print(sum(1 for s in m['slices'] if not s['left'] and s['stored_length'] <= m['leaf_size']))")
FETCHED_SLICES=$(ls "$WORK/slices" | wc -l | tr -d ' ')
FETCHED_MIB=$(python3 -c "import os; d='$WORK/slices'; print(f'{sum(os.path.getsize(os.path.join(d, f)) for f in os.listdir(d)) / 1048576:.2f}')")
SKIPPED_COUNT=$(python3 -c "import json; print(len(json.load(open('$WORK/stats.json'))['skipped']))")
echo ""
echo "================ MM/MR 32 MiB FOLDER BENCHMARK (BPro <-> syd1 WAN) ================"
echo "IPFS add -r (syd1)            : ${ADD_MS} ms"
echo "Fractal packetize (syd1)      : ${PACK_MS} ms"
echo "IPFS full fetch (64 files)    : ${IPFS_FETCH_MS} ms (32.00 MiB WAN, 100% blocks)"
echo "Fractal slice fetch           : ${FRACTAL_FETCH_MS} ms (${FETCHED_SLICES}/${TOTAL_SLICES} base slices, ${FETCHED_MIB} MiB WAN)"
echo "Fractal local XOR repair      : ${FRACTAL_REPAIR_MS} ms (rebuilt ${SKIPPED_COUNT} withheld leaves (1/3), exact SHA-256)"
echo "IPFS absent-CID wait (8s cap) : ${MISSING_IPFS_MS} ms (fails without another provider)"
echo "Fractal missing-leaf recovery : ${FRACTAL_REPAIR_MS} ms (0 network round trips)"
echo "Note: the c-ipfs gateway sends 'Connection: close' (core/api.c), so each of the"
echo "64 file GETs vs ${FETCHED_SLICES} slice GETs pays a separate WAN TCP handshake."
echo "==================================================================================="
echo "ALL FRACTAL BENCHMARK CHECKS PASSED"
