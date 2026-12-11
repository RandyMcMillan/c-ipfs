/* Emscripten codec-kit exports (docs/PLAN_LONGTAIL.md §7 Phase A).
 * Pure C over the verified c-ipfs codecs — no sockets, threads, OpenSSL, or LMDB. */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ipfs/cid/cid.h"
#include "ipfs/crypto/sha256.h"
#include "ipfs/ipld/dag_cbor.h"
#include "ipfs/ipld/dag_json.h"
#include "ipfs/ipld/fractal.h"
#include "ipfs/merkledag/node.h"
#include "ipfs/multibase/multibase.h"
#include "ipfs/nostr/asmap.h"
#include "ipfs/unixfs/unixfs.h"
#include "mh/multihash.h"
#include "varint.h"

#ifndef C_IPFS_VERSION
#define C_IPFS_VERSION "0.0.0-dev"
#endif

/* Minimal libp2p shims so unixfs.c links without OpenSSL / the libp2p logger. */
int libp2p_crypto_hashing_sha256(const unsigned char* input, size_t input_length, unsigned char* output) {
	if (output == NULL || (input == NULL && input_length > 0))
		return 0;
	struct sha256 h;
	sha256(&h, input, input_length);
	memcpy(output, h.u.u8, 32);
	return 1;
}

int libp2p_logger_watching_class(const char* area) {
	(void)area;
	return 0;
}

void libp2p_logger_debug(const char* area, const char* format, ...) {
	(void)area;
	(void)format;
}

void* cipfs_wasm_alloc(size_t n) {
	return malloc(n > 0 ? n : 1);
}

void cipfs_wasm_free(void* p) {
	free(p);
}

const char* cipfs_wasm_version(void) {
	return C_IPFS_VERSION;
}

int cipfs_sha256(const uint8_t* data, size_t len, uint8_t* out32) {
	return libp2p_crypto_hashing_sha256(data, len, out32);
}

int cipfs_multihash_sha256(const uint8_t* data, size_t len, uint8_t* out34) {
	if (out34 == NULL || (data == NULL && len > 0))
		return 0;
	out34[0] = 0x12;
	out34[1] = 0x20;
	return libp2p_crypto_hashing_sha256(data, len, out34 + 2) ? 34 : 0;
}

int cipfs_multihash_unwrap(const uint8_t* mh, size_t mh_len, uint8_t** out, size_t* out_len) {
	if (mh == NULL || out == NULL || out_len == NULL)
		return 0;
	*out = NULL;
	*out_len = 0;
	if (mh_len == 34 && mh[0] == 0x12 && mh[1] == 0x20) {
		*out = malloc(32);
		if (*out == NULL)
			return 0;
		memcpy(*out, mh + 2, 32);
		*out_len = 32;
		return 1;
	}
	size_t pos = 0, n = 0;
	(void)varint_decode(mh, (int)(mh_len > 10 ? 10 : mh_len), &n);
	if (n == 0 || n >= mh_len)
		return 0;
	pos += n;
	unsigned long long digest_len = varint_decode(mh + pos, (int)(mh_len - pos > 10 ? 10 : mh_len - pos), &n);
	if (n == 0 || digest_len == 0 || pos + n + digest_len > mh_len)
		return 0;
	const unsigned char* digest = mh + pos + n;
	*out = malloc(digest_len);
	if (*out == NULL)
		return 0;
	memcpy(*out, digest, digest_len);
	*out_len = digest_len;
	return 1;
}

int cipfs_varint_encode(uint64_t v, uint8_t* out, size_t cap) {
	if (out == NULL || cap < 10)
		return 0;
	size_t written = 0;
	if (varint_encode((unsigned long long)v, out, (int)cap, &written) == NULL)
		return 0;
	return (int)written;
}

int cipfs_varint_decode(const uint8_t* buf, size_t len, uint64_t* v, size_t* used) {
	if (buf == NULL || v == NULL || used == NULL || len == 0)
		return 0;
	size_t n = 0;
	unsigned long long decoded = varint_decode(buf, (int)(len > 10 ? 10 : len), &n);
	if (n == 0 || n > len)
		return 0;
	*v = (uint64_t)decoded;
	*used = n;
	return 1;
}

int cipfs_multibase_encode(char base, const uint8_t* data, size_t len, char* out, size_t cap) {
	if (out == NULL || cap == 0)
		return 0;
	size_t written = 0;
	if (!multibase_encode(base, data, len, (unsigned char*)out, cap, &written) || written == 0)
		return 0;
	/* multibase_encode's length includes the trailing NUL */
	out[cap - 1] = '\0';
	size_t slen = strnlen(out, cap);
	return slen > 0 ? (int)slen : 0;
}

