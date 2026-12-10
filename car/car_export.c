/***
 * CAR v1 export. See include/ipfs/car/car.h for the format summary.
 *
 * Traversal: depth-first preorder from the root, deduplicated by digest.
 * dag-pb blocks have their PBLink Hash fields parsed straight from the raw
 * block bytes (c-ipfs's HashtableNode link decode strips the multihash
 * prefix and loses the child codec — unsuitable here). raw and dag-cbor
 * blocks are leaves.
 */
#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include "ipfs/car/car.h"
#include "ipfs/blocks/block.h"
#include "ipfs/blocks/blockstore.h"

#include "libp2p/utils/logger.h"
#include "protobuf.h"
#include "varint.h"

/* Bounded protobuf tag read: protobuf_decode_field_and_type always returns
 * 1 even on a truncated varint (bytes_read == 0), which would spin forever
 * in the dag-pb link walker on a corrupt block. */
static int car_pb_tag(const unsigned char* buf, size_t remaining,
                      int* field_no, enum WireType* field_type, size_t* used) {
	if (remaining == 0 || remaining > INT_MAX)
		return 0;
	if (!protobuf_decode_field_and_type(buf, (int)remaining, field_no, field_type, used) ||
	    *used == 0 || *used > remaining)
		return 0;
	return 1;
}

/* --- digest set (open addressing, 32-byte sha2-256 keys) --------------- */

struct digest_set {
	unsigned char (*slots)[32];
	unsigned char* used;
	size_t capacity;
};

static int digest_set_init(struct digest_set* s, size_t capacity_pow2) {
	s->slots = (unsigned char (*)[32])calloc(capacity_pow2, 32);
	s->used = (unsigned char*)calloc(capacity_pow2, 1);
	s->capacity = (s->slots != NULL && s->used != NULL) ? capacity_pow2 : 0;
	if (s->capacity == 0) {
		free(s->slots);
		free(s->used);
		s->slots = NULL;
		s->used = NULL;
		return 0;
	}
	return 1;
}

static void digest_set_free(struct digest_set* s) {
	free(s->slots);
	free(s->used);
	s->slots = NULL;
	s->used = NULL;
}

/* returns 1 if the digest was already present, 0 if it was inserted now */
static int digest_set_seen(struct digest_set* s, const unsigned char* digest) {
	size_t h = 0;
	memcpy(&h, digest, sizeof(size_t) < 8 ? sizeof(size_t) : 8);
	size_t i = h & (s->capacity - 1);
	while (s->used[i]) {
		if (memcmp(s->slots[i], digest, 32) == 0)
			return 1;
		i = (i + 1) & (s->capacity - 1);
	}
	s->used[i] = 1;
	memcpy(s->slots[i], digest, 32);
	return 0;
}

/* --- CID worklist ------------------------------------------------------ */

struct cid_list {
	struct Cid** items;
	size_t len;
	size_t cap;
};

static int cid_list_push(struct cid_list* l, struct Cid* cid) {
	if (l->len == l->cap) {
		size_t ncap = l->cap == 0 ? 64 : l->cap * 2;
		struct Cid** ni = (struct Cid**)realloc(l->items, ncap * sizeof(struct Cid*));
		if (ni == NULL)
			return 0;
		l->items = ni;
		l->cap = ncap;
	}
	l->items[l->len++] = cid;
	return 1;
}

static void cid_list_free(struct cid_list* l) {
	for (size_t i = 0; i < l->len; i++)
		ipfs_cid_free(l->items[i]);
	free(l->items);
	l->items = NULL;
	l->len = l->cap = 0;
}

/* blockstore lookup uses the bare-digest key convention */
static int car_blockstore_get(const struct BlockstoreContext* bsc, const struct Cid* wire_cid, struct Block** block) {
	const unsigned char* digest = NULL;
	size_t digest_len = 0;
	if (!ipfs_cid_digest(wire_cid, &digest, &digest_len))
		return 0;
	struct Cid lookup;
	lookup.version = wire_cid->version;
	lookup.codec = wire_cid->codec;
	lookup.hash = (unsigned char*)digest;
	lookup.hash_length = digest_len;
	return ipfs_blockstore_get(bsc, &lookup, block);
}

/* bounds-checked length-delimited read: returns a pointer INTO buf (no copy) */
static int pb_read_ld(const unsigned char* buf, size_t buf_len, const unsigned char** out, size_t* out_len, size_t* bytes_read) {
	size_t n = 0;
	unsigned long long len = varint_decode(buf, (int)buf_len, &n);
	if (n == 0 || n + len > buf_len)
		return 0;
	*out = &buf[n];
	*out_len = (size_t)len;
	*bytes_read = n + (size_t)len;
	return 1;
}

