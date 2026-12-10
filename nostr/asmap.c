/*
 * Clean-room C ASMap engine (docs/PLAN_NOSTR_CRAWLER.md).
 *
 * 128-bit binary prefix trie (IPv4 mapped into ::ffff:0:0/96, matching
 * Bitcoin Core) + Bitcoin Core bit-packed binary asmap codec
 * (RETURN / JUMP / MATCH / DEFAULT instructions, LSB-first bit packing).
 *
 * No external dependencies; format behavior is verified byte-for-byte
 * against reference vectors in test/nostr/test_asmap.h.
 */
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ipfs/nostr/asmap.h"

#define ASMAP_MAX_ASN 33521664u /* (1 + sum_{b=15..24} 2^b) - 1 */

struct asmap_trie {
	uint32_t asn;
	int is_leaf;
	int explicit_prefix;
	struct asmap_trie* child[2];
};

struct IpfsAsmap {
	struct asmap_trie* root;
};

static struct asmap_trie* trie_new(void)
{
	return (struct asmap_trie*)calloc(1, sizeof(struct asmap_trie));
}

static void trie_free(struct asmap_trie* n)
{
	if (n == NULL)
		return;
	trie_free(n->child[0]);
	trie_free(n->child[1]);
	free(n);
}

struct IpfsAsmap* ipfs_asmap_new(void)
{
	struct IpfsAsmap* m = (struct IpfsAsmap*)calloc(1, sizeof(*m));
	if (m != NULL)
		m->root = trie_new();
	if (m == NULL || m->root == NULL) {
		free(m);
		return NULL;
	}
	return m;
}

void ipfs_asmap_free(struct IpfsAsmap* m)
{
	if (m == NULL)
		return;
	trie_free(m->root);
	free(m);
}

/* Parse an IPv4/IPv6 address into a 128-bit big-endian key (IPv4 mapped
 * into ::ffff:0:0/96). Returns 1 on success. */
static int ip_to_key128(const char* s, uint8_t out[16])
{
	struct in_addr a4;
	struct in6_addr a6;
	if (inet_pton(AF_INET, s, &a4) == 1) {
		memset(out, 0, 16);
		out[10] = 0xff;
		out[11] = 0xff;
		memcpy(out + 12, &a4, 4);
		return 1;
	}
	if (inet_pton(AF_INET6, s, &a6) == 1) {
		memcpy(out, &a6, 16);
		return 1;
	}
	return 0;
}

static int key_bit(const uint8_t key[16], int idx)
{
	return (key[idx >> 3] >> (7 - (idx & 7))) & 1;
}

static void trie_merge_children(struct asmap_trie* n)
{
	if (n->child[0] != NULL && n->child[1] != NULL &&
	    n->child[0]->is_leaf && n->child[1]->is_leaf &&
	    n->child[0]->asn == n->child[1]->asn) {
		uint32_t merged = n->child[0]->asn;
		trie_free(n->child[0]);
		trie_free(n->child[1]);
		n->child[0] = n->child[1] = NULL;
		n->is_leaf = 1;
		n->explicit_prefix = 0;
		n->asn = merged;
	}
}

/* Apply a prefix default below its exact depth: longer explicit prefixes
 * already in the trie win; NULL (unassigned) and inherited shorter-prefix
 * regions take the new default so insertion order cannot leave holes. */
static int trie_fill_default(struct asmap_trie* n, uint32_t asn)
{
	if (n->is_leaf) {
		if (!n->explicit_prefix)
			n->asn = asn;
		return 1;
	}
	n->asn = asn;
	for (int b = 0; b < 2; b++) {
		if (n->child[b] == NULL) {
			n->child[b] = trie_new();
			if (n->child[b] == NULL)
				return 0;
			n->child[b]->is_leaf = 1;
			n->child[b]->asn = asn;
		} else if (!trie_fill_default(n->child[b], asn)) {
			return 0;
		}
	}
	trie_merge_children(n);
	if (!n->is_leaf)
		n->asn = asn;
	return 1;
}

