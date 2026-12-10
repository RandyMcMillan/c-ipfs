#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "ipfs/cid/cid.h"
#include "ipfs/crypto/base64.h"
#include "ipfs/ipld/dag_cbor.h"
#include "ipfs/ipld/dag_json.h"
#include "ipfs/repo/fsrepo/jsmn.h"
#include "varint.h"

struct json_out {
	char* data;
	size_t len;
	size_t cap;
	int failed;
};

static void jout_put(struct json_out* o, const char* data, size_t len) {
	if (o->failed)
		return;
	if (len > SIZE_MAX - o->len - 1) {
		o->failed = 1;
		return;
	}
	if (o->len + len + 1 > o->cap) {
		size_t cap = o->cap ? o->cap : 256;
		while (cap < o->len + len + 1) {
			if (cap > SIZE_MAX / 2) {
				cap = o->len + len + 1;
				break;
			}
			cap *= 2;
		}
		char* p = realloc(o->data, cap);
		if (p == NULL) {
			o->failed = 1;
			return;
		}
		o->data = p;
		o->cap = cap;
	}
	memcpy(o->data + o->len, data, len);
	o->len += len;
	o->data[o->len] = '\0';
}

static void jout_str(struct json_out* o, const char* s) {
	jout_put(o, s, strlen(s));
}

static void jout_char(struct json_out* o, char c) {
	jout_put(o, &c, 1);
}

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
		if (++i >= len) {
			free(out);
			return NULL;
		}
		switch (s[i]) {
		case '"':
			out[o++] = '"';
			break;
		case '\\':
			out[o++] = '\\';
			break;
		case '/':
			out[o++] = '/';
			break;
		case 'b':
			out[o++] = '\b';
			break;
		case 'f':
			out[o++] = '\f';
			break;
		case 'n':
			out[o++] = '\n';
			break;
		case 'r':
			out[o++] = '\r';
			break;
		case 't':
			out[o++] = '\t';
			break;
		case 'u': {
			if (i + 4 >= len) {
				free(out);
				return NULL;
			}
			unsigned int cp = 0;
			for (int k = 1; k <= 4; k++) {
				char c = s[i + k];
				cp <<= 4;
				if (c >= '0' && c <= '9')
					cp |= (unsigned)(c - '0');
				else if (c >= 'a' && c <= 'f')
					cp |= (unsigned)(c - 'a' + 10);
				else if (c >= 'A' && c <= 'F')
					cp |= (unsigned)(c - 'A' + 10);
				else {
					free(out);
					return NULL;
				}
			}
			i += 4;
			if (cp >= 0xD800 && cp <= 0xDBFF && i + 6 < len && s[i + 1] == '\\' && s[i + 2] == 'u') {
				unsigned int lo = 0;
				int oklo = 1;
				for (int k = 3; k <= 6; k++) {
					char c = s[i + k];
					lo <<= 4;
					if (c >= '0' && c <= '9')
						lo |= (unsigned)(c - '0');
					else if (c >= 'a' && c <= 'f')
						lo |= (unsigned)(c - 'a' + 10);
					else if (c >= 'A' && c <= 'F')
						lo |= (unsigned)(c - 'A' + 10);
					else {
						oklo = 0;
						break;
					}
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
		default:
			free(out);
			return NULL;
		}
	}
	out[o] = 0;
	return out;
}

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

static int is_token(const char* js, const jsmntok_t* t, const char* lit) {
	size_t n = strlen(lit);
	return (size_t)(t->end - t->start) == n && memcmp(js + t->start, lit, n) == 0;
}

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
		    is_token(js, &toks[*idx], "/") &&
		    toks[*idx + 1].type == JSMN_STRING) {
			char* cid_str = json_unescape(js + toks[*idx + 1].start,
			                              (size_t)(toks[*idx + 1].end - toks[*idx + 1].start));
			if (cid_str == NULL)
				return NULL;
			struct Cid* cid = NULL;
			int ok = ipfs_cid_decode_hash_from_base58((const unsigned char*)cid_str, strlen(cid_str), &cid);
			free(cid_str);
			if (!ok || cid == NULL)
				return NULL;
			uint8_t link_bytes[DAG_CBOR_LINK_MAX_BYTES];
			size_t link_len = 0;
			ok = cid_to_link_bytes(cid, link_bytes, &link_len);
			ipfs_cid_free(cid);
			if (!ok)
				return NULL;
			*idx += 2;
			return dag_cbor_value_new_link(link_bytes, link_len);
		}
		/* dag-json bytes form: exactly {"/": {"$bytes": "<base64>"}} */
		if (npairs == 1 && *idx + 3 < ntoks &&
		    toks[*idx].type == JSMN_STRING &&
		    is_token(js, &toks[*idx], "/") &&
		    toks[*idx + 1].type == JSMN_OBJECT && toks[*idx + 1].size == 1 &&
		    toks[*idx + 2].type == JSMN_STRING &&
		    is_token(js, &toks[*idx + 2], "$bytes") &&
		    toks[*idx + 3].type == JSMN_STRING) {
			char* b64 = json_unescape(js + toks[*idx + 3].start,
			                          (size_t)(toks[*idx + 3].end - toks[*idx + 3].start));
			if (b64 == NULL)
				return NULL;
			size_t b64_len = strlen(b64);
			size_t cap = base64_decoded_length(b64_len);
			uint8_t* raw = malloc(cap > 0 ? cap : 1);
			if (raw == NULL) {
				free(b64);
				return NULL;
			}
			ssize_t n = base64_decode((char*)raw, cap, b64, b64_len);
			free(b64);
			if (n < 0) {
				free(raw);
				return NULL;
			}
			struct DagCborValue* v = dag_cbor_value_new_bytes(raw, (size_t)n);
			free(raw);
			*idx += 4;
			return v;
		}
		struct DagCborValue* map = dag_cbor_value_new_map();
		if (map == NULL)
			return NULL;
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
		if (arr == NULL)
			return NULL;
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

