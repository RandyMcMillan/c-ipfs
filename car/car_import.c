/***
 * CAR v1 import. See include/ipfs/car/car.h for the format summary.
 */
#include <stdlib.h>
#include <string.h>

#include "ipfs/car/car.h"
#include "ipfs/blocks/block.h"
#include "ipfs/blocks/blockstore.h"

#include "libp2p/utils/logger.h"
#include "varint.h"

/* CAR v2 pragma: a varint'd 0x0202 (both bytes 0xa2... actually pragma is
 * 0x0202 encoded as varint = 0x82 0x04) prefixing a 52-byte dummy header.
 * We only need to recognize "not a valid v1 CBOR map" and report clearly. */

static int car_read_varint(FILE* input, unsigned long long* result) {
	unsigned char buf[10];
	size_t i = 0;
	for (;;) {
		int c = fgetc(input);
		if (c == EOF)
			return i == 0 ? 0 : -1; /* clean EOF only before the first byte */
		buf[i] = (unsigned char)c;
		i++;
		if (!(buf[i - 1] & 0x80))
			break;
		if (i >= sizeof(buf))
			return -1;
	}
	size_t n = 0;
	*result = varint_decode(buf, (int)i, &n);
	if (n != i)
		return -1;
	return 1;
}

/* --- minimal CBOR reader for the fixed header shape -------------------- */

struct car_cbor {
	const unsigned char* buf;
	size_t len;
	size_t pos;
};

static int cbor_byte(struct car_cbor* c, unsigned char* out) {
	if (c->pos >= c->len)
		return 0;
	*out = c->buf[c->pos++];
	return 1;
}

/* read a type-0..4 argument (uint / bytes len / text len / array len) */
static int cbor_arg(struct car_cbor* c, unsigned char initial, unsigned long long* arg) {
	unsigned char major = initial >> 5;
	(void)major;
	unsigned char info = initial & 0x1f;
	if (info < 24) {
		*arg = info;
		return 1;
	}
	size_t nbytes = 0;
	if (info == 24)
		nbytes = 1;
	else if (info == 25)
		nbytes = 2;
	else if (info == 26)
		nbytes = 4;
	else if (info == 27)
		nbytes = 8;
	else
		return 0;
	if (c->pos + nbytes > c->len)
		return 0;
	unsigned long long v = 0;
	for (size_t i = 0; i < nbytes; i++)
		v = (v << 8) | c->buf[c->pos++];
	*arg = v;
	return 1;
}

static int cbor_text(struct car_cbor* c, const unsigned char** text, size_t* text_len) {
	unsigned char ib;
	if (!cbor_byte(c, &ib) || (ib >> 5) != 3)
		return 0;
	unsigned long long arg = 0;
	if (!cbor_arg(c, ib, &arg))
		return 0;
	if (c->pos + arg > c->len)
		return 0;
	*text = &c->buf[c->pos];
	*text_len = (size_t)arg;
	c->pos += (size_t)arg;
	return 1;
}

static int cbor_bytes(struct car_cbor* c, const unsigned char** bytes, size_t* bytes_len) {
	unsigned char ib;
	if (!cbor_byte(c, &ib) || (ib >> 5) != 2)
		return 0;
	unsigned long long arg = 0;
	if (!cbor_arg(c, ib, &arg))
		return 0;
	if (c->pos + arg > c->len)
		return 0;
	*bytes = &c->buf[c->pos];
	*bytes_len = (size_t)arg;
	c->pos += (size_t)arg;
	return 1;
}

/* expect tag 42 (CID link): 0xd8 0x2a, or 0xd9 0x00 0x2a */
static int cbor_tag42(struct car_cbor* c) {
	unsigned char ib;
	if (!cbor_byte(c, &ib) || ib != 0xd8)
		return 0;
	unsigned char tag;
	if (!cbor_byte(c, &tag))
		return 0;
	return tag == 42;
}

