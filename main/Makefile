CC = gcc
IPFS_VERSION := $(shell cat ../VERSION 2>/dev/null || echo 0.0.0-dev)
# Build metadata baked into `ipfs version` (borrowed from gnostr's
# build.rs): short commit + build date, SOURCE_DATE_EPOCH-aware so
# reproducible builds stay reproducible.
GIT_COMMIT := $(shell git rev-parse --short=7 HEAD 2>/dev/null || echo unknown)
BUILD_DATE := $(shell if [ -n "$$SOURCE_DATE_EPOCH" ]; then date -u -r $$SOURCE_DATE_EPOCH +%Y-%m-%d 2>/dev/null || date -u -d @$$SOURCE_DATE_EPOCH +%Y-%m-%d; else date -u +%Y-%m-%d; fi)
CFLAGS = -fPIC -DC_IPFS_COMMIT='"$(GIT_COMMIT)"' -DC_IPFS_BUILD_DATE='"$(BUILD_DATE)"' -O0 -I../include -I../c-libp2p/include -I../c-libp2p/v2/include -I../c-libp2p/c-multihash/include -I../c-libp2p/c-multiaddr/include -I../c-libp2p/c-protobuf -I../lmdb/libraries/liblmdb -I../secp256k1/include -I../thirdparty/tuibox -I../c-libnostr/include -I../c-libnostr/build/include -g3 -Wall -std=gnu99 -DC_IPFS_VERSION='"$(IPFS_VERSION)"' -MMD -MP
LWS_LIB = ../libwebsockets/build-c-ipfs/lib/libwebsockets.a
# libp2p is linked STATICALLY (libp2p.a) — no bundled dylib, no rpath.
# The standalone multihash/multiaddr archives stay on the line because
# Linux libp2p.a carries them as nested members GNU ld won't recurse into
# (Darwin's libtool-flattened archive already defines them; archives only
# resolve undefined symbols, so listing both is safe on either).
LFLAGS = ../c-libp2p/libp2p.a -L../c-libp2p/c-multihash -L../c-libp2p/c-multiaddr -lm -lmultihash -lmultiaddr -lpthread -lresolv $(LWS_LIB)
SECP256K1_AR = ../secp256k1/.libs/libsecp256k1.a
$(SECP256K1_AR):
	$(MAKE) -C .. secp256k1

# c-libnostr (hybrid Nostr protocol support)
NOSTR_LIB = ../c-libnostr/build/libnostr.a
$(NOSTR_LIB):
	$(MAKE) -C ../c-libnostr build

# lsquic + BoringSSL (optional; experimental due to OpenSSL symbol conflicts)
LSQUIC_LIB = ../lsquic/build-c-ipfs/src/liblsquic/liblsquic.a
BORINGSSL_LIB = ../boringssl/build-c-ipfs/libssl.a ../boringssl/build-c-ipfs/libcrypto.a

ifeq ($(shell uname -s),Darwin)
LFLAGS += -framework SystemConfiguration -framework CoreFoundation
endif

