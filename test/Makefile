CC = gcc
IPFS_VERSION := $(shell cat ../VERSION 2>/dev/null || echo 0.0.0-dev)
CFLAGS = -fPIC -O0 -I../include -I../c-libp2p/include -I../c-libp2p/v2/include -I../c-libp2p/c-multihash/include -I../c-libp2p/c-multiaddr/include -I../c-libp2p/c-protobuf -I../lmdb/libraries/liblmdb -I../secp256k1/include -I../c-libnostr/include -I../c-libnostr/build/include -g3 -Wall -std=gnu99 -DC_IPFS_VERSION='"$(IPFS_VERSION)"' -MMD -MP
LWS_LIB = ../libwebsockets/build-c-ipfs/lib/libwebsockets.a
NOSTR_LIB = ../c-libnostr/build/libnostr.a
STATIC_LIB_DEPS = ../c-libp2p/libp2p.a ../lmdb/libraries/liblmdb/liblmdb.a ../secp256k1/.libs/libsecp256k1.a
LFLAGS = ../c-libp2p/libp2p.a -L../c-libp2p/c-multihash -L../c-libp2p/c-multiaddr -lm -lmultihash -lmultiaddr -lpthread -lresolv $(LWS_LIB)
ifeq ($(shell uname -s),Darwin)
LFLAGS += -framework SystemConfiguration -framework CoreFoundation
endif

# lsquic + BoringSSL (optional; experimental due to OpenSSL symbol conflicts)
LSQUIC_LIB = ../lsquic/build-c-ipfs/src/liblsquic/liblsquic.a
BORINGSSL_LIB = ../boringssl/build-c-ipfs/libssl.a ../boringssl/build-c-ipfs/libcrypto.a
ifeq ($(shell uname -s),Darwin)
CXX_STDLIB = -lc++
else
CXX_STDLIB = -lstdc++
endif

