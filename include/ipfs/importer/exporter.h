#pragma once

#include "ipfs/cmd/cli.h"
#include "ipfs/core/ipfs_node.h"

/**
 * Pull bytes from the hashtable
 */

/**
 * get a file by its hash, and write the data to a file
 * @param hash the base58 multihash of the cid
 * @param file_name the file name to write to
 * @returns true(1) on success
 */
int ipfs_exporter_to_file(const unsigned char* hash, const char* file_name, struct IpfsNode* local_node);

/***
 * Retrieve a protobuf'd Node from the router
 * @param local_node the context
 * @param hash the hash to retrieve
 * @param hash_size the length of the hash
 * @param result a place to store the Node
 * @returns true(1) on success, otherwise false(0)
 */
int ipfs_exporter_get_node(struct IpfsNode* local_node, const unsigned char* hash, const size_t hash_size, struct HashtableNode** result);
/* CID-aware fetch: real CID to bitswap (response matching works for v1) and
 * raw bytes kept for non-dag-pb codecs. */
struct Cid;
int ipfs_exporter_get_node_with_cid(struct IpfsNode* local_node, const struct Cid* cid, struct HashtableNode** result);

int ipfs_exporter_object_get(int argc, char** argv);

/***
 * Called from the command line with ipfs cat [hash]. Retrieves the object pointed to by hash, and displays its block data (links and data elements)
 * @param argc number of arguments
 * @param argv arguments
 * @param output_file where to stream the results
 * @returns true(1) on success
 */
int ipfs_exporter_object_cat(struct CliArguments* args, FILE* output_file);

/**
 * Retrieves the object pointed to by hash and displays the raw data
 * @param local_node the local node
 * @param hash the hash to use
 * @param hash_size the length of the hash
 * @param file the file descrptor to write to
 * @returns true(1) on success, false(0) otherwise
 */
int ipfs_exporter_object_cat_to_file(struct IpfsNode *local_node, unsigned char* hash, int hash_size, FILE* file);

/**
 * rebuild a file from a base58 CID string into an open filestream
 * @param hash the base58-encoded CID (as produced by ipfs_cid_hash_to_base58)
 * @param file_descriptor the filestream to fill
 * @param local_node the context
 * @returns true(1) on success, false(0) otherwise
 */
int ipfs_exporter_to_filestream(const unsigned char* hash, FILE* file_descriptor, struct IpfsNode* local_node);

/**
 * cat/ls with "CID/path" arguments (#40): traverses dag-pb link names from
 * the head CID (multibase-aware); a final raw-leaf segment is served
 * straight from the blockstore. ls emits kubo-shaped
 * {"Objects":[{Hash,Links:[{Name,Hash,Size}]}]}.
 */
int ipfs_exporter_cat_path(struct IpfsNode* local_node, const char* path, FILE* out);
int ipfs_exporter_ls_path(struct IpfsNode* local_node, const char* path, FILE* out);
/* recursive disk export: file target -> one file at <out>, directory target
 * -> tree recreated under <out> (kubo `ipfs get -o` semantics) */
int ipfs_exporter_get_path(struct IpfsNode* local_node, const char* path, const char* out);

/** `ipfs ls <cid>[/path]` CLI entry (API when a daemon is up, else local). */
int ipfs_cli_ls(struct CliArguments* args, FILE* output_file);

/**
 * rebuild a file based on this HashtableNode, traversing links
 * @param node the HashtableNode to start with
 * @param local_node the context
 * @param file the filestream to fill
 * @returns true(1) on success, false(0) otherwise
 */
int ipfs_exporter_cat_node(struct HashtableNode* node, struct IpfsNode* local_node, FILE *file);
