#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "ipfs/nostr/negentropy.h"
#include "ipfs/crypto/sha256.h"

/* Negentropy protocol v1 engine. Splitting strategy (implementation-defined
 * by the spec): mismatched Fingerprint ranges are answered with an IdList
 * when they hold <= 16 records, else split into <=512-record buckets whose
 * last upper bound is the PEER's range bound verbatim (the spec's cover
 * rule — a bound derived from our own items could leave a same-timestamp
 * sliver of the peer's range implicitly skipped). */

#define NEG_IDLIST_MAX 16
#define NEG_BUCKET 512

/* ---------- varint: base-128 digits, most significant digit first ---------- */

static size_t neg_varint_put(uint64_t v, unsigned char* out) {
	unsigned char tmp[10];
	int n = 0;
	do {
		tmp[n++] = (unsigned char)(v & 0x7f);
		v >>= 7;
	} while (v != 0);
	for (int i = 0; i < n; i++)
		out[i] = (unsigned char)(tmp[n - 1 - i] | (i < n - 1 ? 0x80 : 0));
	return (size_t)n;
}

static size_t neg_varint_get(const unsigned char* in, size_t len, uint64_t* out) {
	uint64_t v = 0;
	size_t i = 0;
	while (i < len && i < 10) {
		v = (v << 7) | (uint64_t)(in[i] & 0x7f);
		if (!(in[i] & 0x80)) {
			*out = v;
			return i + 1;
		}
		i++;
	}
	return 0;
}

/* ---------- bounds ---------- */

struct neg_bound {
	uint64_t ts;
	unsigned char prefix[32];
	size_t plen;
	int infinity;
};

static size_t bound_get(const unsigned char* in, size_t len, uint64_t* prev_ts,
                        struct neg_bound* b) {
	uint64_t enc, pl;
	size_t o = 0, n;
	n = neg_varint_get(in, len, &enc);
	if (n == 0)
		return 0;
	o += n;
	if (enc == 0) {
		/* infinity timestamp; the grammar still carries the prefix-
		 * length varint (reference emits 0) — consume it and any
		 * (nonstandard) prefix bytes so the mode byte is read next. */
		uint64_t pl;
		b->infinity = 1;
		b->ts = 0;
		b->plen = 0;
		n = neg_varint_get(in + o, len - o, &pl);
		if (n == 0)
			return 0;
		o += n;
		if (pl > 0) {
			if (len - o < pl)
				return 0;
			o += (size_t)pl;
		}
		return o;
	}
	b->infinity = 0;
	b->ts = *prev_ts + enc - 1;
	*prev_ts = b->ts;
	n = neg_varint_get(in + o, len - o, &pl);
	if (n == 0 || pl > 32)
		return 0;
	o += n;
	if (len - o < pl)
		return 0;
	memcpy(b->prefix, in + o, (size_t)pl);
	memset(b->prefix + pl, 0, 32 - (size_t)pl);
	b->plen = (size_t)pl;
	return o + (size_t)pl;
}

/* ---------- record ordering + range mapping ---------- */

static int rec_cmp(const void* a, const void* b) {
	const struct nostr_rec* x = (const struct nostr_rec*)a;
	const struct nostr_rec* y = (const struct nostr_rec*)b;
	if (x->ts != y->ts)
		return x->ts < y->ts ? -1 : 1;
	return memcmp(x->id, y->id, 32);
}

/* does record r sort at-or-after bound b? (infinity: nothing does) */
static int rec_ge_bound(const struct nostr_rec* r, const struct neg_bound* b) {
	if (b->infinity)
		return 0;
	if (r->ts > b->ts)
		return 1;
	if (r->ts < b->ts)
		return 0;
	return memcmp(r->id, b->prefix, b->plen) >= 0;
}

static size_t lower_bound_idx(const struct neg_state* st, const struct neg_bound* b) {
	size_t lo = 0, hi = st->n;
	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2;
		if (rec_ge_bound(&st->recs[mid], b))
			hi = mid;
		else
			lo = mid + 1;
	}
	return lo;
}

/* Upper bound separating recs[idx-1] from recs[idx]; idx >= n is infinity.
 * Same-timestamp neighbors need the distinguishing id prefix (common+1);
 * different timestamps need none. */
