#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>

#include "ipfs/ipld/fractal.h"
#include "ipfs/repo/fsrepo/jsmn.h"
#include "libp2p/crypto/sha256.h"

static char* fractal_strdup(const char* s) {
	if (s == NULL)
		return NULL;
	size_t n = strlen(s) + 1;
	char* out = (char*)malloc(n);
	if (out != NULL)
		memcpy(out, s, n);
	return out;
}

static char* fractal_child_id(const char* parent, const char* suffix) {
	size_t pl = strlen(parent);
	size_t sl = strlen(suffix);
	char* out = (char*)malloc(pl + sl + 1);
	if (out == NULL)
		return NULL;
	memcpy(out, parent, pl);
	memcpy(out + pl, suffix, sl + 1);
	return out;
}

struct IpfsFractalSlice* ipfs_fractal_find_slice(struct IpfsFractalManifest* m, const char* id) {
	if (m == NULL || id == NULL)
		return NULL;
	for (size_t i = 0; i < m->slice_count; i++) {
		if (m->slices[i].id != NULL && strcmp(m->slices[i].id, id) == 0)
			return &m->slices[i];
	}
	return NULL;
}

void ipfs_fractal_manifest_free(struct IpfsFractalManifest* m) {
	if (m == NULL)
		return;
	for (size_t i = 0; i < m->slice_count; i++) {
		struct IpfsFractalSlice* s = &m->slices[i];
		free(s->id);
		free(s->left_id);
		free(s->right_id);
		free(s->parity_id);
		free(s->data);
	}
	free(m->slices);
	free(m->alg);
	free(m->root_id);
	free(m);
}

static void fractal_hex32(const uint8_t digest[32], char out[65]) {
	static const char hex[] = "0123456789abcdef";
	for (size_t i = 0; i < 32; i++) {
		out[i * 2] = hex[digest[i] >> 4];
		out[i * 2 + 1] = hex[digest[i] & 0x0f];
	}
	out[64] = '\0';
}

void ipfs_fractal_set_verbose(struct IpfsFractalManifest* m, int verbose) {
	if (m == NULL)
		return;
	m->verbose = verbose ? 1 : 0;
	if (!m->verbose)
		return;
	size_t nodes = 0, leaves = 0, parity = 0;
	for (size_t i = 0; i < m->slice_count; i++) {
		const struct IpfsFractalSlice* s = &m->slices[i];
		if (s->parity_id != NULL && s->parity_id[0] != '\0')
			nodes++;
		else if (s->kind == IPFS_FRACTAL_PARITY)
			parity++;
		else
			leaves++;
	}
	fprintf(stderr, "fractal: manifest v%u alg=%s bytes=%llu leaf_size=%llu root=%s slices=%zu (nodes=%zu leaves=%zu parity=%zu)\n",
	        m->version, m->alg != NULL ? m->alg : "?", (unsigned long long)m->total_length,
	        (unsigned long long)m->leaf_size, m->root_id != NULL ? m->root_id : "?",
	        m->slice_count, nodes, leaves, parity);
	for (size_t i = 0; i < m->slice_count; i++) {
		const struct IpfsFractalSlice* s = &m->slices[i];
		char hex[65];
		fractal_hex32(s->sha256, hex);
		int depth = 0;
		for (const char* p = s->id; p != NULL && *p != '\0'; p++) {
			if (*p == '.')
				depth++;
		}
		if (depth > 2 && m->slice_count > 32)
			continue;
		const char* kind = (s->parity_id != NULL && s->parity_id[0] != '\0') ? "node" :
		                                                                       (s->kind == IPFS_FRACTAL_PARITY ? "parity" : "leaf");
		if (strcmp(kind, "node") == 0) {
			fprintf(stderr, "fractal: %*s%s [%s] off=%llu len=%llu sha256=%s left=%s right=%s parity=%s\n",
			        depth * 2, "", s->id, kind, (unsigned long long)s->offset,
			        (unsigned long long)s->length, hex, s->left_id, s->right_id, s->parity_id);
		} else {
			fprintf(stderr, "fractal: %*s%s [%s] off=%llu len=%llu stored=%llu sha256=%s%s\n",
			        depth * 2, "", s->id, kind, (unsigned long long)s->offset,
			        (unsigned long long)s->length, (unsigned long long)s->stored_length, hex,
			        s->present ? "" : " (absent)");
		}
		if (depth > 2 && i + 1 == m->slice_count)
			fprintf(stderr, "fractal: ... (deep slices omitted; %zu total)\n", m->slice_count);
	}
	if (m->slice_count > 32)
		fprintf(stderr, "fractal: ... (showing top 3 tree levels of %zu slices; repair events capped at 16)\n",
		        m->slice_count);
}

