#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "ipfs/cmd/ipfs/dag.h"
#include "ipfs/car/car.h"
#include "ipfs/cid/cid.h"
#include "ipfs/repo/init.h"
#include "ipfs/repo/fsrepo/jsmn.h"
#include "ipfs/core/ipfs_node.h"
#include "ipfs/ipld/dag_cbor.h"
#include "ipfs/blocks/block.h"
#include "libp2p/utils/logger.h"
#include "libp2p/crypto/sha256.h"
#include "libp2p/crypto/encoding/base64.h"
#include "varint.h"

static int dag_import(struct IpfsNode* node, const char* path) {
	FILE* input = NULL;
	if (strcmp(path, "-") == 0) {
		input = stdin;
	} else {
		input = fopen(path, "rb");
	}
	if (input == NULL) {
		fprintf(stderr, "dag import: cannot open %s\n", path);
		return 0;
	}
	struct Cid** roots = NULL;
	size_t nroots = 0, nblocks = 0;
	int ok = ipfs_car_import(node->repo, input, &roots, &nroots, &nblocks);
	if (input != stdin)
		fclose(input);
	if (!ok) {
		fprintf(stderr, "dag import: import failed\n");
		return 0;
	}
	for (size_t i = 0; i < nroots; i++) {
		char* root_str = NULL;
		if (ipfs_cid_to_string(roots[i], &root_str) && root_str != NULL) {
			printf("Root: %s\n", root_str);
			free(root_str);
		}
	}
	printf("Imported %zu blocks\n", nblocks);
	ipfs_car_roots_free(roots, nroots);
	return 1;
}

static int dag_export(struct IpfsNode* node, const char* cid_str) {
	struct Cid* root = NULL;
	if (!ipfs_cid_decode_hash_from_base58((const unsigned char*)cid_str, strlen(cid_str), &root) || root == NULL) {
		fprintf(stderr, "dag export: cannot parse CID %s\n", cid_str);
		return 0;
	}
	/* the CAR stream is stdout — nothing else may be printed there */
	size_t nblocks = 0;
	int ok = ipfs_car_export(node->repo, root, stdout, &nblocks);
	ipfs_cid_free(root);
	if (!ok) {
		fprintf(stderr, "dag export: export failed\n");
		return 0;
	}
	fprintf(stderr, "Exported %zu blocks\n", nblocks);
	return 1;
}

/* ---------------------------------------------------------------------------
 * dag put / dag get (#10): kubo-shaped dag-cbor object round-trip.
 *
 * put:  json (default) -> jsmn walk -> DagCborValue -> canonical dag-cbor
 *       (sorted map keys, float64) -> sha2-256 -> CIDv1 -> blockstore.
 *       raw input stores the bytes untouched under the --codec label.
 * get:  blockstore -> dag-cbor decode -> dag-json on stdout (links render
 *       as {"/":"<cid>"}, bytes as {"/":{"$bytes":"<b64>"}}); non-dag-cbor
 *       blocks stream raw.
 * ------------------------------------------------------------------------- */

static uint8_t* dag_read_all(const char* path, size_t* out_len) {
	FILE* f = (strcmp(path, "-") == 0) ? stdin : fopen(path, "rb");
	if (f == NULL)
		return NULL;
	size_t cap = 1 << 16, len = 0;
	uint8_t* buf = malloc(cap);
	if (buf == NULL) {
		if (f != stdin) fclose(f);
		return NULL;
	}
	for (;;) {
		if (len == cap) {
			cap *= 2;
			uint8_t* nb = realloc(buf, cap);
			if (nb == NULL) { free(buf); if (f != stdin) fclose(f); return NULL; }
			buf = nb;
		}
		size_t r = fread(buf + len, 1, cap - len, f);
		len += r;
		if (r == 0)
			break;
	}
	if (f != stdin)
		fclose(f);
	*out_len = len;
	return buf;
}

/* JSON string unescape (jsmn tokens keep raw escapes): \" \\ \/ \b \f \n \r
 * \t \uXXXX (incl. surrogate pairs) -> UTF-8. Returns malloc'd string. */