int cipfs_multibase_decode(const char* s, size_t len, uint8_t** out, size_t* out_len) {
	if (s == NULL || out == NULL || out_len == NULL || len == 0)
		return 0;
	*out = NULL;
	*out_len = 0;
	int cap = multibase_decode_size(s[0], (const unsigned char*)s, len);
	if (cap <= 0)
		return 0;
	uint8_t* buf = malloc((size_t)cap);
	if (buf == NULL)
		return 0;
	size_t written = 0;
	if (!multibase_decode((const unsigned char*)s, len, buf, (size_t)cap, &written)) {
		free(buf);
		return 0;
	}
	*out = buf;
	*out_len = written;
	return 1;
}

static int cid_store_bytes(const struct Cid* cid, uint8_t** out, size_t* out_len) {
	size_t cap = ipfs_cid_to_bytes_size(cid);
	if (cap == 0)
		return 0;
	uint8_t* buf = malloc(cap);
	if (buf == NULL)
		return 0;
	size_t written = 0;
	if (!ipfs_cid_to_bytes(cid, buf, cap, &written)) {
		free(buf);
		return 0;
	}
	*out = buf;
	*out_len = written;
	return 1;
}

int cipfs_cid_parse(const char* s, size_t len, uint8_t** bytes_out, size_t* bytes_len, int* ver, int* codec) {
	if (s == NULL || bytes_out == NULL || bytes_len == NULL || ver == NULL || codec == NULL)
		return 0;
	*bytes_out = NULL;
	*bytes_len = 0;
	struct Cid* cid = NULL;
	const char* start = s;
	size_t slen = len;
	if (slen >= 6 && memcmp(start, "/ipfs/", 6) == 0) {
		start += 6;
		slen -= 6;
		const char* slash = memchr(start, '/', slen);
		if (slash != NULL)
			slen = (size_t)(slash - start);
	}
	if (!ipfs_cid_decode_hash_from_base58((const unsigned char*)start, slen, &cid) || cid == NULL)
		return 0;
	int ok = cid_store_bytes(cid, bytes_out, bytes_len);
	if (ok) {
		*ver = cid->version;
		*codec = cid->codec;
	}
	ipfs_cid_free(cid);
	return ok;
}

int cipfs_cid_build(int ver, int codec, const uint8_t* digest, size_t digest_len,
                    uint8_t** bytes_out, size_t* bytes_len, char** str_out, size_t* str_len) {
	if (digest == NULL || bytes_out == NULL || bytes_len == NULL || str_out == NULL || str_len == NULL)
		return 0;
	*bytes_out = NULL;
	*bytes_len = 0;
	*str_out = NULL;
	*str_len = 0;
	const uint8_t* bare = digest;
	size_t bare_len = digest_len;
	if (bare_len == 34 && bare[0] == 0x12 && bare[1] == 0x20) {
		bare += 2;
		bare_len = 32;
	}
	struct Cid* cid = NULL;
	if (ver == 0) {
		cid = ipfs_cid_new(0, bare, bare_len, CID_DAG_PROTOBUF);
	} else if (ver == 1) {
		if (bare_len != 32 || bare_len + 2 > DAG_CBOR_LINK_MAX_BYTES)
			return 0;
		uint8_t mh[DAG_CBOR_LINK_MAX_BYTES];
		mh[0] = 0x12;
		mh[1] = 0x20;
		memcpy(mh + 2, bare, bare_len);
		cid = ipfs_cid_new(1, mh, bare_len + 2, codec);
	}
	if (cid == NULL)
		return 0;
	char* str = NULL;
	if (!cid_store_bytes(cid, bytes_out, bytes_len) || ipfs_cid_to_string(cid, &str) == NULL || str == NULL) {
		if (*bytes_out != NULL) {
			free(*bytes_out);
			*bytes_out = NULL;
			*bytes_len = 0;
		}
		if (str != NULL)
			free(str);
		ipfs_cid_free(cid);
		return 0;
	}
	*str_out = str;
	*str_len = strlen(str);
	ipfs_cid_free(cid);
	return 1;
}

int cipfs_cid_parts(const uint8_t* cid_bytes, size_t cid_len, int* ver, int* codec) {
	if (cid_bytes == NULL || ver == NULL || codec == NULL)
		return 0;
	struct Cid* cid = NULL;
	if (!ipfs_cid_from_bytes(cid_bytes, cid_len, &cid) || cid == NULL)
		return 0;
	*ver = cid->version;
	*codec = cid->codec;
	ipfs_cid_free(cid);
	return 1;
}

int cipfs_cid_digest_bytes(const uint8_t* cid_bytes, size_t cid_len, uint8_t** out, size_t* out_len) {
	if (cid_bytes == NULL || out == NULL || out_len == NULL)
		return 0;
	*out = NULL;
	*out_len = 0;
	struct Cid* cid = NULL;
	if (!ipfs_cid_from_bytes(cid_bytes, cid_len, &cid) || cid == NULL)
		return 0;
	const unsigned char* digest = NULL;
	size_t digest_len = 0;
	int ok = ipfs_cid_digest(cid, &digest, &digest_len) && digest != NULL && digest_len > 0;
	if (ok) {
		*out = malloc(digest_len);
		if (*out == NULL) {
			ok = 0;
		} else {
			memcpy(*out, digest, digest_len);
			*out_len = digest_len;
		}
	}
	ipfs_cid_free(cid);
	return ok;
}

