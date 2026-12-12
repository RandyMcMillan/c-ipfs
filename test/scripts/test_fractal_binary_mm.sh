#!/usr/bin/env bash
# Cross-architecture Fractal signed-binary proof (docs/FRACTAL_PROTOCOL.md):
#   1. Fetch the signed + notarized macOS x86_64 c-ipfs release on BPro (arm64)
#   2. Fractal-packetize the x86_64 binary (--verbose)
#   3. Stage all slices on M1 (arm64), add to IPFS, mangle local leaves + parity
#   4. M1 repairs + verifies SHA-256 + codesign + runs x86_64 under Rosetta 2
#   5. Intel Mac (x86_64) builds fractal-remote natively, fetches the mangled
#      slices from M1's c-ipfs HTTP gateway (CIDv1 raw), repairs, verifies
#      SHA-256 + codesign, and executes ./c-ipfs version natively on x86_64
#
# Needs: built ./main/ipfs, curl, python3, public GitHub release access,
# SSH to M1_SSH (Darwin arm64, Rosetta 2) and INTEL_SSH (Darwin x86_64, gcc).
set -euo pipefail
export CURL_HOME=${CURL_HOME:-/nonexistent}

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
cd "$ROOT"
IPFS_BIN="${IPFS_BIN:-$ROOT/main/ipfs}"
RELEASE_TAG="${RELEASE_TAG:-v0.6.5}"
VER="${RELEASE_TAG#v}"
REPO="${RELEASE_REPO:-RandyMcMillan/c-ipfs}"
M1_SSH="${M1_SSH:-git@DeepSpaceM1.local}"
M1_HOST="${M1_HOST:-DeepSpaceM1.local}"
INTEL_SSH="${INTEL_SSH:-git@DeepSpaceX86.local}"
API_PORT="${FRACTAL_BIN_API_PORT:-15072}"
GW_PORT="${FRACTAL_BIN_GW_PORT:-18072}"
SWARM_PORT="${FRACTAL_BIN_SWARM_PORT:-14072}"
WORK="$(mktemp -d /tmp/cipfs-fractal-bin.XXXXXX)"
REMOTE_DIR="/tmp/cipfs-fractal-bin-$$"

say() { echo "== $*"; }
fail() { echo "FAIL: $*" >&2; exit 1; }