/* parse the dag-cbor header: { roots: [CID...], version: 1 } in any key order */
static int car_parse_header(const unsigned char* buf, size_t len, struct Cid*** roots_out, size_t* roots_len) {
	struct car_cbor c = {buf, len, 0};
	unsigned char ib;
	if (!cbor_byte(&c, &ib) || (ib >> 5) != 5)
		return 0;
	unsigned long long pairs = 0;
	if (!cbor_arg(&c, ib, &pairs) || pairs > 8)
		return 0;

	struct Cid** roots = NULL;
	size_t nroots = 0;
	int saw_version = 0;

	for (unsigned long long i = 0; i < pairs; i++) {
		const unsigned char* key;
		size_t key_len;
		if (!cbor_text(&c, &key, &key_len))
			goto fail;
		if (key_len == 5 && memcmp(key, "roots", 5) == 0) {
			unsigned char ab;
			if (!cbor_byte(&c, &ab) || (ab >> 5) != 4)
				goto fail;
			unsigned long long n = 0;
			if (!cbor_arg(&c, ab, &n) || n > 1024 || roots != NULL)
				goto fail;
			roots = (struct Cid**)calloc(n > 0 ? (size_t)n : 1, sizeof(struct Cid*));
			if (roots == NULL)
				goto fail;
			for (unsigned long long j = 0; j < n; j++) {
				if (!cbor_tag42(&c))
					goto fail;
				const unsigned char* cid_bytes;
				size_t cid_len;
				if (!cbor_bytes(&c, &cid_bytes, &cid_len))
					goto fail;
				/* tag-42 links carry a leading 0x00 (identity multibase) byte */
				if (cid_len < 2 || cid_bytes[0] != 0x00)
					goto fail;
				if (!ipfs_cid_from_bytes(&cid_bytes[1], cid_len - 1, &roots[nroots]))
					goto fail;
				nroots++;
			}
		} else if (key_len == 7 && memcmp(key, "version", 7) == 0) {
			unsigned char vb;
			if (!cbor_byte(&c, &vb) || (vb >> 5) != 0)
				goto fail;
			unsigned long long v = 0;
			if (!cbor_arg(&c, vb, &v))
				goto fail;
			if (v != 1)
				goto fail;
			saw_version = 1;
		} else {
			goto fail; /* unknown header key: not a CAR v1 we understand */
		}
	}
	if (!saw_version)
		goto fail;

	*roots_out = roots;
	*roots_len = nroots;
	return 1;
fail:
	if (roots != NULL) {
		for (size_t i = 0; i < nroots; i++)
			ipfs_cid_free(roots[i]);
		free(roots);
	}
	return 0;
}

/* length in bytes of the binary CID at the front of buf (0 on failure) */
static size_t car_cid_bytes_length(const unsigned char* buf, size_t len) {
	size_t n = 0;
	if (len < 2)
		return 0;
	/* v0: bare multihash 0x12 0x20 <32> */
	unsigned long long first = varint_decode(buf, (int)len, &n);
	if (n == 0)
		return 0;
	if (first == 0x12) {
		size_t n2 = 0;
		unsigned long long digest_len = varint_decode(&buf[n], (int)(len - n), &n2);
		if (n2 == 0 || n + n2 + digest_len > len)
			return 0;
		return n + n2 + (size_t)digest_len;
	}
	if (first != 1)
		return 0; /* CIDv1 only past here */
	size_t pos = n;
	/* codec */
	unsigned long long codec = varint_decode(&buf[pos], (int)(len - pos), &n);
	if (n == 0)
		return 0;
	(void)codec;
	pos += n;
	/* multihash: code + digest len + digest */
	if (pos >= len)
		return 0;
	varint_decode(&buf[pos], (int)(len - pos), &n);
	if (n == 0)
		return 0;
	pos += n;
	if (pos >= len)
		return 0;
	unsigned long long digest_len = varint_decode(&buf[pos], (int)(len - pos), &n);
	if (n == 0 || pos + n + digest_len > len)
		return 0;
	return pos + n + (size_t)digest_len;
}