int cipfs_dag_json_to_cbor(const char* json, size_t json_len, uint8_t** out, size_t* out_len) {
	return ipfs_ipld_dag_json_to_cbor(json, json_len, out, out_len);
}

int cipfs_cbor_to_dag_json(const uint8_t* cbor, size_t cbor_len, char** out, size_t* out_len) {
	return ipfs_ipld_cbor_to_dag_json(cbor, cbor_len, out, out_len);
}

struct jbuf {
	char* data;
	size_t len;
	size_t cap;
	int failed;
};

static void jb_put(struct jbuf* b, const char* s, size_t n) {
	if (b->failed)
		return;
	if (b->len + n + 1 > b->cap) {
		size_t cap = b->cap ? b->cap * 2 : 256;
		while (cap < b->len + n + 1)
			cap *= 2;
		char* p = realloc(b->data, cap);
		if (p == NULL) {
			b->failed = 1;
			return;
		}
		b->data = p;
		b->cap = cap;
	}
	memcpy(b->data + b->len, s, n);
	b->len += n;
	b->data[b->len] = '\0';
}

static void jb_str(struct jbuf* b, const char* s) {
	jb_put(b, s, strlen(s));
}

static void jb_json_string(struct jbuf* b, const char* s, size_t n) {
	jb_str(b, "\"");
	for (size_t i = 0; i < n; i++) {
		unsigned char c = (unsigned char)s[i];
		if (c == '"' || c == '\\') {
			char esc[2] = {'\\', (char)c};
			jb_put(b, esc, 2);
		} else if (c < 0x20) {
			char esc[7];
			snprintf(esc, sizeof(esc), "\\u%04x", c);
			jb_str(b, esc);
		} else {
			jb_put(b, (const char*)&c, 1);
		}
	}
	jb_str(b, "\"");
}

static char* jb_finish(struct jbuf* b, size_t* out_len) {
	if (b->failed) {
		free(b->data);
		return NULL;
	}
	if (b->data == NULL) {
		b->data = malloc(1);
		if (b->data == NULL)
			return NULL;
		b->data[0] = '\0';
	}
	*out_len = b->len;
	return b->data;
}

static int link_to_cid_bytes(const struct NodeLink* link, uint8_t** out, size_t* out_len) {
	if (link->version == 0) {
		uint8_t mh[34];
		if (link->hash_size != 32)
			return 0;
		mh[0] = 0x12;
		mh[1] = 0x20;
		memcpy(mh + 2, link->hash, 32);
		struct Cid* cid = ipfs_cid_new(0, mh + 2, 32, CID_DAG_PROTOBUF);
		if (cid == NULL)
			return 0;
		int ok = cid_store_bytes(cid, out, out_len);
		ipfs_cid_free(cid);
		return ok;
	}
	uint8_t mh[DAG_CBOR_LINK_MAX_BYTES];
	if (link->hash_size + 2 > sizeof(mh))
		return 0;
	mh[0] = 0x12;
	mh[1] = 0x20;
	memcpy(mh + 2, link->hash, link->hash_size);
	struct Cid* cid = ipfs_cid_new(1, mh, link->hash_size + 2, link->codec);
	if (cid == NULL)
		return 0;
	int ok = cid_store_bytes(cid, out, out_len);
	ipfs_cid_free(cid);
	return ok;
}

struct wasm_store;
struct wasm_block {
	uint8_t* cid;
	size_t cid_len;
	uint8_t* data;
	size_t data_len;
	struct wasm_block* next;
};
static struct wasm_block* store_find(struct wasm_store* s, const uint8_t* cid, size_t cid_len);