static char* json_unescape(const char* s, size_t len) {
	char* out = malloc(len * 3 + 1);
	if (out == NULL)
		return NULL;
	size_t o = 0;
	for (size_t i = 0; i < len; i++) {
		if (s[i] != '\\') {
			out[o++] = s[i];
			continue;
		}
		if (++i >= len) { free(out); return NULL; }
		switch (s[i]) {
			case '"': out[o++] = '"'; break;
			case '\\': out[o++] = '\\'; break;
			case '/': out[o++] = '/'; break;
			case 'b': out[o++] = '\b'; break;
			case 'f': out[o++] = '\f'; break;
			case 'n': out[o++] = '\n'; break;
			case 'r': out[o++] = '\r'; break;
			case 't': out[o++] = '\t'; break;
			case 'u': {
				if (i + 4 >= len) { free(out); return NULL; }
				unsigned int cp = 0;
				for (int k = 1; k <= 4; k++) {
					char c = s[i + k];
					cp <<= 4;
					if (c >= '0' && c <= '9') cp |= (unsigned)(c - '0');
					else if (c >= 'a' && c <= 'f') cp |= (unsigned)(c - 'a' + 10);
					else if (c >= 'A' && c <= 'F') cp |= (unsigned)(c - 'A' + 10);
					else { free(out); return NULL; }
				}
				i += 4;
				if (cp >= 0xD800 && cp <= 0xDBFF && i + 6 < len && s[i+1] == '\\' && s[i+2] == 'u') {
					unsigned int lo = 0;
					int oklo = 1;
					for (int k = 3; k <= 6; k++) {
						char c = s[i + k];
						lo <<= 4;
						if (c >= '0' && c <= '9') lo |= (unsigned)(c - '0');
						else if (c >= 'a' && c <= 'f') lo |= (unsigned)(c - 'a' + 10);
						else if (c >= 'A' && c <= 'F') lo |= (unsigned)(c - 'A' + 10);
						else { oklo = 0; break; }
					}
					if (oklo && lo >= 0xDC00 && lo <= 0xDFFF) {
						cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
						i += 6;
					}
				}
				if (cp < 0x80) {
					out[o++] = (char)cp;
				} else if (cp < 0x800) {
					out[o++] = (char)(0xC0 | (cp >> 6));
					out[o++] = (char)(0x80 | (cp & 0x3F));
				} else if (cp < 0x10000) {
					out[o++] = (char)(0xE0 | (cp >> 12));
					out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
					out[o++] = (char)(0x80 | (cp & 0x3F));
				} else {
					out[o++] = (char)(0xF0 | (cp >> 18));
					out[o++] = (char)(0x80 | ((cp >> 12) & 0x3F));
					out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
					out[o++] = (char)(0x80 | (cp & 0x3F));
				}
				break;
			}
			default: free(out); return NULL;
		}
	}
	out[o] = 0;
	return out;
}

/* serialize a parsed CID to its dag-cbor link binary form:
 * v0 = bare multihash; v1 = varint(version) || varint(codec) || multihash */
static int cid_to_link_bytes(const struct Cid* cid, uint8_t* out, size_t* out_len) {
	size_t pos = 0;
	if (cid->version == 0) {
		if (cid->hash_length + 2 > DAG_CBOR_LINK_MAX_BYTES)
			return 0;
		out[pos++] = 0x12;
		out[pos++] = 0x20;
		memcpy(out + pos, cid->hash, cid->hash_length);
		pos += cid->hash_length;
	} else {
		if (cid->hash_length + 10 > DAG_CBOR_LINK_MAX_BYTES)
			return 0;
		size_t written = 0;
		if (varint_encode((unsigned long long)cid->version, out + pos, 10, &written) == NULL)
			return 0;
		pos += written;
		if (varint_encode((unsigned long long)cid->codec, out + pos, 10, &written) == NULL)
			return 0;
		pos += written;
		memcpy(out + pos, cid->hash, cid->hash_length);
		pos += cid->hash_length;
	}
	*out_len = pos;
	return 1;
}

/* recursive jsmn walker: tokens[idx] is the current value; advances idx past
 * the value's whole subtree. Returns NULL on malformed input. */