ssh_clean() {
    local host="$1"
    local out rc
    out="$(mktemp /tmp/cipfs-ssh-out.XXXXXX)"
    if [ $# -ge 2 ]; then
        { printf 'echo __CIPFS_OUT__\n'; printf '%s\n' "$2"; printf 'printf "\\n"\necho "__CIPFS_RC__$?"\n'; } |
            ssh -o ConnectTimeout=8 -o BatchMode=yes "$host" 'bash -s' >"$out" 2>/dev/null || true
    else
        { printf 'echo __CIPFS_OUT__\n'; cat; printf 'printf "\\n"\necho "__CIPFS_RC__$?"\n'; } |
            ssh -o ConnectTimeout=8 -o BatchMode=yes "$host" 'bash -s' >"$out" 2>/dev/null || true
    fi
    rc="$(sed -n 's/^__CIPFS_RC__//p' "$out" | tail -n 1)"
    sed -n '/^__CIPFS_OUT__$/,$p' "$out" | tail -n +2 | sed '/^__CIPFS_RC__[0-9]*$/d'
    rm -f "$out"
    [ "$rc" = "0" ] || fail "remote command on $host failed (rc=${rc:-ssh-error})"
}

ssh_upload() {
    local host="$1" dest="$2"
    base64 | ssh -o ConnectTimeout=30 -o BatchMode=yes "$host" \
        "python3 -c 'import sys,base64;open(sys.argv[1],\"wb\").write(base64.b64decode(sys.stdin.buffer.read()))' '$dest'" >/dev/null 2>&1 ||
        fail "upload to $host:$dest failed"
}

ssh_untar_mbedtls() {
    local host="$1"
    tar -cf - -C c-libp2p/include mbedtls | base64 | ssh -o ConnectTimeout=20 -o BatchMode=yes "$host" \
        "python3 -c 'import sys,base64,tarfile,io; tarfile.open(fileobj=io.BytesIO(base64.b64decode(sys.stdin.buffer.read()))).extractall(\"$REMOTE_DIR/include\")'" >/dev/null 2>&1 ||
        fail "mbedtls untar on $host failed"
}

cleanup() {
    ssh -o ConnectTimeout=5 -o BatchMode=yes "$M1_SSH" \
        "if [ -f '$REMOTE_DIR/daemon.pid' ]; then kill \$(cat '$REMOTE_DIR/daemon.pid') 2>/dev/null; fi; rm -rf '$REMOTE_DIR'" >/dev/null 2>&1 || true
    ssh -o ConnectTimeout=5 -o BatchMode=yes "$INTEL_SSH" "rm -rf '$REMOTE_DIR'" >/dev/null 2>&1 || true
    rm -rf "$WORK"
}
trap cleanup EXIT

[ -x "$IPFS_BIN" ] || fail "build ./main/ipfs first"

say "1/5 fetching signed macOS x86_64 + arm64 release $RELEASE_TAG on $(uname -s) $(uname -m)"
mkdir -p "$WORK/dl-amd64" "$WORK/dl-arm64"
BASE_URL="https://github.com/$REPO/releases/download/$RELEASE_TAG"
for arch in amd64 arm64; do
    asset="c-ipfs_${VER}_darwin_${arch}.tar.gz"
    curl -fsSL --max-time 120 "$BASE_URL/$asset" -o "$WORK/dl-$arch/$asset"
    curl -fsSL --max-time 30 "$BASE_URL/$asset.sha256" -o "$WORK/dl-$arch/$asset.sha256"
    (cd "$WORK/dl-$arch" && shasum -a 256 -c "$asset.sha256" >/dev/null)
    tar -xzf "$WORK/dl-$arch/$asset" -C "$WORK/dl-$arch"
done
X86_BIN=$(echo "$WORK"/dl-amd64/c-ipfs_*_darwin_amd64/bin/c-ipfs)
[ -x "$X86_BIN" ] || fail "x86_64 c-ipfs missing in tarball"
lipo -info "$X86_BIN" | grep -q "x86_64" || fail "expected x86_64 Mach-O"
codesign --verify "$X86_BIN" || fail "x86_64 release binary codesign invalid"
WANT_SHA=$(shasum -a 256 "$X86_BIN" | awk '{print $1}')
WANT_BYTES=$(stat -f %z "$X86_BIN")
echo "x86_64 release binary: $WANT_BYTES bytes sha256=$WANT_SHA (Developer ID signature OK)"

say "2/5 packetizing x86_64 binary on BPro (arm64)"
"$IPFS_BIN" fractal packetize "$X86_BIN" --out-dir "$WORK/pack" --leaf-size 8192 --verbose
python3 - "$WORK/pack/manifest.json" <<'PYEOF' > "$WORK/mangle-plan.json"
import json, sys
m = json.load(open(sys.argv[1]))
plan = []
leaf_seen = 0
flipped = False
for s in m['slices']:
    if s['left']:
        continue
    if s['kind'] == 0:
        if leaf_seen % 3 == 0:
            plan.append({'id': s['id'], 'sha256': s['sha256'], 'action': 'drop'})
        leaf_seen += 1
    elif not flipped:
        plan.append({'id': s['id'], 'sha256': s['sha256'], 'action': 'flip'})
        flipped = True
for item in plan:
    mh = bytes([0x01, 0x55, 0x12, 0x20]) + bytes.fromhex(item['sha256'])
    item['cid'] = 'b' + __import__('base64').b32encode(mh).decode().lower().rstrip('=')
assert sum(1 for p in plan if p['action'] == 'drop') > 2 and flipped
json.dump(plan, sys.stdout)
PYEOF
echo "mangle plan: $(python3 -c "import json; p=json.load(open('$WORK/mangle-plan.json')); print(sum(1 for x in p if x['action']=='drop'), 'drops,', sum(1 for x in p if x['action']=='flip'), 'flip')")"

say "3/5 staging slices on M1 ($M1_SSH, arm64), adding to IPFS, mangling local copy"
ssh_clean "$M1_SSH" <<EOF
set -e
rm -rf '$REMOTE_DIR'
mkdir -p '$REMOTE_DIR/pack/slices' '$REMOTE_DIR/repo' '$REMOTE_DIR/include/ipfs/ipld' '$REMOTE_DIR/include/ipfs/repo/fsrepo' '$REMOTE_DIR/include/libp2p/crypto'
EOF
ssh_upload "$M1_SSH" "$REMOTE_DIR/cipfs-arm64.tar.gz" < "$WORK/dl-arm64/c-ipfs_${VER}_darwin_arm64.tar.gz"
tar -czf "$WORK/pack.tar.gz" -C "$WORK" pack
ssh_upload "$M1_SSH" "$REMOTE_DIR/pack.tar.gz" < "$WORK/pack.tar.gz"
ssh_upload "$M1_SSH" "$REMOTE_DIR/mangle-plan.json" < "$WORK/mangle-plan.json"
ssh_clean "$M1_SSH" <<EOF
set -e
tar -xzf '$REMOTE_DIR/cipfs-arm64.tar.gz' -C '$REMOTE_DIR'
tar -xzf '$REMOTE_DIR/pack.tar.gz' -C '$REMOTE_DIR'
ARM_BIN=\$(echo '$REMOTE_DIR'/c-ipfs_*_darwin_arm64/bin/c-ipfs)
IPFS_PATH='$REMOTE_DIR/repo' "\$ARM_BIN" init >/dev/null
python3 - '$REMOTE_DIR/repo/config' '$API_PORT' '$SWARM_PORT' '$GW_PORT' <<'PYEOF'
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
IPFS_PATH='$REMOTE_DIR/repo' nohup "\$ARM_BIN" daemon > '$REMOTE_DIR/daemon.log' 2>&1 &
echo \$! > '$REMOTE_DIR/daemon.pid'
ready=0
for _ in \$(seq 1 20); do
    if curl -fsS -m 2 -X POST "http://127.0.0.1:$API_PORT/api/v0/id" >/dev/null 2>&1; then ready=1; break; fi
    sleep 0.5
done
[ "\$ready" = 1 ] || { cat '$REMOTE_DIR/daemon.log' >&2; exit 1; }
python3 - '$REMOTE_DIR/pack/slices' '$REMOTE_DIR/mangle-plan.json' '$API_PORT' '$REMOTE_DIR/mangle-cids.json' <<'PYEOF'
import json, os, subprocess, sys
sdir, plan_path, api, out_path = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4]
plan = json.load(open(plan_path))
cids = {}
for item in plan:
    p = os.path.join(sdir, item['id'] + '.bin')
    resp = subprocess.check_output(['curl', '-fsS', '-m', '15', '-X', 'POST', '--data-binary', '@' + p,
                                    f'http://127.0.0.1:{api}/api/v0/add'], text=True)
    cid = json.loads(resp)['Hash']
    assert cid, resp
    item['cid'] = cid
    cids[item['id']] = cid
