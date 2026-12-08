#include <stdio.h>
#include <string.h>
#include <pthread.h>
#include <errno.h>
#include <sys/stat.h>

#include "ipfs/cid/cid.h"
#include "ipfs/core/http_request.h"
#include "ipfs/importer/exporter.h"
#include "ipfs/blocks/block.h"
#include "ipfs/blocks/blockstore.h"
#include "ipfs/merkledag/merkledag.h"
#include "ipfs/merkledag/node.h"
#include "ipfs/repo/fsrepo/fs_repo.h"
#include "ipfs/repo/init.h"
#include "ipfs/core/ipfs_node.h"
#include "libp2p/utils/logger.h"
#include "ipfs/namesys/name.h"
#include "ipfs/repo/fsrepo/jsmn.h"

/**
 * pull objects from ipfs
 */

/***
 * Helper method to retrieve a protobuf'd Node from the router
 * @param local_node the context
 * @param hash the hash to retrieve
 * @param hash_size the length of the hash
 * @param result a place to store the Node
 * @returns true(1) on success, otherwise false(0)
 */
int ipfs_exporter_get_node(struct IpfsNode* local_node, const unsigned char* hash, const size_t hash_size,
		struct HashtableNode** result) {
	unsigned char *buffer = NULL;
	size_t buffer_size = 0;
	int retVal = 0;
	struct KademliaMessage* msg = NULL;
	struct Block* block = NULL;
	struct Cid* cid = NULL;

	if (result == NULL)
		return 0;
	*result = NULL;

	// 1. Try the local blockstore / datastore first.
	if (ipfs_merkledag_get(hash, hash_size, result, local_node->repo)) {
		return 1;
	}

	// 1.5. Raw blocks (CIDv1 raw leaves) fail the dag-pb decode in step 1 —
	// fetch the block bytes and wrap them so cat-style consumers can emit
	// them verbatim. hash may be a bare digest or a sha2-256 multihash.
	if (local_node->repo != NULL) {
		const unsigned char* dg = hash;
		size_t dg_len = hash_size;
		if (hash_size == 34 && hash[0] == 0x12 && hash[1] == 0x20) {
			dg = hash + 2;
			dg_len = 32;
		}
		struct BlockstoreContext bsc;
		bsc.fs_repo = local_node->repo;
		struct Cid lookup;
		lookup.version = 1;
		lookup.codec = CID_RAW;
		lookup.hash = (unsigned char*)dg;
		lookup.hash_length = dg_len;
		struct Block* raw_block = NULL;
		if (ipfs_blockstore_get(&bsc, &lookup, &raw_block) && raw_block != NULL) {
			if (ipfs_hashtable_node_new(result)) {
				(*result)->data = (unsigned char*)malloc(raw_block->data_length > 0 ? raw_block->data_length : 1);
				if ((*result)->data != NULL) {
					memcpy((*result)->data, raw_block->data, raw_block->data_length);
					(*result)->data_size = raw_block->data_length;
					(*result)->hash = (unsigned char*)malloc(dg_len);
					if ((*result)->hash != NULL) {
						memcpy((*result)->hash, dg, dg_len);
						(*result)->hash_size = dg_len;
						ipfs_block_free(raw_block);
						return 1;
					}
				}
				ipfs_hashtable_node_free(*result);
				*result = NULL;
			}
			ipfs_block_free(raw_block);
		}
	}

	// 2. If we are online, ask the network via the Bitswap exchange.
	if (local_node->mode != MODE_OFFLINE && local_node->exchange != NULL && local_node->exchange->GetBlock != NULL) {
		/* The want encoder (ipfs_cid_to_bytes v0 branch) mh_new-wraps
		 * cid->hash — handing it an already-multihashed 34-byte value
		 * double-wraps it into a garbage 36-byte multihash that no provider
		 * will ever answer (the kubo-relay dag-cbor cat timeout). Normalize
		 * to the bare digest first, same convention as the blockstore. */
		const unsigned char* want_hash = hash;
		size_t want_hash_len = hash_size;
		if (want_hash_len == 34 && want_hash != NULL && want_hash[0] == 0x12 && want_hash[1] == 0x20) {
			want_hash += 2;
			want_hash_len = 32;
		}
		cid = ipfs_cid_new(0, (unsigned char*)want_hash, want_hash_len, CID_DAG_PROTOBUF);
		if (cid != NULL && local_node->exchange->GetBlock(local_node->exchange, cid, &block) && block != NULL) {
			if (ipfs_hashtable_node_protobuf_decode(block->data, block->data_length, result)) {
				(*result)->hash_size = hash_size;
				(*result)->hash = (unsigned char*)malloc(hash_size);
				if ((*result)->hash != NULL) {
					memcpy((*result)->hash, hash, hash_size);
					retVal = 1;
				} else {
					ipfs_hashtable_node_free(*result);
					*result = NULL;
				}
			} else if (ipfs_hashtable_node_new(result)) {
				/* fetched block is not dag-pb (dag-cbor etc.): wrap the raw
				 * bytes so cat-style consumers emit them verbatim — the same
				 * treatment step 1.5 gives locally-present raw blocks (the
				 * kubo-relay CI Test 4 dag-cbor cat failed here) */
				(*result)->data = (unsigned char*)malloc(block->data_length > 0 ? block->data_length : 1);
				if ((*result)->data != NULL) {
					memcpy((*result)->data, block->data, block->data_length);
					(*result)->data_size = block->data_length;
					const unsigned char* dg = hash;
					size_t dg_len = hash_size;
					if (hash_size == 34 && hash[0] == 0x12 && hash[1] == 0x20) {
						dg = hash + 2;
						dg_len = 32;
					}
					(*result)->hash = (unsigned char*)malloc(dg_len);
					if ((*result)->hash != NULL) {
						memcpy((*result)->hash, dg, dg_len);
						(*result)->hash_size = dg_len;
						retVal = 1;
					}
				}
				if (!retVal) {
					ipfs_hashtable_node_free(*result);
					*result = NULL;
				}
			}
		}
	}

	// 3. Fall back to the legacy routing/DHT value path (used for IPNS names, etc.).
	if (!retVal && local_node->routing != NULL && local_node->routing->GetValue != NULL) {
		/* A zero-length value cannot be a dag-pb node: protobuf-decode of
		 * empty input false-positives into an "empty" node that the cat
		 * walker emits as a bogus empty 200 (MM 2026-12-08: cat of a
		 * remote-only CID closed 200/0-bytes at the GetBlock timeout). */
		if (local_node->routing->GetValue(local_node->routing, hash, hash_size, (void**)&buffer, &buffer_size) && buffer_size > 0) {
			if (ipfs_hashtable_node_protobuf_decode(buffer, buffer_size, result)) {
				(*result)->hash_size = hash_size;
				(*result)->hash = (unsigned char*)malloc(hash_size);
				if ((*result)->hash != NULL) {
					memcpy((*result)->hash, hash, hash_size);
					retVal = 1;
				} else {
					ipfs_hashtable_node_free(*result);
					*result = NULL;
				}
			}
		}
	}

	if (!retVal) {
		libp2p_logger_debug("exporter", "get_node could not retrieve hash locally or from network.\n");
	}

	if (cid != NULL)
		ipfs_cid_free(cid);
	if (block != NULL)
		ipfs_block_free(block);
	if (buffer != NULL)
		free(buffer);
	if (msg != NULL)
		libp2p_message_free(msg);

	return retVal;
}