static int links_to_json(struct wasm_store* s, struct NodeLink* head, char** out, size_t* out_len) {
	struct jbuf b = {0};
	jb_str(&b, "[");
	int first = 1;
	for (struct NodeLink* l = head; l != NULL; l = l->next) {
		uint8_t* cb = NULL;
		size_t cb_len = 0;
		if (!link_to_cid_bytes(l, &cb, &cb_len)) {
			free(b.data);
			return 0;
		}
		const uint8_t* render_cid = cb;
		size_t render_len = cb_len;
		if (s != NULL) {
			/* A wire link may encode a raw leaf as a CIDv0 multihash; when the
			 * child block is in the store, report its canonical CID. */
			struct wasm_block* child = store_find(s, cb, cb_len);
			if (child != NULL) {
				render_cid = child->cid;
				render_len = child->cid_len;
			}
		}
		struct Cid* cid = NULL;
		char* cid_str = NULL;
		int ok = ipfs_cid_from_bytes(render_cid, render_len, &cid) && ipfs_cid_to_string(cid, &cid_str) && cid_str != NULL;
		free(cb);
		if (!ok) {
			if (cid != NULL)
				ipfs_cid_free(cid);
			free(b.data);
			return 0;
		}
		if (!first)
			jb_str(&b, ",");
		first = 0;
		jb_str(&b, "{\"Name\":");
		jb_json_string(&b, l->name != NULL ? l->name : "", l->name != NULL ? strlen(l->name) : 0);
		jb_str(&b, ",\"Hash\":");
		jb_json_string(&b, cid_str, strlen(cid_str));
		char tail[96];
		snprintf(tail, sizeof(tail), ",\"Size\":%llu,\"Version\":%d,\"Codec\":%d}",
		         (unsigned long long)l->t_size, cid->version, cid->codec);
		jb_str(&b, tail);
		free(cid_str);
		ipfs_cid_free(cid);
	}
	jb_str(&b, "]");
	*out = jb_finish(&b, out_len);
	return *out != NULL;
}

int cipfs_dag_pb_links_json(const uint8_t* block, size_t len, char** out, size_t* out_len) {
	if (block == NULL || out == NULL || out_len == NULL)
		return 0;
	*out = NULL;
	*out_len = 0;
	struct HashtableNode* node = NULL;
	if (!ipfs_hashtable_node_protobuf_decode((unsigned char*)block, len, &node) || node == NULL)
		return 0;
	int ok = links_to_json(NULL, node->head_link, out, out_len);
	ipfs_hashtable_node_free(node);
	return ok;
}

static const char* unixfs_type_name(enum UnixFSDataType t) {
	switch (t) {
	case UNIXFS_RAW:
		return "raw";
	case UNIXFS_DIRECTORY:
		return "directory";
	case UNIXFS_FILE:
		return "file";
	case UNIXFS_METADATA:
		return "metadata";
	case UNIXFS_SYMLINK:
		return "symlink";
	case UNIXFS_HAMT_SHARD:
		return "hamt-shard";
	}
	return "unknown";
}

/* IPFS UnixFS blocks are usually DAG-PB nodes wrapping UnixFS.Data; bare
 * UnixFS.Data is also accepted. Both decoders are strict (no raw-text
 * false positives). */
static int wasm_unixfs_decode_block(const uint8_t* block, size_t len, struct UnixFS** out) {
	if (ipfs_unixfs_protobuf_decode((unsigned char*)block, len, out) && *out != NULL)
		return 1;
	struct HashtableNode* node = NULL;
	if (!ipfs_hashtable_node_protobuf_decode((unsigned char*)block, len, &node) || node == NULL)
		return 0;
	int ok = node->data != NULL && node->data_size > 0 &&
	         ipfs_unixfs_protobuf_decode(node->data, node->data_size, out) && *out != NULL;
	ipfs_hashtable_node_free(node);
	return ok;
}

int cipfs_unixfs_inspect_json(const uint8_t* block, size_t len, char** out, size_t* out_len) {
	if (block == NULL || out == NULL || out_len == NULL)
		return 0;
	*out = NULL;
	*out_len = 0;
	struct UnixFS* ufs = NULL;
	if (!wasm_unixfs_decode_block(block, len, &ufs))
		return 0;
	struct jbuf b = {0};
	char head[256];
	snprintf(head, sizeof(head),
	         "{\"type\":%d,\"typeName\":\"%s\",\"filesize\":%llu,\"dataLength\":%zu,\"blockSizes\":[",
	         (int)ufs->data_type, unixfs_type_name(ufs->data_type),
	         (unsigned long long)ufs->file_size, ufs->bytes_size);
	jb_str(&b, head);
	int first = 1;
	for (struct UnixFSBlockSizeNode* bs = ufs->block_size_head; bs != NULL; bs = bs->next) {
		if (!first)
			jb_str(&b, ",");
		first = 0;
		char num[32];
		snprintf(num, sizeof(num), "%zu", bs->block_size);
		jb_str(&b, num);
	}
	char tail[192];
	snprintf(tail, sizeof(tail), "],\"hashType\":%llu,\"fanout\":%llu,\"mode\":",
	         ufs->hash_type, ufs->fanout);
	jb_str(&b, tail);
	if (ufs->has_mode) {
		char num[32];
		snprintf(num, sizeof(num), "%llu", ufs->mode);
		jb_str(&b, num);
	} else {
		jb_str(&b, "null");
	}
	jb_str(&b, ",\"mtime\":");
	if (ufs->mtime != NULL) {
		char num[96];
		snprintf(num, sizeof(num), "{\"seconds\":%lld,\"nanoseconds\":%u}",
		         ufs->mtime->seconds, ufs->mtime->fractional_nanoseconds);
		jb_str(&b, num);
	} else {
		jb_str(&b, "null");
	}
	jb_str(&b, "}");
	ipfs_unixfs_free(ufs);
	*out = jb_finish(&b, out_len);
	return *out != NULL;
}