static int trie_insert(struct asmap_trie* n, const uint8_t key[16], int nbits,
                       int depth, uint32_t asn)
{
	if (depth == nbits) {
		if (!n->is_leaf && (n->child[0] != NULL || n->child[1] != NULL))
			return trie_fill_default(n, asn);
		trie_free(n->child[0]);
		trie_free(n->child[1]);
		n->child[0] = n->child[1] = NULL;
		n->is_leaf = 1;
		n->asn = asn;
		n->explicit_prefix = (asn != 0);
		return 1;
	}
	if (n->is_leaf) {
		uint32_t inherited = n->asn;
		n->is_leaf = 0;
		n->explicit_prefix = 0;
		n->child[0] = trie_new();
		n->child[1] = trie_new();
		if (n->child[0] == NULL || n->child[1] == NULL)
			return 0;
		n->child[0]->is_leaf = 1;
		n->child[1]->is_leaf = 1;
		n->child[0]->asn = inherited;
		n->child[1]->asn = inherited;
	}
	int b = key_bit(key, depth);
	if (n->child[b] == NULL) {
		n->child[b] = trie_new();
		if (n->child[b] == NULL)
			return 0;
		n->child[b]->asn = n->asn;
	}
	if (!trie_insert(n->child[b], key, nbits, depth + 1, asn))
		return 0;
	trie_merge_children(n);
	return 1;
}

static int parse_cidr_key(const char* cidr, uint8_t key[16], int* out_nbits)
{
	if (cidr == NULL || strlen(cidr) >= 80)
		return 0;
	char buf[80];
	strcpy(buf, cidr);
	char* slash = strchr(buf, '/');
	long plen = -1;
	if (slash != NULL) {
		*slash = '\0';
		if (slash[1] == '\0')
			return 0;
		for (const char* p = slash + 1; *p; p++)
			if (*p < '0' || *p > '9')
				return 0;
		if (strlen(slash + 1) > 3)
			return 0;
		plen = strtol(slash + 1, NULL, 10);
	}
	if (!ip_to_key128(buf, key))
		return 0;
	int max_plen = (strchr(buf, ':') != NULL) ? 128 : 32;
	if (plen < 0)
		plen = max_plen;
	if (plen < 0 || plen > max_plen)
		return 0;
	int nbits = (max_plen == 32) ? (int)plen + 96 : (int)plen;
	for (int i = nbits; i < 128; i++)
		if (key_bit(key, i))
			key[i >> 3] &= (uint8_t)~(1u << (7 - (i & 7)));
	*out_nbits = nbits;
	return 1;
}

int ipfs_asmap_insert_cidr(struct IpfsAsmap* m, const char* cidr, uint32_t asn)
{
	if (m == NULL || asn > ASMAP_MAX_ASN)
		return 0;
	uint8_t key[16];
	int nbits = 0;
	if (!parse_cidr_key(cidr, key, &nbits))
		return 0;
	if (m->root == NULL)
		m->root = trie_new();
	if (m->root == NULL)
		return 0;
	return trie_insert(m->root, key, nbits, 0, asn);
}

static int trie_remove(struct asmap_trie* n, const uint8_t key[16], int nbits,
                       int depth, uint32_t inherited)
{
	if (depth == nbits) {
		if (!n->is_leaf && n->child[0] == NULL && n->child[1] == NULL)
			return 0;
		trie_free(n->child[0]);
		trie_free(n->child[1]);
		n->child[0] = n->child[1] = NULL;
		n->is_leaf = 1;
		n->explicit_prefix = 0;
		n->asn = inherited;
		return 1;
	}
	if (n->is_leaf) {
		inherited = n->asn;
		n->is_leaf = 0;
		n->explicit_prefix = 0;
		n->child[0] = trie_new();
		n->child[1] = trie_new();
		if (n->child[0] == NULL || n->child[1] == NULL)
			return 0;
		n->child[0]->is_leaf = 1;
		n->child[1]->is_leaf = 1;
		n->child[0]->asn = inherited;
		n->child[1]->asn = inherited;
	} else {
		inherited = n->asn;
	}
	int b = key_bit(key, depth);
	if (n->child[b] == NULL)
		return 0;
	if (!trie_remove(n->child[b], key, nbits, depth + 1, inherited))
		return 0;
	trie_merge_children(n);
	return 1;
}