static int fractal_append_slice(struct IpfsFractalManifest* m, struct IpfsFractalSlice* s) {
	if (m->slice_count >= IPFS_FRACTAL_MAX_SLICES)
		return 0;
	struct IpfsFractalSlice* ns = (struct IpfsFractalSlice*)realloc(
	        m->slices, (m->slice_count + 1) * sizeof(struct IpfsFractalSlice));
	if (ns == NULL)
		return 0;
	m->slices = ns;
	m->slices[m->slice_count++] = *s;
	return 1;
}

static int fractal_build(struct IpfsFractalManifest* m, const char* id,
                         const uint8_t* data, size_t len, uint64_t offset) {
	if (len <= m->leaf_size) {
		struct IpfsFractalSlice s;
		memset(&s, 0, sizeof(s));
		s.id = fractal_strdup(id);
		s.left_id = fractal_strdup("");
		s.right_id = fractal_strdup("");
		s.parity_id = fractal_strdup("");
		s.kind = IPFS_FRACTAL_LEAF;
		s.offset = offset;
		s.length = len;
		s.stored_length = len;
		s.data_len = len;
		s.present = 1;
		if (len > 0) {
			s.data = (uint8_t*)malloc(len);
			if (s.data == NULL)
				goto leaf_fail;
			memcpy(s.data, data, len);
		}
		libp2p_crypto_hashing_sha256(len > 0 ? data : (const uint8_t*)"", len, s.sha256);
		if (s.id == NULL || s.left_id == NULL || s.right_id == NULL || s.parity_id == NULL ||
		    !fractal_append_slice(m, &s))
			goto leaf_fail;
		return 1;
	leaf_fail:
		free(s.id);
		free(s.left_id);
		free(s.right_id);
		free(s.parity_id);
		free(s.data);
		return 0;
	}

	size_t half = len / 2;
	char* left_id = fractal_child_id(id, ".0");
	char* right_id = fractal_child_id(id, ".1");
	char* parity_id = fractal_child_id(id, ".P");
	if (left_id == NULL || right_id == NULL || parity_id == NULL) {
		free(left_id);
		free(right_id);
		free(parity_id);
		return 0;
	}
	if (!fractal_build(m, left_id, data, half, offset) ||
	    !fractal_build(m, right_id, data + half, len - half, offset + half)) {
		free(left_id);
		free(right_id);
		free(parity_id);
		return 0;
	}
	struct IpfsFractalSlice* left = ipfs_fractal_find_slice(m, left_id);
	struct IpfsFractalSlice* right = ipfs_fractal_find_slice(m, right_id);
	if (left == NULL || right == NULL || left->data == NULL || right->data == NULL) {
		free(left_id);
		free(right_id);
		free(parity_id);
		return 0;
	}
	size_t plen = left->stored_length > right->stored_length ? left->stored_length : right->stored_length;

	struct IpfsFractalSlice p;
	memset(&p, 0, sizeof(p));
	p.id = fractal_strdup(parity_id);
	p.left_id = fractal_strdup("");
	p.right_id = fractal_strdup("");
	p.parity_id = fractal_strdup("");
	p.kind = IPFS_FRACTAL_PARITY;
	p.offset = offset;
	p.length = len;
	p.stored_length = plen;
	p.data_len = plen;
	p.present = 1;
	p.data = (uint8_t*)calloc(plen > 0 ? plen : 1, 1);
	if (p.id == NULL || p.left_id == NULL || p.right_id == NULL || p.parity_id == NULL || p.data == NULL) {
		free(p.id);
		free(p.left_id);
		free(p.right_id);
		free(p.parity_id);
		free(p.data);
		free(left_id);
		free(right_id);
		free(parity_id);
		return 0;
	}
	for (size_t i = 0; i < plen; i++) {
		uint8_t lb = i < left->stored_length ? left->data[i] : 0;
		uint8_t rb = i < right->stored_length ? right->data[i] : 0;
		p.data[i] = lb ^ rb;
	}
	libp2p_crypto_hashing_sha256(p.data, plen, p.sha256);
	if (!fractal_append_slice(m, &p)) {
		free(p.id);
		free(p.left_id);
		free(p.right_id);
		free(p.parity_id);
		free(p.data);
		free(left_id);
		free(right_id);
		free(parity_id);
		return 0;
	}

	struct IpfsFractalSlice node;
	memset(&node, 0, sizeof(node));
	node.id = fractal_strdup(id);
	node.left_id = left_id;
	node.right_id = right_id;
	node.parity_id = parity_id;
	node.kind = IPFS_FRACTAL_LEAF;
	node.offset = offset;
	node.length = len;
	node.stored_length = len;
	node.data_len = len;
	node.present = 1;
	node.data = (uint8_t*)malloc(len);
	if (node.data == NULL) {
		free(node.id);
		free(node.left_id);
		free(node.right_id);
		free(node.parity_id);
		return 0;
	}
	memcpy(node.data, data, len);
	libp2p_crypto_hashing_sha256(data, len, node.sha256);
	if (node.id == NULL || !fractal_append_slice(m, &node)) {
		free(node.id);
		free(node.left_id);
		free(node.right_id);
		free(node.parity_id);
		free(node.data);
		return 0;
	}
	return 1;
}