static void bound_for_index(const struct neg_state* st, size_t idx, struct neg_bound* b) {
	if (idx >= st->n) {
		memset(b, 0, sizeof(*b));
		b->infinity = 1;
		return;
	}
	const struct nostr_rec* cur = &st->recs[idx];
	b->infinity = 0;
	b->ts = (uint64_t)cur->ts;
	b->plen = 0;
	if (idx == 0)
		return;
	const struct nostr_rec* prev = &st->recs[idx - 1];
	if (prev->ts != cur->ts)
		return;
	size_t common = 0;
	while (common < 32 && prev->id[common] == cur->id[common])
		common++;
	b->plen = common + 1 > 32 ? 32 : common + 1;
	memcpy(b->prefix, cur->id, b->plen);
}

/* ---------- output cursor ---------- */

struct out_cur {
	unsigned char* buf;
	size_t cap;
	size_t o;
	uint64_t prev_ts;
	int full;
	int content; /* a non-skip range was emitted */
};

static void cur_bytes(struct out_cur* c, const void* p, size_t n) {
	if (c->full || n == 0)
		return;
	if (c->cap - c->o < n) {
		c->full = 1;
		return;
	}
	memcpy(c->buf + c->o, p, n);
	c->o += n;
}

static void cur_varint(struct out_cur* c, uint64_t v) {
	unsigned char tmp[10];
	size_t n = neg_varint_put(v, tmp);
	cur_bytes(c, tmp, n);
}

static void cur_bound(struct out_cur* c, const struct neg_bound* b) {
	if (b->infinity) {
		/* encoded timestamp 0 for infinity; the Bound grammar still
		 * carries the (zero) prefix-length varint after it — the
		 * reference/strfry parser reads BOTH (caught by the strfry
		 * wire differential: a lone zero makes strfry read the mode
		 * byte as the length and fail 'parse ends prematurely'). */
		cur_varint(c, 0);
		cur_varint(c, 0);
		return;
	}
	cur_varint(c, 1 + b->ts - c->prev_ts);
	c->prev_ts = b->ts;
	cur_varint(c, (uint64_t)b->plen);
	cur_bytes(c, b->prefix, b->plen);
}

static void cur_range(struct out_cur* c, const struct neg_bound* hi, uint64_t mode,
                      const unsigned char* payload, size_t plen) {
	cur_bound(c, hi);
	cur_varint(c, mode);
	cur_bytes(c, payload, plen);
}

/* ---------- state ---------- */

void neg_state_init(struct neg_state* st, struct nostr_rec* recs, size_t n) {
	st->recs = recs;
	st->n = n;
	st->is_server = 0;
	if (n > 1)
		qsort(recs, n, sizeof(*recs), rec_cmp);
}

void neg_state_free(struct neg_state* st) {
	if (st == NULL)
		return;
	free(st->recs);
	st->recs = NULL;
	st->n = 0;
}

/* ---------- fingerprint ---------- */

void neg_fingerprint_range(const struct neg_state* st, size_t lo, size_t hi,
                           unsigned char out[16]) {
	unsigned char sum[32] = {0};
	for (size_t i = lo; i < hi; i++) {
		unsigned carry = 0;
		for (int j = 0; j < 32; j++) {
			unsigned v = (unsigned)sum[j] + st->recs[i].id[j] + carry;
			sum[j] = (unsigned char)(v & 0xff);
			carry = v >> 8;
		}
	}
	unsigned char buf[40];
	size_t o = 32;
	memcpy(buf, sum, 32);
	o += neg_varint_put(hi - lo, buf + o);
	struct sha256_ctx ctx;
	struct sha256 digest;
	sha256_init(&ctx);
	sha256_update(&ctx, buf, o);
	sha256_done(&ctx, &digest);
	memcpy(out, digest.u.u8, 16);
}

/* ---------- message building ---------- */

/* Answer the range [ilo,ihi) of our records. Ends the emitted ranges at
 * peer_hi verbatim so they cover the peer's range exactly. */
static void emit_answer(struct out_cur* c, const struct neg_state* st,
                        size_t ilo, size_t ihi, const struct neg_bound* peer_hi) {
	size_t n = ihi - ilo;
	c->content = 1;
	if (n <= NEG_IDLIST_MAX) {
		unsigned char* payload = (unsigned char*)malloc(n * 32 + 10);
		if (payload == NULL) {
			c->full = 1;
			return;
		}
		size_t po = neg_varint_put(n, payload);
		for (size_t i = ilo; i < ihi; i++) {
			memcpy(payload + po, st->recs[i].id, 32);
			po += 32;
		}
		cur_range(c, peer_hi, 2, payload, po);
		free(payload);
		return;
	}
	size_t nb = (n + NEG_BUCKET - 1) / NEG_BUCKET;
	if (nb < 2)
		nb = 2; /* never answer one fingerprint with a single fingerprint —
			   the exchange may never terminate (spec warning) */
	for (size_t k = 0; k < nb; k++) {
		size_t a = ilo + (size_t)((uint64_t)k * n / nb);
		size_t b = ilo + (size_t)((uint64_t)(k + 1) * n / nb);
		unsigned char fp[16];
		neg_fingerprint_range(st, a, b, fp);
		struct neg_bound hi;
		if (k == nb - 1)
			hi = *peer_hi; /* exact cover of the peer's range */
		else
			bound_for_index(st, b, &hi);
		cur_range(c, &hi, 1, fp, 16);
	}
}