int ipfs_asmap_remove_cidr(struct IpfsAsmap* m, const char* cidr)
{
	if (m == NULL || m->root == NULL)
		return 0;
	uint8_t key[16];
	int nbits = 0;
	if (!parse_cidr_key(cidr, key, &nbits))
		return 0;
	return trie_remove(m->root, key, nbits, 0, 0);
}

int ipfs_asmap_load_csv(struct IpfsAsmap* m, const char* path)
{
	FILE* f = fopen(path, "r");
	if (f == NULL)
		return -1;
	char line[256];
	int count = 0;
	while (fgets(line, sizeof(line), f) != NULL) {
		char* p = line;
		while (*p == ' ' || *p == '\t')
			p++;
		if (*p == '#' || *p == '\n' || *p == '\r' || *p == '\0')
			continue;
		char* sep = strchr(p, ',');
		if (sep == NULL)
			sep = strchr(p, ' ');
		if (sep == NULL)
			continue;
		*sep = '\0';
		char* asn_s = sep + 1;
		while (*asn_s == ' ' || *asn_s == '\t')
			asn_s++;
		for (char* e = asn_s; *e; e++) {
			if (*e == '\n' || *e == '\r' || *e == ' ' || *e == '\t') {
				*e = '\0';
				break;
			}
		}
		if (asn_s[0] == '\0')
			continue;
		for (const char* d = asn_s; *d; d++)
			if (*d < '0' || *d > '9') {
				asn_s[0] = '\0';
				break;
			}
		if (asn_s[0] == '\0')
			continue;
		unsigned long long v = strtoull(asn_s, NULL, 10);
		if (v > ASMAP_MAX_ASN)
			continue;
		if (ipfs_asmap_insert_cidr(m, p, (uint32_t)v))
			count++;
	}
	fclose(f);
	return count;
}

uint32_t ipfs_asmap_lookup(const struct IpfsAsmap* m, const char* ip_str)
{
	if (m == NULL || ip_str == NULL || m->root == NULL)
		return 0;
	uint8_t key[16];
	if (!ip_to_key128(ip_str, key))
		return 0;
	const struct asmap_trie* n = m->root;
	for (int i = 0; i < 128; i++) {
		if (n->is_leaf)
			return n->asn;
		n = n->child[key_bit(key, i)];
		if (n == NULL)
			return 0;
	}
	return n->is_leaf ? n->asn : 0;
}

/* -- Bitcoin Core binary asmap instruction tree --------------------------- */

enum { BIN_RETURN = 0, BIN_JUMP = 1, BIN_MATCH = 2, BIN_DEFAULT = 3, BIN_END = 4 };

struct bin_node {
	int ins;
	uint32_t arg;
	int size;
	int refs;
	struct bin_node* a;
	struct bin_node* b;
};

static const int CLS_INS[] = {0, 0, 1};
static const int CLS_ASN[] = {15, 16, 17, 18, 19, 20, 21, 22, 23, 24};
static const int CLS_MATCH[] = {1, 2, 3, 4, 5, 6, 7, 8};
static const int CLS_JUMP[] = {5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18,
                               19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30};

static int var_size(uint32_t minval, const int* cls, int ncls, uint32_t val)
{
	uint32_t v = val - minval;
	int ret = 0, bits = 0;
	for (int k = 0; k < ncls; k++) {
		bits = cls[k];
		if (v >> bits) {
			v -= (1u << bits);
			ret += 1;
		} else {
			ret += (k + 1 < ncls) ? 1 : 0;
			break;
		}
	}
	return ret + bits;
}

static struct bin_node* bin_new(int ins, uint32_t arg, struct bin_node* a, struct bin_node* b)
{
	struct bin_node* n = (struct bin_node*)calloc(1, sizeof(*n));
	if (n == NULL)
		return NULL;
	n->ins = ins;
	n->arg = arg;
	n->a = a;
	n->b = b;
	n->refs = 1;
	switch (ins) {
	case BIN_END:
		n->size = 0;
		break;
	case BIN_RETURN:
		n->size = var_size(0, CLS_INS, 3, (uint32_t)ins) + var_size(1, CLS_ASN, 10, arg);
		break;
	case BIN_JUMP:
		n->size = var_size(0, CLS_INS, 3, (uint32_t)ins) +
		          var_size(17, CLS_JUMP, 26, (uint32_t)a->size) + a->size + b->size;
		break;
	case BIN_DEFAULT:
		n->size = var_size(0, CLS_INS, 3, (uint32_t)ins) + var_size(1, CLS_ASN, 10, arg) + a->size;
		break;
	case BIN_MATCH:
		n->size = var_size(0, CLS_INS, 3, (uint32_t)ins) + var_size(2, CLS_MATCH, 8, arg) + a->size;
		break;
	}
	return n;
}