int ipfs_fractal_packetize(const uint8_t* data, size_t len, size_t leaf_size,
                           struct IpfsFractalManifest** out) {
	if (out == NULL || (data == NULL && len > 0))
		return 0;
	*out = NULL;
	if (leaf_size == 0)
		leaf_size = IPFS_FRACTAL_DEFAULT_LEAF_SIZE;
	if (leaf_size < IPFS_FRACTAL_MIN_LEAF_SIZE || leaf_size > IPFS_FRACTAL_MAX_LEAF_SIZE)
		return 0;

	struct IpfsFractalManifest* m = (struct IpfsFractalManifest*)calloc(1, sizeof(*m));
	if (m == NULL)
		return 0;
	m->version = IPFS_FRACTAL_VERSION;
	m->alg = fractal_strdup("xor2");
	m->root_id = fractal_strdup("r");
	m->total_length = len;
	m->leaf_size = leaf_size;
	if (m->alg == NULL || m->root_id == NULL || !fractal_build(m, "r", data, len, 0)) {
		ipfs_fractal_manifest_free(m);
		return 0;
	}
	*out = m;
	return 1;
}

static int fractal_verify_or_drop(struct IpfsFractalSlice* s, int verbose, size_t* log_budget) {
	if (!s->present) {
		if (verbose && *log_budget > 0) {
			(*log_budget)--;
			fprintf(stderr, "fractal:   %-14s absent\n", s->id);
		}
		return 0;
	}
	if (s->data_len != s->stored_length || (s->stored_length > 0 && s->data == NULL)) {
		if (verbose && *log_budget > 0) {
			(*log_budget)--;
			fprintf(stderr, "fractal:   %-14s REJECT length %zu != stored %llu\n",
			        s->id, s->data_len, (unsigned long long)s->stored_length);
		}
		free(s->data);
		s->data = NULL;
		s->data_len = 0;
		s->present = 0;
		return 0;
	}
	uint8_t digest[32];
	libp2p_crypto_hashing_sha256(s->stored_length > 0 ? s->data : (const uint8_t*)"", s->stored_length, digest);
	if (memcmp(digest, s->sha256, 32) != 0) {
		if (verbose && *log_budget > 0) {
			(*log_budget)--;
			char got[65], want[65];
			fractal_hex32(digest, got);
			fractal_hex32(s->sha256, want);
			fprintf(stderr, "fractal:   %-14s REJECT sha256 got=%s want=%s\n", s->id, got, want);
		}
		free(s->data);
		s->data = NULL;
		s->data_len = 0;
		s->present = 0;
		return 0;
	}
	return 1;
}

