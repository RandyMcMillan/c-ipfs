#!/bin/sh
# ignore any user ~/.curlrc — gates must see stock curl behavior (a curlrc
# UA disguise gets 403d by kubo's CSRF guard; observed on the M1)
export CURL_HOME=${CURL_HOME:-/nonexistent}
curl() { command curl --disable "$@"; }
# Gate: #49 phase 1 — the pubsub FFI surface, exercised the way gnostr-pool
# binds it (in-process nodes, no CLI/HTTP). Compiles the probe against the
# same objects as main/ipfs and runs it.
set -e
cd "$(dirname "$0")/../.."

[ -f main/main.o ] || { echo "SKIP: build main first (make all)"; exit 0; }

# the probe links nostril's objects; the root Makefile's prepare (any root
# make, e.g. make install) deletes them for platform hygiene — rebuild when
# absent instead of failing the link
if [ ! -f nostril/sha256.o ] || [ ! -f nostril/libsecp256k1.a ]; then
    make -C nostril -j1 config.h sha256.o libsecp256k1.a > /dev/null 2>&1 || true
fi

PROBE=/tmp/ffi_pubsub_probe
# link exactly like main/Makefile does (minus main.o — the probe has main)
gcc -O0 -Iinclude -Ic-libp2p/include -Ic-libp2p/v2/include -Ic-libp2p/c-multihash/include \
    -Ic-libp2p/c-multiaddr/include -Ic-libp2p/c-protobuf -Ilmdb/libraries/liblmdb \
    -Inostril -Inostril/deps/secp256k1/include -Ithirdparty/tuibox \
    -Ic-libnostr/include -Ic-libnostr/build/include -std=gnu99 \
    -I/opt/homebrew/opt/openssl/include \
    -o "$PROBE" test/test_ffi_pubsub_probe.c \
    blocks/*.o bitcoin/*.o car/*.o cid/*.o cmd/cli.o cmd/ipfs/init.o cmd/ipfs/id.o cmd/ipfs/get.o \
    cmd/ipfs/dag.o cmd/ipfs/tui.o cmd/ipfs/verbs.o cmd/ipfs/sync.o cmd/ipfs/commit.o cmd/ipfs/nostr.o \
    commands/*.o commands/cli/*.o \
    core/*.o crypto/*.o datastore/*.o dnslink/*.o exchange/bitswap/*.o ffi/*.o flatfs/*.o \
    importer/*.o ipld/*.o journal/*.o merkledag/*.o multibase/*.o namesys/*.o \
    nostr/*.o path/*.o pin/*.o pubsub/*.o repo/init.o repo/fsrepo/*.o repo/config/*.o \
    routing/*.o rbsr/*.o security/*.o thirdparty/ipfsaddr/*.o transport/*.o \
    unixfs/*.o util/*.o \
    c-libp2p/c-protobuf/protobuf.o c-libp2p/c-protobuf/varint.o \
    nostril/sha256.o nostril/libsecp256k1.a \
    c-libp2p/v2/src/conn/noise.o c-libp2p/v2/src/conn/noise_callbacks.o \
    c-libp2p/v2/src/conn/multistream.o c-libp2p/v2/src/conn/yamux.o \
    c-libp2p/v2/src/conn/connection.o c-libp2p/v2/src/crypto/verify.o \
    c-libp2p/v2/src/net/tcp_dial.o c-libp2p/v2/src/net/ws_dial.o c-libp2p/v2/src/net/ws_listen.o \
    c-libp2p/v2/src/identify/identify_v2.o c-libp2p/v2/src/identify/identify_v2_ipfs.o \
    c-libp2p/v2/src/peer/peerstore.o c-libp2p/v2/src/swarm/swarm.o \
    c-libp2p/v2/src/net/multiaddr.o c-libp2p/v2/src/net/mdns.o c-libp2p/v2/src/utils/logger.o \
    -L c-libp2p -L c-libp2p/c-multihash -L c-libp2p/c-multiaddr \
    -lp2p -lmultihash -lmultiaddr -lpthread -lresolv -lm \
    libwebsockets/build-c-ipfs/lib/libwebsockets.a \
    -Wl,-rpath,@loader_path/../c-libp2p -Wl,-rpath,$(pwd)/c-libp2p \
    -framework SystemConfiguration -framework CoreFoundation \
    -L/opt/homebrew/opt/openssl/lib -lcurl -lz -lssl -lcrypto \
    c-libnostr/build/libnostr.a lmdb/libraries/liblmdb/liblmdb.a

RA=/tmp/ffi-ps-a
RB=/tmp/ffi-ps-b
rm -rf "$RA" "$RB"
"$PROBE" "$RA" "$RB"
rc=$?
rm -rf "$RA" "$RB" "$PROBE"
[ $rc -eq 0 ] && echo "ALL FFI PUBSUB TESTS PASS" || { echo "FFI PUBSUB TESTS FAILED"; exit 1; }
