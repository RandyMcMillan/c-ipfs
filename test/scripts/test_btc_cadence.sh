#!/bin/sh
# Gate: #53 option E — the bitcoin chain as the cadence reference.
# Queries several well-known mainnet nodes with the minimal p2p handshake
# (protocol ported from seeder.bitcoincore.dev) and asserts a height
# consensus. NETWORK-DEPENDENT: skips cleanly when the seeds are
# unreachable (offline CI), like the other public-network suites.
set -e
cd "$(dirname "$0")/../.."

BIN=/tmp/btc_cadence_probe
cat > /tmp/btc_probe_main.c <<'EOF'
#include <stdio.h>
#include "ipfs/bitcoin/btc_cadence.h"
int main(void) {
    IpfsBtcCadence c;
    uint32_t magic = 0xF9BEB4D9; /* mainnet message start (wire order) */
    int ok = ipfs_btc_cadence_query(ipfs_btc_mainnet_seeds,
                                    ipfs_btc_mainnet_seed_count, 8333, magic, &c);
    printf("responders=%d agree=%d median_height=%ld\n", c.responders, c.agree, c.height);
    if (c.responders == 0) { printf("SKIP: no bitcoin seeds reachable\n"); return 77; }
    if (!ok) { printf("FAIL: no height consensus\n"); return 1; }
    if (!c.have_tip || c.pow_verified < 1) { printf("FAIL: no PoW-verified tip walk\n"); return 1; }
    if (c.tip_agree < 1) { printf("FAIL: no second responder agreed on the tip hash\n"); return 1; }
    printf("tip: height %ld hash ", c.tip_height);
    for (int i = 31; i >= 0; i--) printf("%02x", c.tip_hash[i]);
    printf(" (%d headers PoW-verified, %d peers agree on the exact tip)\n",
           c.pow_verified, c.tip_agree + 1);
    printf("PASS: bitcoin cadence height %ld (%d/%d agree)\n", c.height, c.agree, c.responders);
    return 0;
}
EOF
OPENSSL_PREFIX=$(brew --prefix openssl 2>/dev/null || echo /opt/homebrew/opt/openssl)
gcc -O0 -g -Wall -std=gnu99 -I include -I c-libp2p/include \
    -I "$OPENSSL_PREFIX/include" \
    -o "$BIN" /tmp/btc_probe_main.c bitcoin/btc_cadence.c \
    c-libp2p/libp2p.a \
    -L c-libp2p/c-multiaddr -lmultiaddr \
    -L c-libp2p/c-multihash -lmultihash \
    c-libp2p/c-protobuf/protobuf.o c-libp2p/c-protobuf/varint.o \
    -L "$OPENSSL_PREFIX/lib" -lcrypto \
    -Wl,-rpath,"$(pwd)/c-libp2p/c-multiaddr" -Wl,-rpath,"$(pwd)/c-libp2p/c-multihash" 2>&1

rc=0
"$BIN" || rc=$?
[ $rc -eq 77 ] && { echo "BTC CADENCE GATE SKIPPED (offline)"; exit 0; }
[ $rc -eq 0 ] || { echo "BTC CADENCE GATE FAILED"; exit 1; }
exit 0