int ipfs_fractal_repair(struct IpfsFractalManifest* m) {
	if (m == NULL || m->slice_count == 0)
		return 0;
	if (m->verbose)
		fprintf(stderr, "fractal: repair verifying %zu slices\n", m->slice_count);
	size_t verified_in = 0;
	size_t absent_or_rejected = 0;
	size_t reject_budget = m->slice_count > 32 ? 8 : m->slice_count;
	size_t event_budget = m->slice_count > 32 ? 16 : m->slice_count * 2;
	size_t rebuilt_n = 0, assembled_n = 0;
	for (size_t i = 0; i < m->slice_count; i++) {
		if (fractal_verify_or_drop(&m->slices[i], m->verbose, &reject_budget))
			verified_in++;
		else
			absent_or_rejected++;
	}
	if (m->verbose)
		fprintf(stderr, "fractal: %zu/%zu slices verified (%zu absent/rejected); starting XOR repair\n",
		        verified_in, m->slice_count, absent_or_rejected);

	int progress = 1;
	while (progress) {
		progress = 0;
		/* Children precede parents (post-order): one forward pass repairs
		 * every level for which two of three siblings are available. */
		for (size_t i = 0; i < m->slice_count; i++) {
			struct IpfsFractalSlice* node = &m->slices[i];
			if (node->parity_id == NULL || node->parity_id[0] == '\0')
				continue;
			struct IpfsFractalSlice* l = ipfs_fractal_find_slice(m, node->left_id);
			struct IpfsFractalSlice* r = ipfs_fractal_find_slice(m, node->right_id);
			struct IpfsFractalSlice* p = ipfs_fractal_find_slice(m, node->parity_id);
			if (l == NULL || r == NULL || p == NULL) {
				if (m->verbose)
					fprintf(stderr, "fractal: broken links at %s (left=%s right=%s parity=%s)\n",
					        node->id, node->left_id, node->right_id, node->parity_id);
				return 0;
			}
			if (!l->present || !r->present || !p->present) {
				struct IpfsFractalSlice* present[2] = {NULL, NULL};
				int np = 0;
				if (l->present)
					present[np++] = l;
				if (r->present)
					present[np++] = r;
				if (p->present)
					present[np++] = p;
				if (np != 2)
					continue;
				struct IpfsFractalSlice* missing = !l->present ? l : (!r->present ? r : p);
				struct IpfsFractalSlice* a = present[0];
				struct IpfsFractalSlice* b = present[1];
				size_t span = l->stored_length > r->stored_length ? l->stored_length : r->stored_length;
				if (a->stored_length > span || b->stored_length > span || missing->stored_length > span)
					continue;
				if ((a == p || b == p) && p->stored_length != span)
					continue;
				uint8_t* rebuilt = (uint8_t*)malloc(span > 0 ? span : 1);
				if (rebuilt == NULL)
					return 0;
				for (size_t k = 0; k < span; k++) {
					uint8_t ab = k < a->stored_length ? a->data[k] : 0;
					uint8_t bb = k < b->stored_length ? b->data[k] : 0;
					rebuilt[k] = ab ^ bb;
				}
				/* On odd splits the shorter child is zero-padded to `span` in
				 * the parity frame; verify the unpadded logical length and the
				 * zero-padding tail. */
				uint8_t digest[32];
				libp2p_crypto_hashing_sha256(rebuilt, missing->stored_length, digest);
				int tail_ok = 1;
				for (size_t k = missing->stored_length; k < span; k++) {
					if (rebuilt[k] != 0) {
						tail_ok = 0;
						break;
					}
				}
				if (tail_ok && memcmp(digest, missing->sha256, 32) == 0) {
					rebuilt_n++;
					if (m->verbose && event_budget > 0) {
						event_budget--;
						char hex[65];
						fractal_hex32(digest, hex);
						fprintf(stderr, "fractal:   rebuilt   %-14s = %s ^ %s (%llu bytes, span %zu) sha256=%s\n",
						        missing->id, a->id, b->id, (unsigned long long)missing->stored_length, span, hex);
					}
					free(missing->data);
					missing->data = rebuilt;
					missing->data_len = missing->stored_length;
					missing->present = 1;
					progress = 1;
				} else {
					if (m->verbose && event_budget > 0) {
						event_budget--;
						fprintf(stderr, "fractal:   rebuild FAILED %s = %s ^ %s (digest/tail mismatch)\n",
						        missing->id, a->id, b->id);
					}
					free(rebuilt);
				}
			}
			if (!node->present && l->present && r->present &&
			    l->stored_length + r->stored_length == node->stored_length) {
				uint8_t* full = (uint8_t*)malloc(node->stored_length > 0 ? node->stored_length : 1);
				if (full == NULL)
					return 0;
				size_t lp = l->stored_length < node->stored_length ? l->stored_length : node->stored_length;
				if (lp > 0)
					memcpy(full, l->data, lp);
				if (node->stored_length > lp) {
					size_t rp = r->stored_length < node->stored_length - lp ? r->stored_length : node->stored_length - lp;
					if (rp > 0)
						memcpy(full + lp, r->data, rp);
				}
				uint8_t digest[32];
				libp2p_crypto_hashing_sha256(full, node->stored_length, digest);
				if (memcmp(digest, node->sha256, 32) == 0) {
					assembled_n++;
					if (m->verbose && event_budget > 0) {
						event_budget--;
						char hex[65];
						fractal_hex32(digest, hex);
						fprintf(stderr, "fractal:   assembled  %-14s = %s || %s (%llu bytes) sha256=%s\n",
						        node->id, l->id, r->id, (unsigned long long)node->stored_length, hex);
					}
					free(node->data);
					node->data = full;
					node->data_len = node->stored_length;
					node->present = 1;
					progress = 1;
				} else {
					if (m->verbose && event_budget > 0) {
						event_budget--;
						fprintf(stderr, "fractal:   assemble FAILED %s = %s || %s (digest mismatch)\n",
						        node->id, l->id, r->id);
					}
					free(full);
				}
			}
		}
	}
	struct IpfsFractalSlice* root = ipfs_fractal_find_slice(m, m->root_id);
	int ok = root != NULL && root->present;
	if (m->verbose) {
		fprintf(stderr, "fractal: repair totals: %zu absent/rejected, %zu rebuilt, %zu assembled\n",
		        absent_or_rejected, rebuilt_n, assembled_n);
		if (ok) {
			char hex[65];
			fractal_hex32(root->sha256, hex);
			fprintf(stderr, "fractal: ROOT VERIFIED %s bytes=%llu sha256=%s\n",
			        root->id, (unsigned long long)root->stored_length, hex);
		} else {
			fprintf(stderr, "fractal: ROOT UNRECOVERABLE %s\n", m->root_id);
		}
	}
	return ok;
}