static struct bin_node* bin_ref(struct bin_node* n)
{
	if (n != NULL)
		n->refs++;
	return n;
}

static void bin_unref(struct bin_node* n)
{
	if (n == NULL)
		return;
	if (--n->refs > 0)
		return;
	bin_unref(n->a);
	bin_unref(n->b);
	free(n);
}

static int bit_length_u32(uint32_t v)
{
	int n = 0;
	while (v) {
		n++;
		v >>= 1;
	}
	return n;
}

static struct bin_node* make_leaf(uint32_t asn)
{
	return bin_new(BIN_RETURN, asn, NULL, NULL);
}

static struct bin_node* make_end(void)
{
	return bin_new(BIN_END, 0, NULL, NULL);
}

static struct bin_node* make_branch(struct bin_node* n0, struct bin_node* n1)
{
	if (n0 == NULL || n1 == NULL)
		return NULL;
	if (n0->ins == BIN_END && n1->ins == BIN_END)
		return bin_ref(n0);
	if (n0->ins == BIN_END) {
		if (n1->ins == BIN_MATCH && n1->arg <= 0xFF)
			return bin_new(BIN_MATCH, n1->arg + (1u << bit_length_u32(n1->arg)), bin_ref(n1->a), NULL);
		return bin_new(BIN_MATCH, 3, bin_ref(n1), NULL);
	}
	if (n1->ins == BIN_END) {
		if (n0->ins == BIN_MATCH && n0->arg <= 0xFF)
			return bin_new(BIN_MATCH, n0->arg + (1u << (bit_length_u32(n0->arg) - 1)), bin_ref(n0->a), NULL);
		return bin_new(BIN_MATCH, 2, bin_ref(n0), NULL);
	}
	return bin_new(BIN_JUMP, 0, bin_ref(n0), bin_ref(n1));
}

static struct bin_node* make_default(uint32_t asn, struct bin_node* sub)
{
	if (sub == NULL)
		return NULL;
	if (sub->ins == BIN_END)
		return make_leaf(asn);
	if (sub->ins == BIN_RETURN || sub->ins == BIN_DEFAULT)
		return bin_ref(sub);
	return bin_new(BIN_DEFAULT, asn, bin_ref(sub), NULL);
}

/* DP candidate map: keys are -1 (None) and 0..ASMAP_MAX_ASN. On hole-free
 * subtrees many numeric keys can simultaneously beat the JUMP candidate, so
 * the map grows dynamically with the number of distinct ASNs. */
struct cand {
	int64_t ctx; /* -1 = None */
	struct bin_node* node;
};

struct cand_set {
	struct cand* items;
	size_t n;
	size_t cap;
	int hole;
	int oom;
};

static void cand_free(struct cand_set* s)
{
	for (size_t i = 0; i < s->n; i++)
		bin_unref(s->items[i].node);
	free(s->items);
	memset(s, 0, sizeof(*s));
}

static void cand_sort(struct cand_set* s)
{
	for (size_t i = 1; i < s->n; i++) {
		struct cand tmp = s->items[i];
		size_t j = i;
		while (j > 0 && ((s->items[j - 1].ctx == -1 && tmp.ctx != -1) ||
		                 (s->items[j - 1].ctx != -1 && tmp.ctx != -1 &&
		                  s->items[j - 1].ctx > tmp.ctx))) {
			s->items[j] = s->items[j - 1];
			j--;
		}
		s->items[j] = tmp;
	}
}

