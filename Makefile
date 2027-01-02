
DEBUG = true
export DEBUG
.DEFAULT_GOAL := help

# Modules that are part of the main project
MODULES := blocks car cid cmd commands core crypto exchange importer ipld journal merkledag multibase pin pubsub repo flatfs datastore thirdparty unixfs routing dnslink namesys path util rbsr nostr bitcoin main transport ffi

# External submodules
SUBMODULES := c-libp2p lmdb secp256k1 libwebsockets boringssl lsquic c-libnostr

# Utility scripts
SCRIPTS := scripts

# Local act helpers
include ACT.mk

prepare:
	@# Header-only submodules (tuibox) have no build step; make sure new
	@# ones are checked out after a pull so compiles never see empty dirs.
	@if [ -f .gitmodules ] && [ ! -f thirdparty/tuibox/tuibox.h ]; then \
		echo "  INIT thirdparty/tuibox"; \
		git submodule update --init thirdparty/tuibox; \
	fi
	@case "$$(uname -s)" in \
		Darwin) bad_fmt='Mach-O' ;; \
		*) bad_fmt='ELF' ;; \
	esac; \
	if find . -type f \( -name '*.o' -o -name '*.so' -o -name '*.so.*' -o -name '*.dylib' \) -exec file {} + 2>/dev/null | grep -vq "$$bad_fmt"; then \
		echo "  CLEAN stale foreign build outputs"; \
		find . -type f \( -name '*.o' -o -name '*.so' -o -name '*.so.*' -o -name '*.dylib' \) -delete; \
	fi

# ---------------------------------------------------------------------------
# Top-level aggregates
# ---------------------------------------------------------------------------
BUILD_FLAVOR := $(if $(filter true,$(HAS_LSQUIC)),lsquic,openssl)
FLAVOR_STAMP := .build-flavor

# Runs before everything (prepare depends on it): if the requested flavor
# differs from the stamp, delete flavor-dependent objects so they rebuild.
# The cmake submodules are handled separately (lws has its own cache guard;
# boringssl/lsquic/secp256k1/lmdb are flavor-independent).
flavor-check:
	@prev=$$(cat $(FLAVOR_STAMP) 2>/dev/null || echo none); \
	if [ "$$prev" != "$(BUILD_FLAVOR)" ] && \
	   find c-libp2p/v2/src -name '*.o' 2>/dev/null | grep -q .; then \
		echo "  FLAVOR SWITCH $$prev -> $(BUILD_FLAVOR): cleaning flavor-dependent objects"; \
		find $(MODULES) main test c-libp2p/v2/src -name '*.o' -delete 2>/dev/null; \
		rm -f main/ipfs test/test_ipfs test/test_c_libnostr_standalone \
			test/test_nostr_interop_probe test/test_nostr_event_gen \
			test/test_nostr_stream_client cmd/c-gnostr/c-gnostr; \
	fi
	@echo "$(BUILD_FLAVOR)" > $(FLAVOR_STAMP)

prepare: flavor-check

all: prepare $(SUBMODULES) $(MODULES) $(SCRIPTS) build-test-module libipfs.a

# -j ordering: modules link against submodule artifacts (libp2p, secp256k1,
# lmdb, lws, libnostr) — without these edges make -j runs them concurrently
# with the submodule (re)builds and links against half-written archives.
$(SUBMODULES): prepare
$(MODULES): $(SUBMODULES)
# main links every other module's objects and its Makefile globs them at
# parse time — on a clean tree the globs stay literal unless main runs LAST.
main: $(filter-out main,$(MODULES))
$(SCRIPTS): $(MODULES)

clean: $(addprefix clean-,$(SUBMODULES)) $(addprefix clean-,$(MODULES)) clean-$(SCRIPTS) clean-build-test-module
	rm -f libipfs.a

clean-all: clean

rebuild: clean all

# Ergonomic alias: a from-scratch build. `all` includes libipfs.a and is
# incremental; `build` guarantees nothing stale survives.
build: rebuild

# ---------------------------------------------------------------------------
# Formatting & static analysis (.clang-format / .clang-tidy)
# ---------------------------------------------------------------------------
# Defaults to uncommitted .c/.h files so existing modules are never
# mass-reformatted; pass FILES='blocks/block.c ...' to target specific files.
CLANG_FORMAT ?= $(shell command -v clang-format 2>/dev/null || echo /opt/homebrew/opt/llvm/bin/clang-format)
CLANG_TIDY ?= $(shell command -v clang-tidy 2>/dev/null || echo /opt/homebrew/opt/llvm/bin/clang-tidy)
FILES ?= $(shell git status --porcelain -- '*.c' '*.h' | awk '{print $$NF}' | grep -v '^thirdparty/' || true)
LINT_INCLUDES := -Iinclude -Ic-libp2p/include -Ic-libp2p/v2/include \
	-Ic-libp2p/c-multiaddr/include -Ic-libp2p/c-multihash/include -Ic-libp2p/c-protobuf \
	-Isecp256k1/include -Ilmdb/libraries/liblmdb -Ic-libnostr/include -Ic-libnostr/build/include

format:
	@if [ -z "$(strip $(FILES))" ]; then \
		echo "usage: make format FILES='path/to/file.c ...' (or edit uncommitted .c/.h files)"; \
	else \
		$(CLANG_FORMAT) --style=file -i $(FILES); \
	fi

format-check:
	@if [ -z "$(strip $(FILES))" ]; then \
		echo "usage: make format-check FILES='path/to/file.c ...' (or edit uncommitted .c/.h files)"; \
	else \
		$(CLANG_FORMAT) --style=file --dry-run --Werror $(FILES); \
	fi