int cipfs_unixfs_file_bytes(const uint8_t* block, size_t len, uint8_t** out, size_t* out_len) {
	if (block == NULL || out == NULL || out_len == NULL)
		return 0;
	*out = NULL;
	*out_len = 0;
	struct UnixFS* ufs = NULL;
	if (!wasm_unixfs_decode_block(block, len, &ufs))
		return 0;
	if (ufs->data_type == UNIXFS_DIRECTORY || ufs->data_type == UNIXFS_HAMT_SHARD) {
		ipfs_unixfs_free(ufs);
		return 0;
	}
	*out = malloc(ufs->bytes_size > 0 ? ufs->bytes_size : 1);
	if (*out == NULL) {
		ipfs_unixfs_free(ufs);
		return 0;
	}
	if (ufs->bytes_size > 0)
		memcpy(*out, ufs->bytes, ufs->bytes_size);
	*out_len = ufs->bytes_size;
	ipfs_unixfs_free(ufs);
	return 1;
}

/* ---- In-memory block store + CAR v1 reader + UnixFS/DAG-PB reassembly ---- */

struct wasm_store {
	struct wasm_block* head;
	size_t count;
};

void* cipfs_store_new(void) {
	return calloc(1, sizeof(struct wasm_store));
}

void cipfs_store_free(void* st) {
	struct wasm_store* s = st;
	while (s != NULL && s->head != NULL) {
		struct wasm_block* b = s->head;
		s->head = b->next;
		free(b->cid);
		free(b->data);
		free(b);
	}
	free(s);
}

static int store_cid_digest(const uint8_t* cid_bytes, size_t cid_len, uint8_t* out, size_t cap, size_t* dg_len) {
	struct Cid* cid = NULL;
	if (!ipfs_cid_from_bytes(cid_bytes, cid_len, &cid) || cid == NULL)
		return 0;
	const uint8_t* dg = NULL;
	size_t n = 0;
	int ok = ipfs_cid_digest(cid, &dg, &n) && dg != NULL && n > 0 && n <= cap;
	if (ok)
		memcpy(out, dg, n);
	*dg_len = n;
	ipfs_cid_free(cid);
	return ok;
}

/* A block's identity is its multihash digest: a CIDv0 link (12 20 <digest>)
 * and a CIDv1 raw/dag-pb CAR section (01 <codec> 12 20 <digest>) address the
 * same block bytes, matching blockstore_key_bytes(). */
static struct wasm_block* store_find(struct wasm_store* s, const uint8_t* cid, size_t cid_len) {
	uint8_t want_dg[64];
	size_t want_len = 0;
	if (store_cid_digest(cid, cid_len, want_dg, sizeof(want_dg), &want_len)) {
		for (struct wasm_block* b = s->head; b != NULL; b = b->next) {
			uint8_t bdg[64];
			size_t blen = 0;
			if (store_cid_digest(b->cid, b->cid_len, bdg, sizeof(bdg), &blen) &&
			    blen == want_len && memcmp(bdg, want_dg, want_len) == 0)
				return b;
		}
		return NULL;
	}
	for (struct wasm_block* b = s->head; b != NULL; b = b->next) {
		if (b->cid_len == cid_len && memcmp(b->cid, cid, cid_len) == 0)
			return b;
	}
	return NULL;
}

static int store_insert(struct wasm_store* s, const uint8_t* cid, size_t cid_len, const uint8_t* data, size_t data_len) {
	if (s == NULL || cid == NULL || cid_len == 0 || (data == NULL && data_len > 0))
		return 0;
	struct wasm_block* existing = store_find(s, cid, cid_len);
	if (existing != NULL) {
		uint8_t* copy = malloc(data_len > 0 ? data_len : 1);
		if (copy == NULL)
			return 0;
		if (data_len > 0)
			memcpy(copy, data, data_len);
		free(existing->data);
		existing->data = copy;
		existing->data_len = data_len;
		return 1;
	}
	struct wasm_block* b = calloc(1, sizeof(*b));
	if (b == NULL)
		return 0;
	b->cid = malloc(cid_len);
	b->data = malloc(data_len > 0 ? data_len : 1);
	if (b->cid == NULL || b->data == NULL) {
		free(b->cid);
		free(b->data);
		free(b);
		return 0;
	}
	memcpy(b->cid, cid, cid_len);
	if (data_len > 0)
		memcpy(b->data, data, data_len);
	b->cid_len = cid_len;
	b->data_len = data_len;
	b->next = s->head;
	s->head = b;
	s->count++;
	return 1;
}

