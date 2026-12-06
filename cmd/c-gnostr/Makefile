CC = gcc
IPFS_VERSION := $(shell cat ../../VERSION 2>/dev/null || echo 0.0.0-dev)
CFLAGS = -O0 -I../../include -I../../secp256k1/include -DC_IPFS_VERSION='"$(IPFS_VERSION)"' -g3 -Wall -std=gnu99 -MMD -MP
ifeq ($(shell uname -s),Darwin)
SSL_CFLAGS = -I/opt/homebrew/opt/openssl@3/include
SSL_LIBS = -L/opt/homebrew/opt/openssl@3/lib -lssl -lcrypto
else
SSL_LIBS = -lssl -lcrypto
endif

OBJS = c-gnostr.o ../../nostr/event.o ../../nostr/tag.o ../../nostr/kind.o \
	../../nostr/nip04.o \
	../../crypto/sha256.o ../../crypto/aes.o ../../crypto/base64.o

all: c-gnostr

c-gnostr: $(OBJS)
	$(CC) -o $@ $(OBJS) ../../secp256k1/.libs/libsecp256k1.a $(SSL_LIBS) -lpthread

%.o: %.c
	$(CC) -c -o $@ $< $(CFLAGS) $(SSL_CFLAGS)

clean:
	rm -f c-gnostr c-gnostr.o

-include c-gnostr.d