/***
 * Get a file by its hash, and write the data to a filestream
 * @param hash the base58 multihash of the cid
 * @param file_descriptor where to write
 * @param local_node the context
 */
int ipfs_exporter_to_filestream(const unsigned char* hash, FILE* file_descriptor, struct IpfsNode* local_node) {

	// convert hash to cid
	struct Cid* cid = NULL;
	if ( ipfs_cid_decode_hash_from_base58(hash, strlen((char*)hash), &cid) == 0) {
		return 0;
	}

	// find block
	struct HashtableNode* read_node = NULL;
	if (!ipfs_exporter_get_node(local_node, cid->hash, cid->hash_length, &read_node)) {
		ipfs_cid_free(cid);
		return 0;
	}

	// no longer need the cid
	ipfs_cid_free(cid);

	if (read_node->head_link == NULL) {
		// convert the node's data into a UnixFS data block
		struct UnixFS* unix_fs;
		ipfs_unixfs_protobuf_decode(read_node->data, read_node->data_size, &unix_fs);
		size_t bytes_written = fwrite(unix_fs->bytes, 1, unix_fs->bytes_size, file_descriptor);
		if (bytes_written != unix_fs->bytes_size) {
			ipfs_hashtable_node_free(read_node);
			ipfs_unixfs_free(unix_fs);
			return 0;
		}
		ipfs_unixfs_free(unix_fs);
	} else {
		struct NodeLink* link = read_node->head_link;
		struct HashtableNode* link_node = NULL;
		while (link != NULL) {
			if ( !ipfs_exporter_get_node(local_node, link->hash, link->hash_size, &link_node)) {
				ipfs_hashtable_node_free(read_node);
				return 0;
			}
			struct UnixFS* unix_fs;
			ipfs_unixfs_protobuf_decode(link_node->data, link_node->data_size, &unix_fs);
			size_t bytes_written = fwrite(unix_fs->bytes, 1, unix_fs->bytes_size, file_descriptor);
			if (bytes_written != unix_fs->bytes_size) {
				ipfs_hashtable_node_free(link_node);
				ipfs_hashtable_node_free(read_node);
				ipfs_unixfs_free(unix_fs);
				return 0;
			}
			ipfs_hashtable_node_free(link_node);
			ipfs_unixfs_free(unix_fs);
			link = link->next;
		}
	}

	if (read_node != NULL)
		ipfs_hashtable_node_free(read_node);

	return 1;
}


