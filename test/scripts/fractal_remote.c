/* Standalone Fractal reconstruct helper for MM/MR remote hosts (no daemon needed).
 * Build: cc -O2 -std=gnu99 -Iinclude -I. fractal.c jsmn.c sha256.c mbedtls_sha256.c fractal_remote.c -o fractal-remote
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "ipfs/ipld/fractal.h"

static int read_file(const char* p, unsigned char** out, size_t* n) {
	FILE* f = fopen(p, "rb");
	if (!f)
		return 0;
	if (fseek(f, 0, SEEK_END) != 0) {
		fclose(f);
		return 0;
	}
	long sz = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (sz < 0) {
		fclose(f);
		return 0;
	}
	*out = (unsigned char*)malloc((size_t)sz + 1);
	if (*out == NULL) {
		fclose(f);
		return 0;
	}
	*n = fread(*out, 1, (size_t)sz, f);
	(*out)[*n] = 0;
	fclose(f);
	return 1;
}

int main(int argc, char** argv) {
	int verbose = 0;
	if (argc == 8 && strcmp(argv[7], "--verbose") == 0)
		verbose = 1;
	if ((argc != 7 && argc != 8) || strcmp(argv[1], "reconstruct") != 0) {
		fprintf(stderr, "usage: %s reconstruct <manifest> --slices <dir> --out <out> [--verbose]\n", argv[0]);
		return 2;
	}
	unsigned char* j = NULL;
	size_t jn = 0;
	if (!read_file(argv[2], &j, &jn))
		return 2;
	struct IpfsFractalManifest* m = NULL;
	if (!ipfs_fractal_manifest_from_json((char*)j, &m)) {
		free(j);
		return 2;
	}
	free(j);
	ipfs_fractal_set_verbose(m, verbose);
	char sp[1024];
	size_t loaded = 0;
	for (size_t i = 0; i < m->slice_count; i++) {
		struct IpfsFractalSlice* s = &m->slices[i];
		if (s->parity_id != NULL && s->parity_id[0] != '\0')
			continue;
		if (strchr(s->id, '/') || strchr(s->id, '\\'))
			continue;
		snprintf(sp, sizeof(sp), "%s/%s.bin", argv[4], s->id);
		unsigned char* sd = NULL;
		size_t sn = 0;
		if (read_file(sp, &sd, &sn)) {
			s->data = sd;
			s->data_len = sn;
			s->present = 1;
			loaded++;
		}
	}
	int ok = ipfs_fractal_repair(m);
	struct IpfsFractalSlice* root = ipfs_fractal_find_slice(m, m->root_id);
	if (!ok || !root) {
		fprintf(stderr, "fractal-remote: unrecoverable (%zu loaded)\n", loaded);
		ipfs_fractal_manifest_free(m);
		return 1;
	}
	FILE* out = fopen(argv[6], "wb");
	if (!out) {
		ipfs_fractal_manifest_free(m);
		return 2;
	}
	size_t wr = root->stored_length ? fwrite(root->data, 1, root->stored_length, out) : 0;
	fclose(out);
	printf("{\"repaired\":true,\"loaded\":%zu,\"bytes\":%llu}\n",
	       loaded, (unsigned long long)root->stored_length);
	ipfs_fractal_manifest_free(m);
	return wr == root->stored_length ? 0 : 2;
}