lint:
	@if [ -z "$(strip $(FILES))" ]; then \
		echo "usage: make lint FILES='path/to/file.c ...' (or edit uncommitted .c/.h files)"; \
	else \
		$(CLANG_TIDY) --config-file=.clang-tidy $(FILES) -- -std=gnu99 -DHAS_LIBWEBSOCKETS=1 $(LINT_INCLUDES); \
	fi

# Worktree-safe hook install (.git may be a gitfile, so use core.hooksPath).
hooks:
	git config core.hooksPath githooks
	@echo "git hooks enabled: githooks/pre-push (clang-format ratchet; SKIP_FORMAT_HOOK=1 to bypass)"

hooks-uninstall:
	@git config --unset core.hooksPath || true
	@echo "git hooks path reset to .git/hooks"

# Depends on install (not just all): the epilogue tells users to run the
# installed c-ipfs, so it must match the build that produced the archive.
selfhost: install
	@# DEBUG=true is exported for the build; strip it so debug scopes do not
	@# pollute the CLI output the script parses.
	env -u DEBUG ./scripts/selfhost.sh

# ---------------------------------------------------------------------------
# Install
# ---------------------------------------------------------------------------
# Installs as 'c-ipfs' by default so an existing kubo 'ipfs' on PATH is never
# shadowed silently; use `make install BIN_NAME=ipfs` for the classic name.
# Default prefix: /opt/homebrew on Apple-Silicon macs where it is writable
# (no sudo), else /usr/local (may need `sudo make install` on macOS).
ifeq ($(shell uname -s),Darwin)
  ifeq ($(shell [ -w /opt/homebrew/bin ] && echo yes),yes)
    PREFIX ?= /opt/homebrew
  else
    PREFIX ?= /usr/local
  endif
else
  PREFIX ?= /usr/local
endif
BIN_NAME ?= c-ipfs
LIB_DIR := $(PREFIX)/lib/c-ipfs

install: all
	@mkdir -p $(DESTDIR)$(PREFIX)/bin 2>/dev/null || { \
		echo "error: cannot create $(PREFIX)/bin"; \
		echo "hint: sudo make install, or make install PREFIX=~/.local"; \
		exit 1; }
	install -m 755 main/ipfs $(DESTDIR)$(PREFIX)/bin/$(BIN_NAME)
	install -m 755 cmd/c-gnostr/c-gnostr $(DESTDIR)$(PREFIX)/bin/c-gnostr
	install -m 755 cmd/git-remote-ipfs/git-remote-ipfs $(DESTDIR)$(PREFIX)/bin/git-remote-ipfs
	ln -f $(DESTDIR)$(PREFIX)/bin/git-remote-ipfs $(DESTDIR)$(PREFIX)/bin/git-remote-ipns
	@# Rust bins (cipfs/cipfswatch/cgnostr): installed when cargo is
	@# available; the release pipeline builds them unconditionally.
	@if command -v cargo >/dev/null 2>&1; then \
		(cd rust && CIPFS_LIB_DIR=$(CURDIR) cargo build --release --locked) && \
		install -m 755 rust/target/release/cipfs $(DESTDIR)$(PREFIX)/bin/cipfs && \
		install -m 755 rust/target/release/cipfswatch $(DESTDIR)$(PREFIX)/bin/cipfswatch && \
		install -m 755 rust/target/release/cgnostr $(DESTDIR)$(PREFIX)/bin/cgnostr && \
		echo "installed rust bins: cipfs cipfswatch cgnostr"; \
	else \
		echo "note: cargo not found — skipping rust bins (cipfs/cipfswatch/cgnostr)"; \
	fi
	# libp2p is statically linked — no dylib to install, no rpath surgery.
	# The v0.1.54 hardlink-ordering trap died with them.
	ln -f $(DESTDIR)$(PREFIX)/bin/$(BIN_NAME) $(DESTDIR)$(PREFIX)/bin/$(BIN_NAME)watch
	@echo "installed: $(DESTDIR)$(PREFIX)/bin/$(BIN_NAME) (self-contained, static libp2p)"

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/$(BIN_NAME) $(DESTDIR)$(PREFIX)/bin/$(BIN_NAME)watch \
		$(DESTDIR)$(PREFIX)/bin/c-gnostr
	rm -rf $(DESTDIR)$(LIB_DIR)