/**
 * get a file by its hash, and write the data to a file
 * @param hash the base58 multihash of the cid
 * @param file_name the file name to write to
 * @returns true(1) on success
 */
int ipfs_exporter_to_file(const unsigned char* hash, const char* file_name, struct IpfsNode *local_node) {
	// process blocks
	FILE* file = fopen(file_name, "wb");
	if (file == NULL) {
		return 0;
	}
	int retVal = ipfs_exporter_to_filestream(hash, file, local_node);
	fclose(file);
	return retVal;
}

/**
 * get a file by its hash, and write the data to a file
 * @param hash the base58 multihash of the cid
 * @param file_name the file name to write to
 * @returns true(1) on success
 */
int ipfs_exporter_to_console(const unsigned char* hash, struct IpfsNode *local_node) {
	// convert hash to cid
	struct Cid* cid = NULL;
	if ( ipfs_cid_decode_hash_from_base58(hash, strlen((char*)hash), &cid) == 0) {
		return 0;
	}

	// find block
	struct HashtableNode* read_node = NULL;
	if (!ipfs_exporter_get_node(local_node, cid->hash, cid->hash_length, &read_node)) {
		ipfs_cid_free(cid);
		return 0;
	}

	// no longer need the cid
	ipfs_cid_free(cid);

	// process blocks
	struct NodeLink* link = read_node->head_link;
	printf("{Links:[");
	while (link != NULL) {
		unsigned char b58[100];
		ipfs_cid_hash_to_base58(link->hash, link->hash_size, b58, 100);
		printf("{\"Name\":\"%s\",\"Hash\":\"%s\",\"Size\":%lu}", (link->name != NULL ? link->name : ""), (char*)b58, link->t_size);
		link = link->next;
	}
	printf("],\"Data\":\"");
	for(size_t i = 0LU; i < read_node->data_size; i++) {
		printf("%02x", read_node->data[i]);
	}
	printf("\"}\n");

	if (read_node != NULL)
		ipfs_hashtable_node_free(read_node);

	return 1;
}

/***
 * Called from the command line with ipfs object get [hash].
 * Retrieves the object pointed to by hash, and displays
 * its block data (links and data elements)
 * @param argc number of arguments
 * @param argv arguments
 * @returns true(1) on success
 */
int ipfs_exporter_object_get(int argc, char** argv) {
	char* repo_path = NULL;

	if (!ipfs_repo_get_directory(argc, argv, &repo_path)) {
		fprintf(stderr, "Unable to open repository: %s\n", repo_path);
		return 0;
	}

	struct IpfsNode* local_node = NULL;
	if (!ipfs_node_online_new(repo_path, &local_node))
		return 0;

	// find hash
	int retVal = ipfs_exporter_to_console((unsigned char*)argv[3], local_node);

	ipfs_node_free(local_node);

	return retVal;
}

/**
 * rebuild a file based on this HashtableNode, traversing links
 * @param node the HashtableNode to start with
 * @param local_node the context
 * @param file the filestream to fill
 * @returns true(1) on success, false(0) otherwise
 */
