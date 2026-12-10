#pragma once

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ipfs/nostr/negentropy.h"

/* Negentropy engine regression (#relay-swarm phase 3). In-process
 * client<->server reconciliation over synthetic (ts,id) sets; ids are
 * derived from ts so overlapping windows share records. Guards the three
 * behaviors that bit during bring-up:
 *   - 1v1 exchange settles in one round (IdList echo path)
 *   - bucketed split (1200v1200, 300 unique each way) terminates and
 *     reports exactly the symmetric difference
 *   - same-timestamp neighbors reconcile exactly (prefix-bound path) —
 *     the cover rule (answers end at the PEER's range bound) is what
 *     keeps settled slivers from being re-reported */

struct test_neg_tally {
	int have, need;
};

static void test_neg_have_cb(const unsigned char id[32], void* vctx) {
	(void)id;
	((struct test_neg_tally*)vctx)->have++;
}

static void test_neg_need_cb(const unsigned char id[32], void* vctx) {
	(void)id;
	((struct test_neg_tally*)vctx)->need++;
}

static struct neg_state test_neg_mk(long long t0, long long t1) {
	size_t n = (size_t)(t1 - t0);
	struct nostr_rec* r = (struct nostr_rec*)malloc(n * sizeof(*r));
	struct neg_state st = {0};
	if (r == NULL)
		return st;
	for (long long i = 0; i < (long long)n; i++) {
		long long v = t0 + i; /* id derived from ts: equal ts => equal id */
		r[i].ts = v;
		memset(r[i].id, 0, 32);
		r[i].id[31] = (unsigned char)(v & 0xff);
		r[i].id[30] = (unsigned char)((v >> 8) & 0xff);
	}
	neg_state_init(&st, r, n);
	return st;
}

/* run a full reconciliation; returns the client's view of the diff */
static int test_neg_run(struct neg_state* cli, struct neg_state* srv,
                        int* have, int* need, int* rounds) {
	unsigned char* a = (unsigned char*)malloc(1 << 20);
	unsigned char* b = (unsigned char*)malloc(1 << 20);
	if (a == NULL || b == NULL) {
		free(a);
		free(b);
		return 0;
	}
	struct test_neg_tally tl = {0, 0};
	size_t al = neg_build_initial(cli, a, 1 << 20);
	int r = 0;
	while (r++ < 100) {
		size_t bl = neg_reconcile(srv, a, al, b, 1 << 20,
		                          test_neg_have_cb, test_neg_need_cb,
		                          &(struct test_neg_tally){0});
		size_t al2 = neg_reconcile(cli, b, bl, a, 1 << 20,
		                           test_neg_have_cb, test_neg_need_cb, &tl);
		if (al2 == 0)
			break;
		al = al2;
	}
	free(a);
	free(b);
	*have = tl.have;
	*need = tl.need;
	*rounds = r;
	return r < 100;
}

int test_negentropy_sync(void) {
	/* A: 1 vs 1, distinct */
	{
		struct neg_state cli = test_neg_mk(200, 201);
		struct neg_state srv = test_neg_mk(100, 101);
		srv.is_server = 1;
		int h, n, r;
		if (cli.recs == NULL || srv.recs == NULL ||
		    !test_neg_run(&cli, &srv, &h, &n, &r) ||
		    h != 1 || n != 1 || r != 1) {
			fprintf(stderr, "FAIL: negentropy 1v1 (have=%d need=%d rounds=%d)\n", h, n, r);
			neg_state_free(&cli);
			neg_state_free(&srv);
			return 0;
		}
		neg_state_free(&cli);
		neg_state_free(&srv);
	}

	/* B: client 301..1500, server 1..1200 -> 300 unique each way */
	{
		struct neg_state cli = test_neg_mk(301, 1501);
		struct neg_state srv = test_neg_mk(1, 1201);
		srv.is_server = 1;
		int h, n, r;
		if (cli.recs == NULL || srv.recs == NULL ||
		    !test_neg_run(&cli, &srv, &h, &n, &r) ||
		    h != 300 || n != 300) {
			fprintf(stderr, "FAIL: negentropy buckets (have=%d want 300, need=%d want 300)\n", h, n);
			neg_state_free(&cli);
			neg_state_free(&srv);
			return 0;
		}
		neg_state_free(&cli);
		neg_state_free(&srv);
	}

	/* C: same ts, 15 shared + 5 unique each side */
	{
		size_t nc = 20, ns = 20, i;
		struct nostr_rec* cr = (struct nostr_rec*)malloc(nc * sizeof(*cr));
		struct nostr_rec* srr = (struct nostr_rec*)malloc(ns * sizeof(*srr));
		if (cr == NULL || srr == NULL) {
			free(cr);
			free(srr);
			fprintf(stderr, "FAIL: negentropy same-ts alloc\n");
			return 0;
		}
		for (i = 0; i < 20; i++) {
			memset(cr[i].id, 0, 32);
			cr[i].ts = 5;
			cr[i].id[31] = (unsigned char)(30 + i);
			memset(srr[i].id, 0, 32);
			srr[i].ts = 5;
			srr[i].id[31] = (unsigned char)(i < 15 ? 30 + i : 115 + i);
		}
		struct neg_state cli = {0}, srv = {0};
		neg_state_init(&cli, cr, nc);
		neg_state_init(&srv, srr, ns);
		srv.is_server = 1;
		int h, n, r;
		if (!test_neg_run(&cli, &srv, &h, &n, &r) || h != 5 || n != 5) {
			fprintf(stderr, "FAIL: negentropy same-ts (have=%d want 5, need=%d want 5)\n", h, n);
			neg_state_free(&cli);
			neg_state_free(&srv);
			return 0;
		}
		neg_state_free(&cli);
		neg_state_free(&srv);
	}

	/* D: unsupported protocol version gets the lone downgrade byte */
	{
		struct neg_state cli = test_neg_mk(1, 2);
		unsigned char out[8];
		unsigned char bad[4] = {0x62, 0x00, 0x00, 0x00};
		size_t n = neg_reconcile(&cli, bad, sizeof(bad), out, sizeof(out),
		                         NULL, NULL, NULL);
		if (n != 1 || out[0] != NEG_PROTO_VERSION) {
			fprintf(stderr, "FAIL: negentropy version downgrade\n");
			neg_state_free(&cli);
			return 0;
		}
		neg_state_free(&cli);
	}

	return 1;
}