static struct DagCborValue* json_to_value(const char* js, const jsmntok_t* toks, int ntoks, int* idx) {
	if (*idx >= ntoks)
		return NULL;
	const jsmntok_t* t = &toks[*idx];
	if (t->type == JSMN_OBJECT) {
		(*idx)++;
		int npairs = t->size;
		/* dag-json link form: exactly {"/": "<cid-string>"} */
		if (npairs == 1 && *idx + 1 < ntoks &&
			toks[*idx].type == JSMN_STRING &&
			toks[*idx].end - toks[*idx].start == 1 &&
			js[toks[*idx].start] == '/' &&
			toks[*idx + 1].type == JSMN_STRING) {
			char* cid_str = json_unescape(js + toks[*idx + 1].start,
				(size_t)(toks[*idx + 1].end - toks[*idx + 1].start));
			if (cid_str == NULL)
				return NULL;
			struct Cid* cid = NULL;
			int ok = ipfs_cid_decode_hash_from_base58((const unsigned char*)cid_str, strlen(cid_str), &cid);
			free(cid_str);
			if (!ok || cid == NULL)
				return NULL; /* a one-key "/" object with a non-CID value is not a link */
			uint8_t link_bytes[DAG_CBOR_LINK_MAX_BYTES];
			size_t link_len = 0;
			ok = cid_to_link_bytes(cid, link_bytes, &link_len);
			ipfs_cid_free(cid);
			if (!ok)
				return NULL;
			*idx += 2;
			return dag_cbor_value_new_link(link_bytes, link_len);
		}
		struct DagCborValue* map = dag_cbor_value_new_map();
		for (int i = 0; i < npairs; i++) {
			if (*idx >= ntoks || toks[*idx].type != JSMN_STRING) {
				dag_cbor_value_free(map);
				return NULL;
			}
			char* key = json_unescape(js + toks[*idx].start,
				(size_t)(toks[*idx].end - toks[*idx].start));
			(*idx)++;
			if (key == NULL) {
				dag_cbor_value_free(map);
				return NULL;
			}
			struct DagCborValue* val = json_to_value(js, toks, ntoks, idx);
			if (val == NULL) {
				free(key);
				dag_cbor_value_free(map);
				return NULL;
			}
			dag_cbor_value_map_set(map, key, val);
			free(key);
		}
		return map;
	}
	if (t->type == JSMN_ARRAY) {
		(*idx)++;
		struct DagCborValue* arr = dag_cbor_value_new_array();
		for (int i = 0; i < t->size; i++) {
			struct DagCborValue* item = json_to_value(js, toks, ntoks, idx);
			if (item == NULL) {
				dag_cbor_value_free(arr);
				return NULL;
			}
			dag_cbor_value_array_append(arr, item);
		}
		return arr;
	}
	if (t->type == JSMN_STRING) {
		char* s = json_unescape(js + t->start, (size_t)(t->end - t->start));
		if (s == NULL)
			return NULL;
		struct DagCborValue* v = dag_cbor_value_new_string(s);
		free(s);
		(*idx)++;
		return v;
	}
	if (t->type == JSMN_PRIMITIVE) {
		const char* p = js + t->start;
		size_t n = (size_t)(t->end - t->start);
		(*idx)++;
		if (n == 4 && memcmp(p, "true", 4) == 0)
			return dag_cbor_value_new_bool(1);
		if (n == 5 && memcmp(p, "false", 5) == 0)
			return dag_cbor_value_new_bool(0);
		if (n == 4 && memcmp(p, "null", 4) == 0)
			return dag_cbor_value_new_null();
		char num[64];
		if (n == 0 || n >= sizeof(num))
			return NULL;
		memcpy(num, p, n);
		num[n] = 0;
		if (memchr(num, '.', n) || memchr(num, 'e', n) || memchr(num, 'E', n))
			return dag_cbor_value_new_float(strtod(num, NULL));
		return dag_cbor_value_new_int(strtoll(num, NULL, 10));
	}
	return NULL;
}

/* shortest %g that round-trips the double (Go strconv 'g' -1 analogue) */
static void format_float(double d, char* out, size_t cap) {
	for (int prec = 15; prec <= 17; prec++) {
		snprintf(out, cap, "%.*g", prec, d);
		if (strtod(out, NULL) == d)
			return;
	}
}

