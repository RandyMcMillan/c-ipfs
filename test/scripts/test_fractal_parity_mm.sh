#!/usr/bin/env bash
# Multi-machine / multi-arch / multi-protocol Fractal XOR-parity gate.
#
#   1. Local arm64 mangled-slice reconstruction (drop 1-of-2 per pair + bit-flip parity)
#   2. Native Linux x86_64 build + mangled reconstruction on syd1 (SSH)
#   3. Cross-machine slice recovery over syd1's c-ipfs HTTP gateway (:18099)
#   4. Slice exchange over Nostr relay (ws://209.38.92.146:7777, kind 39079)
#   5. Negative control: 1 surviving slice cannot reconstruct
#
# Every positive leg clones the reconstructed git bundle, runs `git fsck
# --strict`, and asserts HEAD == the original commit SHA.
#
# Needs: built ./main/ipfs, ssh access to DROPLET_SSH, network.
set -euo pipefail
export CURL_HOME=${CURL_HOME:-/nonexistent}

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
cd "$ROOT"
IPFS_BIN="${IPFS_BIN:-$ROOT/main/ipfs}"
DROPLET_SSH="${DROPLET_SSH:-root@209.38.92.146}"
DROPLET_HOST="${DROPLET_HOST:-209.38.92.146}"
REMOTE_CIPFS="${REMOTE_CIPFS:-/opt/c-ipfs/current/bin/c-ipfs}"
DM_RELAY="${DM_RELAY:-ws://209.38.92.146:7777}"
GW_PORT="${FRACTAL_GW_PORT:-18099}"
API_PORT="${FRACTAL_API_PORT:-15099}"
SWARM_PORT="${FRACTAL_SWARM_PORT:-14099}"
WORK="$(mktemp -d /tmp/cipfs-fractal-mm.XXXXXX)"
REMOTE_DIR="/tmp/cipfs-fractal-mm-$$"

cleanup() {
    ssh -o ConnectTimeout=8 "$DROPLET_SSH" "for pid in \$(pgrep -x c-ipfs); do if tr '\\0' '\\n' < /proc/\$pid/environ 2>/dev/null | grep -q '^IPFS_PATH=$REMOTE_DIR'; then kill \$pid; fi; done; rm -rf '$REMOTE_DIR'" >/dev/null 2>&1 || true
    rm -rf "$WORK"
}
trap cleanup EXIT

say() { echo "== $*"; }
fail() { echo "FAIL: $*" >&2; exit 1; }

verify_git_bundle() { # bundle, workdir, expected_head
    local bundle="$1" vdir="$2" want="$3"
    [ -s "$bundle" ] || fail "empty bundle $bundle"
    git clone -q "$bundle" "$vdir/clone" 2>/dev/null || fail "git clone $bundle"
    git -C "$vdir/clone" fsck --strict >/dev/null 2>&1 || fail "git fsck --strict $bundle"
    local got
    got=$(git -C "$vdir/clone" rev-parse HEAD)
    [ "$got" = "$want" ] || fail "HEAD mismatch: got $got want $want"
}

mangle_slices() { # slices_dir manifest_json
    python3 - "$1" "$2" <<'PYEOF'
import json, os, sys
sdir, mpath = sys.argv[1], sys.argv[2]
m = json.load(open(mpath))
dropped = 0
flipped = 0
for s in m['slices']:
    if s['left']:
        lpath = os.path.join(sdir, s['left'] + '.bin')
        if os.path.exists(lpath):
            os.unlink(lpath)
            dropped += 1
    if s['parity'] and flipped == 0:
        ppath = os.path.join(sdir, s['parity'] + '.bin')
        if os.path.exists(ppath):
            b = bytearray(open(ppath, 'rb').read())
            if b:
                b[0] ^= 0x80
                open(ppath, 'wb').write(b)
                flipped += 1
assert dropped > 0, "nothing dropped"
print(f"mangled: dropped={dropped} flipped={flipped}")
PYEOF
}