int ipfs_exporter_cat_node(struct HashtableNode* node, struct IpfsNode* local_node, FILE *file) {
	// process this node, then move on to the links

	// build the unixfs; for non-UnixFS blocks (e.g. dag-cbor leaves) emit the
	// raw block bytes instead of failing — kubo's cat is codec-agnostic for
	// leaf blocks.
	struct UnixFS* unix_fs;
	if (!ipfs_unixfs_protobuf_decode(node->data, node->data_size, &unix_fs)) {
		/* Links but no decodable Data and nothing to raw-emit: a directory
		 * or undecodable structure, not file content — kubo errors on
		 * `cat` of a directory. Returning 1 here made the HTTP cat handler
		 * answer 200 with an empty body (MM 2026-12-08). */
		if (node->data_size == 0 && node->head_link != NULL)
			return 0;
		if (node->data_size > 0)
			fwrite(node->data, 1, node->data_size, file);
		return 1;
	}
	for(size_t i = 0LU; i < unix_fs->bytes_size; i++) {
		fprintf(file, "%c", unix_fs->bytes[i]);
	}
	ipfs_unixfs_free(unix_fs);
	// process links
	struct NodeLink* current = node->head_link;
	while (current != NULL) {
		if (current->codec == CID_RAW) {
			/* raw leaf: emit the block bytes verbatim — running them through
			 * the unixfs/protobuf decode can false-positive on arbitrary
			 * content and corrupt the output */
			struct BlockstoreContext bsc;
			bsc.fs_repo = local_node->repo;
			struct Cid lookup;
			lookup.version = 1;
			lookup.codec = CID_RAW;
			lookup.hash = current->hash;
			lookup.hash_length = current->hash_size;
			struct Block* raw_block = NULL;
			if (!ipfs_blockstore_get(&bsc, &lookup, &raw_block) || raw_block == NULL) {
				return 0;
			}
			if (raw_block->data_length > 0)
				fwrite(raw_block->data, 1, raw_block->data_length, file);
			ipfs_block_free(raw_block);
			current = current->next;
			continue;
		}
		// find the node
		struct HashtableNode* child_node = NULL;
		if (!ipfs_exporter_get_node(local_node, current->hash, current->hash_size, &child_node)) {
			return 0;
		}
		ipfs_exporter_cat_node(child_node, local_node, file);
		ipfs_hashtable_node_free(child_node);
		current = current->next;
	}

	return 1;
}

/* CID-aware block fetch: unlike ipfs_exporter_get_node (which builds a
 * v0/dag-pb want and protobuf-decodes the result), this passes the real CID
 * to bitswap — response CIDs must compare equal to the want — and keeps
 * non-dag-pb blocks as raw bytes instead of forcing a UnixFS/protobuf
 * decode. dag-cbor/raw fetches failed on both counts before. */
int ipfs_exporter_get_node_with_cid(struct IpfsNode* local_node, const struct Cid* cid, struct HashtableNode** result) {
	if (local_node == NULL || cid == NULL || result == NULL)
		return 0;
	const unsigned char* dg = NULL;
	size_t dg_len = 0;
	if (!ipfs_cid_digest(cid, &dg, &dg_len))
		return 0;
	*result = NULL;

	if (ipfs_merkledag_get(dg, dg_len, result, local_node->repo))
		return 1;

	if (local_node->mode != MODE_OFFLINE && local_node->exchange != NULL && local_node->exchange->GetBlock != NULL) {
		struct Block* block = NULL;
		if (local_node->exchange->GetBlock(local_node->exchange, (struct Cid*)cid, &block) && block != NULL) {
			int retVal = 0;
			if (cid->codec == CID_DAG_PROTOBUF) {
				if (ipfs_hashtable_node_protobuf_decode(block->data, block->data_length, result)) {
					(*result)->hash_size = dg_len;
					(*result)->hash = (unsigned char*)malloc(dg_len);
					if ((*result)->hash != NULL) {
						memcpy((*result)->hash, dg, dg_len);
						retVal = 1;
					} else {
						ipfs_hashtable_node_free(*result);
						*result = NULL;
					}
				}
			} else {
				*result = (struct HashtableNode*)calloc(1, sizeof(struct HashtableNode));
				if (*result != NULL) {
					(*result)->data = (unsigned char*)malloc(block->data_length > 0 ? block->data_length : 1);
					if ((*result)->data != NULL) {
						memcpy((*result)->data, block->data, block->data_length);
						(*result)->data_size = block->data_length;
						(*result)->hash = (unsigned char*)malloc(dg_len);
						if ((*result)->hash != NULL) {
							memcpy((*result)->hash, dg, dg_len);
							(*result)->hash_size = dg_len;
							retVal = 1;
						}
					}
					if (!retVal) {
						ipfs_hashtable_node_free(*result);
						*result = NULL;
					}
				}
			}
			ipfs_block_free(block);
			return retVal;
		}
	}
	return 0;
}