static void cand_put(struct cand_set* s, int64_t ctx, struct bin_node* node)
{
	if (node == NULL)
		return;
	for (size_t i = 0; i < s->n; i++) {
		if (s->items[i].ctx == ctx) {
			if (node->size < s->items[i].node->size) {
				bin_unref(s->items[i].node);
				s->items[i].node = node;
			} else {
				bin_unref(node);
			}
			return;
		}
	}
	if (s->n == s->cap) {
		size_t ncap = s->cap ? s->cap * 2 : 8;
		struct cand* ni = (struct cand*)realloc(s->items, ncap * sizeof(*ni));
		if (ni == NULL) {
			s->oom = 1;
			bin_unref(node);
			return;
		}
		s->items = ni;
		s->cap = ncap;
	}
	s->items[s->n].ctx = ctx;
	s->items[s->n].node = node;
	s->n++;
}

static struct bin_node* cand_get(const struct cand_set* s, int64_t ctx)
{
	for (size_t i = 0; i < s->n; i++)
		if (s->items[i].ctx == ctx)
			return s->items[i].node;
	return NULL;
}

static void cand_remove_ctx_not(struct cand_set* s, int keep_none, int keep_zero)
{
	struct bin_node* none_n = keep_none ? cand_get(s, -1) : NULL;
	for (size_t i = 0; i < s->n;) {
		int64_t c = s->items[i].ctx;
		int drop = 0;
		if (none_n != NULL && c != -1 && s->items[i].node->size >= none_n->size)
			drop = 1;
		if (keep_zero && c != -1 && c != 0)
			drop = 1;
		if (drop) {
			bin_unref(s->items[i].node);
			s->n--;
			if (i != s->n)
				s->items[i] = s->items[s->n];
		} else {
			i++;
		}
	}
}

static struct cand_set to_binnode_rec(const struct asmap_trie* t)
{
	struct cand_set ret = {0};
	if (t == NULL || (t->is_leaf && t->asn == 0)) {
		cand_put(&ret, 0, make_end());
		ret.hole = 1;
		return ret;
	}
	if (t->is_leaf) {
		cand_put(&ret, -1, make_leaf(t->asn));
		cand_put(&ret, (int64_t)t->asn, make_end());
		return ret;
	}
	struct cand_set left = to_binnode_rec(t->child[0]);
	struct cand_set right = to_binnode_rec(t->child[1]);
	int hole = (left.hole || right.hole);

	struct cand_set uni = {0};
	for (size_t i = 0; i < left.n; i++)
		cand_put(&uni, left.items[i].ctx, bin_ref(left.items[i].node));
	for (size_t i = 0; i < right.n; i++)
		if (cand_get(&uni, right.items[i].ctx) == NULL)
			cand_put(&uni, right.items[i].ctx, bin_ref(right.items[i].node));
	cand_sort(&uni);
	for (size_t i = 0; i < uni.n; i++) {
		int64_t ctx = uni.items[i].ctx;
		struct bin_node *l_ctx = cand_get(&left, ctx), *r_ctx = cand_get(&right, ctx);
		struct bin_node *l_none = cand_get(&left, -1), *r_none = cand_get(&right, -1);
		if (l_ctx && r_ctx)
			cand_put(&ret, ctx, make_branch(l_ctx, r_ctx));
		if (l_none && r_ctx)
			cand_put(&ret, ctx, make_branch(l_none, r_ctx));
		if (l_ctx && r_none)
			cand_put(&ret, ctx, make_branch(l_ctx, r_none));
	}
	if (!hole) {
		cand_sort(&ret);
		for (size_t i = 0; i < ret.n; i++) {
			int64_t ctx = ret.items[i].ctx;
			if (ctx != -1)
				cand_put(&ret, -1, make_default((uint32_t)ctx, ret.items[i].node));
		}
	}
	cand_remove_ctx_not(&ret, 1, 0);
	if (hole)
		cand_remove_ctx_not(&ret, 0, 1);
	ret.oom = ret.oom || left.oom || right.oom || uni.oom;
	cand_free(&uni);
	cand_free(&left);
	cand_free(&right);
	ret.hole = hole;
	return ret;
}

/* -- LSB-first bitstream -------------------------------------------------- */

struct bitbuf {
	uint8_t* data;
	size_t nbits;
	size_t cap;
	int overflow;
};