struct fractal_jbuf {
	char* buf;
	size_t len;
	size_t cap;
	int failed;
};

static void fj_put(struct fractal_jbuf* o, const char* data, size_t len) {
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
		char* nb = (char*)realloc(o->buf, cap);
		if (nb == NULL) {
			o->failed = 1;
			return;
		}
		o->buf = nb;
		o->cap = cap;
	}
	memcpy(o->buf + o->len, data, len);
	o->len += len;
	o->buf[o->len] = '\0';
}

static void fj_str(struct fractal_jbuf* o, const char* s) {
	fj_put(o, s, strlen(s));
}

static void fj_json_string(struct fractal_jbuf* o, const char* s) {
	fj_put(o, "\"", 1);
	for (const unsigned char* p = (const unsigned char*)s; *p != '\0'; p++) {
		char esc[7];
		switch (*p) {
		case '"':
			fj_put(o, "\\\"", 2);
			break;
		case '\\':
			fj_put(o, "\\\\", 2);
			break;
		case '\n':
			fj_put(o, "\\n", 2);
			break;
		case '\r':
			fj_put(o, "\\r", 2);
			break;
		case '\t':
			fj_put(o, "\\t", 2);
			break;
		default:
			if (*p < 0x20) {
				snprintf(esc, sizeof(esc), "\\u%04x", *p);
				fj_put(o, esc, 6);
			} else {
				fj_put(o, (const char*)p, 1);
			}
			break;
		}
	}
	fj_put(o, "\"", 1);
}

