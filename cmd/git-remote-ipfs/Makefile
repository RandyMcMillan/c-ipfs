CC = gcc
IPFS_VERSION := $(shell cat ../../VERSION 2>/dev/null || echo 0.0.0-dev)
CFLAGS = -fPIC -O2 -Wall -std=gnu99 -DC_IPFS_VERSION='"$(IPFS_VERSION)"' -MMD -MP

ifdef DEBUG
CFLAGS += -g3
endif

# Standalone: no c-ipfs lib linkage — drives the c-ipfs CLI + git.
LFLAGS = -pthread

OBJS = git-remote-ipfs.o

%.o: %.c
	$(CC) -c -o $@ $< $(CFLAGS)

git-remote-ipfs: $(OBJS)
	$(CC) -o $@ $^ $(LFLAGS)
	ln -f git-remote-ipfs git-remote-ipns

all: git-remote-ipfs

clean:
	rm -f *.o git-remote-ipfs git-remote-ipns

-include $(OBJS:.o=.d)
