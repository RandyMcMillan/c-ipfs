/***
 * CAR (Content Addressable aRchive) v1 import/export.
 *
 * Format (https://ipld.io/specs/transport/car/carv1/):
 *   car        := header section*
 *   header     := varint(len) dag-cbor { roots: [CID], version: 1 }
 *   section    := varint(len) ( binary-CID || block-bytes )
 *
 * CAR v2 is detected and rejected. Blocks are stored/fetched through the
 * blockstore using the bare-digest key convention (see ipfs_cid_digest);
 * section CIDs keep their wire form (v1 = full multihash) for output.
 * Only sha2-256 blocks pass blockstore validation; other multihashes
 * fail the import with a clear error.
 */
#ifndef IPFS_CAR_CAR_H
#define IPFS_CAR_CAR_H

#include <stdio.h>
#include <stddef.h>
#include "ipfs/cid/cid.h"
#include "ipfs/repo/fsrepo/fs_repo.h"

/***
 * Import a CAR v1 stream into the repo's blockstore.
 * @param fs_repo the repo
 * @param input the CAR stream (binary)
 * @param roots_out optional: receives a malloc'd array of parsed root CIDs
 *        (free each with ipfs_cid_free, the array with free, or use
 *        ipfs_car_roots_free)
 * @param roots_len optional: number of roots
 * @param blocks_out optional: number of blocks written
 * @returns 1 on success, 0 on failure
 */
int ipfs_car_import(const struct FSRepo* fs_repo, FILE* input, struct Cid*** roots_out,
                    size_t* roots_len, size_t* blocks_out);

/***
 * Export the DAG reachable from root as a CAR v1 stream. Depth-first,
 * preorder, deduplicated. dag-pb links are followed; raw and dag-cbor
 * blocks are section leaves (dag-cbor link traversal not implemented).
 * @param fs_repo the repo
 * @param root the root CID (v0 Qm... or v1 bafy... form)
 * @param output the CAR stream (binary)
 * @param blocks_out optional: number of blocks written
 * @returns 1 on success, 0 on failure (missing block, unsupported codec)
 */
int ipfs_car_export(const struct FSRepo* fs_repo, const struct Cid* root, FILE* output,
                    size_t* blocks_out);

/***
 * Free a roots array returned by ipfs_car_import
 */
void ipfs_car_roots_free(struct Cid** roots, size_t roots_len);

#endif