int ipfs_exporter_object_cat_to_file(struct IpfsNode *local_node, unsigned char* hash, int hash_size, FILE* file) {
	struct HashtableNode* read_node = NULL;

	// find block
	if (!ipfs_exporter_get_node(local_node, hash, hash_size, &read_node)) {
		return 0;
	}

	int retVal = ipfs_exporter_cat_node(read_node, local_node, file);
	ipfs_hashtable_node_free(read_node);
	return retVal;
}

/***
 * Called from the command line with ipfs cat [hash]. Retrieves the object
 * pointed to by hash, and displays its raw block data to the console
 * @param argc number of arguments
 * @param argv arguments
 * @returns true(1) on success
 */
int ipfs_exporter_object_cat(struct CliArguments* args, FILE* output_file) {
	struct IpfsNode *local_node = NULL;
	char* repo_dir = NULL;

	if (!ipfs_repo_get_directory(args->argc, args->argv, &repo_dir)) {
		libp2p_logger_error("exporter", "Unable to open repo: %s\n", repo_dir);
		return 0;
	}

	if (!ipfs_node_offline_new(repo_dir, &local_node)) {
		libp2p_logger_error("exporter", "Unable to create new offline node based on config at %s.\n", repo_dir);
		return 0;
	}

	if (local_node->mode == MODE_API_AVAILABLE) {
		const char ipns_prefix[] = "/ipns/";
		const char ipfs_prefix[] = "/ipfs/";
		char* hash = args->argv[args->verb_index + 1];
		libp2p_logger_debug("exporter", "We're attempting to use the API for this cat of %s.\n", hash);
		if (memcmp(hash, ipfs_prefix, sizeof(ipfs_prefix)-1) == 0) {
			// skip ipfs_prefix;
			hash += sizeof(ipfs_prefix)-1;
		} else if (memcmp(hash, ipns_prefix, sizeof(ipns_prefix)-1) == 0) {
			char *response = NULL;
			size_t response_size;
			if (ipfs_name_resolve(local_node, hash, &response, &response_size) && response && response_size > 0) {
				hash = jsmn_simple_parser(response, response_size, "Path");
				if (!hash) {
					return 0;
				}
			}
		}
		struct HttpRequest* request = ipfs_core_http_request_new();
		char* response = NULL;
		/* the cat endpoint traverses files (multi-chunk) and CID/path
		 * arguments (#40); object/get returned only the root block */
		request->command = "cat";
		request->sub_command = NULL;
		request->arguments = libp2p_utils_vector_new(1);
		libp2p_utils_vector_add(request->arguments, hash);
		size_t response_size = 0;
		int retVal = ipfs_core_http_request_post(local_node, request, &response, &response_size, "", 0);
		if (response != NULL && response_size > 0) {
			fwrite(response, 1, response_size, output_file);
			free(response);
		} else {
			retVal = 0;
		}
		ipfs_core_http_request_free(request);
		return retVal;
	} else {
		libp2p_logger_debug("exporter", "API not available, using direct access.\n");
		const char* arg = args->argv[args->verb_index+1];
		if (strchr(arg, '/') != NULL && strncmp(arg, "/ipfs/", 6) != 0) {
			/* CID/path offline (#40) */
			return ipfs_exporter_cat_path(local_node, arg, output_file);
		}
		if (strncmp(arg, "/ipfs/", 6) == 0 && strchr(arg + 6, '/') != NULL) {
			return ipfs_exporter_cat_path(local_node, arg + 6, output_file);
		}
		struct Cid* cid = NULL;
		if ( ipfs_cid_decode_hash_from_base58((unsigned char*)arg, strlen(arg), &cid) == 0) {
			libp2p_logger_error("exporter", "Unable to decode hash from base58 [%s]\n", arg);
			return 0;
		}

		const unsigned char* digest = NULL;
		size_t digest_len = 0;
		if (!ipfs_cid_digest(cid, &digest, &digest_len)) {
			ipfs_cid_free(cid);
			return 0;
		}
		int retVal = 0;
		if (cid->codec != CID_DAG_PROTOBUF) {
			// non-dag-pb blocks (raw, dag-cbor, …): emit the block bytes directly
			struct BlockstoreContext bsc;
			bsc.fs_repo = local_node->repo;
			struct Cid lookup;
			lookup.version = cid->version;
			lookup.codec = cid->codec;
			lookup.hash = (unsigned char*)digest;
			lookup.hash_length = digest_len;
			struct Block* block = NULL;
			if (ipfs_blockstore_get(&bsc, &lookup, &block) && block != NULL) {
				if (block->data_length > 0)
					fwrite(block->data, 1, block->data_length, output_file);
				ipfs_block_free(block);
				retVal = 1;
			}
		} else {
			retVal = ipfs_exporter_object_cat_to_file(local_node, (unsigned char*)digest, digest_len, output_file);
		}
		ipfs_cid_free(cid);

		return retVal;
	}

	return 0;

}

