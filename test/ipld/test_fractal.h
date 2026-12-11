#pragma once

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>

#include "ipfs/ipld/fractal.h"

#define FRACTAL_CHECK(cond)                                                                                \
	do {                                                                                               \
		if (!(cond)) {                                                                             \
			fprintf(stderr, "FRACTAL_CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
			goto exit;                                                                         \
		}                                                                                          \
	} while (0)

static int fractal_root_matches(const struct IpfsFractalManifest* m, const uint8_t* data, size_t len) {
	struct IpfsFractalSlice* root = ipfs_fractal_find_slice((struct IpfsFractalManifest*)m, m->root_id);
	if (root == NULL || !root->present || root->stored_length != len)
		return 0;
	return len == 0 || memcmp(root->data, data, len) == 0;
}

static int fractal_drop_one_per_pair(struct IpfsFractalManifest* m) {
	size_t dropped = 0;
	for (size_t i = 0; i < m->slice_count; i++) {
		struct IpfsFractalSlice* s = &m->slices[i];
		if (s->parity_id != NULL && s->parity_id[0] != '\0') {
			struct IpfsFractalSlice* l = ipfs_fractal_find_slice(m, s->left_id);
			if (l != NULL && l->present && (l->parity_id == NULL || l->parity_id[0] == '\0')) {
				free(l->data);
				l->data = NULL;
				l->data_len = 0;
				l->present = 0;
				dropped++;
			}
		}
	}
	return (int)dropped;
}

int test_fractal_packetize_repair_vectors(void) {
	const size_t sizes[] = {0, 1, 63, 64, 65, 1003, 65536, 100003, 524288};
	uint8_t* buf = NULL;
	int ok = 0;

	for (size_t si = 0; si < sizeof(sizes) / sizeof(sizes[0]); si++) {
		size_t n = sizes[si];
		buf = (uint8_t*)malloc(n > 0 ? n : 1);
		FRACTAL_CHECK(buf != NULL);
		for (size_t i = 0; i < n; i++)
			buf[i] = (uint8_t)((i * 131u + (i >> 8)) & 0xffu);

		size_t leaf = n <= 65536 ? 64 : 4096;
		struct IpfsFractalManifest* m = NULL;
		FRACTAL_CHECK(ipfs_fractal_packetize(buf, n, leaf, &m));
		FRACTAL_CHECK(m->slice_count > 0);
		FRACTAL_CHECK(fractal_root_matches(m, buf, n));

		/* JSON manifest round-trip preserves topology and repair. */
		char* json = NULL;
		FRACTAL_CHECK(ipfs_fractal_manifest_to_json(m, &json));
		struct IpfsFractalManifest* m2 = NULL;
		FRACTAL_CHECK(ipfs_fractal_manifest_from_json(json, &m2));
		free(json);
		FRACTAL_CHECK(m2->slice_count == m->slice_count && m2->total_length == n);
		for (size_t i = 0; i < m2->slice_count; i++) {
			struct IpfsFractalSlice* s = &m2->slices[i];
			if (s->left_id != NULL && s->left_id[0] == '\0') {
				struct IpfsFractalSlice* orig = ipfs_fractal_find_slice(m, s->id);
				FRACTAL_CHECK(orig != NULL);
				s->data = (uint8_t*)malloc(orig->stored_length > 0 ? orig->stored_length : 1);
				FRACTAL_CHECK(s->data != NULL);
				if (orig->stored_length > 0)
					memcpy(s->data, orig->data, orig->stored_length);
				s->data_len = orig->stored_length;
				s->present = 1;
			}
		}
		int dropped = fractal_drop_one_per_pair(m2);
		FRACTAL_CHECK(dropped > 0 || n <= leaf);
		FRACTAL_CHECK(ipfs_fractal_repair(m2));
		FRACTAL_CHECK(fractal_root_matches(m2, buf, n));

		ipfs_fractal_manifest_free(m2);
		ipfs_fractal_manifest_free(m);
		free(buf);
		buf = NULL;
	}
	ok = 1;
exit:
	free(buf);
	return ok;
}

int test_fractal_mangled_slice_and_unrecoverable_pair(void) {
	const size_t n = 200000;
	uint8_t* buf = (uint8_t*)malloc(n);
	struct IpfsFractalManifest* m = NULL;
	int ok = 0;
	FRACTAL_CHECK(buf != NULL);
	for (size_t i = 0; i < n; i++)
		buf[i] = (uint8_t)(i * 17u + 5u);

	FRACTAL_CHECK(ipfs_fractal_packetize(buf, n, 4096, &m));

	/* Bit-flip a leaf: sha256 rejects it, sibling + parity rebuild it. */
	size_t flipped = 0;
	for (size_t i = 0; i < m->slice_count; i++) {
		struct IpfsFractalSlice* s = &m->slices[i];
		if (s->stored_length > 0 && s->parity_id[0] == '\0' && s->data != NULL) {
			s->data[0] ^= 0x80;
			flipped++;
			break;
		}
	}
	FRACTAL_CHECK(flipped == 1);
	FRACTAL_CHECK(ipfs_fractal_repair(m));
	FRACTAL_CHECK(fractal_root_matches(m, buf, n));

	/* Lost parity on an odd split with both data leaves intact must not
	 * block assembling the parent from left || right (n=129, leaf=64 ->
	 * left=64B, right=65B, parity=65B). */
	for (size_t depth_case = 0; depth_case < 2; depth_case++) {
		const size_t on = depth_case == 0 ? 129 : 258;
		const size_t oleaf = 64;
		uint8_t* obuf = (uint8_t*)malloc(on);
		struct IpfsFractalManifest* mo = NULL;
		FRACTAL_CHECK(obuf != NULL);
		for (size_t i = 0; i < on; i++)
			obuf[i] = (uint8_t)(i * 7u + 1u);
		FRACTAL_CHECK(ipfs_fractal_packetize(obuf, on, oleaf, &mo));
		const char* pid = depth_case == 0 ? "r.P" : "r.0.P";
		struct IpfsFractalSlice* ps = ipfs_fractal_find_slice(mo, pid);
		FRACTAL_CHECK(ps != NULL && ps->present && ps->stored_length > 0);
		ps->data[0] ^= 0xff;
		if (depth_case == 1) {
			struct IpfsFractalSlice* root_p = ipfs_fractal_find_slice(mo, "r.P");
			FRACTAL_CHECK(root_p != NULL && root_p->present);
			free(root_p->data);
			root_p->data = NULL;
			root_p->data_len = 0;
			root_p->present = 0;
		}
		FRACTAL_CHECK(ipfs_fractal_repair(mo));
		FRACTAL_CHECK(fractal_root_matches(mo, obuf, on));
		ipfs_fractal_manifest_free(mo);
		free(obuf);
	}

	/* Negative control: leave only 1 slice out of the entire tree. Note that
	 * losing both leaves of one pair alone IS still recoverable via the
	 * rebuilt sibling subtree + ancestor parity; 1 survivor cannot recover. */
	for (size_t i = 1; i < m->slice_count; i++) {
		struct IpfsFractalSlice* s = &m->slices[i];
		free(s->data);
		s->data = NULL;
		s->data_len = 0;
		s->present = 0;
	}
	FRACTAL_CHECK(!ipfs_fractal_repair(m));
	struct IpfsFractalSlice* root = ipfs_fractal_find_slice(m, m->root_id);
	FRACTAL_CHECK(root != NULL && !root->present);

	ok = 1;
exit:
	ipfs_fractal_manifest_free(m);
	free(buf);
	return ok;
}

int test_fractal_verbose_trace(void) {
	uint8_t buf[1000];
	struct IpfsFractalManifest* m = NULL;
	FILE* tf = NULL;
	int saved = -1;
	char* captured = NULL;
	int ok = 0;

	for (size_t i = 0; i < sizeof(buf); i++)
		buf[i] = (uint8_t)(i * 13u + 7u);
	FRACTAL_CHECK(ipfs_fractal_packetize(buf, sizeof(buf), 128, &m));
	ipfs_fractal_set_verbose(NULL, 1);

	tf = tmpfile();
	FRACTAL_CHECK(tf != NULL);
	fflush(stderr);
	saved = dup(STDERR_FILENO);
	FRACTAL_CHECK(saved >= 0);
	FRACTAL_CHECK(dup2(fileno(tf), STDERR_FILENO) >= 0);

	ipfs_fractal_set_verbose(m, 1);
	struct IpfsFractalSlice* victim = NULL;
	for (size_t i = 0; i < m->slice_count; i++) {
		if (m->slices[i].parity_id != NULL && m->slices[i].parity_id[0] == '\0' &&
		    m->slices[i].kind == IPFS_FRACTAL_LEAF && m->slices[i].stored_length > 0) {
			victim = &m->slices[i];
			break;
		}
	}
	FRACTAL_CHECK(victim != NULL && victim->present);
	victim->data[0] ^= 0x40;
	int repaired = ipfs_fractal_repair(m);
	ipfs_fractal_set_verbose(m, 0);

	fflush(stderr);
	FRACTAL_CHECK(dup2(saved, STDERR_FILENO) >= 0);
	close(saved);
	saved = -1;
	FRACTAL_CHECK(repaired && fractal_root_matches(m, buf, sizeof(buf)));

	long sz = ftell(tf);
	FRACTAL_CHECK(sz > 0);
	rewind(tf);
	captured = (char*)malloc((size_t)sz + 1);
	FRACTAL_CHECK(captured != NULL);
	FRACTAL_CHECK(fread(captured, 1, (size_t)sz, tf) == (size_t)sz);
	captured[sz] = '\0';
	FRACTAL_CHECK(strstr(captured, "fractal: manifest v1") != NULL);
	FRACTAL_CHECK(strstr(captured, "REJECT sha256") != NULL);
	FRACTAL_CHECK(strstr(captured, "rebuilt") != NULL);
	FRACTAL_CHECK(strstr(captured, "ROOT VERIFIED r") != NULL);

	ok = 1;
exit:
	if (saved >= 0) {
		fflush(stderr);
		dup2(saved, STDERR_FILENO);
		close(saved);
	}
	if (tf != NULL)
		fclose(tf);
	free(captured);
	ipfs_fractal_manifest_free(m);
	return ok;
}

/* Regression (32 MiB WAN benchmark segfault): internal nodes above
 * IPFS_FRACTAL_MAX_LEAF_SIZE (16 MiB) must parse from JSON, and a field
 * error before left/right/parity must reject cleanly without NULL deref. */
int test_fractal_large_internal_nodes_json_roundtrip(void) {
	const size_t len = (size_t)IPFS_FRACTAL_MAX_LEAF_SIZE + 65536u;
	uint8_t* buf = NULL;
	struct IpfsFractalManifest* m = NULL;
	struct IpfsFractalManifest* parsed = NULL;
	char* json = NULL;
	int ok = 0;

	buf = (uint8_t*)malloc(len);
	FRACTAL_CHECK(buf != NULL);
	for (size_t i = 0; i < len; i++)
		buf[i] = (uint8_t)((i >> 8) ^ (i * 29u));
	FRACTAL_CHECK(ipfs_fractal_packetize(buf, len, 65536, &m));
	struct IpfsFractalSlice* root = ipfs_fractal_find_slice(m, m->root_id);
	FRACTAL_CHECK(root != NULL && root->stored_length > IPFS_FRACTAL_MAX_LEAF_SIZE);
	FRACTAL_CHECK(ipfs_fractal_manifest_to_json(m, &json));
	FRACTAL_CHECK(ipfs_fractal_manifest_from_json(json, &parsed));
	for (size_t i = 0; i < m->slice_count; i++) {
		struct IpfsFractalSlice* src = &m->slices[i];
		struct IpfsFractalSlice* dst = ipfs_fractal_find_slice(parsed, src->id);
		FRACTAL_CHECK(dst != NULL && src->present);
		dst->data = (uint8_t*)malloc(src->stored_length ? (size_t)src->stored_length : 1);
		FRACTAL_CHECK(dst->data != NULL);
		if (src->stored_length)
			memcpy(dst->data, src->data, (size_t)src->stored_length);
		dst->data_len = (size_t)src->stored_length;
		dst->present = 1;
	}
	FRACTAL_CHECK(fractal_drop_one_per_pair(parsed) > 0);
	FRACTAL_CHECK(ipfs_fractal_repair(parsed));
	FRACTAL_CHECK(fractal_root_matches(parsed, buf, len));
	ipfs_fractal_manifest_free(parsed);
	parsed = NULL;
	free(json);
	json = NULL;

	const char* bad =
	        "{\"version\":1,\"alg\":\"xor2\",\"total_length\":100,\"leaf_size\":64,\"root_id\":\"r\",\"slices\":["
	        "{\"id\":\"r.0\",\"kind\":0,\"offset\":0,\"length\":100,\"stored_length\":-1}]}";
	FRACTAL_CHECK(!ipfs_fractal_manifest_from_json(bad, &parsed));
	FRACTAL_CHECK(parsed == NULL);
	ok = 1;
exit:
	free(json);
	ipfs_fractal_manifest_free(parsed);
	ipfs_fractal_manifest_free(m);
	free(buf);
	return ok;
}