say "building git fixture + packetizing on $(uname -s) $(uname -m)"
mkdir -p "$WORK/src"
git -C "$WORK/src" init -q
git -C "$WORK/src" config user.email "fractal@test"
git -C "$WORK/src" config user.name "Fractal Test"
python3 - "$WORK/src" <<'PYEOF'
import os, sys
root = sys.argv[1]
with open(os.path.join(root, 'README.md'), 'w') as f:
    f.write('# fractal parity fixture\n' + ('line of text\n' * 500))
import random
with open(os.path.join(root, 'blob.bin'), 'wb') as f:
    f.write(random.Random(42).randbytes(180000))
PYEOF
git -C "$WORK/src" add .
git -C "$WORK/src" commit -qm "initial fixture"
git -C "$WORK/src" checkout -qb side
echo "side branch" >> "$WORK/src/README.md"
git -C "$WORK/src" commit -qam "side commit"
git -C "$WORK/src" checkout -q master 2>/dev/null || git -C "$WORK/src" checkout -q main
HEAD_SHA=$(git -C "$WORK/src" rev-parse HEAD)
git -C "$WORK/src" bundle create "$WORK/repo.bundle" --all >/dev/null 2>&1

"$IPFS_BIN" fractal packetize "$WORK/repo.bundle" --out-dir "$WORK/pack" --leaf-size 2048 >/dev/null

say "leg 1: local mangled-slice reconstruction"
cp -R "$WORK/pack/slices" "$WORK/local-slices"
mangle_slices "$WORK/local-slices" "$WORK/pack/manifest.json"
"$IPFS_BIN" fractal reconstruct "$WORK/pack/manifest.json" --slices "$WORK/local-slices" --out "$WORK/local-reconstructed.bundle" >/dev/null
cmp -s "$WORK/repo.bundle" "$WORK/local-reconstructed.bundle" || fail "local bundle bytes differ"
verify_git_bundle "$WORK/local-reconstructed.bundle" "$WORK/local-verify" "$HEAD_SHA"
echo "ok: local arm64 parity reconstruction + git fsck --strict"

say "leg 2: native Linux x86_64 build + mangled reconstruction on $DROPLET_SSH"
ssh -o ConnectTimeout=8 "$DROPLET_SSH" "rm -rf '$REMOTE_DIR' && mkdir -p '$REMOTE_DIR/src/include/ipfs/ipld' '$REMOTE_DIR/src/include/ipfs/repo/fsrepo' '$REMOTE_DIR/src/include/libp2p/crypto'"
ssh -o ConnectTimeout=8 "$DROPLET_SSH" "cat > '$REMOTE_DIR/src/fractal.c'" < ipld/fractal.c
ssh -o ConnectTimeout=8 "$DROPLET_SSH" "cat > '$REMOTE_DIR/src/jsmn.c'" < repo/fsrepo/jsmn.c
ssh -o ConnectTimeout=8 "$DROPLET_SSH" "cat > '$REMOTE_DIR/src/libp2p_sha256.c'" < c-libp2p/crypto/sha256.c
ssh -o ConnectTimeout=8 "$DROPLET_SSH" "cat > '$REMOTE_DIR/src/mbedtls_sha256.c'" < c-libp2p/thirdparty/mbedtls/sha256.c
ssh -o ConnectTimeout=8 "$DROPLET_SSH" "cat > '$REMOTE_DIR/src/include/ipfs/ipld/fractal.h'" < include/ipfs/ipld/fractal.h
ssh -o ConnectTimeout=8 "$DROPLET_SSH" "cat > '$REMOTE_DIR/src/include/ipfs/repo/fsrepo/jsmn.h'" < include/ipfs/repo/fsrepo/jsmn.h
ssh -o ConnectTimeout=8 "$DROPLET_SSH" "cat > '$REMOTE_DIR/src/include/libp2p/crypto/sha256.h'" < c-libp2p/include/libp2p/crypto/sha256.h
tar -cf - -C c-libp2p/include mbedtls | ssh -o ConnectTimeout=8 "$DROPLET_SSH" "tar -xf - -C '$REMOTE_DIR/src/include'"
ssh -o ConnectTimeout=8 "$DROPLET_SSH" "cat > '$REMOTE_DIR/src/fractal_main.c'" <<'EOF'
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <errno.h>
#include "ipfs/ipld/fractal.h"