/* ---- CID/path resolution (#40) ------------------------------------------
 * Shared walker for "CID/seg/seg..." arguments: decodes the head as a CID
 * (the decode helper is multibase-aware — Qm… and bafy…/bafk… both work)
 * and matches each segment against dag-pb link names. A final segment that
 * names a raw leaf (no dag-pb node) is returned as a hash for the caller
 * to serve from the blockstore. */

/* returns 1 (final dag-pb node in *out_node), 2 (final segment is a raw
 * leaf: hash in raw_hash/raw_hash_len, *out_node is the PARENT — caller
 * frees either way), 0 on failure */
static int exporter_walk_path(struct IpfsNode* node, const char* path,
                              struct HashtableNode** out_node,
                              unsigned char* raw_hash, size_t* raw_hash_len) {
	char* copy = strdup(path);
	if (copy == NULL)
		return 0;
	char* segs[64];
	int nsegs = 0;
	for (char* s = strtok(copy, "/"); s != NULL && nsegs < 64; s = strtok(NULL, "/"))
		segs[nsegs++] = s;
	if (nsegs == 0) {
		free(copy);
		return 0;
	}
	struct Cid* cid = NULL;
	if (!ipfs_cid_decode_hash_from_base58((unsigned char*)segs[0], strlen(segs[0]), &cid)) {
		free(copy);
		return 0;
	}
	struct HashtableNode* cur = NULL;
	if (!ipfs_exporter_get_node(node, cid->hash, cid->hash_length, &cur) || cur == NULL) {
		ipfs_cid_free(cid);
		free(copy);
		return 0;
	}
	ipfs_cid_free(cid);
	for (int i = 1; i < nsegs; i++) {
		struct NodeLink* link = cur->head_link;
		while (link != NULL && (link->name == NULL || strcmp(link->name, segs[i]) != 0))
			link = link->next;
		if (link == NULL) {
			ipfs_hashtable_node_free(cur);
			free(copy);
			return 0;
		}
		struct HashtableNode* child = NULL;
		if (ipfs_exporter_get_node(node, link->hash, link->hash_size, &child) && child != NULL) {
			ipfs_hashtable_node_free(cur);
			cur = child;
			continue;
		}
		if (i == nsegs - 1) {
			/* final segment names a raw leaf */
			size_t n = link->hash_size < 64 ? link->hash_size : 64;
			memcpy(raw_hash, link->hash, n);
			*raw_hash_len = n;
			*out_node = cur;
			free(copy);
			return 2;
		}
		ipfs_hashtable_node_free(cur);
		free(copy);
		return 0;
	}
	free(copy);
	*out_node = cur;
	return 1;
}

/* cat "CID/path": traverse to the target and write its bytes to out. */
int ipfs_exporter_cat_path(struct IpfsNode* local_node, const char* path, FILE* out) {
	struct HashtableNode* n = NULL;
	unsigned char raw_hash[64];
	size_t raw_len = 0;
	int rc = exporter_walk_path(local_node, path, &n, raw_hash, &raw_len);
	if (rc == 0)
		return 0;
	int ok = 0;
	if (rc == 2) {
		/* raw leaf: CIDv1(raw, sha256=digest) — same fast path the gateway uses */
		struct BlockstoreContext bsc;
		bsc.fs_repo = local_node->repo;
		struct Cid lookup;
		lookup.version = 1;
		lookup.codec = CID_RAW;
		lookup.hash = raw_hash;
		lookup.hash_length = raw_len;
		struct Block* block = NULL;
		if (ipfs_blockstore_get(&bsc, &lookup, &block) && block != NULL) {
			fwrite(block->data, 1, block->data_length, out);
			ipfs_block_free(block);
			ok = 1;
		}
	} else {
		ok = ipfs_exporter_cat_node(n, local_node, out);
	}
	ipfs_hashtable_node_free(n);
	return ok;
}