static void format_float(double d, char* out, size_t cap) {
	for (int prec = 15; prec <= 17; prec++) {
		snprintf(out, cap, "%.*g", prec, d);
		if (strtod(out, NULL) == d)
			return;
	}
}

static void json_escape_into(const char* s, size_t len, struct json_out* out) {
	for (size_t i = 0; i < len; i++) {
		unsigned char c = (unsigned char)s[i];
		switch (c) {
		case '"':
			jout_str(out, "\\\"");
			break;
		case '\\':
			jout_str(out, "\\\\");
			break;
		case '\b':
			jout_str(out, "\\b");
			break;
		case '\f':
			jout_str(out, "\\f");
			break;
		case '\n':
			jout_str(out, "\\n");
			break;
		case '\r':
			jout_str(out, "\\r");
			break;
		case '\t':
			jout_str(out, "\\t");
			break;
		default:
			if (c < 0x20) {
				char esc[7];
				snprintf(esc, sizeof(esc), "\\u%04x", c);
				jout_str(out, esc);
			} else {
				jout_char(out, (char)c);
			}
		}
	}
}

static int value_render(const struct DagCborValue* v, struct json_out* out) {
	if (v == NULL || out->failed)
		return 0;
	switch (v->type) {
	case DAG_CBOR_TYPE_NULL:
		jout_str(out, "null");
		return !out->failed;
	case DAG_CBOR_TYPE_BOOL:
		jout_str(out, v->as.boolean ? "true" : "false");
		return !out->failed;
	case DAG_CBOR_TYPE_INT: {
		char num[32];
		snprintf(num, sizeof(num), "%lld", (long long)v->as.integer);
		jout_str(out, num);
		return !out->failed;
	}
	case DAG_CBOR_TYPE_FLOAT: {
		char num[40];
		format_float(v->as.floating, num, sizeof(num));
		jout_str(out, num);
		return !out->failed;
	}
	case DAG_CBOR_TYPE_STRING:
		jout_char(out, '"');
		json_escape_into(v->as.string.data, v->as.string.len, out);
		jout_char(out, '"');
		return !out->failed;
	case DAG_CBOR_TYPE_BYTES: {
		size_t cap = base64_encoded_length(v->as.bytes.len) + 1;
		char* b64 = malloc(cap);
		if (b64 == NULL)
			return 0;
		ssize_t n = base64_encode(b64, cap, (const char*)v->as.bytes.data, v->as.bytes.len);
		if (n < 0) {
			free(b64);
			return 0;
		}
		jout_str(out, "{\"/\":{\"$bytes\":\"");
		jout_put(out, b64, (size_t)n);
		jout_str(out, "\"}}");
		free(b64);
		return !out->failed;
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
		jout_str(out, "{\"/\":\"");
		jout_str(out, s);
		jout_str(out, "\"}");
		free(s);
		return !out->failed;
	}
	case DAG_CBOR_TYPE_ARRAY:
		jout_char(out, '[');
		for (size_t i = 0; i < v->as.array.count; i++) {
			if (i)
				jout_char(out, ',');
			if (!value_render(v->as.array.items[i], out))
				return 0;
		}
		jout_char(out, ']');
		return !out->failed;
	case DAG_CBOR_TYPE_MAP:
		jout_char(out, '{');
		for (size_t i = 0; i < v->as.map.count; i++) {
			if (i)
				jout_char(out, ',');
			jout_char(out, '"');
			json_escape_into(v->as.map.keys[i], strlen(v->as.map.keys[i]), out);
			jout_str(out, "\":");
			if (!value_render(v->as.map.values[i], out))
				return 0;
		}
		jout_char(out, '}');
		return !out->failed;
	default:
		return 0;
	}
}