int os_mkdir(char* dir) {
    char* tmp = strdup(dir);
    if (!tmp) return 0;
    for (char* p = tmp + 1; *p; p++) {
        if (*p == '/') { *p = 0; mkdir(tmp, 0700); *p = '/'; }
    }
    int ok = mkdir(tmp, 0700) == 0 || errno == EEXIST;
    free(tmp);
    return ok;
}

static int read_file(const char* p, unsigned char** out, size_t* n) {
    FILE* f = fopen(p, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0) { fclose(f); return 0; }
    *out = malloc((size_t)sz + 1);
    *n = fread(*out, 1, (size_t)sz, f);
    (*out)[*n] = 0;
    fclose(f);
    return 1;
}

int main(int argc, char** argv) {
    if (argc != 7 || strcmp(argv[1], "reconstruct") != 0) {
        fprintf(stderr, "usage: %s reconstruct <manifest> --slices <dir> --out <out>\n", argv[0]);
        return 2;
    }
    unsigned char* j = NULL;
    size_t jn = 0;
    if (!read_file(argv[2], &j, &jn)) return 2;
    struct IpfsFractalManifest* m = NULL;
    if (!ipfs_fractal_manifest_from_json((char*)j, &m)) { free(j); return 2; }
    free(j);
    char sp[1024];
    for (size_t i = 0; i < m->slice_count; i++) {
        struct IpfsFractalSlice* s = &m->slices[i];
        if (strchr(s->id, '/') || strchr(s->id, '\\')) continue;
        snprintf(sp, sizeof(sp), "%s/%s.bin", argv[4], s->id);
        unsigned char* sd = NULL;
        size_t sn = 0;
        if (read_file(sp, &sd, &sn)) { s->data = sd; s->data_len = sn; s->present = 1; }
    }
    int ok = ipfs_fractal_repair(m);
    struct IpfsFractalSlice* root = ipfs_fractal_find_slice(m, m->root_id);
    if (!ok || !root) { ipfs_fractal_manifest_free(m); return 1; }
    FILE* out = fopen(argv[6], "wb");
    if (!out) { ipfs_fractal_manifest_free(m); return 2; }
    size_t wr = root->stored_length ? fwrite(root->data, 1, root->stored_length, out) : 0;
    fclose(out);
    ipfs_fractal_manifest_free(m);
    return wr == root->stored_length ? 0 : 2;
}
EOF
tar -cf - -C "$WORK/pack" slices manifest.json | ssh -o ConnectTimeout=8 "$DROPLET_SSH" "mkdir -p '$REMOTE_DIR/remote-pack' && tar -xf - -C '$REMOTE_DIR/remote-pack'"