int ipfs_fractal_manifest_to_json(const struct IpfsFractalManifest* m, char** out_json) {
	if (m == NULL || out_json == NULL)
		return 0;
	*out_json = NULL;
	struct fractal_jbuf o;
	memset(&o, 0, sizeof(o));
	char num[96];
	fj_str(&o, "{\"version\":");
	snprintf(num, sizeof(num), "%u", m->version);
	fj_str(&o, num);
	fj_str(&o, ",\"alg\":");
	fj_json_string(&o, m->alg != NULL ? m->alg : "xor2");
	fj_str(&o, ",\"total_length\":");
	snprintf(num, sizeof(num), "%" PRIu64, m->total_length);
	fj_str(&o, num);
	fj_str(&o, ",\"leaf_size\":");
	snprintf(num, sizeof(num), "%" PRIu64, m->leaf_size);
	fj_str(&o, num);
	fj_str(&o, ",\"root_id\":");
	fj_json_string(&o, m->root_id != NULL ? m->root_id : "r");
	fj_str(&o, ",\"slices\":[");

	static const char hex[] = "0123456789abcdef";
	for (size_t i = 0; i < m->slice_count; i++) {
		const struct IpfsFractalSlice* s = &m->slices[i];
		char hexbuf[65];
		for (int k = 0; k < 32; k++) {
			hexbuf[2 * k] = hex[s->sha256[k] >> 4];
			hexbuf[2 * k + 1] = hex[s->sha256[k] & 0x0f];
		}
		hexbuf[64] = '\0';
		fj_str(&o, i > 0 ? ",{\"id\":" : "{\"id\":");
		fj_json_string(&o, s->id);
		fj_str(&o, ",\"kind\":");
		snprintf(num, sizeof(num), "%d", s->kind);
		fj_str(&o, num);
		fj_str(&o, ",\"offset\":");
		snprintf(num, sizeof(num), "%" PRIu64, s->offset);
		fj_str(&o, num);
		fj_str(&o, ",\"length\":");
		snprintf(num, sizeof(num), "%" PRIu64, s->length);
		fj_str(&o, num);
		fj_str(&o, ",\"stored_length\":");
		snprintf(num, sizeof(num), "%" PRIu64, s->stored_length);
		fj_str(&o, num);
		fj_str(&o, ",\"sha256\":\"");
		fj_put(&o, hexbuf, 64);
		fj_str(&o, "\",\"left\":");
		fj_json_string(&o, s->left_id != NULL ? s->left_id : "");
		fj_str(&o, ",\"right\":");
		fj_json_string(&o, s->right_id != NULL ? s->right_id : "");
		fj_str(&o, ",\"parity\":");
		fj_json_string(&o, s->parity_id != NULL ? s->parity_id : "");
		fj_put(&o, "}", 1);
	}
	fj_str(&o, "]}");
	if (o.failed) {
		free(o.buf);
		return 0;
	}
	*out_json = o.buf;
	return 1;
}

static int jtok_eq(const char* json, const jsmntok_t* t, const char* lit) {
	size_t n = (size_t)(t->end - t->start);
	return strlen(lit) == n && memcmp(json + t->start, lit, n) == 0;
}

static char* jtok_str(const char* json, const jsmntok_t* t) {
	if (t->type != JSMN_STRING || t->end < t->start)
		return NULL;
	size_t n = (size_t)(t->end - t->start);
	char* out = (char*)malloc(n + 1);
	if (out == NULL)
		return NULL;
	memcpy(out, json + t->start, n);
	out[n] = '\0';
	return out;
}