ifdef HAS_LSQUIC
TLS_LIB_DEPS = $(LSQUIC_LIB) $(BORINGSSL_LIB)
CFLAGS += -DHAS_LSQUIC -I../lsquic/include -I../boringssl/include
TEST_SSL_LIBS = $(BORINGSSL_LIB) -lz $(CXX_STDLIB)
LFLAGS += $(LSQUIC_LIB) $(BORINGSSL_LIB) -lz -lcurl -lz ../secp256k1/.libs/libsecp256k1.a $(CXX_STDLIB)
else
ifeq ($(shell uname -s),Darwin)
CFLAGS += -I/opt/homebrew/opt/openssl@3/include
LFLAGS += -L/opt/homebrew/opt/openssl@3/lib
endif
LFLAGS += -lcurl -lz -lssl -lcrypto ../secp256k1/.libs/libsecp256k1.a
TEST_SSL_LIBS = -L/opt/homebrew/opt/openssl@3/lib -lssl -lcrypto
endif
DEPS = cmd/ipfs/test_init.h repo/test_repo_bootstrap_peers.h repo/test_repo_config.h repo/test_repo_identity.h cid/test_cid.h transport/test_transport.h
OBJS = testit.o test_helper.o identify/test_identify_v2.o \
	../blocks/block.o ../blocks/blockstore.o ../blocks/blockstore_shard.o \
	../car/car_import.o ../car/car_export.o \
	../cid/cid.o ../cid/set.o ../cid/cid_v1.o \
	../cmd/cli.o \
	../cmd/ipfs/init.o \
	../cmd/ipfs/dag.o \
	../cmd/ipfs/asmap.o ../cmd/ipfs/store_export.o \
	../commands/argument.o ../commands/command_option.o ../commands/command.o ../commands/cli/parse.o \
	$(filter-out ../core/net.o,$(patsubst %.c,%.o,$(wildcard ../core/*.c))) \
	../ffi/ffi.o \
	../crypto/verify.o ../crypto/verify_impl.o ../crypto/security.o \
	../datastore/ds_helper.o ../datastore/key.o ../datastore/key_impl.o \
	../dnslink/dnslink.o ../dnslink/dns_cache.o \
	$(patsubst %.c,%.o,$(wildcard ../exchange/bitswap/*.c)) \
	../flatfs/flatfs.o \
	../importer/importer.o ../importer/exporter.o ../importer/resolver.o ../importer/ignore.o ../importer/recursive.o ../importer/progress.o \
	../ipld/dag_cbor.o ../ipld/dag_json.o ../ipld/fractal.o \
	$(patsubst %.c,%.o,$(wildcard ../journal/*.c)) \
	../merkledag/merkledag.o ../merkledag/node.o ../merkledag/node_copy.o \
	../multibase/multibase.o \
	../namesys/base.o \
	../namesys/dns.o \
	../namesys/isdomain.o \
	../namesys/namesys.o \
	../namesys/pb.o \
	../namesys/proquint.o \
	../namesys/publisher.o \
	../namesys/resolver.o ../namesys/namesys_resolve.o \
	../namesys/name.o \
	../namesys/verify.o \
	../path/path.o \
	../path/resolver.o \
	../pin/pin.o ../pin/pin_gc.o \
	../pubsub/ipns_pubsub.o ../pubsub/gossipsub.o \
	../repo/init.o \
	$(filter-out ../repo/fsrepo/fs_repo_version.o,$(patsubst %.c,%.o,$(wildcard ../repo/fsrepo/*.c))) \
	$(patsubst %.c,%.o,$(wildcard ../repo/config/*.c)) \
	../routing/offline.o \
	../routing/online.o \
	../routing/k_routing.o \
	../routing/supernode.o \
	../thirdparty/ipfsaddr/ipfs_addr.o \
	../transport/quic_transport.o ../transport/ws_transport.o ../transport/registry.o ../transport/stream_bridge.o \
	../transport/v2_stream_wrapper.o ../transport/noise_v2_bridge.o \
	../transport/dnsaddr_resolver.o ../transport/swarm_dialer_v2_bridge.o \
	../security/secio_noise_fallback.o \
	../routing/nostr_hybrid_routing.o ../routing/dht_server_api.o \
	../unixfs/unixfs.o ../unixfs/hamt.o \
	../util/thread_pool.o ../util/time.o ../util/errs.o ../util/errs_impl.o ../util/weeble.o \
	../bitcoin/btc_cadence.o ../bitcoin/btc_relay.o \
	../nostr/event.o ../nostr/git.o ../nostr/kind.o ../nostr/pip.o ../nostr/tag.o ../nostr/nostr_client.o ../nostr/store.o ../nostr/nip01.o ../nostr/negentropy.o ../nostr/asmap.o ../nostr/crawl.o \
	../rbsr/rbsr.o \
	../crypto/sha256.o ../crypto/aes.o ../crypto/base64.o ../crypto/hkdf_sha256.o ../crypto/hmac_sha256.o ../crypto/chacha20.o ../nostr/nip44.o ../nostr/nip04.o ../nostr/giftwrap.o \
	../c-libp2p/c-protobuf/protobuf.o ../c-libp2p/c-protobuf/varint.o

V2_OBJS = ../c-libp2p/v2/src/conn/noise.o ../c-libp2p/v2/src/conn/noise_callbacks.o ../c-libp2p/v2/src/conn/multistream.o ../c-libp2p/v2/src/conn/yamux.o ../c-libp2p/v2/src/conn/connection.o ../c-libp2p/v2/src/crypto/verify.o ../c-libp2p/v2/src/crypto/ed25519.o ../c-libp2p/v2/src/net/tcp_dial.o ../c-libp2p/v2/src/net/ws_dial.o ../c-libp2p/v2/src/net/ws_listen.o ../c-libp2p/v2/src/identify/identify_v2.o ../c-libp2p/v2/src/identify/identify_v2_ipfs.o ../c-libp2p/v2/src/peer/peerstore.o ../c-libp2p/v2/src/swarm/swarm.o ../c-libp2p/v2/src/net/multiaddr.o ../c-libp2p/v2/src/net/mdns.o ../c-libp2p/v2/src/utils/logger.o
ifdef HAS_LSQUIC
V2_OBJS += ../c-libp2p/v2/src/conn/tls.o ../c-libp2p/v2/src/conn/tls_stream.o ../c-libp2p/v2/src/net/quic_dial.o ../c-libp2p/v2/src/net/quic_listen.o
endif

# Compiled with v2 includes first so it sees the v2 peerstore/multiaddr definitions.
identify/test_identify_v2.o: identify/test_identify_v2.c
	$(CC) -c -o $@ $< $(CFLAGS_V2)

CFLAGS_V2 = -O0 -I../c-libp2p/v2/include -I../c-libp2p/include -I../include -I../c-libp2p/c-multihash/include -I../c-libp2p/c-multiaddr/include -I../c-libp2p/c-protobuf -I../lmdb/libraries/liblmdb -I../secp256k1/include -I../c-libnostr/include -I../c-libnostr/build/include -g3 -Wall -std=gnu99

# Order-only on $(LWS_LIB): c-libp2p/v2's Makefile keys -DHAS_LIBWEBSOCKETS
# off whether libwebsockets.a exists at parse time. Without this edge a clean
# `make -C test test_v2_kubo` compiled the !HAS_LIBWEBSOCKETS stubs and then
# failed to link nostr_relay.o (libp2p_net_ws_listener_stream_set_text).
$(V2_OBJS): | lws-flavor
	$(MAKE) -C ../c-libp2p/v2

# Always run the root Makefile's lws flavor guard (CMakeCache.txt check) with
# our HAS_LSQUIC flavor — a prior non-lsquic `make` leaves an OpenSSL lws
# archive that fails to link under HAS_LSQUIC=true.
.PHONY: lws-flavor
lws-flavor:
	$(MAKE) -C .. libwebsockets HAS_LSQUIC="$(HAS_LSQUIC)"

$(LWS_LIB): | lws-flavor
	@test -f $(LWS_LIB)

# Order-only on $(NOSTR_LIB): c-libnostr's CMake configure generates
# c-libnostr/build/include/nostr_features.h, which nostr/*.c includes.
# Without this, `make -C test -j test_v2_kubo` raced crawl.o ahead of
# cmake -B and failed with "nostr_features.h: No such file or directory".
%.o: %.c $(DEPS) | $(NOSTR_LIB)
	$(CC) -c -o $@ $< $(CFLAGS)

test_ipfs: $(OBJS) $(V2_OBJS) $(NOSTR_LIB) $(STATIC_LIB_DEPS) $(TLS_LIB_DEPS) | lws-flavor
	$(CC) -o $@ $(OBJS) $(V2_OBJS) $(LFLAGS) $(NOSTR_LIB) ../lmdb/libraries/liblmdb/liblmdb.a

$(NOSTR_LIB):
	$(MAKE) -C .. c-libnostr

../c-libp2p/libp2p.a:
	$(MAKE) -C .. c-libp2p

../lmdb/libraries/liblmdb/liblmdb.a:
	$(MAKE) -C .. lmdb

../secp256k1/.libs/libsecp256k1.a:
	$(MAKE) -C .. secp256k1

ifdef HAS_LSQUIC
$(LSQUIC_LIB):
	$(MAKE) -C .. lsquic
endif

$(BORINGSSL_LIB):
	$(MAKE) -C .. boringssl

# Standalone v2-stack dialer used by Kubo interop tests (avoids testit.o main).
test_v2_kubo_OBJS = $(filter-out testit.o test_helper.o identify/test_identify_v2.o,$(OBJS)) test_v2_kubo.o

test_v2_kubo: $(test_v2_kubo_OBJS) $(V2_OBJS) $(NOSTR_LIB) $(STATIC_LIB_DEPS) $(TLS_LIB_DEPS)
	$(CC) -o $@ $(test_v2_kubo_OBJS) $(V2_OBJS) $(LFLAGS) $(NOSTR_LIB) ../lmdb/libraries/liblmdb/liblmdb.a

# Relay v2 hop client: verifies a c-ipfs daemon's hop RESERVE handler.
test_relay_client_OBJS = $(filter-out testit.o test_helper.o identify/test_identify_v2.o,$(OBJS)) test_relay_client.o

test_relay_client: $(test_relay_client_OBJS) $(V2_OBJS) $(NOSTR_LIB) $(STATIC_LIB_DEPS) $(TLS_LIB_DEPS)
	$(CC) -o $@ $(test_relay_client_OBJS) $(V2_OBJS) $(LFLAGS) $(NOSTR_LIB) ../lmdb/libraries/liblmdb/liblmdb.a

# /nostr/1.0.0 stream gate client (#37a); driven by test/scripts/test_nostr_stream.sh
test_nostr_stream_client_OBJS = $(filter-out testit.o test_helper.o identify/test_identify_v2.o,$(OBJS)) test_nostr_stream_client.o

test_nostr_stream_client: $(test_nostr_stream_client_OBJS) $(V2_OBJS) $(NOSTR_LIB) $(STATIC_LIB_DEPS) $(TLS_LIB_DEPS)
	$(CC) -o $@ $(test_nostr_stream_client_OBJS) $(V2_OBJS) $(LFLAGS) $(NOSTR_LIB) ../lmdb/libraries/liblmdb/liblmdb.a

# c-libnostr standalone smoke test (separate binary; legacy symbols were
# renamed to ipfs_nostr_* so libnostr.a links cleanly everywhere now)
test_c_libnostr_standalone: nostr/test_c_libnostr_standalone.c $(NOSTR_LIB) ../secp256k1/.libs/libsecp256k1.a $(TLS_LIB_DEPS)
	$(CC) -o $@ $< $(CFLAGS) $(NOSTR_LIB) ../secp256k1/.libs/libsecp256k1.a $(TEST_SSL_LIBS) -lpthread

# NIP-01 sign/verify probe for the JS (nostr-tools) interop round-trip;
# driven by test/scripts/test_nostr_interop.sh
test_nostr_interop_probe: nostr/test_nostr_interop_probe.c $(NOSTR_LIB) ../secp256k1/.libs/libsecp256k1.a $(TLS_LIB_DEPS)
	$(CC) -o $@ $< $(CFLAGS) $(NOSTR_LIB) ../secp256k1/.libs/libsecp256k1.a $(TEST_SSL_LIBS) -lpthread

# signed kind-1 event generator (legacy event API) for the relay gate;
# driven by test/scripts/test_nostr_relay.sh
test_nostr_event_gen_OBJS = ../nostr/event.o ../nostr/tag.o ../crypto/sha256.o ../crypto/aes.o ../crypto/base64.o ../crypto/hkdf_sha256.o ../crypto/hmac_sha256.o ../crypto/chacha20.o ../nostr/nip44.o

test_nostr_event_gen: nostr/test_nostr_event_gen.c $(test_nostr_event_gen_OBJS) ../secp256k1/.libs/libsecp256k1.a $(TLS_LIB_DEPS)
	$(CC) -o $@ $< $(CFLAGS) $(test_nostr_event_gen_OBJS) ../secp256k1/.libs/libsecp256k1.a $(TEST_SSL_LIBS) -lpthread

all: test_ipfs test_c_libnostr_standalone test_nostr_interop_probe test_nostr_event_gen test_nostr_stream_client

# secp256k1 cross-verification: libsecp256k1 vs linked SSL library
OPENSSL_LDFLAGS =
ifeq ($(shell uname -s),Darwin)
OPENSSL_LDFLAGS += -L/opt/homebrew/opt/openssl@3/lib
endif
SECP256K1_LDFLAGS = -L../secp256k1/.libs -lsecp256k1

test_secp256k1_cross_openssl: crypto/test_secp256k1_cross.c ../secp256k1/.libs/libsecp256k1.a
	$(CC) -o $@ $< $(CFLAGS) $(OPENSSL_LDFLAGS) -lssl -lcrypto $(SECP256K1_LDFLAGS) -lpthread

test_secp256k1_cross_boringssl: crypto/test_secp256k1_cross.c $(BORINGSSL_LIB) ../secp256k1/.libs/libsecp256k1.a
	$(CC) -o $@ $< $(CFLAGS) -I../boringssl/include \
		../boringssl/build-c-ipfs/libssl.a ../boringssl/build-c-ipfs/libcrypto.a \
		$(SECP256K1_LDFLAGS) -lpthread -lz \
		$(shell if [ "$$(uname -s)" = "Darwin" ]; then echo "-lc++"; else echo "-lstdc++"; fi)

secp256k1-cross-verify: test_secp256k1_cross_openssl test_secp256k1_cross_boringssl
	@echo "=== OpenSSL-linked verification ==="
	./test_secp256k1_cross_openssl
	@echo "=== BoringSSL-linked verification ==="
	./test_secp256k1_cross_boringssl

clean:
	rm -f *.o
	rm -f test_ipfs
	rm -f test_c_libnostr_standalone
	rm -f test_nostr_interop_probe
	rm -f test_nostr_event_gen
	rm -f test_nostr_stream_client
	rm -f test_secp256k1_cross_openssl test_secp256k1_cross_boringssl
	
rebuild: clean all

# auto header dependencies (generated by -MMD)
-include $(OBJS:.o=.d)