static void bit_put(struct bitbuf* bb, int bit)
{
	if (bb->nbits >= bb->cap * 8) {
		size_t ncap = bb->cap ? bb->cap * 2 : 256;
		uint8_t* nd = (uint8_t*)realloc(bb->data, ncap);
		if (nd == NULL) {
			bb->overflow = 1;
			return;
		}
		memset(nd + bb->cap, 0, ncap - bb->cap);
		bb->data = nd;
		bb->cap = ncap;
	}
	if (bit)
		bb->data[bb->nbits >> 3] |= (uint8_t)(1u << (bb->nbits & 7));
	bb->nbits++;
}

static int bit_get(const uint8_t* data, size_t nbits, size_t* pos)
{
	if (*pos >= nbits)
		return -1;
	int b = (data[*pos >> 3] >> (*pos & 7)) & 1;
	(*pos)++;
	return b;
}

static void var_encode(struct bitbuf* bb, uint32_t minval, const int* cls, int ncls, uint32_t val)
{
	uint32_t v = val - minval;
	int bits = 0;
	for (int k = 0; k < ncls; k++) {
		bits = cls[k];
		if (v >> bits) {
			v -= (1u << bits);
			bit_put(bb, 1);
		} else {
			if (k + 1 < ncls)
				bit_put(bb, 0);
			break;
		}
	}
	for (int b = bits - 1; b >= 0; b--)
		bit_put(bb, (v >> b) & 1);
}

static int var_decode(const uint8_t* data, size_t nbits, size_t* pos,
                      uint32_t minval, const int* cls, int ncls, uint32_t* out)
{
	uint32_t val = minval;
	int bits = 0;
	for (int k = 0; k < ncls; k++) {
		bits = cls[k];
		int bit = 0;
		if (k + 1 < ncls) {
			bit = bit_get(data, nbits, pos);
			if (bit < 0)
				return 0;
		}
		if (!bit)
			break;
		val += (1u << bits);
	}
	for (int i = 0; i < bits; i++) {
		int bit = bit_get(data, nbits, pos);
		if (bit < 0)
			return 0;
		val += ((uint32_t)bit) << (bits - 1 - i);
	}
	*out = val;
	return 1;
}

static int encode_rec(const struct bin_node* n, struct bitbuf* bb)
{
	var_encode(bb, 0, CLS_INS, 3, (uint32_t)n->ins);
	switch (n->ins) {
	case BIN_RETURN:
		var_encode(bb, 1, CLS_ASN, 10, n->arg);
		return !bb->overflow;
	case BIN_JUMP:
		var_encode(bb, 17, CLS_JUMP, 26, (uint32_t)n->a->size);
		return encode_rec(n->a, bb) && encode_rec(n->b, bb);
	case BIN_DEFAULT:
		var_encode(bb, 1, CLS_ASN, 10, n->arg);
		return encode_rec(n->a, bb);
	case BIN_MATCH:
		var_encode(bb, 2, CLS_MATCH, 8, n->arg);
		return encode_rec(n->a, bb);
	default:
		return 1;
	}
}

uint8_t* ipfs_asmap_encode_raw(const struct IpfsAsmap* m, size_t* out_len)
{
	if (out_len != NULL)
		*out_len = 0;
	if (m == NULL || m->root == NULL || out_len == NULL)
		return NULL;
	struct cand_set res = to_binnode_rec(m->root);
	struct bin_node* top = cand_get(&res, 0);
	if (top == NULL)
		top = cand_get(&res, -1);
	struct bitbuf bb = {0};
	int ok = (!res.oom && top != NULL && top->ins != BIN_END) ? encode_rec(top, &bb) : 0;
	cand_free(&res);
	if (!ok || bb.overflow) {
		free(bb.data);
		return NULL;
	}
	if (bb.data == NULL)
		bb.data = (uint8_t*)calloc(1, 1);
	*out_len = (bb.nbits + 7) / 8;
	return bb.data;
}