static void json_escape_into(const char* s, size_t len, FILE* out) {
	for (size_t i = 0; i < len; i++) {
		unsigned char c = (unsigned char)s[i];
		switch (c) {
			case '"': fputs("\\\"", out); break;
			case '\\': fputs("\\\\", out); break;
			case '\b': fputs("\\b", out); break;
			case '\f': fputs("\\f", out); break;
			case '\n': fputs("\\n", out); break;
			case '\r': fputs("\\r", out); break;
			case '\t': fputs("\\t", out); break;
			default:
				if (c < 0x20)
					fprintf(out, "\\u%04x", c);
				else
					fputc(c, out);
		}
	}
}

/* dag-json rendering of a decoded value (kubo dag get's default output) */
static int value_to_dag_json(const struct DagCborValue* v, FILE* out) {
	if (v == NULL)
		return 0;
	switch (v->type) {
		case DAG_CBOR_TYPE_NULL: fputs("null", out); return 1;
		case DAG_CBOR_TYPE_BOOL: fputs(v->as.boolean ? "true" : "false", out); return 1;
		case DAG_CBOR_TYPE_INT: fprintf(out, "%lld", (long long)v->as.integer); return 1;
		case DAG_CBOR_TYPE_FLOAT: {
			char num[40];
			format_float(v->as.floating, num, sizeof(num));
			fputs(num, out);
			return 1;
		}
		case DAG_CBOR_TYPE_STRING:
			fputc('"', out);
			json_escape_into(v->as.string.data, v->as.string.len, out);
			fputc('"', out);
			return 1;
		case DAG_CBOR_TYPE_BYTES: {
			size_t b64_max = libp2p_crypto_encoding_base64_encode_size(v->as.bytes.len);
			char* b64 = malloc(b64_max + 1);
			if (b64 == NULL)
				return 0;
			size_t b64_len = 0;
			if (!libp2p_crypto_encoding_base64_encode(v->as.bytes.data, v->as.bytes.len,
					(unsigned char*)b64, b64_max, &b64_len)) {
				free(b64);
				return 0;
			}
			b64[b64_len] = 0;
			fprintf(out, "{\"/\":{\"$bytes\":\"%s\"}}", b64);
			free(b64);
			return 1;
		}
		case DAG_CBOR_TYPE_LINK: {
			struct Cid* cid = NULL;
			if (!ipfs_cid_from_bytes(v->as.link.bytes, v->as.link.len, &cid) || cid == NULL)
				return 0;
			char* s = NULL;
			ipfs_cid_to_string(cid, &s);
			ipfs_cid_free(cid);
			if (s == NULL)
				return 0;
			fprintf(out, "{\"/\":\"%s\"}", s);
			free(s);
			return 1;
		}
		case DAG_CBOR_TYPE_ARRAY:
			fputc('[', out);
			for (size_t i = 0; i < v->as.array.count; i++) {
				if (i) fputc(',', out);
				if (!value_to_dag_json(v->as.array.items[i], out))
					return 0;
			}
			fputc(']', out);
			return 1;
		case DAG_CBOR_TYPE_MAP:
			fputc('{', out);
			for (size_t i = 0; i < v->as.map.count; i++) {
				if (i) fputc(',', out);
				fputc('"', out);
				json_escape_into(v->as.map.keys[i], strlen(v->as.map.keys[i]), out);
				fputs("\":", out);
				if (!value_to_dag_json(v->as.map.values[i], out))
					return 0;
			}
			fputc('}', out);
			return 1;
		default:
			return 0;
	}
}