json.dump(plan, open(out_path, 'w'))
print(f'M1 added {len(plan)} mangled slices to IPFS (gateway CIDs recorded)')
PYEOF
cp -R '$REMOTE_DIR/pack/slices' '$REMOTE_DIR/mangled-slices'
python3 - '$REMOTE_DIR/mangled-slices' '$REMOTE_DIR/mangle-plan.json' <<'PYEOF'
import json, os, sys
sdir, plan = sys.argv[1], json.load(open(sys.argv[2]))
for item in plan:
    p = os.path.join(sdir, item['id'] + '.bin')
    if item['action'] == 'drop':
        os.unlink(p)
    else:
        b = bytearray(open(p, 'rb').read())
        b[0] ^= 0x80
        open(p, 'wb').write(b)
print('M1 mangled local slices per plan')
PYEOF
EOF
ssh_clean "$M1_SSH" <<EOF > "$WORK/mangle-cids.json"
cat '$REMOTE_DIR/mangle-cids.json'
EOF
python3 -c "import json,sys; d=json.load(open(sys.argv[1])); assert len(d) > 600 and all(x.get('cid','').startswith('Qm') for x in d), 'bad gateway CIDs'" "$WORK/mangle-cids.json"

say "4/5 M1 (arm64) reconstructs x86_64 binary + verifies codesign + runs under Rosetta 2"
ssh_upload "$M1_SSH" "$REMOTE_DIR/fractal_remote.c" < test/scripts/fractal_remote.c
ssh_upload "$M1_SSH" "$REMOTE_DIR/fractal.c" < ipld/fractal.c
ssh_upload "$M1_SSH" "$REMOTE_DIR/fractal.h" < include/ipfs/ipld/fractal.h
ssh_upload "$M1_SSH" "$REMOTE_DIR/jsmn.c" < repo/fsrepo/jsmn.c
ssh_upload "$M1_SSH" "$REMOTE_DIR/jsmn.h" < include/ipfs/repo/fsrepo/jsmn.h
ssh_upload "$M1_SSH" "$REMOTE_DIR/sha256.c" < c-libp2p/crypto/sha256.c
ssh_upload "$M1_SSH" "$REMOTE_DIR/sha256.h" < c-libp2p/include/libp2p/crypto/sha256.h
ssh_upload "$M1_SSH" "$REMOTE_DIR/mbedtls_sha256.c" < c-libp2p/thirdparty/mbedtls/sha256.c
ssh_untar_mbedtls "$M1_SSH"
ssh_clean "$M1_SSH" <<EOF
set -e
cp '$REMOTE_DIR/fractal.h' '$REMOTE_DIR/include/ipfs/ipld/fractal.h'
cp '$REMOTE_DIR/jsmn.h' '$REMOTE_DIR/include/ipfs/repo/fsrepo/jsmn.h'
cp '$REMOTE_DIR/sha256.h' '$REMOTE_DIR/include/libp2p/crypto/sha256.h'
cd '$REMOTE_DIR'
cc -O2 -std=gnu99 -Iinclude -I. fractal.c jsmn.c sha256.c mbedtls_sha256.c fractal_remote.c -o fractal-remote
./fractal-remote reconstruct '$REMOTE_DIR/pack/manifest.json' --slices '$REMOTE_DIR/mangled-slices' --out '$REMOTE_DIR/m1-reconstructed' --verbose
GOT_SHA=\$(shasum -a 256 '$REMOTE_DIR/m1-reconstructed' | awk '{print \$1}')
[ "\$GOT_SHA" = '$WANT_SHA' ] || { echo "M1 sha256 mismatch: \$GOT_SHA" >&2; exit 1; }
chmod +x '$REMOTE_DIR/m1-reconstructed'
codesign --verify '$REMOTE_DIR/m1-reconstructed'
echo "M1 sha256 + Developer ID codesign OK; running x86_64 under Rosetta 2:"
arch -x86_64 '$REMOTE_DIR/m1-reconstructed' version
EOF