int ipfs_ipld_dag_json_to_cbor(const char* json, size_t json_len, uint8_t** out, size_t* out_len) {
	if (json == NULL || out == NULL || out_len == NULL)
		return 0;
	*out = NULL;
	*out_len = 0;

	jsmn_parser parser;
	jsmn_init(&parser);
	int ntoks = jsmn_parse(&parser, json, json_len, NULL, 0);
	if (ntoks <= 0)
		return 0;
	jsmntok_t* toks = malloc(sizeof(jsmntok_t) * (size_t)ntoks);
	if (toks == NULL)
		return 0;
	jsmn_init(&parser);
	if (jsmn_parse(&parser, json, json_len, toks, (size_t)ntoks) < 0) {
		free(toks);
		return 0;
	}
	int idx = 0;
	struct DagCborValue* root = json_to_value(json, toks, ntoks, &idx);
	free(toks);
	if (root == NULL || idx != ntoks) {
		if (root)
			dag_cbor_value_free(root);
		return 0;
	}
	int ok = dag_cbor_encode(root, out, out_len);
	dag_cbor_value_free(root);
	return ok;
}

int ipfs_ipld_value_to_dag_json(const struct DagCborValue* v, char** out, size_t* out_len) {
	if (out == NULL || out_len == NULL)
		return 0;
	*out = NULL;
	*out_len = 0;
	struct json_out buf = {0};
	if (!value_render(v, &buf) || buf.failed) {
		free(buf.data);
		return 0;
	}
	if (buf.data == NULL) {
		buf.data = malloc(1);
		if (buf.data == NULL)
			return 0;
		buf.data[0] = '\0';
	}
	*out = buf.data;
	*out_len = buf.len;
	return 1;
}

int ipfs_ipld_cbor_to_dag_json(const uint8_t* cbor, size_t cbor_len, char** out, size_t* out_len) {
	if (cbor == NULL && cbor_len > 0)
		return 0;
	struct DagCborValue* root = NULL;
	if (!dag_cbor_decode(cbor, cbor_len, &root) || root == NULL)
		return 0;
	int ok = ipfs_ipld_value_to_dag_json(root, out, out_len);
	dag_cbor_value_free(root);
	return ok;
}