static struct bin_node* decode_rec(const uint8_t* data, size_t nbits, size_t* pos, int depth)
{
	if (depth > 512)
		return NULL;
	uint32_t ins = 0, arg = 0;
	if (!var_decode(data, nbits, pos, 0, CLS_INS, 3, &ins) || ins > BIN_DEFAULT)
		return NULL;
	if (ins == BIN_RETURN) {
		if (!var_decode(data, nbits, pos, 1, CLS_ASN, 10, &arg))
			return NULL;
		return make_leaf(arg);
	}
	if (ins == BIN_JUMP) {
		uint32_t jump = 0;
		if (!var_decode(data, nbits, pos, 17, CLS_JUMP, 26, &jump))
			return NULL;
		size_t before = *pos;
		struct bin_node* left = decode_rec(data, nbits, pos, depth + 1);
		if (left == NULL || *pos != before + jump) {
			bin_unref(left);
			return NULL;
		}
		struct bin_node* right = decode_rec(data, nbits, pos, depth + 1);
		if (right == NULL) {
			bin_unref(left);
			return NULL;
		}
		return bin_new(BIN_JUMP, 0, left, right);
	}
	if (ins == BIN_MATCH) {
		if (!var_decode(data, nbits, pos, 2, CLS_MATCH, 8, &arg))
			return NULL;
		struct bin_node* sub = decode_rec(data, nbits, pos, depth + 1);
		if (sub == NULL)
			return NULL;
		return bin_new(BIN_MATCH, arg, sub, NULL);
	}
	if (!var_decode(data, nbits, pos, 1, CLS_ASN, 10, &arg))
		return NULL;
	struct bin_node* sub = decode_rec(data, nbits, pos, depth + 1);
	if (sub == NULL)
		return NULL;
	return bin_new(BIN_DEFAULT, arg, sub, NULL);
}

static int trie_from_bin(struct asmap_trie* t, const struct bin_node* n, uint32_t def)
{
	switch (n->ins) {
	case BIN_RETURN:
		t->is_leaf = 1;
		t->asn = n->arg;
		return 1;
	case BIN_DEFAULT:
		return trie_from_bin(t, n->a, n->arg);
	case BIN_JUMP:
		t->is_leaf = 0;
		t->child[0] = trie_new();
		t->child[1] = trie_new();
		if (t->child[0] == NULL || t->child[1] == NULL)
			return 0;
		return trie_from_bin(t->child[0], n->a, def) &&
		       trie_from_bin(t->child[1], n->b, def);
	case BIN_MATCH: {
		/* Build the match chain bottom-up, then graft onto t. */
		struct asmap_trie* cur = t;
		cur->is_leaf = 0;
		cur->child[0] = trie_new();
		cur->child[1] = trie_new();
		if (cur->child[0] == NULL || cur->child[1] == NULL)
			return 0;
		uint32_t v = n->arg;
		uint32_t path[16];
		int np = 0;
		while (v >= 2 && np < 16) {
			path[np++] = v & 1u;
			v >>= 1;
		}
		for (int i = np - 1; i >= 0; i--) {
			cur->is_leaf = 0;
			cur->child[0] = trie_new();
			cur->child[1] = trie_new();
			if (cur->child[0] == NULL || cur->child[1] == NULL)
				return 0;
			if (path[i]) {
				cur->child[0]->is_leaf = 1;
				cur->child[0]->asn = def;
				cur = cur->child[1];
			} else {
				cur->child[1]->is_leaf = 1;
				cur->child[1]->asn = def;
				cur = cur->child[0];
			}
		}
		return trie_from_bin(cur, n->a, def);
	}
	default:
		return 0;
	}
}

struct IpfsAsmap* ipfs_asmap_decode_raw(const uint8_t* data, size_t len)
{
	if (data == NULL && len > 0)
		return NULL;
	struct IpfsAsmap* m = ipfs_asmap_new();
	if (m == NULL)
		return NULL;
	if (len == 0)
		return m;
	size_t pos = 0;
	struct bin_node* top = decode_rec(data, len * 8, &pos, 0);
	if (top == NULL) {
		ipfs_asmap_free(m);
		return NULL;
	}
	/* Remaining padding must be < 8 bits and all zero. */
	int ok = (pos <= len * 8) && (len * 8 - pos < 8);
	for (size_t i = pos; ok && i < len * 8; i++) {
		if ((data[i >> 3] >> (i & 7)) & 1)
			ok = 0;
	}
	if (ok) {
		trie_free(m->root);
		m->root = trie_new();
		if (m->root == NULL || !trie_from_bin(m->root, top, 0))
			ok = 0;
	}
	bin_unref(top);
	if (!ok) {
		ipfs_asmap_free(m);
		return NULL;
	}
	return m;
}