static int jtok_u64(const char* json, const jsmntok_t* t, uint64_t* out) {
	if (t->type != JSMN_PRIMITIVE || t->end <= t->start)
		return 0;
	uint64_t v = 0;
	for (int i = t->start; i < t->end; i++) {
		char c = json[i];
		if (c < '0' || c > '9')
			return 0;
		if (v > (UINT64_MAX - (uint64_t)(c - '0')) / 10)
			return 0;
		v = v * 10 + (uint64_t)(c - '0');
	}
	*out = v;
	return 1;
}

static int jtok_sha256(const char* json, const jsmntok_t* t, uint8_t out[32]) {
	if (t->type != JSMN_STRING || t->end - t->start != 64)
		return 0;
	for (int i = 0; i < 32; i++) {
		int hi = 0, lo = 0;
		char c1 = json[t->start + 2 * i];
		char c2 = json[t->start + 2 * i + 1];
		if (c1 >= '0' && c1 <= '9')
			hi = c1 - '0';
		else if (c1 >= 'a' && c1 <= 'f')
			hi = c1 - 'a' + 10;
		else
			return 0;
		if (c2 >= '0' && c2 <= '9')
			lo = c2 - '0';
		else if (c2 >= 'a' && c2 <= 'f')
			lo = c2 - 'a' + 10;
		else
			return 0;
		out[i] = (uint8_t)((hi << 4) | lo);
	}
	return 1;
}

