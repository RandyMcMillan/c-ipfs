#pragma once

#include <pthread.h>

#include "ipfs/util/thread_pool.h"

struct util_tp_counter {
	pthread_mutex_t mtx;
	int count;
};

static void util_tp_incr(void* arg) {
	struct util_tp_counter* c = (struct util_tp_counter*)arg;
	pthread_mutex_lock(&c->mtx);
	c->count += 1;
	pthread_mutex_unlock(&c->mtx);
}

int test_util_thread_pool_multi_pool_isolation(void) {
	threadpool p1 = thpool_init(2);
	threadpool p2 = thpool_init(2);
	if (p1 == NULL || p2 == NULL) {
		thpool_destroy(p1);
		thpool_destroy(p2);
		return 0;
	}
	struct util_tp_counter c1 = { PTHREAD_MUTEX_INITIALIZER, 0 };
	struct util_tp_counter c2 = { PTHREAD_MUTEX_INITIALIZER, 0 };

	for (int i = 0; i < 16; i++)
		thpool_add_work(p1, util_tp_incr, &c1);
	thpool_wait(p1);
	/* Destroying p1 previously cleared the global threads_keepalive, killing p2's workers */
	thpool_destroy(p1);

	for (int i = 0; i < 32; i++)
		thpool_add_work(p2, util_tp_incr, &c2);
	thpool_wait(p2);
	int ok = (c1.count == 16 && c2.count == 32);
	thpool_destroy(p2);
	pthread_mutex_destroy(&c1.mtx);
	pthread_mutex_destroy(&c2.mtx);
	return ok;
}