int ipfs_car_import(const struct FSRepo* fs_repo, FILE* input, struct Cid*** roots_out,
                    size_t* roots_len, size_t* blocks_out) {
	if (fs_repo == NULL || input == NULL)
		return 0;
	if (roots_out != NULL)
		*roots_out = NULL;
	if (roots_len != NULL)
		*roots_len = 0;
	if (blocks_out != NULL)
		*blocks_out = 0;

	/* header */
	unsigned long long header_len = 0;
	int vr = car_read_varint(input, &header_len);
	if (vr != 1) {
		libp2p_logger_error("car", "import: no CAR header (empty or unreadable stream)\n");
		return 0;
	}
	if (header_len == 0 || header_len > 1ULL * 1024 * 1024) {
		libp2p_logger_error("car", "import: implausible header length %llu\n", header_len);
		return 0;
	}
	unsigned char* header = (unsigned char*)malloc((size_t)header_len);
	if (header == NULL)
		return 0;
	if (fread(header, 1, (size_t)header_len, input) != (size_t)header_len) {
		libp2p_logger_error("car", "import: truncated header\n");
		free(header);
		return 0;
	}
	struct Cid** roots = NULL;
	size_t nroots = 0;
	if (!car_parse_header(header, (size_t)header_len, &roots, &nroots)) { /* CAR v2 starts with a 0x0202 pragma varint (0x82 0x04), which never
		 * parses as a CBOR map — call it out for the user's sake. */
		if (header_len >= 2 && header[0] == 0x82 && header[1] == 0x04)
			libp2p_logger_error("car", "import: this is a CAR v2 file; only CAR v1 is supported (kubo: ipfs dag export --car-version=1)\n");
		else
			libp2p_logger_error("car", "import: header is not a CAR v1 dag-cbor header\n");
		free(header);
		return 0;
	}
	free(header);

	size_t nblocks = 0;
	int ok = 1;
	for (;;) {
		unsigned long long section_len = 0;
		vr = car_read_varint(input, &section_len);
		if (vr == 0)
			break; /* clean EOF at a section boundary */
		if (vr < 0 || section_len == 0 || section_len > 64ULL * 1024 * 1024) {
			libp2p_logger_error("car", "import: bad section length %llu\n", section_len);
			ok = 0;
			break;
		}
		unsigned char* section = (unsigned char*)malloc((size_t)section_len);
		if (section == NULL) {
			ok = 0;
			break;
		}
		if (fread(section, 1, (size_t)section_len, input) != (size_t)section_len) {
			libp2p_logger_error("car", "import: truncated section %zu\n", nblocks);
			free(section);
			ok = 0;
			break;
		}
		size_t cid_len = car_cid_bytes_length(section, (size_t)section_len);
		struct Cid* wire_cid = NULL;
		if (cid_len == 0 || !ipfs_cid_from_bytes(section, cid_len, &wire_cid)) {
			libp2p_logger_error("car", "import: section %zu has an unparseable/unsupported CID\n", nblocks);
			free(section);
			ok = 0;
			break;
		}
		const unsigned char* digest = NULL;
		size_t digest_len = 0;
		if (!ipfs_cid_digest(wire_cid, &digest, &digest_len) || digest_len != 32) {
			libp2p_logger_error("car", "import: section %zu: only sha2-256 blocks are supported\n", nblocks);
			ipfs_cid_free(wire_cid);
			free(section);
			ok = 0;
			break;
		}
		/* blockstore keys and validation use the bare-digest convention */
		struct Cid store_cid;
		store_cid.version = wire_cid->version;
		store_cid.codec = wire_cid->codec;
		store_cid.hash = (unsigned char*)digest;
		store_cid.hash_length = digest_len;

		struct Block block;
		block.cid = &store_cid;
		block.data = &section[cid_len];
		block.data_length = (size_t)section_len - cid_len;

		size_t written = 0;
		/* flatfs block + lmdb datastore record (merkledag_get consults the
		 * datastore first, so a bare blockstore put would be unreadable) */
		if (!ipfs_repo_fsrepo_block_write(&block, fs_repo, &written)) {
			libp2p_logger_error("car", "import: blockstore put failed for section %zu (hash mismatch or io error)\n", nblocks);
			ipfs_cid_free(wire_cid);
			free(section);
			ok = 0;
			break;
		}
		ipfs_cid_free(wire_cid);
		free(section);
		nblocks++;
	}

	if (!ok) {
		if (roots != NULL)
			ipfs_car_roots_free(roots, nroots);
		return 0;
	}
	if (roots_out != NULL) {
		*roots_out = roots;
	} else if (roots != NULL) {
		ipfs_car_roots_free(roots, nroots);
	}
	if (roots_len != NULL)
		*roots_len = nroots;
	if (blocks_out != NULL)
		*blocks_out = nblocks;
	return 1;
}

void ipfs_car_roots_free(struct Cid** roots, size_t roots_len) {
	if (roots == NULL)
		return;
	for (size_t i = 0; i < roots_len; i++)
		ipfs_cid_free(roots[i]);
	free(roots);
}