ssh -o ConnectTimeout=20 "$DROPLET_SSH" "set -e
cd '$REMOTE_DIR/src'
gcc -O2 -std=gnu99 -Iinclude -I. -c fractal.c -o fractal.o
gcc -O2 -std=gnu99 -Iinclude -I. -c jsmn.c -o jsmn.o
gcc -O2 -std=gnu99 -Iinclude -I. -c libp2p_sha256.c -o sha256.o
gcc -O2 -std=gnu99 -Iinclude -I. -c mbedtls_sha256.c -o mbedtls_sha256.o
gcc -O2 -std=gnu99 -Iinclude -I. -c fractal_main.c -o fractal_main.o
gcc fractal.o jsmn.o sha256.o mbedtls_sha256.o fractal_main.o -o '$REMOTE_DIR/fractal-remote'
[ \"\$(uname -m)\" = x86_64 ]
cp -R '$REMOTE_DIR/remote-pack/slices' '$REMOTE_DIR/mangled-slices'
python3 - '$REMOTE_DIR/mangled-slices' '$REMOTE_DIR/remote-pack/manifest.json' <<'PYEOF'
import json, os, sys
sdir, mpath = sys.argv[1], sys.argv[2]
m = json.load(open(mpath))
for s in m['slices']:
    if s['left']:
        p = os.path.join(sdir, s['left'] + '.bin')
        if os.path.exists(p): os.unlink(p)
    if s['parity']:
        p = os.path.join(sdir, s['parity'] + '.bin')
        if os.path.exists(p):
            b = bytearray(open(p, 'rb').read())
            if b: b[0] ^= 0x40; open(p, 'wb').write(b)
        break
PYEOF
'$REMOTE_DIR/fractal-remote' reconstruct '$REMOTE_DIR/remote-pack/manifest.json' --slices '$REMOTE_DIR/mangled-slices' --out '$REMOTE_DIR/remote-reconstructed.bundle'
"
ssh -o ConnectTimeout=8 "$DROPLET_SSH" "cat '$REMOTE_DIR/remote-reconstructed.bundle'" > "$WORK/remote-reconstructed.bundle"
cmp -s "$WORK/repo.bundle" "$WORK/remote-reconstructed.bundle" || fail "cross-arch bundle bytes differ"
verify_git_bundle "$WORK/remote-reconstructed.bundle" "$WORK/remote-verify" "$HEAD_SHA"
echo "ok: Linux x86_64 native parity reconstruction + git fsck --strict"

say "leg 3: cross-machine recovery over c-ipfs HTTP gateway (:$GW_PORT)"
ssh -o ConnectTimeout=10 "$DROPLET_SSH" "set -e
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
ready=0
for _ in \$(seq 1 20); do
    if curl -fsS -m 2 -X POST \"http://127.0.0.1:$API_PORT/api/v0/id\" >/dev/null 2>&1; then ready=1; break; fi
    sleep 0.5
done
[ \"\$ready\" = 1 ] || { cat '$REMOTE_DIR/daemon.log' >&2; exit 1; }
python3 - '$REMOTE_DIR/remote-pack/manifest.json' '$REMOTE_DIR/remote-pack/slices' \"\$IPFS_PATH/cid-map.json\" '$API_PORT' <<'PYEOF'
import json, os, subprocess, sys
mpath, sdir, out, api_port = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4]
m = json.load(open(mpath))
mapping = {}
for s in m['slices']:
    if not s['left']:
        p = os.path.join(sdir, s['id'] + '.bin')
        if os.path.exists(p):
            resp = subprocess.check_output(
                ['curl', '-fsS', '-m', '15', '-X', 'POST', '--data-binary', '@' + p,
                 f'http://127.0.0.1:{api_port}/api/v0/add'], text=True)
            mapping[s['id']] = json.loads(resp)['Hash']
json.dump(mapping, open(out, 'w'))
PYEOF
"
cp "$WORK/pack/manifest.json" "$WORK/gw-manifest.json"
rm -rf "$WORK/gw-slices" && cp -R "$WORK/pack/slices" "$WORK/gw-slices"
scp -q -o ConnectTimeout=8 "$DROPLET_SSH:$REMOTE_DIR/repo/cid-map.json" "$WORK/cid-map.json"
python3 - "$WORK/gw-slices" "$WORK/cid-map.json" "$DROPLET_HOST" "$GW_PORT" <<'PYEOF'
import json, os, subprocess, sys
sdir, cmap_path, host, port = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4]
cmap = json.load(open(cmap_path))
removed = 0
for sid, cid in cmap.items():
    p = os.path.join(sdir, sid + '.bin')
    if removed % 2 == 0 and os.path.exists(p):
        os.unlink(p)
        subprocess.run(['curl', '-fsSL', '--max-time', '15', f'http://{host}:{port}/ipfs/{cid}', '-o', p], check=True)
    removed += 1