int cipfs_store_put(void* st, const char* cid_str, const uint8_t* cid_bytes, size_t cid_len,
                    const uint8_t* data, size_t data_len) {
	struct wasm_store* s = st;
	if (s == NULL)
		return 0;
	if (cid_str != NULL && cid_str[0] != '\0') {
		struct Cid* cid = NULL;
		if (!ipfs_cid_decode_hash_from_base58((const unsigned char*)cid_str, strlen(cid_str), &cid) || cid == NULL)
			return 0;
		uint8_t* cb = NULL;
		size_t cb_len = 0;
		int ok = cid_store_bytes(cid, &cb, &cb_len);
		ipfs_cid_free(cid);
		if (!ok)
			return 0;
		ok = store_insert(s, cb, cb_len, data, data_len);
		free(cb);
		return ok;
	}
	return store_insert(s, cid_bytes, cid_len, data, data_len);
}

static int read_varint_mem(const uint8_t* buf, size_t len, size_t* pos, uint64_t* out) {
	if (*pos >= len)
		return 0;
	size_t used = 0;
	if (!cipfs_varint_decode(buf + *pos, len - *pos, out, &used))
		return 0;
	*pos += used;
	return 1;
}

static int parse_cid_prefix(const uint8_t* buf, size_t len, size_t* cid_len) {
	if (len == 0)
		return 0;
	if (len >= 34 && buf[0] == 0x12 && buf[1] == 0x20) {
		*cid_len = 34;
		return 1;
	}
	if (buf[0] != 0x01)
		return 0;
	size_t pos = 1;
	uint64_t codec = 0, mh_code = 0, mh_len = 0;
	if (!read_varint_mem(buf, len, &pos, &codec) ||
	    !read_varint_mem(buf, len, &pos, &mh_code) ||
	    !read_varint_mem(buf, len, &pos, &mh_len))
		return 0;
	if (mh_len > len - pos)
		return 0;
	*cid_len = pos + (size_t)mh_len;
	return 1;
}

int cipfs_car_import_mem(void* st, const uint8_t* car, size_t len, char** roots_json, size_t* roots_len) {
	struct wasm_store* s = st;
	if (s == NULL || car == NULL || roots_json == NULL || roots_len == NULL)
		return 0;
	*roots_json = NULL;
	*roots_len = 0;

	size_t pos = 0;
	uint64_t header_len = 0;
	if (!read_varint_mem(car, len, &pos, &header_len))
		return 0;
	/* CAR v2 pragma is varint 0x0202 (514) = 0x82 0x04 */
	if (header_len == 514)
		return 0;
	if (header_len == 0 || header_len > len - pos)
		return 0;

	struct DagCborValue* hdr = NULL;
	if (!dag_cbor_decode(car + pos, (size_t)header_len, &hdr) || hdr == NULL || hdr->type != DAG_CBOR_TYPE_MAP) {
		if (hdr != NULL)
			dag_cbor_value_free(hdr);
		return 0;
	}
	pos += (size_t)header_len;

	struct jbuf roots = {0};
	jb_str(&roots, "{\"roots\":[");
	int have_roots = 0;
	int version_ok = 0;
	for (size_t i = 0; i < hdr->as.map.count; i++) {
		const char* key = hdr->as.map.keys[i];
		struct DagCborValue* val = hdr->as.map.values[i];
		if (strcmp(key, "version") == 0 && val->type == DAG_CBOR_TYPE_INT && val->as.integer == 1) {
			version_ok = 1;
		} else if (strcmp(key, "roots") == 0 && val->type == DAG_CBOR_TYPE_ARRAY) {
			have_roots = 1;
			for (size_t r = 0; r < val->as.array.count; r++) {
				struct DagCborValue* item = val->as.array.items[r];
				if (item->type != DAG_CBOR_TYPE_LINK)
					continue;
				struct Cid* rcid = NULL;
				if (!ipfs_cid_from_bytes(item->as.link.bytes, item->as.link.len, &rcid) || rcid == NULL)
					continue;
				char* rs = NULL;
				if (ipfs_cid_to_string(rcid, &rs) && rs != NULL) {
					if (roots.len > strlen("{\"roots\":["))
						jb_str(&roots, ",");
					jb_json_string(&roots, rs, strlen(rs));
					free(rs);
				}
				ipfs_cid_free(rcid);
			}
		}
	}
	dag_cbor_value_free(hdr);
	if (!version_ok || !have_roots) {
		free(roots.data);
		return 0;
	}
	jb_str(&roots, "],\"blocks\":");

	size_t before = s->count;
	while (pos < len) {
		uint64_t sec_len = 0;
		if (!read_varint_mem(car, len, &pos, &sec_len) || sec_len > len - pos) {
			free(roots.data);
			return 0;
		}
		size_t cid_len = 0;
		if (!parse_cid_prefix(car + pos, (size_t)sec_len, &cid_len)) {
			free(roots.data);
			return 0;
		}
		const uint8_t* blk = car + pos + cid_len;
		size_t blk_len = (size_t)sec_len - cid_len;

		struct Cid* scid = NULL;
		if (!ipfs_cid_from_bytes(car + pos, cid_len, &scid) || scid == NULL) {
			free(roots.data);
			return 0;
		}
		const unsigned char* want = NULL;
		size_t want_len = 0;
		uint8_t actual[32];
		int valid = ipfs_cid_digest(scid, &want, &want_len) && want_len == 32 &&
		            libp2p_crypto_hashing_sha256(blk, blk_len, actual) && memcmp(actual, want, 32) == 0;
		ipfs_cid_free(scid);
		if (!valid || !store_insert(s, car + pos, cid_len, blk, blk_len)) {
			free(roots.data);
			return 0;
		}
		pos += (size_t)sec_len;
	}
	char num[32];
	snprintf(num, sizeof(num), "%zu}", s->count - before);
	jb_str(&roots, num);
	*roots_json = jb_finish(&roots, roots_len);
	return *roots_json != NULL;
}