/* skip a varint field value */
static int pb_skip_varint(const unsigned char* buf, size_t buf_len, size_t* bytes_read) {
	size_t n = 0;
	varint_decode(buf, (int)buf_len, &n);
	if (n == 0)
		return 0;
	*bytes_read = n;
	return 1;
}

/* parse the PBLink Hash fields of a dag-pb block straight from its bytes,
 * pushing one wire-form CID per link. dag-pb: node { data=1, links=2 },
 * PBLink { Hash=1, Name=2, Tsize=3 }. */
static int car_dagpb_push_links(const unsigned char* data, size_t data_len, struct cid_list* stack) {
	size_t pos = 0;
	while (pos < data_len) {
		size_t bytes_read = 0;
		int field_no = 0;
		enum WireType field_type;
		if (!car_pb_tag(&data[pos], data_len - pos, &field_no, &field_type, &bytes_read))
			return 0;
		pos += bytes_read;
		if (field_type == WIRETYPE_VARINT) {
			size_t skip = 0;
			if (!pb_skip_varint(&data[pos], data_len - pos, &skip))
				return 0;
			pos += skip;
			continue;
		}
		if (field_type != WIRETYPE_LENGTH_DELIMITED)
			return 0; /* 32/64-bit fields don't occur in dag-pb */
		const unsigned char* field = NULL;
		size_t field_len = 0;
		if (!pb_read_ld(&data[pos], data_len - pos, &field, &field_len, &bytes_read))
			return 0;
		pos += bytes_read;
		if (field_no != 2)
			continue; /* field 1 = node data */
		/* walk the PBLink for field 1 (Hash) */
		size_t lpos = 0;
		while (lpos < field_len) {
			size_t lb = 0;
			int lfield = 0;
			enum WireType ltype;
			if (!car_pb_tag(&field[lpos], field_len - lpos, &lfield, &ltype, &lb))
				return 0;
			lpos += lb;
			if (ltype == WIRETYPE_VARINT) {
				size_t skip = 0;
				if (!pb_skip_varint(&field[lpos], field_len - lpos, &skip))
					return 0;
				lpos += skip;
				continue;
			}
			if (ltype != WIRETYPE_LENGTH_DELIMITED)
				return 0;
			const unsigned char* lval = NULL;
			size_t lval_len = 0;
			if (!pb_read_ld(&field[lpos], field_len - lpos, &lval, &lval_len, &lb))
				return 0;
			lpos += lb;
			if (lfield != 1)
				continue; /* Name / Tsize */
			struct Cid* child = NULL;
			if (!ipfs_cid_from_bytes(lval, lval_len, &child))
				return 0;
			if (!cid_list_push(stack, child)) {
				ipfs_cid_free(child);
				return 0;
			}
		}
	}
	return 1;
}

/* --- CAR header writer -------------------------------------------------- */

/* { roots: [ <cid> ], version: 1 } in canonical dag-cbor form */
static size_t car_header_build(const unsigned char* cid_bytes, size_t cid_len, unsigned char* out, size_t max) {
	if (out == NULL || (cid_bytes == NULL && cid_len > 0) || cid_len >= 0xffff)
		return 0;
	size_t pos = 0;
#define CAR_PUT(b)                \
	do {                      \
		if (pos >= max)   \
			return 0; \
		out[pos++] = (b); \
	} while (0)
#define CAR_PUT_BYTES(p, n)                         \
	do {                                        \
		size_t _n = (n);                    \
		if (_n > max - pos)                 \
			return 0;                   \
		if (_n > 0)                         \
			memcpy(&out[pos], (p), _n); \
		pos += _n;                          \
	} while (0)
	CAR_PUT(0xa2); /* map(2) */
	CAR_PUT(0x65); /* text(5) "roots" */
	CAR_PUT_BYTES("roots", 5);
	CAR_PUT(0x81); /* array(1) */
	CAR_PUT(0xd8); /* tag(42) */
	CAR_PUT(0x2a);
	/* bytes(cid_len + 1) with 0x00 identity prefix */
	if (cid_len + 1 < 24) {
		CAR_PUT((unsigned char)(0x40 + cid_len + 1));
	} else if (cid_len + 1 <= 0xff) {
		CAR_PUT(0x58);
		CAR_PUT((unsigned char)(cid_len + 1));
	} else {
		CAR_PUT(0x59);
		CAR_PUT((unsigned char)((cid_len + 1) >> 8));
		CAR_PUT((unsigned char)((cid_len + 1) & 0xff));
	}
	CAR_PUT(0x00); /* identity multibase prefix */
	CAR_PUT_BYTES(cid_bytes, cid_len);
	CAR_PUT(0x67); /* text(7) "version" */
	CAR_PUT_BYTES("version", 7);
	CAR_PUT(0x01); /* uint 1 */
#undef CAR_PUT_BYTES
#undef CAR_PUT
	return pos;
}