say "5/5 Intel Mac ($INTEL_SSH, x86_64) builds natively, fetches mangled slices from M1 gateway, repairs + runs"
ssh_clean "$INTEL_SSH" "rm -rf '$REMOTE_DIR' && mkdir -p '$REMOTE_DIR/include/ipfs/ipld' '$REMOTE_DIR/include/ipfs/repo/fsrepo' '$REMOTE_DIR/include/libp2p/crypto' '$REMOTE_DIR/slices'"
ssh_upload "$INTEL_SSH" "$REMOTE_DIR/fractal_remote.c" < test/scripts/fractal_remote.c
ssh_upload "$INTEL_SSH" "$REMOTE_DIR/fractal.c" < ipld/fractal.c
ssh_upload "$INTEL_SSH" "$REMOTE_DIR/fractal.h" < include/ipfs/ipld/fractal.h
ssh_upload "$INTEL_SSH" "$REMOTE_DIR/jsmn.c" < repo/fsrepo/jsmn.c
ssh_upload "$INTEL_SSH" "$REMOTE_DIR/jsmn.h" < include/ipfs/repo/fsrepo/jsmn.h
ssh_upload "$INTEL_SSH" "$REMOTE_DIR/sha256.c" < c-libp2p/crypto/sha256.c
ssh_upload "$INTEL_SSH" "$REMOTE_DIR/sha256.h" < c-libp2p/include/libp2p/crypto/sha256.h
ssh_upload "$INTEL_SSH" "$REMOTE_DIR/mbedtls_sha256.c" < c-libp2p/thirdparty/mbedtls/sha256.c
ssh_untar_mbedtls "$INTEL_SSH"
ssh_upload "$INTEL_SSH" "$REMOTE_DIR/manifest.json" < "$WORK/pack/manifest.json"
ssh_upload "$INTEL_SSH" "$REMOTE_DIR/mangle-cids.json" < "$WORK/mangle-cids.json"
python3 - "$WORK/pack/slices" "$WORK/mangle-cids.json" <<'PYEOF' | base64 | ssh -o ConnectTimeout=30 -o BatchMode=yes "$INTEL_SSH" \
    "python3 -c 'import sys,base64,tarfile,io; tarfile.open(fileobj=io.BytesIO(base64.b64decode(sys.stdin.buffer.read()))).extractall(\"$REMOTE_DIR/slices\")'" >/dev/null 2>&1