#define WASM_CAT_MAX_DEPTH 128
#define WASM_CAT_MAX_BYTES (64u * 1024u * 1024u)

static int cat_walk(struct wasm_store* s, const uint8_t* cid, size_t cid_len, struct jbuf* out, int depth) {
	if (depth > WASM_CAT_MAX_DEPTH || out->len > WASM_CAT_MAX_BYTES)
		return 0;
	struct wasm_block* b = store_find(s, cid, cid_len);
	if (b == NULL)
		return 0;

	int ver = 0, codec = 0;
	if (!cipfs_cid_parts(b->cid, b->cid_len, &ver, &codec))
		return 0;
	if (codec != CID_DAG_PROTOBUF) {
		jb_put(out, (const char*)b->data, b->data_len);
		return !out->failed;
	}

	struct HashtableNode* node = NULL;
	if (!ipfs_hashtable_node_protobuf_decode(b->data, b->data_len, &node) || node == NULL)
		return 0;

	struct UnixFS* ufs = NULL;
	if (node->data != NULL && ipfs_unixfs_protobuf_decode(node->data, node->data_size, &ufs) && ufs != NULL) {
		if (ufs->data_type == UNIXFS_DIRECTORY || ufs->data_type == UNIXFS_HAMT_SHARD) {
			ipfs_unixfs_free(ufs);
			ipfs_hashtable_node_free(node);
			return 0;
		}
		jb_put(out, (const char*)ufs->bytes, ufs->bytes_size);
		ipfs_unixfs_free(ufs);
	}

	int ok = !out->failed;
	for (struct NodeLink* l = node->head_link; ok && l != NULL; l = l->next) {
		uint8_t* child_cid = NULL;
		size_t child_len = 0;
		if (!link_to_cid_bytes(l, &child_cid, &child_len)) {
			ok = 0;
			break;
		}
		ok = cat_walk(s, child_cid, child_len, out, depth + 1);
		free(child_cid);
	}
	ipfs_hashtable_node_free(node);
	return ok && !out->failed;
}

int cipfs_store_cat(void* st, const char* cid_str, uint8_t** out, size_t* out_len) {
	struct wasm_store* s = st;
	if (s == NULL || cid_str == NULL || out == NULL || out_len == NULL)
		return 0;
	*out = NULL;
	*out_len = 0;
	struct Cid* cid = NULL;
	if (!ipfs_cid_decode_hash_from_base58((const unsigned char*)cid_str, strlen(cid_str), &cid) || cid == NULL)
		return 0;
	uint8_t* cb = NULL;
	size_t cb_len = 0;
	int ok = cid_store_bytes(cid, &cb, &cb_len);
	ipfs_cid_free(cid);
	if (!ok)
		return 0;
	struct jbuf buf = {0};
	ok = cat_walk(s, cb, cb_len, &buf, 0);
	free(cb);
	if (!ok) {
		free(buf.data);
		return 0;
	}
	*out = (uint8_t*)jb_finish(&buf, out_len);
	return *out != NULL;
}

int cipfs_store_ls_json(void* st, const char* cid_str, char** out, size_t* out_len) {
	struct wasm_store* s = st;
	if (s == NULL || cid_str == NULL || out == NULL || out_len == NULL)
		return 0;
	*out = NULL;
	*out_len = 0;
	struct Cid* cid = NULL;
	if (!ipfs_cid_decode_hash_from_base58((const unsigned char*)cid_str, strlen(cid_str), &cid) || cid == NULL)
		return 0;
	uint8_t* cb = NULL;
	size_t cb_len = 0;
	int ok = cid_store_bytes(cid, &cb, &cb_len);
	ipfs_cid_free(cid);
	if (!ok)
		return 0;
	struct wasm_block* b = store_find(s, cb, cb_len);
	free(cb);
	if (b == NULL)
		return 0;
	struct HashtableNode* node = NULL;
	if (!ipfs_hashtable_node_protobuf_decode(b->data, b->data_len, &node) || node == NULL)
		return 0;
	ok = links_to_json(s, node->head_link, out, out_len);
	ipfs_hashtable_node_free(node);
	return ok;
}