static int dag_put(struct IpfsNode* node, const char* path, const char* input_enc, const char* codec_name) {
	int codec;
	if (strcmp(codec_name, "dag-cbor") == 0)
		codec = CID_DAG_CBOR;
	else if (strcmp(codec_name, "raw") == 0)
		codec = CID_RAW;
	else {
		fprintf(stderr, "dag put: unsupported codec %s (dag-cbor, raw)\n", codec_name);
		return 0;
	}

	size_t input_len = 0;
	uint8_t* input = dag_read_all(path, &input_len);
	if (input == NULL) {
		fprintf(stderr, "dag put: cannot read %s\n", path);
		return 0;
	}

	uint8_t* block_bytes = NULL;
	size_t block_len = 0;
	if (strcmp(input_enc, "json") == 0 || strcmp(input_enc, "dag-json") == 0) {
		jsmn_parser parser;
		jsmn_init(&parser);
		int ntoks = jsmn_parse(&parser, (const char*)input, input_len, NULL, 0);
		if (ntoks <= 0) {
			fprintf(stderr, "dag put: invalid JSON input\n");
			free(input);
			return 0;
		}
		jsmntok_t* toks = malloc(sizeof(jsmntok_t) * (size_t)ntoks);
		if (toks == NULL) {
			free(input);
			return 0;
		}
		jsmn_init(&parser);
		if (jsmn_parse(&parser, (const char*)input, input_len, toks, (size_t)ntoks) < 0) {
			fprintf(stderr, "dag put: invalid JSON input\n");
			free(toks);
			free(input);
			return 0;
		}
		int idx = 0;
		struct DagCborValue* root = json_to_value((const char*)input, toks, ntoks, &idx);
		free(toks);
		if (root == NULL || idx > ntoks) {
			fprintf(stderr, "dag put: unsupported JSON shape\n");
			if (root) dag_cbor_value_free(root);
			free(input);
			return 0;
		}
		if (!dag_cbor_encode(root, &block_bytes, &block_len)) {
			fprintf(stderr, "dag put: dag-cbor encode failed\n");
			dag_cbor_value_free(root);
			free(input);
			return 0;
		}
		dag_cbor_value_free(root);
	} else if (strcmp(input_enc, "raw") == 0) {
		block_bytes = input;
		block_len = input_len;
		input = NULL; /* ownership moved */
	} else {
		fprintf(stderr, "dag put: unsupported input-enc %s (json, raw)\n", input_enc);
		free(input);
		return 0;
	}
	free(input);

	uint8_t digest[32];
	libp2p_crypto_hashing_sha256(block_bytes, block_len, digest);

	/* CIDv1 carries the FULL multihash in cid->hash (the #10 convention) */
	unsigned char mh[34];
	mh[0] = 0x12;
	mh[1] = 0x20;
	memcpy(mh + 2, digest, 32);
	struct Cid* cid = ipfs_cid_new(1, mh, sizeof(mh), codec);
	if (cid == NULL) {
		free(block_bytes);
		return 0;
	}

	/* store under the bare-digest key convention (flatfs + lmdb record) */
	struct Cid store_cid;
	store_cid.version = cid->version;
	store_cid.codec = cid->codec;
	store_cid.hash = digest;
	store_cid.hash_length = sizeof(digest);
	struct Block block;
	block.cid = &store_cid;
	block.data = block_bytes;
	block.data_length = block_len;
	size_t written = 0;
	if (!ipfs_repo_fsrepo_block_write(&block, node->repo, &written)) {
		fprintf(stderr, "dag put: blockstore write failed\n");
		ipfs_cid_free(cid);
		free(block_bytes);
		return 0;
	}
	free(block_bytes);

	char* cid_str = NULL;
	ipfs_cid_to_string(cid, &cid_str);
	ipfs_cid_free(cid);
	if (cid_str == NULL) {
		fprintf(stderr, "dag put: cid render failed\n");
		return 0;
	}
	printf("%s\n", cid_str);
	free(cid_str);
	return 1;
}

