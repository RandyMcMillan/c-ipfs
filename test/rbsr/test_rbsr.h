#pragma once

#include <stdint.h>
#include <stdlib.h>

#include "ipfs/rbsr.h"

int test_rbsr_single_key_termination(void) {
	struct RbsrSet set;
	rbsr_set_init(&set);
	if (!rbsr_set_add(&set, "refs/heads/main", 0x1111) ||
	    !rbsr_set_add(&set, "refs/heads/dev", 0x2222) ||
	    !rbsr_set_add(&set, "refs/tags/v1", 0xcafebabe)) {
		rbsr_set_free(&set);
		return 0;
	}
	rbsr_set_sort(&set);

	/* A remote fingerprint claiming count > threshold for a single-key range
	 * used to recurse forever on [k, k] because mid == min_key. */
	uint64_t k = rbsr_hash_path("refs/heads/main");
	struct RbsrFingerprint single = { k, k, 5, 0 };
	struct RbsrEntry* out = NULL;
	size_t out_count = 0, out_steps = 0;
	if (!rbsr_reconcile(&set, &single, 2, &out, &out_count, &out_steps)) {
		rbsr_set_free(&set);
		return 0;
	}
	int ok = (out_steps == 1 && out_count == 1 && out[0].hash == 0x1111);
	free(out);
	if (!ok) {
		rbsr_set_free(&set);
		return 0;
	}

	/* Full-range root fingerprint in base case */
	struct RbsrFingerprint root = rbsr_fingerprint(&set, 0, UINT64_MAX);
	if (root.count != 3 || root.xor_sum != (0x1111ULL ^ 0x2222ULL ^ 0xcafebabeULL)) {
		rbsr_set_free(&set);
		return 0;
	}
	/* Diverged remote fingerprint forces base-case entry exchange */
	struct RbsrFingerprint diverged = root;
	diverged.xor_sum ^= 1;
	out = NULL;
	out_count = out_steps = 0;
	if (!rbsr_reconcile(&set, &diverged, 10, &out, &out_count, &out_steps) || out_count != 3) {
		free(out);
		rbsr_set_free(&set);
		return 0;
	}
	free(out);

	/* Invalid range and NULL guards */
	struct RbsrFingerprint inverted = { 10, 5, 1, 0 };
	if (rbsr_reconcile(&set, &inverted, 2, &out, &out_count, &out_steps) != 0) {
		rbsr_set_free(&set);
		return 0;
	}
	if (rbsr_reconcile(NULL, &root, 2, &out, &out_count, &out_steps) != 0 ||
	    rbsr_set_add(&set, NULL, 1) != 0) {
		rbsr_set_free(&set);
		return 0;
	}

	rbsr_set_free(&set);
	return 1;
}