print(f"gateway round-trip slices={removed}")
PYEOF
"$IPFS_BIN" fractal reconstruct "$WORK/gw-manifest.json" --slices "$WORK/gw-slices" --out "$WORK/gw-reconstructed.bundle" >/dev/null
verify_git_bundle "$WORK/gw-reconstructed.bundle" "$WORK/gw-verify" "$HEAD_SHA"
echo "ok: cross-machine HTTP gateway slice recovery + git fsck --strict"

say "leg 4: slice exchange over Nostr relay ($DM_RELAY, kind 39079)"
KEY_HEX=$(openssl rand -hex 32)
# Pick a leaf slice present in the manifest, mangle it locally, and fetch its
# replacement from syd1 via a signed kind-39079 event on our relay.
VICTIM=$(python3 -c "import json; m=json.load(open('$WORK/pack/manifest.json')); print(next(s['id'] for s in m['slices'] if not s['left']))")
VICTIM_B64=$(ssh -o ConnectTimeout=8 "$DROPLET_SSH" "base64 -w0 '$REMOTE_DIR/remote-pack/slices/$VICTIM.bin'")
"$IPFS_BIN" nostr note --seckey "$KEY_HEX" --kind 39079 --tag "slice=$VICTIM" --content "$VICTIM_B64" --relay "$DM_RELAY" >/dev/null
rm -rf "$WORK/nostr-slices" && cp -R "$WORK/pack/slices" "$WORK/nostr-slices"
python3 - "$WORK/nostr-slices/$VICTIM.bin" <<'PYEOF'
import sys
p = sys.argv[1]
b = bytearray(open(p, 'rb').read())
b[0] ^= 0xff
open(p, 'wb').write(b)
PYEOF
sleep 1
EVENTS=$("$IPFS_BIN" nostr req --kind 39079 --search "$VICTIM" --relay "$DM_RELAY" --limit 5 2>/dev/null || true)
python3 - "$WORK/nostr-slices/$VICTIM.bin" "$KEY_HEX" "$VICTIM" "$EVENTS" <<'PYEOF'
import base64, json, sys
out_path, seckey, victim, raw = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4]
found = None
for line in raw.splitlines():
    line = line.strip()
    if not line.startswith('{'):
        continue
    try:
        ev = json.loads(line)
    except Exception:
        continue
    if ['slice', victim] in ev.get('tags', []):
        found = ev['content']
if found is None:
    raise SystemExit(f"slice {victim} not found on relay")
open(out_path, 'wb').write(base64.b64decode(found))
PYEOF
"$IPFS_BIN" fractal reconstruct "$WORK/pack/manifest.json" --slices "$WORK/nostr-slices" --out "$WORK/nostr-reconstructed.bundle" >/dev/null
cmp -s "$WORK/repo.bundle" "$WORK/nostr-reconstructed.bundle" || fail "nostr-recovered slice bytes differ"
verify_git_bundle "$WORK/nostr-reconstructed.bundle" "$WORK/nostr-verify" "$HEAD_SHA"
echo "ok: Nostr relay slice exchange + git fsck --strict"

say "leg 5: negative control (1 surviving slice cannot reconstruct)"
ssh -o ConnectTimeout=10 "$DROPLET_SSH" "set -e
rm -rf '$REMOTE_DIR/one-slice' && mkdir -p '$REMOTE_DIR/one-slice'
FIRST=\$(ls '$REMOTE_DIR/remote-pack/slices' | head -n 1)
cp '$REMOTE_DIR/remote-pack/slices/'\$FIRST '$REMOTE_DIR/one-slice/'\$FIRST
if '$REMOTE_DIR/fractal-remote' reconstruct '$REMOTE_DIR/remote-pack/manifest.json' --slices '$REMOTE_DIR/one-slice' --out '$REMOTE_DIR/should-not-exist.bundle' 2>/dev/null; then
    echo 'negative control unexpectedly succeeded' >&2
    exit 1
fi
[ ! -s '$REMOTE_DIR/should-not-exist.bundle' ]
"
echo "ok: unrecoverable slice loss fails closed"

echo "ALL FRACTAL PARITY MM/MR TESTS PASSED"