/* ls "CID[/path]": kubo-shaped {"Objects":[{Hash,Links:[{Name,Hash,Size}]}]} */
int ipfs_exporter_ls_path(struct IpfsNode* local_node, const char* path, FILE* out) {
	struct HashtableNode* n = NULL;
	unsigned char raw_hash[64];
	size_t raw_len = 0;
	int rc = exporter_walk_path(local_node, path, &n, raw_hash, &raw_len);
	if (rc != 1) {
		if (n != NULL)
			ipfs_hashtable_node_free(n);
		return 0;
	}
	unsigned char b58[128];
	b58[0] = 0;
	ipfs_cid_hash_to_base58(n->hash, n->hash_size, b58, sizeof(b58));
	fprintf(out, "{\"Objects\":[{\"Hash\":\"%s\",\"Links\":[", b58);
	int first = 1;
	for (struct NodeLink* link = n->head_link; link != NULL; link = link->next) {
		unsigned char lb[128];
		lb[0] = 0;
		ipfs_cid_hash_to_base58(link->hash, link->hash_size, lb, sizeof(lb));
		fprintf(out, "%s{\"Name\":\"%s\",\"Hash\":\"%s\",\"Size\":%llu}",
			first ? "" : ",", link->name ? link->name : "", lb,
			(unsigned long long)link->t_size);
		first = 0;
	}
	fprintf(out, "]}]}");
	ipfs_hashtable_node_free(n);
	return 1;
}

/* ---- recursive disk export (`ipfs get`, #45 follow-up) ------------------
 * get.c historically wrote to a file literally named "-o" (its arg scan
 * took argv[hash+2] as the outfile) and could only export single files;
 * a directory root produced a 0-byte file. This exports the tree: file
 * targets write one file, directory targets are recreated under <out>. */

static int exporter_safe_name(const char* name) {
	/* link names come from the DAG — refuse anything that could escape
	 * the target directory */
	return name != NULL && name[0] != 0 && strcmp(name, ".") != 0 &&
		strcmp(name, "..") != 0 && strchr(name, '/') == NULL;
}

static int exporter_export_dir(struct IpfsNode* node, struct HashtableNode* dir, const char* outdir);

static int exporter_export_child(struct IpfsNode* node, struct NodeLink* link, const char* outpath) {
	/* raw leaves go straight to the blockstore — the dag-pb fetch path
	 * treats them as misses and attempts provider discovery (seconds of
	 * network timeout PER FILE; a 419-block webui CAR took 7+ minutes
	 * before this ordering) */
	if (link->codec == CID_RAW) {
		struct BlockstoreContext bsc;
		bsc.fs_repo = node->repo;
		struct Cid lookup;
		lookup.version = 1;
		lookup.codec = CID_RAW;
		lookup.hash = link->hash;
		lookup.hash_length = link->hash_size;
		struct Block* block = NULL;
		if (!ipfs_blockstore_get(&bsc, &lookup, &block) || block == NULL)
			return 0;
		FILE* f = fopen(outpath, "wb");
		if (f == NULL) {
			ipfs_block_free(block);
			return 0;
		}
		if (block->data_length > 0)
			fwrite(block->data, 1, block->data_length, f);
		fclose(f);
		ipfs_block_free(block);
		return 1;
	}
	struct HashtableNode* child = NULL;
	if (!ipfs_exporter_get_node(node, link->hash, link->hash_size, &child) || child == NULL) {
		return 0;
	}
	int ret = 0;
	struct UnixFS* ufs = NULL;
	if (ipfs_unixfs_protobuf_decode(child->data, child->data_size, &ufs) && ufs != NULL) {
		if (ufs->data_type == UNIXFS_DIRECTORY || ufs->data_type == UNIXFS_HAMT_SHARD) {
			ipfs_unixfs_free(ufs);
			ret = exporter_export_dir(node, child, outpath);
		} else if (ufs->data_type == UNIXFS_SYMLINK) {
			fprintf(stderr, "get: skipping symlink %s\n", outpath);
			ipfs_unixfs_free(ufs);
			ret = 1;
		} else {
			ipfs_unixfs_free(ufs);
			FILE* f = fopen(outpath, "wb");
			if (f != NULL) {
				ret = ipfs_exporter_cat_node(child, node, f);
				fclose(f);
			}
		}
	} else {
		/* non-unixfs leaf (dag-cbor etc.): raw block bytes */
		FILE* f = fopen(outpath, "wb");
		if (f != NULL) {
			if (child->data_size > 0)
				fwrite(child->data, 1, child->data_size, f);
			fclose(f);
			ret = 1;
		}
	}
	ipfs_hashtable_node_free(child);
	return ret;
}