static int dag_get(struct IpfsNode* node, const char* cid_str) {
	struct Cid* cid = NULL;
	if (!ipfs_cid_decode_hash_from_base58((const unsigned char*)cid_str, strlen(cid_str), &cid) || cid == NULL) {
		fprintf(stderr, "dag get: cannot parse CID %s\n", cid_str);
		return 0;
	}
	const unsigned char* digest = NULL;
	size_t digest_len = 0;
	if (!ipfs_cid_digest(cid, &digest, &digest_len)) {
		ipfs_cid_free(cid);
		return 0;
	}
	struct Block* block = NULL;
	if (!ipfs_repo_fsrepo_block_read(digest, digest_len, &block, node->repo) || block == NULL) {
		fprintf(stderr, "dag get: block not found (offline read; fetch via the daemon first)\n");
		ipfs_cid_free(cid);
		return 0;
	}
	int codec = cid->codec;
	ipfs_cid_free(cid);

	int ok = 1;
	if (codec == CID_DAG_CBOR) {
		struct DagCborValue* root = NULL;
		if (!dag_cbor_decode(block->data, block->data_length, &root) || root == NULL) {
			fprintf(stderr, "dag get: dag-cbor decode failed\n");
			ok = 0;
		} else {
			ok = value_to_dag_json(root, stdout);
			if (ok)
				fputc('\n', stdout);
			dag_cbor_value_free(root);
		}
	} else {
		if (block->data_length > 0 && fwrite(block->data, 1, block->data_length, stdout) != block->data_length)
			ok = 0;
	}
	ipfs_block_free(block);
	return ok;
}

int ipfs_dag(int argc, char** argv) {
	/* collect positionals in order (dag, sub, target), consuming the
	 * --codec/--store-codec/--input-enc/--input-codec switch values in
	 * either --k v or --k=v form wherever they appear */
	const char* positional[3] = {NULL, NULL, NULL};
	int npositional = 0;
	const char* codec = "dag-cbor";
	const char* input_enc = "json";
	for (int i = 1; i < argc; i++) {
		if (strncmp(argv[i], "--codec=", 8) == 0) {
			codec = argv[i] + 8;
		} else if (strcmp(argv[i], "--codec") == 0 && i + 1 < argc) {
			codec = argv[++i];
		} else if (strncmp(argv[i], "--store-codec=", 14) == 0) {
			codec = argv[i] + 14; /* kubo's spelling */
		} else if (strcmp(argv[i], "--store-codec") == 0 && i + 1 < argc) {
			codec = argv[++i];
		} else if (strncmp(argv[i], "--input-enc=", 12) == 0) {
			input_enc = argv[i] + 12;
		} else if (strcmp(argv[i], "--input-enc") == 0 && i + 1 < argc) {
			input_enc = argv[++i];
		} else if (strncmp(argv[i], "--input-codec=", 14) == 0) {
			input_enc = argv[i] + 14; /* kubo's spelling */
		} else if (strcmp(argv[i], "--input-codec") == 0 && i + 1 < argc) {
			input_enc = argv[++i];
		} else if (argv[i][0] != '-' || strcmp(argv[i], "-") == 0) {
			/* a lone "-" is the conventional stdin/stdout positional, not a
			 * switch (dag import - / dag put -) */
			if (npositional < 3)
				positional[npositional++] = argv[i];
		}
	}
	if (npositional < 3) {
		fprintf(stderr, "Usage: ipfs dag import <file.car>|\"-\" | ipfs dag export <cid>\n"
			"       ipfs dag put [--input-enc json|raw] [--codec dag-cbor|raw] <file|\"-\">\n"
			"       ipfs dag get <cid>\n");
		return 0;
	}
	const char* sub = positional[1];
	const char* target = positional[2];

	char* repo_path = NULL;
	if (!ipfs_repo_get_directory(argc, argv, &repo_path)) {
		fprintf(stderr, "Unable to open repository: %s\n", repo_path);
		return 0;
	}
	struct IpfsNode* local_node = NULL;
	if (!ipfs_node_offline_new(repo_path, &local_node)) {
		fprintf(stderr, "Unable to create offline node.\n");
		return 0;
	}

	int ret = 0;
	if (strcmp(sub, "import") == 0) {
		ret = dag_import(local_node, target);
	} else if (strcmp(sub, "export") == 0) {
		ret = dag_export(local_node, target);
	} else if (strcmp(sub, "put") == 0) {
		ret = dag_put(local_node, target, input_enc, codec);
	} else if (strcmp(sub, "get") == 0) {
		ret = dag_get(local_node, target);
	} else {
		fprintf(stderr, "Usage: ipfs dag import <file.car>|\"-\" | ipfs dag export <cid>\n"
			"       ipfs dag put [--input-enc json|raw] [--codec dag-cbor|raw] <file|\"-\">\n"
			"       ipfs dag get <cid>\n");
	}

	ipfs_node_free(local_node);
	return ret;
}
