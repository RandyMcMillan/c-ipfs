#!/bin/sh
# Gate: #52 deterministic scenario harness — cooperative-scheduler wire
# fuzz against the real gossipsub codecs (reorder/duplicate injection,
# seeded and reproducible). Builds the scenario binary from the harness
# sources + pubsub/gossipsub.c and runs it.
set -e
cd "$(dirname "$0")/../.."

BIN=/tmp/scenario_wire
OPENSSL_PREFIX=$(brew --prefix openssl 2>/dev/null || echo /opt/homebrew/opt/openssl)
gcc -O0 -g -Wall -std=gnu99 \
    -I include -I c-libp2p/include -I c-libp2p/v2/include \
    -I "$OPENSSL_PREFIX/include" \
    -o "$BIN" \
    test/scenario/main.c test/scenario/scheduler.c test/scenario/simnet.c \
    test/scenario/scenario_pubsub_wire.c \
    pubsub/gossipsub.c \
    c-libp2p/v2/src/crypto/verify.o \
    c-libp2p/libp2p.a \
    -L c-libp2p/c-multiaddr -lmultiaddr \
    -L c-libp2p/c-multihash -lmultihash \
    c-libp2p/c-protobuf/protobuf.o c-libp2p/c-protobuf/varint.o \
    -L "$OPENSSL_PREFIX/lib" -lcrypto \
    -Wl,-rpath,"$(pwd)/c-libp2p/c-multiaddr" -Wl,-rpath,"$(pwd)/c-libp2p/c-multihash" 2>&1

"$BIN"
exit 0