ifdef HAS_LSQUIC
CFLAGS += -DHAS_LSQUIC -I../lsquic/include -I../boringssl/include
LFLAGS += $(LSQUIC_LIB) $(BORINGSSL_LIB) -lz -lcurl -lz
ifeq ($(shell uname -s),Darwin)
LFLAGS += -lc++
else
LFLAGS += -lstdc++
endif
else
ifeq ($(shell uname -s),Darwin)
CFLAGS += -I/opt/homebrew/opt/openssl@3/include
LFLAGS += -L/opt/homebrew/opt/openssl@3/lib
endif
LFLAGS += -lcurl -lz -lssl -lcrypto
endif
DEPS = cmd/ipfs/test_init.h repo/test_repo_bootstrap_peers.h repo/test_repo_config.h repo/test_repo_identity.h cid/test_cid.h
OBJS = main.o \
	../blocks/block.o ../blocks/blockstore.o \
	../car/car_import.o ../car/car_export.o \
	../cid/cid.o ../cid/set.o \
	../cmd/ipfs/init.o \
	../cmd/ipfs/id.o \
	../cmd/ipfs/get.o \
	../cmd/ipfs/dag.o \
	../cmd/ipfs/fractal.o \
	../cmd/ipfs/tui.o ../cmd/ipfs/verbs.o ../cmd/ipfs/sync.o ../cmd/ipfs/commit.o \
	../cmd/ipfs/watch.o \
	../cmd/ipfs/nostr.o ../cmd/ipfs/crawl_export.o ../cmd/ipfs/store_export.o ../cmd/ipfs/asmap.o \
	../cmd/*.o \
	../commands/argument.o ../commands/command_option.o ../commands/command.o ../commands/cli/parse.o \
	../core/*.o \
	../crypto/verify.o ../crypto/security.o \
	../datastore/ds_helper.o \
	../datastore/key.o \
	../dnslink/*.o \
	../exchange/bitswap/*.o \
	../flatfs/flatfs.o \
	../importer/importer.o ../importer/exporter.o ../importer/resolver.o ../importer/ignore.o \
	../journal/*.o \
	../path/path.o \
	../path/resolver.o \
	../merkledag/merkledag.o ../merkledag/node.o \
	../multibase/multibase.o \
	../namesys/*.o \
	../pin/pin.o \
	../pubsub/*.o \
	../repo/init.o \
	../repo/fsrepo/*.o \
	../repo/config/*.o \
	../routing/*.o \
	../thirdparty/ipfsaddr/ipfs_addr.o \
	../transport/quic_transport.o ../transport/ws_transport.o ../transport/registry.o ../transport/stream_bridge.o ../transport/v2_stream_wrapper.o ../transport/noise_v2_bridge.o \
	../transport/dnsaddr_resolver.o ../transport/swarm_dialer_v2_bridge.o \
	../security/secio_noise_fallback.o \
	../unixfs/unixfs.o ../unixfs/hamt.o ../ipld/dag_cbor.o ../ipld/dag_json.o ../ipld/fractal.o \
	../c-libp2p/c-protobuf/protobuf.o ../c-libp2p/c-protobuf/varint.o \
	../util/errs.o \
	../util/time.o \
	../util/thread_pool.o \
	../util/weeble.o \
	../bitcoin/btc_cadence.o ../bitcoin/btc_relay.o \
	../nostr/event.o ../nostr/tag.o ../nostr/git.o ../nostr/kind.o ../nostr/pip.o ../nostr/nostr_client.o ../nostr/store.o ../nostr/nip01.o ../nostr/crawl.o \
	../nostr/nip04.o ../nostr/negentropy.o ../nostr/asmap.o \
	../rbsr/rbsr.o \
	../crypto/sha256.o ../crypto/aes.o ../crypto/base64.o ../crypto/hkdf_sha256.o ../crypto/hmac_sha256.o ../crypto/chacha20.o ../nostr/nip44.o

V2_OBJS = ../c-libp2p/v2/src/conn/noise.o ../c-libp2p/v2/src/conn/noise_callbacks.o ../c-libp2p/v2/src/conn/multistream.o ../c-libp2p/v2/src/conn/yamux.o ../c-libp2p/v2/src/conn/connection.o ../c-libp2p/v2/src/crypto/verify.o ../c-libp2p/v2/src/crypto/ed25519.o ../c-libp2p/v2/src/net/tcp_dial.o ../c-libp2p/v2/src/net/ws_dial.o ../c-libp2p/v2/src/net/ws_listen.o ../c-libp2p/v2/src/identify/identify_v2.o ../c-libp2p/v2/src/identify/identify_v2_ipfs.o ../c-libp2p/v2/src/peer/peerstore.o ../c-libp2p/v2/src/swarm/swarm.o ../c-libp2p/v2/src/net/multiaddr.o ../c-libp2p/v2/src/net/mdns.o ../c-libp2p/v2/src/utils/logger.o
ifdef HAS_LSQUIC
V2_OBJS += ../c-libp2p/v2/src/conn/tls.o ../c-libp2p/v2/src/conn/tls_stream.o ../c-libp2p/v2/src/net/quic_dial.o ../c-libp2p/v2/src/net/quic_listen.o
endif

$(V2_OBJS): | $(LWS_LIB)
	$(MAKE) -C ../c-libp2p/v2

$(LWS_LIB):
	$(MAKE) -C .. libwebsockets

%.o: %.c $(DEPS)
	$(CC) -c -o $@ $< $(CFLAGS)

ipfs: $(OBJS) $(SECP256K1_AR) $(V2_OBJS) $(NOSTR_LIB)
	$(CC) -o $@ $(OBJS) $(SECP256K1_AR) $(V2_OBJS) $(LFLAGS) $(NOSTR_LIB) ../lmdb/libraries/liblmdb/liblmdb.a
	rm -f ipfswatch && ln ipfs ipfswatch

all: ipfs

clean:
	rm -f *.o
	rm -f ipfs

# auto header dependencies (generated by -MMD)
-include $(OBJS:.o=.d)

# version-stamped object: rebuild when VERSION changes (the 0.2.3-on-0.2.5 trap)
main.o: ../VERSION
