#ifndef IPFS_IPLD_FRACTAL_H
#define IPFS_IPLD_FRACTAL_H

#include <stddef.h>
#include <stdint.h>

#define IPFS_FRACTAL_VERSION 1u
#define IPFS_FRACTAL_DEFAULT_LEAF_SIZE 65536u
#define IPFS_FRACTAL_MIN_LEAF_SIZE 64u
#define IPFS_FRACTAL_MAX_LEAF_SIZE (16u * 1024u * 1024u)
#define IPFS_FRACTAL_MAX_SLICES 1000000u

enum IpfsFractalSliceKind {
	IPFS_FRACTAL_LEAF = 0,
	IPFS_FRACTAL_PARITY = 1
};

struct IpfsFractalSlice {
	char* id;
	int kind;
	uint64_t offset;
	uint64_t length;
	uint64_t stored_length;
	uint8_t sha256[32];
	char* left_id;
	char* right_id;
	char* parity_id;
	uint8_t* data;
	size_t data_len;
	int present;
};

struct IpfsFractalManifest {
	uint32_t version;
	char* alg;
	uint64_t total_length;
	uint64_t leaf_size;
	char* root_id;
	size_t slice_count;
	struct IpfsFractalSlice* slices;
	int verbose;
};

/* Enable/disable human-readable tree and repair tracing on stderr. Enabling
 * on an already-built or parsed manifest immediately dumps its tree. */
void ipfs_fractal_set_verbose(struct IpfsFractalManifest* m, int verbose);

/* Packetize a payload into a post-order binary XOR-parity tree (children
 * precede parents in slices[]; slices[slice_count - 1] is the root).
 * Returns 1 on success (caller frees with ipfs_fractal_manifest_free), 0 on
 * invalid argument or allocation failure. */
int ipfs_fractal_packetize(const uint8_t* data, size_t len, size_t leaf_size,
                           struct IpfsFractalManifest** out);

/* Verify present slices (dropping mangled bytes), then rebuild any missing
 * slice in a {left, right, parity} group when the other two are verified.
 * Returns 1 when the root payload is recovered and verified, 0 otherwise. */
int ipfs_fractal_repair(struct IpfsFractalManifest* m);

/* Compact JSON manifest round-trip (jsmn-backed parser). */
int ipfs_fractal_manifest_to_json(const struct IpfsFractalManifest* m, char** out_json);
int ipfs_fractal_manifest_from_json(const char* json, struct IpfsFractalManifest** out);

struct IpfsFractalSlice* ipfs_fractal_find_slice(struct IpfsFractalManifest* m, const char* id);
void ipfs_fractal_manifest_free(struct IpfsFractalManifest* m);

#endif
