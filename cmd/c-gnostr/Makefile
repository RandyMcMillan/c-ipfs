CC = gcc
IPFS_VERSION := $(shell cat ../../VERSION 2>/dev/null || echo 0.0.0-dev)
CFLAGS = -fPIC -O0 -I../../include -I../../secp256k1/include -DC_IPFS_VERSION='"$(IPFS_VERSION)"' -g3 -Wall -std=gnu99 -MMD -MP
# flavor-correct TLS libs: chacha20.o carries BoringSSL refs in HAS_LSQUIC
# builds (the fourth single-flavor-blindness catch of the day).
ifdef HAS_LSQUIC
SSL_LIBS = ../../boringssl/build-c-ipfs/libssl.a ../../boringssl/build-c-ipfs/libcrypto.a -lz
ifeq ($(shell uname -s),Darwin)
SSL_LIBS += -lc++
else
SSL_LIBS += -lstdc++
endif
else
ifeq ($(shell uname -s),Darwin)
SSL_CFLAGS = -I/opt/homebrew/opt/openssl@3/include
SSL_LIBS = -L/opt/homebrew/opt/openssl@3/lib -lssl -lcrypto
else
SSL_LIBS = -lssl -lcrypto
endif
endif

OBJS = c-gnostr.o ../../nostr/event.o ../../nostr/tag.o ../../nostr/kind.o \
	../../nostr/nip04.o ../../nostr/giftwrap.o ../../nostr/nip44.o \
	../../crypto/sha256.o ../../crypto/aes.o ../../crypto/base64.o ../../crypto/hkdf_sha256.o ../../crypto/hmac_sha256.o ../../crypto/chacha20.o

all: c-gnostr

c-gnostr: $(OBJS)
	$(CC) -o $@ $(OBJS) ../../secp256k1/.libs/libsecp256k1.a $(SSL_LIBS) -lpthread

c-gnostr.o: c-gnostr.c
	$(CC) -c -o $@ $< $(CFLAGS) $(SSL_CFLAGS)

# cross-dir objects belong to their own modules — delegate so they build
# with the module's flavor-correct flags (a bare pattern rule here built
# crypto/chacha20.o with no ssl includes after a flavor-switch clean).
../../crypto/%.o ../../nostr/%.o:
	$(MAKE) -C $(dir $@) $(notdir $@)

clean:
	rm -f c-gnostr c-gnostr.o

-include c-gnostr.d