int ipfs_fractal_manifest_from_json(const char* json, struct IpfsFractalManifest** out) {
	if (json == NULL || out == NULL)
		return 0;
	*out = NULL;
	size_t jlen = strlen(json);
	if (jlen == 0 || jlen > 64 * 1024 * 1024)
		return 0;

	jsmn_parser parser;
	jsmn_init(&parser);
	int needed = jsmn_parse(&parser, json, jlen, NULL, 0);
	if (needed <= 0 || needed > 2000000)
		return 0;
	jsmntok_t* toks = (jsmntok_t*)malloc((size_t)needed * sizeof(jsmntok_t));
	if (toks == NULL)
		return 0;
	jsmn_init(&parser);
	int ntokens = jsmn_parse(&parser, json, jlen, toks, (unsigned int)needed);
	if (ntokens <= 0 || toks[0].type != JSMN_OBJECT) {
		free(toks);
		return 0;
	}

	struct IpfsFractalManifest* m = (struct IpfsFractalManifest*)calloc(1, sizeof(*m));
	if (m == NULL) {
		free(toks);
		return 0;
	}
	m->alg = fractal_strdup("xor2");
	m->root_id = fractal_strdup("r");

	int seen_version = 0, seen_total = 0, seen_leaf = 0, seen_slices = 0;
	int tok = 1;
	int ok = 1;
	for (int i = 0; i < toks[0].size && ok; i++) {
		if (tok + 1 >= ntokens) {
			ok = 0;
			break;
		}
		const jsmntok_t* key = &toks[tok];
		const jsmntok_t* val = &toks[tok + 1];
		int vsize = val->size;
		if (jtok_eq(json, key, "version")) {
			uint64_t v = 0;
			if (!jtok_u64(json, val, &v) || v != IPFS_FRACTAL_VERSION)
				ok = 0;
			m->version = (uint32_t)v;
			seen_version = 1;
			tok += 2;
		} else if (jtok_eq(json, key, "alg")) {
			char* alg = jtok_str(json, val);
			if (alg == NULL || strcmp(alg, "xor2") != 0)
				ok = 0;
			free(m->alg);
			m->alg = alg;
			tok += 2;
		} else if (jtok_eq(json, key, "total_length")) {
			ok = jtok_u64(json, val, &m->total_length);
			seen_total = 1;
			tok += 2;
		} else if (jtok_eq(json, key, "leaf_size")) {
			ok = jtok_u64(json, val, &m->leaf_size);
			if (ok && (m->leaf_size < IPFS_FRACTAL_MIN_LEAF_SIZE || m->leaf_size > IPFS_FRACTAL_MAX_LEAF_SIZE))
				ok = 0;
			seen_leaf = 1;
			tok += 2;
		} else if (jtok_eq(json, key, "root_id")) {
			char* rid = jtok_str(json, val);
			if (rid == NULL || rid[0] == '\0')
				ok = 0;
			free(m->root_id);
			m->root_id = rid;
			tok += 2;
		} else if (jtok_eq(json, key, "slices")) {
			if (val->type != JSMN_ARRAY || vsize <= 0 || (uint64_t)vsize > IPFS_FRACTAL_MAX_SLICES) {
				ok = 0;
				break;
			}
			seen_slices = 1;
			tok += 2;
			for (int sidx = 0; sidx < vsize && ok; sidx++) {
				if (tok >= ntokens || toks[tok].type != JSMN_OBJECT) {
					ok = 0;
					break;
				}
				int nfields = toks[tok].size;
				tok++;
				struct IpfsFractalSlice s;
				memset(&s, 0, sizeof(s));
				int have_id = 0, have_kind = 0, have_len = 0, have_stored = 0, have_sha = 0;
				for (int f = 0; f < nfields && ok; f++) {
					if (tok + 1 >= ntokens) {
						ok = 0;
						break;
					}
					const jsmntok_t* fk = &toks[tok];
					const jsmntok_t* fv = &toks[tok + 1];
					uint64_t uv = 0;
					if (jtok_eq(json, fk, "id")) {
						s.id = jtok_str(json, fv);
						if (s.id == NULL || s.id[0] == '\0')
							ok = 0;
						have_id = 1;
					} else if (jtok_eq(json, fk, "kind")) {
						ok = jtok_u64(json, fv, &uv) && uv <= 1;
						s.kind = (int)uv;
						have_kind = 1;
					} else if (jtok_eq(json, fk, "offset")) {
						ok = jtok_u64(json, fv, &s.offset);
					} else if (jtok_eq(json, fk, "length")) {
						ok = jtok_u64(json, fv, &s.length);
						have_len = 1;
					} else if (jtok_eq(json, fk, "stored_length")) {
						/* Internal nodes and higher-level parities span up to
						 * total_length; only leaves are bounded by leaf_size. */
						ok = jtok_u64(json, fv, &s.stored_length);
						have_stored = 1;
					} else if (jtok_eq(json, fk, "sha256")) {
						ok = jtok_sha256(json, fv, s.sha256);
						have_sha = 1;
					} else if (jtok_eq(json, fk, "left")) {
						s.left_id = jtok_str(json, fv);
						if (s.left_id == NULL)
							ok = 0;
					} else if (jtok_eq(json, fk, "right")) {
						s.right_id = jtok_str(json, fv);
						if (s.right_id == NULL)
							ok = 0;
					} else if (jtok_eq(json, fk, "parity")) {
						s.parity_id = jtok_str(json, fv);
						if (s.parity_id == NULL)
							ok = 0;
					} else {
						ok = 0;
					}
					tok += 2;
				}
				if (!ok || !have_id || !have_kind || !have_len || !have_stored || !have_sha ||
				    s.left_id == NULL || s.right_id == NULL || s.parity_id == NULL ||
				    (seen_total && s.stored_length > m->total_length)) {
					ok = 0;
				}
				if (ok && s.kind == IPFS_FRACTAL_PARITY && s.parity_id[0] != '\0')
					ok = 0;
				if (ok && s.kind == IPFS_FRACTAL_LEAF && s.parity_id[0] != '\0') {
					if (ipfs_fractal_find_slice(m, s.left_id) == NULL ||
					    ipfs_fractal_find_slice(m, s.right_id) == NULL ||
					    ipfs_fractal_find_slice(m, s.parity_id) == NULL)
						ok = 0;
				}
				if (ok && ipfs_fractal_find_slice(m, s.id) != NULL)
					ok = 0;
				if (ok && !fractal_append_slice(m, &s))
					ok = 0;
				if (!ok) {
					free(s.id);
					free(s.left_id);
					free(s.right_id);
					free(s.parity_id);
				}
			}
		} else {
			ok = 0;
		}
	}

	free(toks);
	if (!ok || !seen_version || !seen_total || !seen_leaf || !seen_slices ||
	    ipfs_fractal_find_slice(m, m->root_id) == NULL) {
		ipfs_fractal_manifest_free(m);
		return 0;
	}
	*out = m;
	return 1;
}
