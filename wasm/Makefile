ROOT := $(abspath ..)
BUILD := build
VERSION := $(shell cat $(ROOT)/VERSION 2>/dev/null || echo 0.0.0-dev)
EMCC ?= emcc

INCLUDES := \
	-I$(ROOT)/include \
	-I$(ROOT)/c-libp2p/include \
	-I$(ROOT)/c-libp2p/c-protobuf \
	-I$(ROOT)/c-libp2p/c-multihash/include \
	-I$(ROOT)/c-libp2p/c-multiaddr/include \
	-I$(ROOT)/multibase

SRCS := \
	exports.c \
	$(ROOT)/cid/cid.c \
	$(ROOT)/cid/cid_v1.c \
	$(ROOT)/multibase/multibase.c \
	$(ROOT)/ipld/dag_cbor.c \
	$(ROOT)/ipld/dag_json.c \
	$(ROOT)/ipld/fractal.c \
	$(ROOT)/unixfs/unixfs.c \
	$(ROOT)/merkledag/node.c \
	$(ROOT)/crypto/sha256.c \
	$(ROOT)/crypto/base64.c \
	$(ROOT)/repo/fsrepo/jsmn.c \
	$(ROOT)/nostr/asmap.c \
	$(ROOT)/c-libp2p/c-protobuf/protobuf.c \
	$(ROOT)/c-libp2p/c-protobuf/varint.c \
	$(ROOT)/c-libp2p/c-multihash/src/multihash.c \
	$(ROOT)/c-libp2p/c-multihash/src/hashes.c \
	$(ROOT)/c-libp2p/c-multihash/src/errors.c \
	$(ROOT)/c-libp2p/crypto/encoding/base16.c \
	$(ROOT)/c-libp2p/crypto/encoding/base32.c \
	$(ROOT)/c-libp2p/crypto/encoding/base58.c

EXPORTED_FUNCTIONS := \
	_cipfs_wasm_alloc \
	_cipfs_wasm_free \
	_cipfs_wasm_version \
	_cipfs_sha256 \
	_cipfs_multihash_sha256 \
	_cipfs_multihash_unwrap \
	_cipfs_varint_encode \
	_cipfs_varint_decode \
	_cipfs_multibase_encode \
	_cipfs_multibase_decode \
	_cipfs_cid_parse \
	_cipfs_cid_build \
	_cipfs_cid_parts \
	_cipfs_cid_digest_bytes \
	_cipfs_dag_json_to_cbor \
	_cipfs_cbor_to_dag_json \
	_cipfs_dag_pb_links_json \
	_cipfs_unixfs_inspect_json \
	_cipfs_unixfs_file_bytes \
	_cipfs_store_new \
	_cipfs_store_free \
	_cipfs_store_put \
	_cipfs_car_import_mem \
	_cipfs_store_cat \
	_cipfs_store_ls_json \
	_cipfs_asmap_new \
	_cipfs_asmap_free \
	_cipfs_asmap_insert_cidr \
	_cipfs_asmap_remove_cidr \
	_cipfs_asmap_lookup \
	_cipfs_asmap_encode_raw \
	_cipfs_asmap_decode_raw \
	_cipfs_fractal_packetize \
	_cipfs_fractal_from_json \
	_cipfs_fractal_free \
	_cipfs_fractal_to_json \
	_cipfs_fractal_get_slice \
	_cipfs_fractal_set_slice \
	_cipfs_fractal_repair_bytes

EXPORTS_JSON := $(shell printf '%s\n' $(EXPORTED_FUNCTIONS) | sed 's/.*/"&"/' | paste -sd, -)

EMFLAGS := -O2 -std=gnu99 -Wall $(INCLUDES) -DC_IPFS_VERSION='"$(VERSION)"' \
	-s WASM=1 \
	-s MODULARIZE=1 \
	-s EXPORT_ES6=1 \
	-s EXPORT_NAME=createCipfsCodecModule \
	-s ENVIRONMENT=web,node \
	-s IMPORTED_MEMORY=1 \
	-s INITIAL_MEMORY=16777216 \
	-s ALLOW_MEMORY_GROWTH=1 \
	-s EXPORTED_FUNCTIONS='[$(EXPORTS_JSON)]' \
	-s EXPORTED_RUNTIME_METHODS='["UTF8ToString"]'

.PHONY: all clean docker sync-pages serve

all: $(BUILD)/cipfs-codec.wasm $(BUILD)/cipfs-codec-glue.mjs

$(BUILD)/cipfs-codec.wasm $(BUILD)/cipfs-codec-glue.mjs: $(SRCS) exports.c cipfs-codec.mjs cipfs-codec.d.ts | $(BUILD)
	$(EMCC) $(EMFLAGS) $(SRCS) -o $(BUILD)/cipfs-codec-glue.mjs
	mv -f $(BUILD)/cipfs-codec-glue.wasm $(BUILD)/cipfs-codec.wasm

$(BUILD):
	mkdir -p $(BUILD)

docker:
	docker run --rm -v $(ROOT):/src -w /src/wasm emscripten/emsdk:4.0.10 make all

sync-pages: all
	cp $(BUILD)/cipfs-codec.wasm $(BUILD)/cipfs-codec-glue.mjs cipfs-codec.mjs $(ROOT)/docs/wasm/

serve: sync-pages
	python3 $(ROOT)/scripts/serve_wasm.py --dir $(ROOT)/docs/wasm --port $(or $(PORT),8088) $(if $(filter 0,$(OPEN)),,--open)

clean:
	rm -rf $(BUILD)