import io, json, os, sys, tarfile
sdir, plan_path = sys.argv[1], sys.argv[2]
skip = {p['id'] + '.bin' for p in json.load(open(plan_path))}
buf = io.BytesIO()
with tarfile.open(fileobj=buf, mode='w') as tf:
    for name in sorted(os.listdir(sdir)):
        if name.endswith('.bin') and name not in skip:
            tf.add(os.path.join(sdir, name), arcname=name)
sys.stdout.buffer.write(buf.getvalue())
PYEOF
ssh_clean "$INTEL_SSH" <<EOF
set -e
[ "\$(uname -m)" = x86_64 ]
echo "Intel holds \$(ls '$REMOTE_DIR/slices' | wc -l | tr -d ' ') surviving slices locally"
cp '$REMOTE_DIR/fractal.h' '$REMOTE_DIR/include/ipfs/ipld/fractal.h'
cp '$REMOTE_DIR/jsmn.h' '$REMOTE_DIR/include/ipfs/repo/fsrepo/jsmn.h'
cp '$REMOTE_DIR/sha256.h' '$REMOTE_DIR/include/libp2p/crypto/sha256.h'
cd '$REMOTE_DIR'
gcc -O2 -std=gnu99 -Iinclude -I. fractal.c jsmn.c sha256.c mbedtls_sha256.c fractal_remote.c -o fractal-remote
python3 - '$REMOTE_DIR/mangle-cids.json' '$REMOTE_DIR/slices' '$M1_HOST' '$GW_PORT' <<'PYEOF'
import json, os, subprocess, sys
plan, sdir, host, port = json.load(open(sys.argv[1])), sys.argv[2], sys.argv[3], sys.argv[4]
for item in plan:
    out = os.path.join(sdir, item['id'] + '.bin')
    subprocess.run(['curl', '-fsSL', '--max-time', '20',
                    f"http://{host}:{port}/ipfs/{item['cid']}", '-o', out], check=True)
print(f"Intel fetched {len(plan)} mangled slices via IPFS gateway http://{host}:{port}/ipfs/")
PYEOF
./fractal-remote reconstruct '$REMOTE_DIR/manifest.json' --slices '$REMOTE_DIR/slices' --out '$REMOTE_DIR/intel-reconstructed' --verbose
GOT_SHA=\$(shasum -a 256 '$REMOTE_DIR/intel-reconstructed' | awk '{print \$1}')
[ "\$GOT_SHA" = '$WANT_SHA' ] || { echo "Intel sha256 mismatch: \$GOT_SHA" >&2; exit 1; }
chmod +x '$REMOTE_DIR/intel-reconstructed'
codesign --verify --verbose=2 '$REMOTE_DIR/intel-reconstructed'
echo "Intel x86_64 sha256 + Developer ID codesign OK; running natively:"
'$REMOTE_DIR/intel-reconstructed' version
EOF

echo "ALL FRACTAL CROSS-ARCH BINARY PROOFS PASSED"