static int exporter_export_dir(struct IpfsNode* node, struct HashtableNode* dir, const char* outdir) {
	if (mkdir(outdir, 0755) != 0 && errno != EEXIST) {
		fprintf(stderr, "get: cannot create %s\n", outdir);
		return 0;
	}
	int ret = 1;
	for (struct NodeLink* link = dir->head_link; link != NULL; link = link->next) {
		if (!exporter_safe_name(link->name)) {
			fprintf(stderr, "get: refusing unsafe link name '%s'\n", link->name ? link->name : "(null)");
			ret = 0;
			continue;
		}
		char child_path[1200];
		snprintf(child_path, sizeof(child_path), "%s/%s", outdir, link->name);
		if (!exporter_export_child(node, link, child_path))
			ret = 0;
	}
	return ret;
}

/* `ipfs get <cid>[/path] [-o out]`: file target -> one file at <out>;
 * directory target -> tree recreated under <out>. */
int ipfs_exporter_get_path(struct IpfsNode* local_node, const char* path, const char* out) {
	struct HashtableNode* n = NULL;
	unsigned char raw_hash[64];
	size_t raw_len = 0;
	int rc = exporter_walk_path(local_node, path, &n, raw_hash, &raw_len);
	if (rc == 0)
		return 0;
	if (rc == 2) {
		/* target is a raw leaf: single file from the blockstore */
		struct BlockstoreContext bsc;
		bsc.fs_repo = local_node->repo;
		struct Cid lookup;
		lookup.version = 1;
		lookup.codec = CID_RAW;
		lookup.hash = raw_hash;
		lookup.hash_length = raw_len;
		struct Block* block = NULL;
		if (!ipfs_blockstore_get(&bsc, &lookup, &block) || block == NULL) {
			ipfs_hashtable_node_free(n);
			return 0;
		}
		FILE* f = fopen(out, "wb");
		if (f == NULL) {
			ipfs_block_free(block);
			ipfs_hashtable_node_free(n);
			return 0;
		}
		if (block->data_length > 0)
			fwrite(block->data, 1, block->data_length, f);
		fclose(f);
		ipfs_block_free(block);
		ipfs_hashtable_node_free(n);
		return 1;
	}
	int is_dir = 0;
	struct UnixFS* ufs = NULL;
	if (ipfs_unixfs_protobuf_decode(n->data, n->data_size, &ufs) && ufs != NULL) {
		is_dir = (ufs->data_type == UNIXFS_DIRECTORY || ufs->data_type == UNIXFS_HAMT_SHARD);
		ipfs_unixfs_free(ufs);
	}
	int ret = 0;
	if (is_dir) {
		ret = exporter_export_dir(local_node, n, out);
	} else {
		FILE* f = fopen(out, "wb");
		if (f != NULL) {
			ret = ipfs_exporter_cat_node(n, local_node, f);
			fclose(f);
		}
	}
	ipfs_hashtable_node_free(n);
	return ret;
}

/* `ipfs ls <cid>[/path]` (#40): kubo-shaped link listing via the API when a
 * daemon is up, otherwise straight from the local repo. */
int ipfs_cli_ls(struct CliArguments* args, FILE* output_file) {
	const char* arg = args->argv[args->verb_index + 1];
	if (arg == NULL) {
		fprintf(stderr, "usage: ipfs ls <cid>[/path]\n");
		return 0;
	}
	if (strncmp(arg, "/ipfs/", 6) == 0)
		arg += 6;
	char* repo_dir = NULL;
	if (!ipfs_repo_get_directory(args->argc, args->argv, &repo_dir)) {
		libp2p_logger_error("exporter", "Unable to open repo: %s\n", repo_dir);
		return 0;
	}
	struct IpfsNode* local_node = NULL;
	if (!ipfs_node_offline_new(repo_dir, &local_node)) {
		libp2p_logger_error("exporter", "Unable to create node for repo %s.\n", repo_dir);
		return 0;
	}
	int retVal = 0;
	if (local_node->mode == MODE_API_AVAILABLE) {
		struct HttpRequest* request = ipfs_core_http_request_new();
		char* response = NULL;
		size_t response_size = 0;
		request->command = "ls";
		request->sub_command = NULL;
		request->arguments = libp2p_utils_vector_new(1);
		libp2p_utils_vector_add(request->arguments, (void*)arg);
		if (ipfs_core_http_request_post(local_node, request, &response, &response_size, "", 0) &&
		    response != NULL && response_size > 0) {
			fwrite(response, 1, response_size, output_file);
			fputc('\n', output_file);
			free(response);
			retVal = 1;
		}
		ipfs_core_http_request_free(request);
	} else {
		retVal = ipfs_exporter_ls_path(local_node, arg, output_file);
		if (retVal)
			fputc('\n', output_file);
	}
	ipfs_node_free(local_node);
	return retVal;
}