/* ---- ASMap ---- */

void* cipfs_asmap_new(void) {
	return ipfs_asmap_new();
}

void cipfs_asmap_free(void* m) {
	ipfs_asmap_free(m);
}

int cipfs_asmap_insert_cidr(void* m, const char* cidr, uint32_t asn) {
	return ipfs_asmap_insert_cidr(m, cidr, asn);
}

int cipfs_asmap_remove_cidr(void* m, const char* cidr) {
	return ipfs_asmap_remove_cidr(m, cidr);
}

uint32_t cipfs_asmap_lookup(void* m, const char* ip) {
	return ipfs_asmap_lookup(m, ip);
}

int cipfs_asmap_encode_raw(void* m, uint8_t** out, size_t* out_len) {
	if (out == NULL || out_len == NULL)
		return 0;
	*out = ipfs_asmap_encode_raw(m, out_len);
	return *out != NULL && *out_len > 0;
}

void* cipfs_asmap_decode_raw(const uint8_t* data, size_t len) {
	if (data == NULL || len == 0)
		return NULL;
	return ipfs_asmap_decode_raw(data, len);
}

/* ---- Fractal XOR-parity ---- */

void* cipfs_fractal_packetize(const uint8_t* data, size_t len, size_t leaf_size) {
	struct IpfsFractalManifest* m = NULL;
	if (!ipfs_fractal_packetize(data, len, leaf_size, &m))
		return NULL;
	return m;
}

void* cipfs_fractal_from_json(const char* json) {
	if (json == NULL)
		return NULL;
	struct IpfsFractalManifest* m = NULL;
	if (!ipfs_fractal_manifest_from_json(json, &m))
		return NULL;
	return m;
}

void cipfs_fractal_free(void* m) {
	ipfs_fractal_manifest_free(m);
}

int cipfs_fractal_to_json(void* m, char** out, size_t* out_len) {
	if (m == NULL || out == NULL || out_len == NULL)
		return 0;
	*out = NULL;
	*out_len = 0;
	char* json = NULL;
	if (!ipfs_fractal_manifest_to_json(m, &json) || json == NULL)
		return 0;
	*out = json;
	*out_len = strlen(json);
	return 1;
}

int cipfs_fractal_get_slice(void* m, const char* id, uint8_t** out, size_t* out_len) {
	if (m == NULL || id == NULL || out == NULL || out_len == NULL)
		return 0;
	*out = NULL;
	*out_len = 0;
	struct IpfsFractalSlice* s = ipfs_fractal_find_slice(m, id);
	if (s == NULL || !s->present || (s->stored_length > 0 && s->data == NULL))
		return 0;
	size_t n = s->stored_length;
	uint8_t* copy = (uint8_t*)malloc(n > 0 ? n : 1);
	if (copy == NULL)
		return 0;
	if (n > 0)
		memcpy(copy, s->data, n);
	*out = copy;
	*out_len = n;
	return 1;
}

int cipfs_fractal_set_slice(void* m, const char* id, const uint8_t* data, size_t len) {
	if (m == NULL || id == NULL || (data == NULL && len > 0))
		return 0;
	struct IpfsFractalSlice* s = ipfs_fractal_find_slice(m, id);
	if (s == NULL || (s->parity_id != NULL && s->parity_id[0] != '\0'))
		return 0;
	uint8_t* copy = (uint8_t*)malloc(len > 0 ? len : 1);
	if (copy == NULL)
		return 0;
	if (len > 0)
		memcpy(copy, data, len);
	free(s->data);
	s->data = copy;
	s->data_len = len;
	s->present = 1;
	return 1;
}

int cipfs_fractal_repair_bytes(void* m, uint8_t** out, size_t* out_len) {
	if (m == NULL || out == NULL || out_len == NULL)
		return 0;
	*out = NULL;
	*out_len = 0;
	struct IpfsFractalManifest* manifest = m;
	if (!ipfs_fractal_repair(manifest))
		return 0;
	struct IpfsFractalSlice* root = ipfs_fractal_find_slice(manifest, manifest->root_id);
	if (root == NULL || !root->present || (root->stored_length > 0 && root->data == NULL))
		return 0;
	size_t n = root->stored_length;
	uint8_t* copy = (uint8_t*)malloc(n > 0 ? n : 1);
	if (copy == NULL)
		return 0;
	if (n > 0)
		memcpy(copy, root->data, n);
	*out = copy;
	*out_len = n;
	return 1;
}