int ipfs_car_export(const struct FSRepo* fs_repo, const struct Cid* root, FILE* output,
                    size_t* blocks_out) {
	if (fs_repo == NULL || root == NULL || output == NULL)
		return 0;
	if (blocks_out != NULL)
		*blocks_out = 0;

	struct BlockstoreContext bsc;
	bsc.fs_repo = fs_repo;

	/* header */
	unsigned char root_bytes[128];
	size_t root_bytes_len = 0;
	if (!ipfs_cid_to_bytes(root, root_bytes, sizeof(root_bytes), &root_bytes_len)) {
		libp2p_logger_error("car", "export: cannot serialize root CID\n");
		return 0;
	}
	unsigned char header[256];
	size_t header_len = car_header_build(root_bytes, root_bytes_len, header, sizeof(header));
	if (header_len == 0) {
		libp2p_logger_error("car", "export: header build failed\n");
		return 0;
	}
	unsigned char varint_buf[10];
	size_t varint_len = 0;
	if (varint_encode(header_len, varint_buf, (int)sizeof(varint_buf), &varint_len) == NULL ||
	    varint_len == 0) {
		libp2p_logger_error("car", "export: header varint encode failed\n");
		return 0;
	}
	if (fwrite(varint_buf, 1, varint_len, output) != varint_len ||
	    fwrite(header, 1, header_len, output) != header_len) {
		libp2p_logger_error("car", "export: header write failed\n");
		return 0;
	}

	/* DFS */
	struct cid_list stack = {NULL, 0, 0};
	struct digest_set seen;
	size_t nblocks = 0;
	int ok = 1;

	struct Cid* root_copy = ipfs_cid_copy(root);
	if (root_copy == NULL || !cid_list_push(&stack, root_copy)) {
		ipfs_cid_free(root_copy);
		return 0;
	}
	if (!digest_set_init(&seen, 4096)) {
		cid_list_free(&stack);
		return 0;
	}

	while (stack.len > 0 && ok) {
		struct Cid* cid = stack.items[--stack.len]; /* ownership moves here */
		stack.items[stack.len] = NULL;

		const unsigned char* digest = NULL;
		size_t digest_len = 0;
		if (!ipfs_cid_digest(cid, &digest, &digest_len) || digest_len != 32) {
			libp2p_logger_error("car", "export: only sha2-256 blocks are supported\n");
			ipfs_cid_free(cid);
			ok = 0;
			break;
		}
		if (digest_set_seen(&seen, digest)) {
			ipfs_cid_free(cid);
			continue;
		}

		struct Block* block = NULL;
		if (!car_blockstore_get(&bsc, cid, &block) || block == NULL) {
			char* cid_str = NULL;
			ipfs_cid_to_string(cid, &cid_str);
			libp2p_logger_error("car", "export: block %s not in blockstore\n", cid_str != NULL ? cid_str : "(unprintable)");
			free(cid_str);
			ipfs_cid_free(cid);
			ok = 0;
			break;
		}

		/* section: varint(cid_len + data_len) || cid || data */
		unsigned char cid_bytes[128];
		size_t cid_bytes_len = 0;
		if (!ipfs_cid_to_bytes(cid, cid_bytes, sizeof(cid_bytes), &cid_bytes_len)) {
			ok = 0;
		} else {
			unsigned long long section_len = (unsigned long long)cid_bytes_len + block->data_length;
			varint_len = 0;
			varint_encode(section_len, varint_buf, sizeof(varint_buf), &varint_len);
			if (fwrite(varint_buf, 1, varint_len, output) != varint_len ||
			    fwrite(cid_bytes, 1, cid_bytes_len, output) != cid_bytes_len ||
			    (block->data_length > 0 && fwrite(block->data, 1, block->data_length, output) != block->data_length)) {
				ok = 0;
			}
		}
		if (!ok) {
			libp2p_logger_error("car", "export: section write failed\n");
			ipfs_block_free(block);
			ipfs_cid_free(cid);
			break;
		}
		nblocks++;

		/* follow dag-pb links; raw and dag-cbor blocks are leaves */
		if (cid->codec == CID_DAG_PROTOBUF && block->data_length > 0) {
			if (!car_dagpb_push_links(block->data, block->data_length, &stack)) {
				libp2p_logger_error("car", "export: dag-pb link parse failed\n");
				ok = 0;
			}
		}

		ipfs_block_free(block);
		ipfs_cid_free(cid);
	}

	cid_list_free(&stack); /* frees anything left after a failure */
	digest_set_free(&seen);

	if (!ok)
		return 0;
	if (fflush(output) != 0)
		return 0;
	if (blocks_out != NULL)
		*blocks_out = nblocks;
	return 1;
}
