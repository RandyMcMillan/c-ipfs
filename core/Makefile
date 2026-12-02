CC = gcc
IPFS_VERSION := $(shell cat ../VERSION 2>/dev/null || echo 0.0.0-dev)
CFLAGS = -O0 -I../include -I../c-libp2p/include -I../c-libp2p/v2/include -I../c-libp2p/c-multiaddr/include -I../c-libp2p/c-protobuf -Wall -std=gnu99 -DC_IPFS_VERSION='"$(IPFS_VERSION)"'

ifdef HAS_LSQUIC
CFLAGS += -DHAS_LSQUIC -I../lsquic/include -I../boringssl/include
endif

ifdef DEBUG
CFLAGS += -g3
endif

LFLAGS = 
DEPS = builder.h ipfs_node.h
OBJS = builder.o daemon.o null.o ping.o bootstrap.o ipfs_node.o api.o client_api.o http_request.o swarm.o net_interfaces.o multipart.o api_gzip.o http_dht.o http_query.o bootstrap_impl.o api_kubo_rpc.o v2_listen.o v2_dispatch.o identify_push.o relay.o autonat.o dcutr.o pubsub.o gateway.o

%.o: %.c $(DEPS)
	$(CC) -c -o $@ $< $(CFLAGS)

all: $(OBJS)

clean:
	rm -f *.o