# ---------------------------------------------------------------------------
# libipfs.a — fat static archive for embedders (#49 phase 6: gnostr-pool
# links a static archive in place of the kubo Go FFI). All module objects +
# the c-libp2p v2 stack + the companion static archives, merged into one
# linkable libipfs.a. Consumer link line (documented in docs/EMBEDDING.md):
#   cc app.o libipfs.a -lpthread -lresolv -lm -lcurl -lz -lssl -lcrypto
#   (macOS: -framework SystemConfiguration -framework CoreFoundation)
# ---------------------------------------------------------------------------
LIBIPFS_OBJS = ffi/*.o blocks/*.o car/*.o cid/*.o cmd/*.o \
	$(filter-out cmd/ipfs/main.o,$(wildcard cmd/ipfs/*.o)) \
	commands/*.o commands/cli/*.o core/*.o crypto/*.o datastore/*.o \
	dnslink/*.o exchange/bitswap/*.o flatfs/*.o importer/*.o ipld/*.o \
	journal/*.o merkledag/*.o multibase/*.o namesys/*.o nostr/*.o path/*.o \
	pin/*.o pubsub/*.o repo/init.o repo/fsrepo/*.o repo/config/*.o \
	routing/*.o rbsr/*.o security/*.o thirdparty/ipfsaddr/*.o transport/*.o \
	unixfs/*.o util/*.o bitcoin/*.o \
	c-libp2p/c-protobuf/protobuf.o c-libp2p/c-protobuf/varint.o \
	c-libp2p/v2/src/conn/*.o c-libp2p/v2/src/crypto/*.o c-libp2p/v2/src/net/*.o \
	c-libp2p/v2/src/identify/*.o c-libp2p/v2/src/peer/*.o c-libp2p/v2/src/swarm/*.o \
	c-libp2p/v2/src/utils/*.o
LIBIPFS_ARS = c-libp2p/libp2p.a c-libp2p/c-multihash/libmultihash.a \
	c-libp2p/c-multiaddr/libmultiaddr.a \
	libwebsockets/build-c-ipfs/lib/libwebsockets.a \
	c-libnostr/build/libnostr.a lmdb/libraries/liblmdb/liblmdb.a \
	secp256k1/.libs/libsecp256k1.a

# HAS_LSQUIC builds compile tls.c/noise.c against vendored BoringSSL and
# quic_dial.c against lsquic, whose symbols (CBB_*, EVP_AEAD_*, lsquic_*)
# system OpenSSL does NOT export and no other listed archive provides —
# both archives must ride inside libipfs.a or embed consumers cannot link
# (v0.2.1: boringssl missing; v0.2.2: lsquic missing). liblsquic's own
# external refs are boringssl + zlib (-lz, already in the consumer line) +
# libm/libc, so this closes the set. The merge makes the archive C++, so
# consumers also need -lstdc++ / -lc++. OpenSSL-flavor builds (HAS_LSQUIC
# unset) have no such refs and must NOT merge these — keying on the build
# flag, not the build dir, keeps a local OpenSSL build on a machine with
# stale boringssl/lsquic dirs from going franken.
ifeq ($(HAS_LSQUIC),true)
LIBIPFS_ARS += boringssl/build-c-ipfs/libssl.a boringssl/build-c-ipfs/libcrypto.a \
	lsquic/build-c-ipfs/src/liblsquic/liblsquic.a
endif

# The embed archive. `all` includes this target (the stale-archive trap bit
# three times: the archive silently kept old objects/version stamps while
# the tree moved on), so the merge depends on the build products directly —
# NOT on `all`, which would be a dependency cycle.
libipfs.a: prepare $(SUBMODULES) $(MODULES)
	rm -f libipfs.a
ifeq ($(shell uname -s),Darwin)
	# /usr/bin/libtool ABSOLUTE: CI puts GNU libtool's gnubin on PATH (the
	# secp256k1 autoconf build needs it), and GNU libtool has no -static —
	# it ate this recipe on the v0.2.2 macOS legs ("unrecognised option:
	# '-static'"). Apple's libtool is the one that merges archives.
	/usr/bin/libtool -static -o libipfs.a $(LIBIPFS_OBJS) $(LIBIPFS_ARS)
else
	@rm -f /tmp/libipfs-mri.$$$$; \
	echo "create libipfs.a" > /tmp/libipfs-mri.$$$$; \
	for a in $(LIBIPFS_ARS); do echo "addlib $$a" >> /tmp/libipfs-mri.$$$$; done; \
	for o in $(LIBIPFS_OBJS); do echo "addmod $$o" >> /tmp/libipfs-mri.$$$$; done; \
	echo "save" >> /tmp/libipfs-mri.$$$$; echo "end" >> /tmp/libipfs-mri.$$$$; \
	ar -M < /tmp/libipfs-mri.$$$$ && ranlib libipfs.a && rm -f /tmp/libipfs-mri.$$$$
endif
	@echo "libipfs.a: $$(du -h libipfs.a | cut -f1) — $(words $(LIBIPFS_ARS)) archives merged"

# Rust workspace (libipfs.a consumers): build/test/lint via Cargo.mk, which
# lives at the repo ROOT (CARGO_MANIFEST defaults to rust/Cargo.toml; the
# rust/Makefile include is for working from rust/ directly). Do NOT pass
# -C rust — with it, make cannot find the root Cargo.mk and the step dies
# with exit 2 (silent: newer pushes cancel the red run; bit us for weeks).
# Not part of `all` — the rust side is a consumer, not a build dependency.
rust:
	$(MAKE) -f Cargo.mk build

rust-test:
	$(MAKE) -f Cargo.mk test

# ---------------------------------------------------------------------------
# Submodule builds
# ---------------------------------------------------------------------------
c-libp2p: libwebsockets
	cd c-libp2p && $(MAKE) all
	cd c-libp2p/v2 && $(MAKE) all

lmdb:
	@case "$$(uname -s)" in \
		MSYS*|CYGWIN*) LMDB_XCFLAGS="-fno-unwind-tables -DMDB_USE_ROBUST=0" ;; \
		*) LMDB_XCFLAGS="-fno-unwind-tables" ;; \
	esac; \
	echo "  lmdb XCFLAGS=$$LMDB_XCFLAGS"; \
	cd lmdb/libraries/liblmdb && $(MAKE) all XCFLAGS="$$LMDB_XCFLAGS"

# Root secp256k1 (bitcoin-core, pinned in .gitmodules): THE secp256k1 for
# all c-ipfs code (nostr/, crypto/, FFI, main). The differential gates build
# upstream jb55/nostril out-of-tree (test/scripts/nostril_upstream.sh).
secp256k1:
	@# Fresh clone/pull without submodule init leaves an empty dir —
	@# autogen.sh missing, Error 127 (bitten on DeepSpaceM1).
	@if [ ! -f secp256k1/autogen.sh ]; then \
		git submodule update --init secp256k1; \
	fi
	@# Stale-configure-cache guard for act containers (linux vs macOS).
	@# uname says arm64 where config triplets say aarch64 — normalize or the
	@# guard eats a perfectly good fresh configure (bitten on the first run).
	@# This MUST run before the configure-if-missing block: the guard deletes
	@# Makefile + config.status, and nothing after it re-configures — a
	@# macOS-configured tree fed to a Linux container died with "no makefile
	@# found" (docker-cross local run).
	@if [ -f secp256k1/config.log ]; then \
		host_triplet=$$(grep "^host='" secp256k1/config.log | head -1 | sed "s/host='//;s/'$$//"); \
		current_arch=$$(uname -m); \
		[ "$$current_arch" = "arm64" ] && current_arch=aarch64; \
		current_os=$$(uname -s | tr '[:upper:]' '[:lower:]'); \
		if ! echo "$$host_triplet" | grep -q "$$current_arch" 2>/dev/null || \
		   ! echo "$$host_triplet" | grep -q "$$current_os" 2>/dev/null; then \
			echo "  CLEAN stale secp256k1 configure cache ($$host_triplet != $$current_arch-$$current_os)"; \
			rm -rf secp256k1/config.log secp256k1/config.status secp256k1/Makefile secp256k1/src/*.lo secp256k1/src/.libs; \
		fi; \
	fi
	@if [ ! -f secp256k1/config.log ]; then \
		cd secp256k1 && \
		(if [ ! -x ./configure ]; then ./autogen.sh; fi) && \
		CFLAGS="-std=c99 -O2" ./configure --disable-shared --disable-tests --disable-benchmark --disable-examples --enable-module-ecdh --enable-module-schnorrsig --enable-module-extrakeys; \
	fi
	@# -j1: secp256k1's libtool build races under inherited -j (ar runs before
	@# precomputed_ecmult_gen.o exists — bitten on M1 twice).
	cd secp256k1 && $(MAKE) -j1

# lws WITH TLS (wss dial + nostr relay publish need it). Per-flavor TLS:
# HAS_LSQUIC builds compile lws against vendored BoringSSL (-DLWS_WITH_BORINGSSL
# selects lws's boringssl code paths; one TLS stack in the binary, fully
# static, no openssl runtime dep). OpenSSL-flavor builds use Homebrew
# openssl@3 — the SAME major the link line uses; the unversioned
# /opt/homebrew/opt/openssl now points at @4 and mixing 3/4 is a franken.
# Linux OpenSSL flavor resolves the .so via cc -print-file-name: lws's cmake
# turns BARE names ("ssl;crypto") into bogus absolute paths (/src/ssl), every
# LWS_HAVE_* link check then fails, and lws compiles its pre-1.1 OpenSSL
# fallback against opaque OpenSSL 3 structs (found by the alpine probe).
ifeq ($(HAS_LSQUIC),true)
libwebsockets: boringssl
	@if [ -d libwebsockets/build-c-ipfs ] && { \
		[ ! -f libwebsockets/build-c-ipfs/lib/libwebsockets.a ] || \
		! grep -q "LWS_WITH_SSL:[A-Z]*=ON" libwebsockets/build-c-ipfs/CMakeCache.txt 2>/dev/null || \
		! grep -q "LWS_WITH_SHARED:[A-Z]*=OFF" libwebsockets/build-c-ipfs/CMakeCache.txt 2>/dev/null || \
		! grep -q "LWS_WITH_BORINGSSL:[A-Z]*=ON" libwebsockets/build-c-ipfs/CMakeCache.txt 2>/dev/null || \
		! grep -q "LWS_OPENSSL_INCLUDE_DIRS:[A-Z]*=$(CURDIR)/boringssl/include" libwebsockets/build-c-ipfs/CMakeCache.txt 2>/dev/null || \
		! grep -q "LWS_OPENSSL_LIBRARIES:[A-Z]*=$(CURDIR)/boringssl/build-c-ipfs/libssl" libwebsockets/build-c-ipfs/CMakeCache.txt 2>/dev/null; \
	}; then \
		echo "  CLEAN stale libwebsockets build (flags drifted)"; \
		rm -rf libwebsockets/build-c-ipfs; \
	fi
	@if [ ! -f libwebsockets/build-c-ipfs/lib/libwebsockets.a ]; then \
		cmake -B libwebsockets/build-c-ipfs -S libwebsockets -DLWS_WITH_SSL=ON -DLWS_WITH_HTTP3=OFF -DLWS_WITH_BORINGSSL=ON \
			-DLWS_OPENSSL_INCLUDE_DIRS=$(CURDIR)/boringssl/include \
			-DLWS_OPENSSL_LIBRARIES="$(CURDIR)/boringssl/build-c-ipfs/libssl.a;$(CURDIR)/boringssl/build-c-ipfs/libcrypto.a" \
			-DLWS_WITH_SHARED=OFF -DLWS_WITHOUT_TESTAPPS=ON -DLWS_WITHOUT_TEST_SERVER=ON -DLWS_WITHOUT_TEST_CLIENT=ON -DLWS_WITHOUT_EXTENSIONS=ON \
			-DCMAKE_BUILD_TYPE=Release -DLWS_STATIC_PIC=ON && \
		cmake --build libwebsockets/build-c-ipfs -j$(shell sysctl -n hw.ncpu 2>/dev/null || echo 4); \
	fi
else
libwebsockets:
	@if [ -d libwebsockets/build-c-ipfs ] && { \
		[ ! -f libwebsockets/build-c-ipfs/lib/libwebsockets.a ] || \
		! grep -q "LWS_WITH_SSL:[A-Z]*=ON" libwebsockets/build-c-ipfs/CMakeCache.txt 2>/dev/null || \
		! grep -q "LWS_WITH_SHARED:[A-Z]*=OFF" libwebsockets/build-c-ipfs/CMakeCache.txt 2>/dev/null || \
		grep -q "LWS_WITH_BORINGSSL:[A-Z]*=ON" libwebsockets/build-c-ipfs/CMakeCache.txt 2>/dev/null || \
		grep -q "LWS_OPENSSL_LIBRARIES:[A-Z]*=.*boringssl/build-c-ipfs/libssl" libwebsockets/build-c-ipfs/CMakeCache.txt 2>/dev/null; \
	}; then \
		echo "  CLEAN stale libwebsockets build (flags drifted)"; \
		rm -rf libwebsockets/build-c-ipfs; \
	fi
	@if [ ! -f libwebsockets/build-c-ipfs/lib/libwebsockets.a ]; then \
		case "$$(uname -s)" in \
		Darwin) SSL_INC=$$(brew --prefix openssl@3)/include; \
			SSL_LIBS="$$(brew --prefix openssl@3)/lib/libssl.dylib;$$(brew --prefix openssl@3)/lib/libcrypto.dylib" ;; \
		MSYS*|CYGWIN*) SSL_INC=/usr/include; \
			if [ ! -f "$$SSL_INC/openssl/ssl.h" ] && command -v pkg-config >/dev/null 2>&1; then \
				SSL_INC=$$(pkg-config --variable=includedir openssl 2>/dev/null || echo /usr/include); \
			fi; \
			if [ ! -f "$$SSL_INC/openssl/ssl.h" ]; then \
				echo "error: openssl/ssl.h not found -- install openssl-devel (or build with HAS_LSQUIC=true)" >&2; exit 1; \
			fi; \
			if [ -f /usr/lib/libssl.dll.a ]; then \
				SSL_LIBS="/usr/lib/libssl.dll.a;/usr/lib/libcrypto.dll.a"; \
			else \
				SSL_LIBS="$$(cc -print-file-name=libssl.dll.a);$$(cc -print-file-name=libcrypto.dll.a)"; \
			fi ;; \
		*) SSL_INC=/usr/include; \
			if [ ! -f "$$SSL_INC/openssl/ssl.h" ] && command -v pkg-config >/dev/null 2>&1; then \
				SSL_INC=$$(pkg-config --variable=includedir openssl 2>/dev/null || echo /usr/include); \
			fi; \
			if [ ! -f "$$SSL_INC/openssl/ssl.h" ]; then \
				echo "error: openssl/ssl.h not found — install libssl-dev (or build with HAS_LSQUIC=true)" >&2; exit 1; \
			fi; \
			SSL_LIBS="$$(cc -print-file-name=libssl.so);$$(cc -print-file-name=libcrypto.so)" ;; \
		esac; \
		cmake -B libwebsockets/build-c-ipfs -S libwebsockets -DLWS_WITH_SSL=ON -DLWS_WITH_HTTP3=OFF \
			-DLWS_OPENSSL_INCLUDE_DIRS="$$SSL_INC" \
			-DLWS_OPENSSL_LIBRARIES="$$SSL_LIBS" \
			-DLWS_WITH_SHARED=OFF -DLWS_WITHOUT_TESTAPPS=ON -DLWS_WITHOUT_TEST_SERVER=ON -DLWS_WITHOUT_TEST_CLIENT=ON -DLWS_WITHOUT_EXTENSIONS=ON \
			-DCMAKE_BUILD_TYPE=Release -DLWS_STATIC_PIC=ON && \
		cmake --build libwebsockets/build-c-ipfs -j$(shell sysctl -n hw.ncpu 2>/dev/null || echo 4); \
	fi
endif

# -Wno-stringop-overflow is GCC-only; clang++ rejects it under BoringSSL's
# -Werror, so only pass it when the C++ compiler cmake will use accepts it.
# BoringSSL picks clang-only warnings from the C compiler ID and applies them
# to C++ too, so CC and CXX must be the same family (e.g. CC=clang CXX=clang++).
# Build only the ssl/crypto targets: the default target also builds boringssl's
# test binaries, and ssl_test.cc trips gcc-12's -Werror=array-bounds false
# positive on Debian 12 (ubuntu-latest/gcc-13 does not reproduce). The tests
# are not shipped; lsquic only needs libssl.a + libcrypto.a.
# (Comment stays at column 0: tab-indented lines without a trailing backslash
# would split the recipe into separate shells and drop BORINGSSL_CXX_FLAGS.)
boringssl:
	@BORINGSSL_CXX_FLAGS=""; \
	if echo 'int x;' | $${CXX:-c++} -x c++ -Werror -Wno-stringop-overflow -fsyntax-only - >/dev/null 2>&1; then \
		BORINGSSL_CXX_FLAGS="-Wno-stringop-overflow"; \
	fi; \
	if [ ! -f boringssl/build-c-ipfs/libssl.a ]; then \
		cmake -B boringssl/build-c-ipfs -S boringssl -DCMAKE_BUILD_TYPE=Release \
			-DCMAKE_CXX_FLAGS="$$BORINGSSL_CXX_FLAGS" && \
		cmake --build boringssl/build-c-ipfs --target ssl crypto -j$(shell sysctl -n hw.ncpu 2>/dev/null || echo 4); \
	fi

lsquic: boringssl
	@if [ ! -f lsquic/build-c-ipfs/src/liblsquic/liblsquic.a ]; then \
		cmake -B lsquic/build-c-ipfs -S lsquic -DCMAKE_BUILD_TYPE=Release -DSSLLIB_INCLUDE=$(CURDIR)/boringssl/include -DLIBSSL_LIB=$(CURDIR)/boringssl/build-c-ipfs && \
		cmake --build lsquic/build-c-ipfs -j$(shell sysctl -n hw.ncpu 2>/dev/null || echo 4); \
	fi

c-libnostr: secp256k1
	@if [ ! -f c-libnostr/build/libnostr.a ]; then \
		cmake -B c-libnostr/build -S c-libnostr -DCMAKE_BUILD_TYPE=Release \
			-DSECP256K1_LIB_DIR=$(CURDIR)/secp256k1/.libs \
			-DSECP256K1_INCLUDE_DIRS=$(CURDIR)/secp256k1/include \
			-DSECP256K1_FOUND=TRUE \
			-DNOSTR_FEATURE_RELAY=OFF -DBUILD_SHARED_LIBS=OFF \
			&& cmake --build c-libnostr/build --target nostr_static -j$(shell sysctl -n hw.ncpu 2>/dev/null || echo 4); \
	fi

# ---------------------------------------------------------------------------
# Module builds
# ---------------------------------------------------------------------------
$(MODULES):
	cd $@ && $(MAKE) all

transport: libwebsockets

# ---------------------------------------------------------------------------
# Clean targets
# ---------------------------------------------------------------------------
clean-c-libp2p:
	-cd c-libp2p && $(MAKE) clean
	-cd c-libp2p/v2 && $(MAKE) clean

clean-lmdb:
	-cd lmdb/libraries/liblmdb && $(MAKE) clean

clean-libwebsockets:
	-rm -rf libwebsockets/build-c-ipfs

clean-boringssl:
	-rm -rf boringssl/build-c-ipfs

clean-lsquic:
	-rm -rf lsquic/build-c-ipfs

clean-c-libnostr:
	-rm -rf c-libnostr/build

scripts:
	cd scripts && $(MAKE) all

clean-scripts:
	-cd scripts && $(MAKE) clean

# Explicit multi-target rule. Do NOT replace with a clean-% pattern rule:
# GNU Make 3.81 silently skips pattern rules for targets declared .PHONY
# ("Nothing to be done"), which left every module's *.o stale across
# `make clean` — only submodules (with explicit clean rules) were cleaned.
$(addprefix clean-,$(MODULES)):
	-cd $(@:clean-%=%) && $(MAKE) clean

# Ordered after main: both link lists compile shared ../crypto + ../nostr
# objects via their own pattern rules — running them in parallel under -j
# races the shared .o files (observed as missing-object failures on clean
# builds).
build-test-module: main
	cd test && $(MAKE) all

clean-build-test-module:
	-cd test && $(MAKE) clean

# ---------------------------------------------------------------------------
# Testing
# ---------------------------------------------------------------------------
TEST_BIN     := test/test_ipfs
TESTS        ?=
TEST_TIMEOUT ?= 300

# Portable timeout: Linux has `timeout`, macOS often needs `gtimeout` (coreutils)
TIMEOUT_CMD := $(shell command -v timeout 2>/dev/null || command -v gtimeout 2>/dev/null)

test-build: all
	cd test && $(MAKE) all

test-run:
	@if [ ! -f $(TEST_BIN) ]; then \
		echo "  ERROR: $(TEST_BIN) not found. Run 'make test-build' first."; \
		exit 1; \
	fi
	@if [ -n "$(TIMEOUT_CMD)" ]; then \
		$(TIMEOUT_CMD) $(TEST_TIMEOUT) $(TEST_BIN) $(TESTS); \
	else \
		echo "  WARNING: no timeout command found (install 'coreutils' on macOS)."; \
		echo "           Running tests without timeout protection."; \
		$(TEST_BIN) $(TESTS); \
	fi
	@echo "--- c-libnostr standalone smoke test ---"
	@cd test && $(MAKE) test_c_libnostr_standalone && ./test_c_libnostr_standalone

test: test-build test-run

# Everything: battery + all maintained gates (sync/tui/nostr/blossom/webui/
# kubo-interop/helia/nat-triangle), auto-skipping suites whose dependency
# (kubo, node, helia deps, lsquic build, network) is missing.
#   make test-all                local suites
#   make test-all NETWORK=1      + public-network suites
#   make test-all KUBO=/path     pick the kubo binary
test-all:
	NETWORK='$(NETWORK)' HAS_LSQUIC=true ./test/scripts/test_all.sh

# ---------------------------------------------------------------------------
# Helia (JS libp2p) interop harness — see helia/README.md and docs/INTEROP.md
# ---------------------------------------------------------------------------
helia:
	cd helia && npm ci --no-audit --no-fund

helia-serve: helia
	cd helia && $(if $(BOOTSTRAP),,NO_BOOTSTRAP=1) node server.js

test-helia: all
	./test/scripts/test_helia_interop.sh

# Cross-version interop: previous published release vs current tree over the
# wire — catches protocol self-drift a same-build battery cannot see
# (two daemons; two libipfs.a archives can never share one process).
cross-version: main
	CROSS_VERSION_CURRENT=$(CURDIR)/main/ipfs ./test/scripts/test_cross_version.sh

# Fractal binary over a REAL nostr relay: packetize -> broadcast (kinds
# 39078/39079) -> fetch from the relay only -> XOR-repair -> bit-verify
# (sha256) -> EXECUTE the reconstructed binary. Needs network + a reachable
# relay (NOSTR_RELAY override; default syd1).
fractal-nostr: main
	./test/scripts/test_fractal_binary_nostr.sh

# WASM codec kit + browser playground (docs/wasm/index.html):
#   make wasm-build                     build cipfs-codec.wasm (emcc or Docker) + sync docs/wasm/
#   make wasm-serve                     build if needed + serve http://127.0.0.1:8088/ (opens browser)
#   make wasm-serve WASM_PORT=9000 WASM_OPEN=0    custom port, no browser launch
#   make wasm-serve REBUILD=1           force a fresh WASM build before serving
WASM_PORT ?= 8088
WASM_OPEN ?= 1
wasm-build:
	@if command -v emcc >/dev/null 2>&1; then $(MAKE) -C wasm all; \
	elif command -v docker >/dev/null 2>&1; then $(MAKE) -C wasm docker; \
	else echo "error: neither emcc nor docker is available to build wasm/cipfs-codec.wasm" >&2; exit 1; fi
	cp wasm/build/cipfs-codec.wasm wasm/build/cipfs-codec-glue.mjs wasm/cipfs-codec.mjs docs/wasm/

wasm-serve:
	@if [ "$(REBUILD)" = "1" ] || [ ! -f wasm/build/cipfs-codec.wasm ] || [ ! -f docs/wasm/cipfs-codec.wasm ]; then $(MAKE) wasm-build; fi
	python3 scripts/serve_wasm.py --port $(WASM_PORT) $(if $(filter 0,$(WASM_OPEN)),,--open)

# Two-machine NAT-traversal / DCUtR test — wraps scripts/nat-test.sh
# (procedure: docs/TESTING_REAL_NAT.md). Usage:
#   make nat-test                                    show role usage
#   make nat-test ROLE=relay                         machine 1: run the Helia relay
#   make nat-test ROLE=client RELAY_ADDR=/ip4/...    machine 2: autorelay client
#   make nat-test ROLE=dial CIRCUIT_ADDR=/ip4/...    dialer: connect + watch upgrade
export KUBO
export PUBLIC
nat-test:
	./scripts/nat-test.sh $(ROLE) $(or $(RELAY_ADDR),$(CIRCUIT_ADDR))

# Official ipfs-webui interop (#45):
#   make webui-test           headless: extract dist (c-ipfs dag import+get,
#                             kubo fallback), daemon+proxy, API contract gate
#   make webui-test OPEN=1    ...and open the webui in a browser
webui-test:
	./test/scripts/test_webui_full.sh

# Multi-machine gates (manual LAN / droplet — not hermetic, not in CI):
#   make mm-comms [PIPE_DEBUG=1]   3-channel comms (nostr note + DM + WAN pubsub)
#   make mm-git                    git-remote-ipfs clone/push/republish matrix
#   make mm-watch MM_PEER_ADDR=... ipfswatch --topic announce + remote cat
#   make mm-matrix [PIPE_DEBUG=1]  comms + git (+ watch when MM_PEER_ADDR set)
PIPE_DEBUG ?= 0
MM_SSH ?= git@DeepSpaceM1.local
MM_API_REMOTE ?= 127.0.0.1:15511
mm-comms: main
	PIPE_DEBUG=$(PIPE_DEBUG) ./test/scripts/test_multimachine_comms.sh

mm-git: main
	CIPFS="$(CURDIR)/main/ipfs" IPFS_PATH="$${IPFS_PATH:-/tmp/ipfs-gitrt-mm}" ./test/scripts/test_git_remote_ipfs_mm.sh

LOCAL_API ?= 127.0.0.1:5512
mm-watch: main
	@test -n "$(MM_PEER_ADDR)" || { echo "error: MM_PEER_ADDR=/ip4/<ip>/tcp/<port>/p2p/<peer> required"; exit 2; }
	IPFS_BIN="$(CURDIR)/main/ipfs" MM_PEER_ADDR="$(MM_PEER_ADDR)" MM_SSH="$(MM_SSH)" MM_API_REMOTE="$(MM_API_REMOTE)" LOCAL_API="$(LOCAL_API)" bash ./test/scripts/test_ipfswatch_topic_mm.sh

mm-matrix: mm-comms mm-git
	@if [ -n "$(MM_PEER_ADDR)" ]; then $(MAKE) mm-watch MM_PEER_ADDR="$(MM_PEER_ADDR)"; fi

mm-fractal: main
	./test/scripts/test_fractal_parity_mm.sh

mm-fractal-bin: main
	RELEASE_TAG="$(or $(RELEASE_TAG),v0.6.5)" ./test/scripts/test_fractal_binary_mm.sh

mm-fractal-car: main
	RELEASE_TAG="$(or $(RELEASE_TAG),v0.6.5)" ./test/scripts/test_fractal_car_nostr.sh

mm-bench-fractal: main
	./test/scripts/bench_fractal_vs_ipfs.sh

test-watch-fractal: main
	./test/scripts/test_ipfswatch_fractal.sh

# Nostr relay crawler + ASMap (docs/PLAN_NOSTR_CRAWLER.md):
#   make crawl CRAWL_ARGS='--report'   run the relay crawler (uses IPFS_PATH)
#   make asmap [ASMAP_ARGS='...']      build the relay ASMap (Bitcoin raw codec)
#     e.g. make asmap ASMAP_ARGS='--prefix-map prefixes.csv --raw asmap.raw --lookup 1.2.3.4'
crawl: main
	./main/ipfs nostr crawl $(CRAWL_ARGS)

asmap: main
	./main/ipfs nostr asmap $(ASMAP_ARGS)

# ---------------------------------------------------------------------------
# Help  (act targets live in ACT.mk: make act-help)
# ---------------------------------------------------------------------------
help:
	@echo "c-ipfs build commands"
	@echo ""
	@echo "  make all                Build everything (submodules + modules + tests)"
	@echo "  make clean              Remove all build artifacts"
	@echo "  make rebuild            clean + all"
	@echo "  make selfhost           Build then run self-host script"
	@echo "  make webui-test         Official ipfs-webui interop test (OPEN=1 opens a browser)"
	@echo "  make wasm-build         Build cipfs-codec.wasm (emcc or Docker) + sync docs/wasm/"
	@echo "  make wasm-serve         Serve the WASM playground at http://127.0.0.1:8088/ (WASM_PORT, WASM_OPEN=0)"
	@echo "  make test-all           Run every maintained suite (NETWORK=1 adds network suites)"
	@echo "  make install            Install to PREFIX (default /usr/local) as BIN_NAME (default c-ipfs)"
	@echo "  make uninstall          Remove the installed binary and libs"
	@echo "  make format             clang-format -i changed C files (or FILES='...'; .clang-format)"
	@echo "  make format-check       clang-format --dry-run --Werror (or FILES='...')"
	@echo "  make lint               clang-tidy on changed C files (or FILES='...'; .clang-tidy)"
	@echo "  make hooks              Enable githooks/pre-push clang-format ratchet (core.hooksPath)"
	@echo "  make hooks-uninstall    Reset core.hooksPath back to default"
	@echo "  make act-build              Run the CI build job locally (see ACT.mk / make act-help)"
	@echo "  make act-kubo-interop       Run the Kubo interop job locally"
	@echo "  make act-helia              Run the whole Helia Interoperability workflow locally"
	@echo "  make act-helia-interop      Just the helia-interop job"
	@echo "  make act-kubo-relay-interop Just the kubo-relay-interop job"
	@echo "  make act-nat-triangle       Just the nat-triangle job"
	@echo ""
	@echo "rust workspace (Cargo.mk — also: make -f Cargo.mk help):"
	@echo "  make rust               Build the rust bins (cipfs/cipfswatch/cgnostr)"
	@echo "  make rust-test          Full rust suite vs repo-root libipfs.a"
	@echo "  make -f Cargo.mk help    All rust targets (clippy, fmt, alignment, publish-dry-run...)"
	@echo "  make act-job ACT_JOB=<job> ACT_WORKFLOW=<file>   Any job (default ci-act.yml)"
	@echo "  make act-list               List workflows and jobs"
	@echo ""
	@echo "Submodule targets:"
	@echo "  make c-libp2p           Build c-libp2p submodule"
	@echo "  make lmdb               Build LMDB submodule"
	@echo ""
	@echo "Module targets:"
	@echo "  make <module>           Build a single module (e.g., make namesys)"
	@echo ""
	@echo "Test targets:"
	@echo "  make test               Build and run the full test suite"
	@echo "  make test-build         Build tests only"
	@echo "  make test-run           Run tests without rebuilding"
	@echo "  make test TESTS='t1'    Build and run specific test(s)"
	@echo ""
	@echo "Helia (JS libp2p) interop:"
	@echo "  make helia              Install the vendored Helia harness deps (npm ci)"
	@echo "  make helia-serve        Run the headless Helia relay (BOOTSTRAP=1 for public net)"
	@echo "  make test-helia         Run the c-ipfs <-> Helia interop tests"
	@echo ""
	@echo "Two-machine NAT test (docs/TESTING_REAL_NAT.md):"
	@echo "  make nat-test           Show role usage (relay / client / dial)"
	@echo ""
	@echo "Multi-machine (LAN / droplet) gates:"
	@echo "  make mm-comms [PIPE_DEBUG=1]   nostr note + NIP-04 DM + WAN pubsub comms gate"
	@echo "  make mm-git                    git-remote-ipfs clone/push/republish matrix"
	@echo "  make mm-watch MM_PEER_ADDR=... ipfswatch --topic announce + remote cat"
	@echo "  make mm-matrix [PIPE_DEBUG=1]  comms + git (+ watch when MM_PEER_ADDR set)"
	@echo ""
	@echo "Nostr crawler / ASMap (docs/PLAN_NOSTR_CRAWLER.md):"
	@echo "  make crawl CRAWL_ARGS='--report'   run the relay crawler (uses IPFS_PATH)"
	@echo "  make asmap [ASMAP_ARGS='...']      build relay ASMap JSON / Bitcoin raw asmap (--lookup <ip>)"
	@echo ""
	@echo "Examples:"
	@echo "  make act-nat-triangle"
	@echo "  make act-helia ACT_EXTRA_FLAGS=--rm"
	@echo ""
	@echo "Clean targets:"
	@echo "  make clean-<name>       Clean a specific submodule or module"

.PHONY: all clean clean-all rebuild selfhost install uninstall prepare help test test-build test-run build-test-module clean-build-test-module rust rust-test
.PHONY: helia helia-serve test-helia nat-test mm-comms mm-git mm-watch mm-matrix crawl asmap format format-check lint hooks hooks-uninstall wasm-build wasm-serve mm-fractal mm-fractal-bin mm-fractal-car mm-bench-fractal test-watch-fractal
.PHONY: act-build act-kubo-interop act-helia act-helia-interop act-kubo-relay-interop act-nat-triangle act-job act-list
.PHONY: $(SUBMODULES) $(MODULES) $(SCRIPTS)
.PHONY: $(addprefix clean-,$(SUBMODULES)) $(addprefix clean-,$(MODULES)) $(addprefix clean-,$(SCRIPTS))
