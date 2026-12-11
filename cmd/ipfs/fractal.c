#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <sys/stat.h>
#include <errno.h>

#include "ipfs/cmd/ipfs/fractal.h"
#include "ipfs/ipld/fractal.h"
#include "libp2p/os/utils.h"

static int read_entire_file(const char* path, uint8_t** out, size_t* out_len) {
	*out = NULL;
	*out_len = 0;
	FILE* f = strcmp(path, "-") == 0 ? stdin : fopen(path, "rb");
	if (f == NULL)
		return 0;
	size_t cap = 65536;
	size_t len = 0;
	uint8_t* buf = (uint8_t*)malloc(cap);
	if (buf == NULL) {
		if (f != stdin)
			fclose(f);
		return 0;
	}
	for (;;) {
		if (len == cap) {
			if (cap > SIZE_MAX / 2) {
				free(buf);
				if (f != stdin)
					fclose(f);
				return 0;
			}
			cap *= 2;
			uint8_t* nb = (uint8_t*)realloc(buf, cap);
			if (nb == NULL) {
				free(buf);
				if (f != stdin)
					fclose(f);
				return 0;
			}
			buf = nb;
		}
		size_t n = fread(buf + len, 1, cap - len, f);
		len += n;
		if (n == 0) {
			if (ferror(f)) {
				free(buf);
				if (f != stdin)
					fclose(f);
				return 0;
			}
			break;
		}
	}
	if (f != stdin)
		fclose(f);
	*out = buf;
	*out_len = len;
	return 1;
}

static int write_entire_file(const char* path, const uint8_t* data, size_t len) {
	FILE* f = strcmp(path, "-") == 0 ? stdout : fopen(path, "wb");
	if (f == NULL)
		return 0;
	int ok = len == 0 || fwrite(data, 1, len, f) == len;
	if (f != stdout) {
		if (fclose(f) != 0)
			ok = 0;
	} else {
		fflush(f);
	}
	return ok;
}

static int safe_slice_filename(const char* id) {
	if (id == NULL || id[0] == '\0' || strlen(id) > 200)
		return 0;
	for (const char* p = id; *p != '\0'; p++) {
		if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
		      (*p >= '0' && *p <= '9') || *p == '.' || *p == '_' || *p == '-'))
			return 0;
	}
	return strcmp(id, ".") != 0 && strcmp(id, "..") != 0;
}

static int fractal_cli_packetize(const char* input, const char* out_dir, size_t leaf_size, int verbose) {
	if (input == NULL || out_dir == NULL) {
		fprintf(stderr, "usage: c-ipfs fractal packetize <input-file|-> --out-dir <dir> [--leaf-size <bytes>] [--verbose]\n");
		return 0;
	}
	uint8_t* data = NULL;
	size_t len = 0;
	if (!read_entire_file(input, &data, &len)) {
		fprintf(stderr, "fractal packetize: cannot read %s\n", input);
		return 0;
	}
	struct IpfsFractalManifest* m = NULL;
	if (!ipfs_fractal_packetize(data, len, leaf_size, &m)) {
		fprintf(stderr, "fractal packetize: packetize failed (leaf size %zu)\n", leaf_size);
		free(data);
		return 0;
	}
	free(data);
	ipfs_fractal_set_verbose(m, verbose);

	char slices_dir[4096];
	snprintf(slices_dir, sizeof(slices_dir), "%s/slices", out_dir);
	if (!os_mkdir(slices_dir)) {
		fprintf(stderr, "fractal packetize: cannot create %s\n", slices_dir);
		ipfs_fractal_manifest_free(m);
		return 0;
	}

	char manifest_path[4096];
	snprintf(manifest_path, sizeof(manifest_path), "%s/manifest.json", out_dir);
	char* json = NULL;
	int ok = ipfs_fractal_manifest_to_json(m, &json) &&
	         write_entire_file(manifest_path, (const uint8_t*)json, strlen(json));
	free(json);

	size_t written = 0;
	for (size_t i = 0; ok && i < m->slice_count; i++) {
		struct IpfsFractalSlice* s = &m->slices[i];
		if (s->parity_id != NULL && s->parity_id[0] != '\0')
			continue; /* internal node: reassembled from children, not stored separately */
		if (!safe_slice_filename(s->id)) {
			ok = 0;
			break;
		}
		char spath[4300];
		snprintf(spath, sizeof(spath), "%s/%s.bin", slices_dir, s->id);
		if (!write_entire_file(spath, s->data, s->stored_length))
			ok = 0;
		else
			written++;
	}
	if (!ok) {
		fprintf(stderr, "fractal packetize: failed writing slices to %s\n", slices_dir);
		ipfs_fractal_manifest_free(m);
		return 0;
	}
	printf("{\"root_id\":\"%s\",\"total_length\":%llu,\"slices\":%zu,\"leaf_slices\":%zu,\"manifest\":\"%s\"}\n",
	       m->root_id, (unsigned long long)m->total_length, m->slice_count, written, manifest_path);
	ipfs_fractal_manifest_free(m);
	return 1;
}