size_t neg_build_initial(const struct neg_state* st, unsigned char* out, size_t cap) {
	struct out_cur c;
	memset(&c, 0, sizeof(c));
	c.buf = out;
	c.cap = cap;
	cur_bytes(&c, "\x61", 1);
	struct neg_bound inf;
	bound_for_index(st, st->n, &inf);
	emit_answer(&c, st, 0, st->n, &inf);
	return c.full ? 0 : c.o;
}

size_t neg_reconcile(struct neg_state* st,
                     const unsigned char* msg, size_t msglen,
                     unsigned char* out, size_t cap,
                     void (*have_cb)(const unsigned char id[32], void* ctx),
                     void (*need_cb)(const unsigned char id[32], void* ctx),
                     void* ctx) {
	if (msglen == 0)
		return 0; /* empty message: peer believes sync is done */
	if (msg[0] != NEG_PROTO_VERSION) {
		if (cap < 1)
			return 0;
		out[0] = NEG_PROTO_VERSION; /* highest version we support */
		return 1;
	}

	struct out_cur c;
	memset(&c, 0, sizeof(c));
	c.buf = out;
	c.cap = cap;
	cur_bytes(&c, "\x61", 1);

	uint64_t in_prev = 0;
	size_t in = 1;
	struct neg_bound lo;
	memset(&lo, 0, sizeof(lo)); /* universe start: ts 0, empty prefix */

	while (in < msglen) {
		struct neg_bound hi;
		size_t n = bound_get(msg + in, msglen - in, &in_prev, &hi);
		if (n == 0)
			break;
		in += n;
		uint64_t mode;
		n = neg_varint_get(msg + in, msglen - in, &mode);
		if (n == 0)
			break;
		in += n;

		size_t ilo = lower_bound_idx(st, &lo);
		size_t ihi = lower_bound_idx(st, &hi);

		if (mode == 0) {
			/* Skip is answered with Skip (spec): the ranges we emit must
			 * cover the peer's range exactly, or the peer would merge
			 * settled regions against the full universe. */
			cur_range(&c, &hi, 0, NULL, 0);
		} else if (mode == 1) {
			if (msglen - in < 16)
				break;
			unsigned char fp[16];
			neg_fingerprint_range(st, ilo, ihi, fp);
			if (memcmp(fp, msg + in, 16) == 0)
				cur_range(&c, &hi, 0, NULL, 0); /* match: settled */
			else
				emit_answer(&c, st, ilo, ihi, &hi);
			in += 16;
		} else if (mode == 2) {
			uint64_t cnt;
			n = neg_varint_get(msg + in, msglen - in, &cnt);
			if (n == 0)
				break;
			in += n;
			if (cnt > (msglen - in) / 32)
				break;
			const unsigned char* theirs = msg + in;
			in += (size_t)cnt * 32;
			size_t i = ilo, t = 0;
			while (i < ihi || t < cnt) {
				int cmp;
				if (i >= ihi)
					cmp = 1;
				else if (t >= cnt)
					cmp = -1;
				else
					cmp = memcmp(st->recs[i].id, theirs + t * 32, 32);
				if (cmp == 0) {
					i++;
					t++;
				} else if (cmp < 0) {
					if (have_cb != NULL)
						have_cb(st->recs[i].id, ctx);
					i++;
				} else {
					if (need_cb != NULL)
						need_cb(theirs + t * 32, ctx);
					t++;
				}
			}
			if (st->is_server)
				emit_answer(&c, st, ilo, ihi, &hi); /* echo for the client */
			else
				cur_range(&c, &hi, 0, NULL, 0);
		}

		lo = hi;
		if (hi.infinity)
			break;
	}

	if (c.full)
		return 0; /* overflow: abort rather than emit corrupt framing */
	if (!c.content)
		return 0; /* nothing but skips: the empty message terminates */
	return c.o;
}
