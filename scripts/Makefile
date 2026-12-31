CC = gcc
CFLAGS = -fPIC -Wall -Wextra -O2 -std=c99 -MMD -MP

TARGETS = dag_cbor_encode

all: $(TARGETS)

dag_cbor_encode: dag_cbor_encode.c
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -f $(TARGETS)

.PHONY: all clean