static int fractal_cli_reconstruct(const char* manifest_path, const char* slices_dir, const char* out_path, int verbose) {
	if (manifest_path == NULL || slices_dir == NULL || out_path == NULL) {
		fprintf(stderr, "usage: c-ipfs fractal reconstruct <manifest.json> --slices <dir> --out <output-file|-> [--verbose]\n");
		return 0;
	}
	uint8_t* jbytes = NULL;
	size_t jlen = 0;
	if (!read_entire_file(manifest_path, &jbytes, &jlen)) {
		fprintf(stderr, "fractal reconstruct: cannot read %s\n", manifest_path);
		return 0;
	}
	char* json = (char*)malloc(jlen + 1);
	if (json == NULL) {
		free(jbytes);
		return 0;
	}
	memcpy(json, jbytes, jlen);
	json[jlen] = '\0';
	free(jbytes);

	struct IpfsFractalManifest* m = NULL;
	if (!ipfs_fractal_manifest_from_json(json, &m)) {
		fprintf(stderr, "fractal reconstruct: invalid manifest %s\n", manifest_path);
		free(json);
		return 0;
	}
	free(json);
	ipfs_fractal_set_verbose(m, verbose);

	size_t loaded = 0;
	for (size_t i = 0; i < m->slice_count; i++) {
		struct IpfsFractalSlice* s = &m->slices[i];
		if (s->parity_id != NULL && s->parity_id[0] != '\0')
			continue;
		if (!safe_slice_filename(s->id))
			continue;
		char spath[4300];
		snprintf(spath, sizeof(spath), "%s/%s.bin", slices_dir, s->id);
		uint8_t* sdata = NULL;
		size_t slen = 0;
		if (read_entire_file(spath, &sdata, &slen)) {
			s->data = sdata;
			s->data_len = slen;
			s->present = 1;
			loaded++;
			if (verbose && (m->slice_count <= 32 || loaded <= 16))
				fprintf(stderr, "fractal:   loaded %-14s %zu bytes from %s\n", s->id, slen, spath);
		}
	}

	int repaired = ipfs_fractal_repair(m);
	struct IpfsFractalSlice* root = ipfs_fractal_find_slice(m, m->root_id);
	size_t present = 0;
	for (size_t i = 0; i < m->slice_count; i++) {
		if (m->slices[i].present)
			present++;
	}
	if (!repaired || root == NULL) {
		fprintf(stderr, "fractal reconstruct: unrecoverable (%zu/%zu slices verified, root incomplete)\n",
		        present, m->slice_count);
		ipfs_fractal_manifest_free(m);
		return 0;
	}
	if (!write_entire_file(out_path, root->data, root->stored_length)) {
		fprintf(stderr, "fractal reconstruct: cannot write %s\n", out_path);
		ipfs_fractal_manifest_free(m);
		return 0;
	}
	printf("{\"repaired\":true,\"total_length\":%llu,\"loaded\":%zu,\"verified\":%zu,\"slices\":%zu}\n",
	       (unsigned long long)m->total_length, loaded, present, m->slice_count);
	ipfs_fractal_manifest_free(m);
	return 1;
}

int ipfs_fractal(int argc, char** argv) {
	const char* positional[3] = {NULL, NULL, NULL};
	int npositional = 0;
	const char* out_dir = NULL;
	const char* slices_dir = NULL;
	const char* out_path = NULL;
	size_t leaf_size = IPFS_FRACTAL_DEFAULT_LEAF_SIZE;
	int verbose = 0;

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--out-dir") == 0 && i + 1 < argc) {
			out_dir = argv[++i];
		} else if (strncmp(argv[i], "--out-dir=", 10) == 0) {
			out_dir = argv[i] + 10;
		} else if (strcmp(argv[i], "--slices") == 0 && i + 1 < argc) {
			slices_dir = argv[++i];
		} else if (strncmp(argv[i], "--slices=", 9) == 0) {
			slices_dir = argv[i] + 9;
		} else if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) {
			out_path = argv[++i];
		} else if (strncmp(argv[i], "--out=", 6) == 0) {
			out_path = argv[i] + 6;
		} else if (strcmp(argv[i], "--leaf-size") == 0 && i + 1 < argc) {
			leaf_size = (size_t)strtoull(argv[++i], NULL, 10);
		} else if (strncmp(argv[i], "--leaf-size=", 12) == 0) {
			leaf_size = (size_t)strtoull(argv[i] + 12, NULL, 10);
		} else if (strcmp(argv[i], "--verbose") == 0 || strcmp(argv[i], "-v") == 0) {
			verbose = 1;
		} else if (argv[i][0] != '-' || strcmp(argv[i], "-") == 0) {
			if (npositional < 3)
				positional[npositional++] = argv[i];
		}
	}

	if (npositional < 2) {
		fprintf(stderr, "Usage: c-ipfs fractal packetize <input-file|-> --out-dir <dir> [--leaf-size <bytes>] [--verbose]\n"
		                "       c-ipfs fractal reconstruct <manifest.json> --slices <dir> --out <output-file|-> [--verbose]\n");
		return 0;
	}
	if (strcmp(positional[1], "packetize") == 0)
		return fractal_cli_packetize(positional[2], out_dir, leaf_size, verbose);
	if (strcmp(positional[1], "reconstruct") == 0)
		return fractal_cli_reconstruct(positional[2], slices_dir, out_path, verbose);
	fprintf(stderr, "fractal: unknown subcommand %s\n", positional[1]);
	return 0;
}
