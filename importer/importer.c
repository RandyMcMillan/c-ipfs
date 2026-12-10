// these two for strdup
#define _GNU_SOURCE
#define __USE_GNU
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

#include "ipfs/importer/importer.h"
#include "ipfs/merkledag/merkledag.h"
#include "libp2p/os/utils.h"
#include "ipfs/cmd/cli.h"
#include "ipfs/core/ipfs_node.h"
#include "ipfs/core/http_request.h"
#include "ipfs/repo/fsrepo/fs_repo.h"
#include "ipfs/pin/pin.h"
#include "ipfs/repo/init.h"
#include "ipfs/unixfs/unixfs.h"

#define MAX_DATA_SIZE 262144 // 1024 * 256;

/***
 * Imports OS files into the datastore
 */

/***
 * adds a blocksize to the UnixFS structure stored in the data
 * element of a Node
 * @param node the node to work with
 * @param blocksize the blocksize to add
 * @returns true(1) on success
 */
int ipfs_importer_add_filesize_to_data_section(struct HashtableNode* node, size_t bytes_read) {
	// now add to the data section
	struct UnixFS* data_section = NULL;
	if (node->data == NULL) {
		// nothing in data section yet, create new UnixFS
		ipfs_unixfs_new(&data_section);
		data_section->data_type = UNIXFS_FILE;
	} else {
		ipfs_unixfs_protobuf_decode(node->data, node->data_size, &data_section);
	}
	struct UnixFSBlockSizeNode bs;
	bs.block_size = bytes_read;
	ipfs_unixfs_add_blocksize(&bs, data_section);
	data_section->file_size += bytes_read;
	// put the new data back in the data section
	size_t protobuf_size = ipfs_unixfs_protobuf_encode_size(data_section); //delay bytes_size entry
	unsigned char protobuf[protobuf_size];
	ipfs_unixfs_protobuf_encode(data_section, protobuf, protobuf_size, &protobuf_size);
	ipfs_unixfs_free(data_section);
	ipfs_hashtable_node_set_data(node, protobuf, protobuf_size);
	return 1;
}

/**
 * read the next chunk of bytes, create a node, and add a link to the node in the passed-in node
 * @param file the file handle
 * @param node the node to add to
 * @returns number of bytes read
 */
#define TRICKLE_MAX_LINKS 174

/* kubo adds directory entries in lexicographic name order, which fixes the
 * dir node's link order (and therefore its CID); readdir order does not. */

#include "ipfs/importer/ignore.h"

/* #35: ignore rules for the current recursive add. Process-global by
 * design: the CLI adds one tree at a time; library callers that never set
 * rules see NULL and no filtering. Nested per-directory .ipfsignore files
 * (gitignore alignment) form a frame stack: entering a directory that has
 * one pushes its rules (scoped by base_rel), leaving pops; deeper frames
 * override shallower ones, and the base ruleset (global + flag + root
 * .ipfsignore) is consulted last. */
struct import_ignore_frame {
	struct IpfsIgnoreRules* rules;
	struct import_ignore_frame* parent;
};

static struct {
	struct IpfsIgnoreRules* rules;
	char root[512];
	struct import_ignore_frame* top;
} import_ignore_ctx;

/* load global + flag-file + root .ipfsignore rules for this walk */
static void ipfs_import_ignore_begin(const char* walk_root, const char* rules_path, int no_ignore) {
	memset(&import_ignore_ctx, 0, sizeof(import_ignore_ctx));
	if (no_ignore)
		return; /* rules == NULL + root[0] == 0: no filtering, end() is a no-op */
	import_ignore_ctx.rules = ipfs_ignore_rules_new();
	if (import_ignore_ctx.rules == NULL)
		return;
	snprintf(import_ignore_ctx.root, sizeof(import_ignore_ctx.root), "%s", walk_root != NULL ? walk_root : "");
	/* normalize trailing slashes ("./tree/" -> "./tree") so child prefix
	 * checks (dir_full[rl] == '/') still hold; keep filesystem root "/" */
	size_t rlen = strlen(import_ignore_ctx.root);
	while (rlen > 1 && import_ignore_ctx.root[rlen - 1] == '/')
		import_ignore_ctx.root[--rlen] = '\0';
	/* global rules first (lowest precedence: first in last-match-wins);
	 * $HOME wins over getpwuid here so users (and tests) can relocate the
	 * config the way every other dotfile-consuming tool allows */
	const char* home = getenv("HOME");
	if (home == NULL || home[0] == '\0')
		home = os_utils_get_homedir();
	if (home != NULL) {
		char global_path[600];
		snprintf(global_path, sizeof(global_path), "%s/.config/c-ipfs/ignore", home);
		ipfs_ignore_rules_load_file(import_ignore_ctx.rules, global_path, "");
	}
	if (rules_path != NULL)
		ipfs_ignore_rules_load_file(import_ignore_ctx.rules, rules_path, "");
	if (walk_root != NULL) {
		char root_ignore[600];
		snprintf(root_ignore, sizeof(root_ignore), "%s/.ipfsignore", walk_root);
		ipfs_ignore_rules_load_file(import_ignore_ctx.rules, root_ignore, "");
	}
}

static void ipfs_import_ignore_end(void) {
	while (import_ignore_ctx.top != NULL) {
		struct import_ignore_frame* f = import_ignore_ctx.top;
		import_ignore_ctx.top = f->parent;
		ipfs_ignore_rules_free(f->rules);
		free(f);
	}
	ipfs_ignore_rules_free(import_ignore_ctx.rules);
	memset(&import_ignore_ctx, 0, sizeof(import_ignore_ctx));
}

/* entering directory dir_full (under the walk root): push its .ipfsignore
 * when present. The walk root itself is skipped — its file is already in
 * the base ruleset. */
static void ipfs_import_ignore_push(const char* dir_full) {
	size_t rl = strlen(import_ignore_ctx.root);
	if (rl == 0 || strcmp(dir_full, import_ignore_ctx.root) == 0)
		return;
	const char* rel = dir_full;
	if (strncmp(dir_full, import_ignore_ctx.root, rl) == 0 && dir_full[rl] == '/')
		rel = dir_full + rl + 1;
	if (rel == dir_full)
		return; /* outside the walk root */
	while (*rel == '/')
		rel++; /* "root//child" when fileName kept a trailing slash */
	char path[600];
	snprintf(path, sizeof(path), "%s/.ipfsignore", dir_full);
	struct IpfsIgnoreRules* rules = ipfs_ignore_rules_new();
	if (rules == NULL)
		return;
	if (ipfs_ignore_rules_load_file(rules, path, rel) < 0) {
		ipfs_ignore_rules_free(rules);
		return;
	}
	struct import_ignore_frame* f = (struct import_ignore_frame*)calloc(1, sizeof(*f));
	if (f == NULL) {
		ipfs_ignore_rules_free(rules);
		return;
	}
	f->rules = rules;
	f->parent = import_ignore_ctx.top;
	import_ignore_ctx.top = f;
}

static void ipfs_import_ignore_pop(void) {
	struct import_ignore_frame* f = import_ignore_ctx.top;
	if (f == NULL)
		return;
	import_ignore_ctx.top = f->parent;
	ipfs_ignore_rules_free(f->rules);
	free(f);
}

/* 1 when full_path (under the walk root) is ignored */
static int ipfs_import_ignored(const char* full_path, int is_dir) {
	size_t rl = strlen(import_ignore_ctx.root);
	const char* rel = full_path;
	if (rl > 0 && strncmp(full_path, import_ignore_ctx.root, rl) == 0 && full_path[rl] == '/')
		rel = full_path + rl + 1;
	if (rel == full_path)
		return 0; /* outside the walk root */
	while (*rel == '/')
		rel++; /* "root//child" when fileName kept a trailing slash */
	/* deepest rules file with a decision wins (gitignore nested
	 * precedence); the base ruleset (global + flag + root) decides last */
	for (const struct import_ignore_frame* f = import_ignore_ctx.top; f != NULL; f = f->parent) {
		int state = ipfs_ignore_match_state(f->rules, rel, is_dir);
		if (state >= 0)
			return state;
	}
	return ipfs_ignore_match(import_ignore_ctx.rules, rel, is_dir);
}

static struct FileList* ipfs_import_sort_filelist(struct FileList* head) {
	struct FileList* sorted = NULL;
	while (head != NULL) {
		struct FileList* cur = head;
		head = head->next;
		if (sorted == NULL || strcmp(cur->file_name, sorted->file_name) < 0) {
			cur->next = sorted;
			sorted = cur;
		} else {
			struct FileList* p = sorted;
			while (p->next != NULL && strcmp(cur->file_name, p->next->file_name) >= 0)
				p = p->next;
			cur->next = p->next;
			p->next = cur;
		}
	}
	return sorted;
}

/* Exact dag-pb encoded size of a node — the PBLink Tsize contract (kubo
 * sets it to the child block's serialized size; encode_size() over-allocates
 * with per-field slack and must not be used for this). */
/* kubo dir-link Tsize = the child's CUMULATIVE dag size (its block plus all
 * descendants); child links already carry their own correct tsizes. */
static size_t ipfs_import_exact_node_size(struct HashtableNode* node);
static size_t ipfs_import_cumulative_size(struct HashtableNode* node) {
	size_t total = ipfs_import_exact_node_size(node);
	for (struct NodeLink* l = node->head_link; l != NULL; l = l->next)
		total += l->t_size;
	return total;
}
static size_t ipfs_import_exact_node_size(struct HashtableNode* node) {
	size_t cap = ipfs_hashtable_node_protobuf_encode_size(node);
	if (cap == 0)
		return 0;
	unsigned char buf[cap];
	size_t written = 0;
	if (!ipfs_hashtable_node_protobuf_encode(node, buf, cap, &written))
		return 0;
	return written;
}

struct LeafInfo {
	unsigned char* hash;
	size_t hash_size;
	size_t t_size;
	size_t block_size;
	struct LeafInfo* next;
};

static void free_leaf_list(struct LeafInfo* head) {
	while (head != NULL) {
		struct LeafInfo* next = head->next;
		if (head->hash != NULL) free(head->hash);
		free(head);
		head = next;
	}
}

/**
 * Read a chunk from file, create a leaf node, persist it.
 * @returns bytes read (>0 on success, 0 on EOF/error)
 */
static int ipfs_import_create_leaf(FILE* file, struct FSRepo* fs_repo, struct LeafInfo** leaf) {
	unsigned char buffer[MAX_DATA_SIZE];
	size_t bytes_read = fread(buffer, 1, MAX_DATA_SIZE, file);
	if (bytes_read == 0) {
		*leaf = NULL;
		return 0;
	}

	struct UnixFS* new_unixfs = NULL;
	if (ipfs_unixfs_new(&new_unixfs) == 0)
		return 0;
	new_unixfs->data_type = UNIXFS_FILE;
	new_unixfs->file_size = bytes_read;
	if (ipfs_unixfs_add_data(&buffer[0], bytes_read, new_unixfs) == 0) {
		ipfs_unixfs_free(new_unixfs);
		return 0;
	}

	size_t protobuf_size = ipfs_unixfs_protobuf_encode_size(new_unixfs);
	unsigned char protobuf[protobuf_size];
	size_t bytes_written = 0;
	if (ipfs_unixfs_protobuf_encode(new_unixfs, protobuf, protobuf_size, &bytes_written) == 0) {
		ipfs_unixfs_free(new_unixfs);
		return 0;
	}
	ipfs_unixfs_free(new_unixfs);

	struct HashtableNode* new_node = NULL;
	if (ipfs_hashtable_node_new_from_data(protobuf, bytes_written, &new_node) == 0) {
		return 0;
	}

	size_t size_of_node = 0;
	if (ipfs_merkledag_add(new_node, fs_repo, &size_of_node) == 0) {
		ipfs_hashtable_node_free(new_node);
		return 0;
	}

	*leaf = (struct LeafInfo*)malloc(sizeof(struct LeafInfo));
	if (*leaf == NULL) {
		ipfs_hashtable_node_free(new_node);
		return 0;
	}
	(*leaf)->hash = (unsigned char*)malloc(new_node->hash_size);
	if ((*leaf)->hash == NULL) {
		free(*leaf);
		ipfs_hashtable_node_free(new_node);
		return 0;
	}
	memcpy((*leaf)->hash, new_node->hash, new_node->hash_size);
	(*leaf)->hash_size = new_node->hash_size;
	(*leaf)->t_size = ipfs_import_exact_node_size(new_node);
	(*leaf)->block_size = bytes_read;
	(*leaf)->next = NULL;

	ipfs_hashtable_node_free(new_node);
	return (int)bytes_read;
}

/**
 * Build an empty UnixFS File protobuf for intermediate nodes
 */
static int ipfs_import_set_empty_unixfs(struct HashtableNode* node) {
	struct UnixFS* ufs = NULL;
	if (!ipfs_unixfs_new(&ufs))
		return 0;
	ufs->data_type = UNIXFS_FILE;
	size_t sz = ipfs_unixfs_protobuf_encode_size(ufs);
	unsigned char pb[sz];
	size_t wr = 0;
	ipfs_unixfs_protobuf_encode(ufs, pb, sz, &wr);
	ipfs_unixfs_free(ufs);
	ipfs_hashtable_node_set_data(node, pb, wr);
	return 1;
}

/**
 * Import a file using trickle layout
 */
static int ipfs_import_file_trickle(const char* fileName, struct HashtableNode** parent_node, struct FSRepo* fs_repo, size_t* bytes_written, size_t* total_size) {
	FILE* file = fopen(fileName, "rb");
	if (file == NULL)
		return 0;

	struct LeafInfo* first_leaf = NULL;
	struct LeafInfo* last_leaf = NULL;
	int bytes_read = 1;
	size_t file_size = 0;
	int leaf_count = 0;

	while (bytes_read > 0) {
		struct LeafInfo* leaf = NULL;
		bytes_read = ipfs_import_create_leaf(file, fs_repo, &leaf);
		if (bytes_read > 0) {
			leaf_count++;
			if (first_leaf == NULL)
				first_leaf = leaf;
			else
				last_leaf->next = leaf;
			last_leaf = leaf;
			file_size += leaf->block_size;
		} else if (leaf != NULL) {
			free_leaf_list(leaf);
		}
	}
	fclose(file);

	if (first_leaf == NULL) {
		// empty file
		struct UnixFS* empty_unixfs = NULL;
		ipfs_unixfs_new(&empty_unixfs);
		empty_unixfs->data_type = UNIXFS_FILE;
		size_t pb_size = ipfs_unixfs_protobuf_encode_size(empty_unixfs);
		unsigned char pb[pb_size];
		size_t pb_written = 0;
		ipfs_unixfs_protobuf_encode(empty_unixfs, pb, pb_size, &pb_written);
		ipfs_unixfs_free(empty_unixfs);
		ipfs_hashtable_node_new_from_data(pb, pb_written, parent_node);
		ipfs_merkledag_add(*parent_node, fs_repo, bytes_written);
		*total_size = 0;
		return 1;
	}

	if (first_leaf->next == NULL) {
		// single chunk
		struct HashtableNode* leaf_node = NULL;
		if (!ipfs_merkledag_get(first_leaf->hash, first_leaf->hash_size, &leaf_node, fs_repo)) {
			free_leaf_list(first_leaf);
			return 0;
		}
		*parent_node = leaf_node;
		*bytes_written = first_leaf->t_size;
		*total_size = first_leaf->block_size;
		free_leaf_list(first_leaf);
		return 1;
	}

	const int max_links = TRICKLE_MAX_LINKS;
	struct HashtableNode* current_node = NULL;
	if (ipfs_hashtable_node_new(&current_node) == 0) {
		free_leaf_list(first_leaf);
		return 0;
	}

	int link_count = 0;
	struct LeafInfo* current_leaf = first_leaf;
	int loop_iter = 0;

	while (current_leaf != NULL) {
		loop_iter++;
		if (link_count < max_links) {
			struct NodeLink* new_link = NULL;
			if (ipfs_node_link_create(NULL, current_leaf->hash, current_leaf->hash_size, &new_link) == 0) {
				ipfs_hashtable_node_free(current_node);
				free_leaf_list(first_leaf);
				return 0;
			}
			new_link->t_size = current_leaf->t_size;
			if (ipfs_hashtable_node_add_link(current_node, new_link) == 0) {
				ipfs_hashtable_node_free(current_node);
				free_leaf_list(first_leaf);
				return 0;
			}
			link_count++;
			current_leaf = current_leaf->next;
		} else {
			// Persist current node and create a new parent with current as continuation link
			if (!ipfs_import_set_empty_unixfs(current_node)) {
				ipfs_hashtable_node_free(current_node);
				free_leaf_list(first_leaf);
				return 0;
			}
			size_t node_size = 0;
			if (ipfs_merkledag_add(current_node, fs_repo, &node_size) == 0) {
				ipfs_hashtable_node_free(current_node);
				free_leaf_list(first_leaf);
				return 0;
			}

			struct HashtableNode* new_parent = NULL;
			if (ipfs_hashtable_node_new(&new_parent) == 0) {
				ipfs_hashtable_node_free(current_node);
				free_leaf_list(first_leaf);
				return 0;
			}

			struct NodeLink* cont_link = NULL;
			if (ipfs_node_link_create(NULL, current_node->hash, current_node->hash_size, &cont_link) == 0) {
				ipfs_hashtable_node_free(new_parent);
				ipfs_hashtable_node_free(current_node);
				free_leaf_list(first_leaf);
				return 0;
			}
			cont_link->t_size = ipfs_import_exact_node_size(current_node);
			if (ipfs_hashtable_node_add_link(new_parent, cont_link) == 0) {
				ipfs_hashtable_node_free(new_parent);
				ipfs_hashtable_node_free(current_node);
				free_leaf_list(first_leaf);
				return 0;
			}

			ipfs_hashtable_node_free(current_node);
			current_node = new_parent;
			link_count = 1;
		}
	}

	// Set top node's UnixFS data with file_size and blocksizes
	struct UnixFS* top_unixfs = NULL;
	ipfs_unixfs_new(&top_unixfs);
	top_unixfs->data_type = UNIXFS_FILE;
	top_unixfs->file_size = file_size;
	struct LeafInfo* li = first_leaf;
	while (li != NULL) {
		struct UnixFSBlockSizeNode bs;
		bs.block_size = li->block_size;
		bs.next = NULL;
		ipfs_unixfs_add_blocksize(&bs, top_unixfs);
		li = li->next;
	}
	size_t top_pb_size = ipfs_unixfs_protobuf_encode_size(top_unixfs);
	unsigned char top_pb[top_pb_size];
	size_t top_pb_written = 0;
	ipfs_unixfs_protobuf_encode(top_unixfs, top_pb, top_pb_size, &top_pb_written);
	ipfs_unixfs_free(top_unixfs);
	ipfs_hashtable_node_set_data(current_node, top_pb, top_pb_written);

	size_t final_size = 0;
	if (ipfs_merkledag_add(current_node, fs_repo, &final_size) == 0) {
		ipfs_hashtable_node_free(current_node);
		free_leaf_list(first_leaf);
		return 0;
	}

	*parent_node = current_node;
	*bytes_written = final_size;
	*total_size = file_size;
	free_leaf_list(first_leaf);
	return 1;
}

size_t ipfs_import_chunk(FILE* file, struct HashtableNode* parent_node, struct FSRepo* fs_repo, size_t* total_size, size_t* bytes_written) {
	unsigned char buffer[MAX_DATA_SIZE];
	size_t bytes_read = fread(buffer, 1, MAX_DATA_SIZE, file);

	/* EOF with nothing read: do NOT create an empty trailing node — kubo's
	 * chunker ends at the last real chunk, and an empty node changes the DAG
	 * (and CID) of every file whose size is an exact multiple of the chunk
	 * size, and appends a spurious link to every multi-chunk file. */
	if (bytes_read == 0) {
		*bytes_written = 0;
		/* ...but an exact-multiple file reaches EOF with the parent still
		 * unfinalized (every chunk took the link branch): persist the root
		 * now or it is never stored and its hash stays unset. */
		if (parent_node->head_link != NULL && parent_node->hash == NULL) {
			if (parent_node->head_link->next == NULL) {
				/* exactly one full chunk: kubo's root IS the chunk node —
				 * no wrapper. Swap the child's contents into the parent. */
				struct HashtableNode* child = NULL;
				if (!ipfs_merkledag_get(parent_node->head_link->hash, parent_node->head_link->hash_size, &child, fs_repo))
					return 0;
				free(parent_node->data);
				parent_node->data = child->data;
				parent_node->data_size = child->data_size;
				child->data = NULL;
				child->data_size = 0;
				free(parent_node->hash);
				parent_node->hash = child->hash;
				parent_node->hash_size = child->hash_size;
				child->hash = NULL;
				child->hash_size = 0;
				free(parent_node->encoded);
				parent_node->encoded = child->encoded;
				child->encoded = NULL;
				ipfs_node_link_free(parent_node->head_link);
				parent_node->head_link = child->head_link;
				child->head_link = NULL;
				ipfs_hashtable_node_free(child);
				return 0;
			}
			if (!ipfs_merkledag_add(parent_node, fs_repo, bytes_written))
				return 0;
		}
		return 0;
	}

	// structs used by this method
	struct UnixFS* new_unixfs = NULL;
	struct HashtableNode* new_node = NULL;
	struct NodeLink* new_link = NULL;

	// put the file bits into a new UnixFS file
	if (ipfs_unixfs_new(&new_unixfs) == 0)
		return 0;
	new_unixfs->data_type = UNIXFS_FILE;
	new_unixfs->file_size = bytes_read;
	if (ipfs_unixfs_add_data(&buffer[0], bytes_read, new_unixfs) == 0) {
		ipfs_unixfs_free(new_unixfs);
		return 0;
	}
	// protobuf the UnixFS
	size_t protobuf_size = ipfs_unixfs_protobuf_encode_size(new_unixfs);
	if (protobuf_size == 0) {
		ipfs_unixfs_free(new_unixfs);
		return 0;
	}
	unsigned char protobuf[protobuf_size];
	*bytes_written = 0;
	if (ipfs_unixfs_protobuf_encode(new_unixfs, protobuf, protobuf_size, bytes_written) == 0) {
		ipfs_unixfs_free(new_unixfs);
		return 0;
	}

	// we're done with the UnixFS object
	ipfs_unixfs_free(new_unixfs);

	size_t size_of_node = 0;

	// if there is more to read, create a new node.
	if (bytes_read == MAX_DATA_SIZE) {
		// create a new node
		if (ipfs_hashtable_node_new_from_data(protobuf, *bytes_written, &new_node) == 0) {
			return 0;
		}
		// persist
		size_t size_of_node = 0;
		if (ipfs_merkledag_add(new_node, fs_repo, &size_of_node) == 0) {
			ipfs_hashtable_node_free(new_node);
			return 0;
		}

		// put link in parent node
		if (ipfs_node_link_create(NULL, new_node->hash, new_node->hash_size, &new_link) == 0) {
			ipfs_hashtable_node_free(new_node);
			return 0;
		}
		new_link->t_size = ipfs_import_exact_node_size(new_node);
		*total_size += new_link->t_size;
		// NOTE: disposal of this link object happens when the parent is disposed
		if (ipfs_hashtable_node_add_link(parent_node, new_link) == 0) {
			ipfs_hashtable_node_free(new_node);
			return 0;
		}
		ipfs_importer_add_filesize_to_data_section(parent_node, bytes_read);
		ipfs_hashtable_node_free(new_node);
		*bytes_written = size_of_node;
		size_of_node = 0;
	} else {
		// if there are no existing links, put what we pulled from the file into parent_node
		// otherwise, add it as a link
		if (parent_node->head_link == NULL) {
			ipfs_hashtable_node_set_data(parent_node, protobuf, *bytes_written);
		} else {
			// there are existing links. put the data in a new node, save it, then put the link in parent_node
			// create a new node
			if (ipfs_hashtable_node_new_from_data(protobuf, *bytes_written, &new_node) == 0) {
				return 0;
			}
			// persist
			if (ipfs_merkledag_add(new_node, fs_repo, &size_of_node) == 0) {
				ipfs_hashtable_node_free(new_node);
				return 0;
			}

			// put link in parent node
			if (ipfs_node_link_create(NULL, new_node->hash, new_node->hash_size, &new_link) == 0) {
				ipfs_hashtable_node_free(new_node);
				return 0;
			}
			new_link->t_size = ipfs_import_exact_node_size(new_node);
			*total_size += new_link->t_size;
			// NOTE: disposal of this link object happens when the parent is disposed
			if (ipfs_hashtable_node_add_link(parent_node, new_link) == 0) {
				ipfs_hashtable_node_free(new_node);
				return 0;
			}
			ipfs_importer_add_filesize_to_data_section(parent_node, bytes_read);
			ipfs_hashtable_node_free(new_node);
		}
		// persist the main node
		ipfs_merkledag_add(parent_node, fs_repo, bytes_written);
		*bytes_written += size_of_node;
	} // add to parent vs add as link

	return bytes_read;
}

/**
 * Prints to the console the results of a node import
 * @param node the node imported
 * @param file_name the name of the file
 * @returns true(1) if successful, false(0) if couldn't generate the MultiHash to be displayed
 */
int ipfs_import_print_node_results(const struct HashtableNode* node, const char* file_name) {
	// give some results to the user
	int buffer_len = 100;
	unsigned char buffer[buffer_len];
	if (ipfs_cid_hash_to_base58(node->hash, node->hash_size, buffer, buffer_len) == 0) {
		printf("Unable to generate hash for file %s.\n", file_name);
		return 0;
	}
	printf("added %s %s\n", buffer, file_name);
	/* Kubo prints one line per added file. Child links are enumerated only
	 * for DIRECTORIES (named entries); a multi-chunk file's chunk links are
	 * unnamed and were previously echoed as "added <leaf> <file>/(null)"
	 * lines, which fooled tail-based parsers into treating the LAST CHUNK
	 * as the file's CID (2026-12-08: cross-node cats of multi-chunk files
	 * fetched a leaf and returned 189280 of 1500000 bytes). */
	if (node->head_link != NULL) {
		struct NodeLink* link = node->head_link;
		while (link != NULL) {
			if (link->name != NULL) {
				unsigned char link_buffer[buffer_len];
				if (ipfs_cid_hash_to_base58((unsigned char*)link->hash, link->hash_size, link_buffer, buffer_len) != 0) {
					printf("added %s %s/%s\n", link_buffer, file_name, link->name);
				}
			}
			link = link->next;
		}
	}
	return 1;
}


/**
 * Creates a node based on an incoming file or directory
 * NOTE: this can be called recursively for directories
 * NOTE: When this function completes, parent_node will be either:
 * 	1) the complete file, in the case of a small file (<256k-ish)
 * 	2) a node with links to the various pieces of a large file
 * 	3) a node with links to files and directories if 'fileName' is a directory
 * @param root_dir the directory for where to look for the file
 * @param file_name the file (or directory) to import
 * @param parent_node the root node (has links to others in case this is a large file and is split)
 * @param fs_repo the ipfs repository
 * @param bytes_written number of bytes written to disk
 * @param recursive true if we should navigate directories
 * @returns true(1) on success
 */
/* Asynchronous DHT provide job (see ipfs_import_file_with_layout): the
 * importer must not block on announce_nearest round-trips. */
struct import_provide_arg {
	struct IpfsRouting* routing;
	size_t count;
	size_t* lens;
	unsigned char** hashes;
};

static void* import_provide_worker(void* vp) {
	struct import_provide_arg* pa = (struct import_provide_arg*)vp;
	if (pa != NULL) {
		for (size_t i = 0; i < pa->count; i++)
			pa->routing->Provide(pa->routing, pa->hashes[i], pa->lens[i]);
		for (size_t i = 0; i < pa->count; i++)
			free(pa->hashes[i]);
		free(pa->hashes);
		free(pa->lens);
		free(pa);
	}
	return NULL;
}

int ipfs_import_file_with_layout(const char* root_dir, const char* fileName, struct HashtableNode** parent_node, struct IpfsNode* local_node, size_t* bytes_written, int recursive, enum UnixFSLayout layout) {
	/**
	 * NOTE: When this function completes, parent_node will be either:
	 * 1) the complete file, in the case of a small file (<256k-ish)
	 * 2) a node with links to the various pieces of a large file
	 * 3) a node with links to files and directories if 'fileName' is a directory
	 */
	int retVal = 1;
	int bytes_read = MAX_DATA_SIZE;
	size_t total_size = 0;

	if (os_utils_is_directory(fileName)) {
		// calculate the new root_dir
		char* new_root_dir = (char*)root_dir;
		char* path = NULL;
		char* file = NULL;
		os_utils_split_filename(fileName, &path, &file);
		if (root_dir == NULL) {
			new_root_dir = file;
		} else {
			free(path);
			path = malloc(strlen(root_dir) + strlen(file) + 2);
			if (path == NULL) {
				// memory issue
				if (file != NULL)
					free(file);
				return 0;
			}
			os_utils_filepath_join(root_dir, file, path, strlen(root_dir) + strlen(file) + 2);
			new_root_dir = path;
		}
		// initialize parent_node as a directory
		if (ipfs_hashtable_node_create_directory(parent_node) == 0) {
			if (path != NULL)
				free(path);
			if (file != NULL)
				free(file);
			return 0;
		}
		// get list of files (name-sorted: dir link order is CID-significant)
		struct FileList* first = ipfs_import_sort_filelist(os_utils_list_directory(fileName));
		ipfs_import_ignore_push(fileName);
		/* #35: .ipfsignore itself is never added (kubo special-cases it the
		 * way git treats .git), and ignore rules filter the rest */
		{
			struct FileList** pp = &first;
			while (*pp != NULL) {
				size_t fl = strlen(fileName) + strlen((*pp)->file_name) + 2;
				char full[fl];
				snprintf(full, fl, "%s/%s", fileName, (*pp)->file_name);
				int skip = strcmp((*pp)->file_name, ".ipfsignore") == 0 ||
					ipfs_import_ignored(full, os_utils_is_directory(full));
				if (skip) {
					struct FileList* dead = *pp;
					*pp = dead->next;
					free(dead->file_name);
					free(dead);
				} else {
					pp = &(*pp)->next;
				}
			}
		}
		struct FileList* next = first;
		if (recursive) {
			while (next != NULL) {
				// process each file. NOTE: could be an embedded directory
				*bytes_written = 0;
				struct HashtableNode* file_node;
				// put the filename together from fileName, which is the directory, and next->file_name
				// which is a file (or a directory) within the directory we just found.
				size_t filename_len = strlen(fileName) + strlen(next->file_name) + 2;
				char full_file_name[filename_len];
				os_utils_filepath_join(fileName, next->file_name, full_file_name, filename_len);
				// adjust root directory

				if (ipfs_import_file_with_layout(new_root_dir, full_file_name, &file_node, local_node, bytes_written, recursive, layout) == 0) {
					ipfs_import_ignore_pop();
					ipfs_hashtable_node_free(*parent_node);
					os_utils_free_file_list(first);
					if (file != NULL)
						free(file);
					if (path != NULL)
						free (path);
					return 0;
				}
				// Display what was imported
				int len = strlen(next->file_name) + strlen(new_root_dir) + 2;
				char full_path[len];
				os_utils_filepath_join(new_root_dir, next->file_name, full_path, len);
				ipfs_import_print_node_results(file_node, full_path);
				// file_node may be a file, a split file (sharded), or a directory; all are added as links
				// Create link from file_node
				struct NodeLink* file_node_link;
				ipfs_node_link_create(next->file_name, file_node->hash, file_node->hash_size, &file_node_link);
				file_node_link->t_size = ipfs_import_cumulative_size(file_node);
				// add file_node as link to parent_node
				ipfs_hashtable_node_add_link(*parent_node, file_node_link);
				// clean up file_node
				ipfs_hashtable_node_free(file_node);
				// move to next file in list
				next = next->next;
			} // while going through files
		}
		ipfs_import_ignore_pop();
		// save the parent_node (the directory)
		size_t dir_bytes_written;
		ipfs_merkledag_add(*parent_node, local_node->repo, &dir_bytes_written);
		if (file != NULL)
			free(file);
		if (path != NULL)
			free (path);
		os_utils_free_file_list(first);
	} else {
		// process this file
		if (layout == UNIXFS_LAYOUT_TRICKLE) {
			if (!ipfs_import_file_trickle(fileName, parent_node, local_node->repo, bytes_written, &total_size)) {
				return 0;
			}
		} else {
			FILE* file = fopen(fileName, "rb");
			if (file == 0)
				return 0;
			retVal = ipfs_hashtable_node_new(parent_node);
			if (retVal == 0) {
				fclose(file);
				return 0;
			}

			// add all nodes (will be called multiple times for large files)
			while ( bytes_read == MAX_DATA_SIZE) {
				size_t written = 0;
				bytes_read = ipfs_import_chunk(file, *parent_node, local_node->repo, &total_size, &written);
				*bytes_written += written;
			}
			fclose(file);
		}
	}

	/* kubo parity: providing is ASYNCHRONOUS. A blocking DHT announce
	 * inline stalls the importer — and every HTTP add queued behind it —
	 * whenever the DHT round-trip cannot complete (offline daemon, dead
	 * session: yamux_stream_read waits forever). Hand the root + subnode
	 * hashes to a detached worker; the import returns immediately. */
	if (local_node->api_context != NULL && local_node->routing != NULL && local_node->routing->Provide != NULL) {
		struct HashtableNode *htn = *parent_node;
		size_t nlinks = 0;
		for (struct NodeLink* nl = htn->head_link; nl != NULL; nl = nl->next)
			nlinks++;
		struct import_provide_arg* pa = (struct import_provide_arg*)calloc(1, sizeof(*pa));
		if (pa != NULL) {
			pa->routing = local_node->routing;
			pa->count = 1 + nlinks;
			pa->lens = (size_t*)malloc(pa->count * sizeof(size_t));
			pa->hashes = (unsigned char**)malloc(pa->count * sizeof(unsigned char*));
			int ok = pa->lens != NULL && pa->hashes != NULL;
			if (ok) {
				pa->lens[0] = htn->hash_size;
				pa->hashes[0] = (unsigned char*)malloc(htn->hash_size);
				ok = pa->hashes[0] != NULL;
				if (ok)
					memcpy(pa->hashes[0], htn->hash, htn->hash_size);
			}
			size_t idx = 1;
			for (struct NodeLink* nl = htn->head_link; ok && nl != NULL; nl = nl->next) {
				pa->lens[idx] = nl->hash_size;
				pa->hashes[idx] = (unsigned char*)malloc(nl->hash_size);
				ok = pa->hashes[idx] != NULL;
				if (ok)
					memcpy(pa->hashes[idx], nl->hash, nl->hash_size);
				idx++;
			}
			if (ok) {
				pthread_t th;
				if (pthread_create(&th, NULL, import_provide_worker, pa) == 0) {
					pthread_detach(th);
					return 1;
				}
			}
			/* allocation/thread failure: clean up and fall through to
			 * the synchronous path so providing still happens */
			if (pa->hashes != NULL) {
				for (size_t i = 0; i < pa->count; i++)
					free(pa->hashes[i]);
			}
			free(pa->hashes);
			free(pa->lens);
			free(pa);
		}
			local_node->routing->Provide(local_node->routing, htn->hash, htn->hash_size);
		// notify the network of the subnodes too
		struct NodeLink *nl = htn->head_link;
		while (nl != NULL) {
			local_node->routing->Provide(local_node->routing, nl->hash, nl->hash_size);
			nl = nl->next;
		}
	}

	return 1;
}

int ipfs_import_file(const char* root_dir, const char* fileName, struct HashtableNode** parent_node, struct IpfsNode* local_node, size_t* bytes_written, int recursive) {
	return ipfs_import_file_with_layout(root_dir, fileName, parent_node, local_node, bytes_written, recursive, UNIXFS_LAYOUT_BALANCED);
}

/**
 * Pulls list of files from command line parameters
 * @param argc number of command line parameters
 * @param argv command line parameters
 * @returns a FileList linked list of filenames
 */
struct FileList* ipfs_import_get_filelist(struct CliArguments* args) {
	struct FileList* first = NULL;
	struct FileList* last = NULL;

	for (int i = args->verb_index + 1; i < args->argc; i++) {
		if (strcmp(args->argv[i], "add") == 0) {
			continue;
		}
		if (strcmp(args->argv[i], "--ignore-rules-path") == 0) {
			i++; /* skip the value too */
			continue;
		}
		if (args->argv[i][0] == '-' && args->argv[i][1] != '\0') {
			continue; /* -r, -q, --flags are not paths */
		}
		struct FileList* current = (struct FileList*)malloc(sizeof(struct FileList));
		if (current == NULL) {
			return NULL;
		}
		current->next = NULL;
		current->file_name = args->argv[i];
		// now wire it in
		if (first == NULL) {
			first = current;
		}
		if (last != NULL) {
			last->next = current;
		}
		// now set last to current
		last = current;
	}
	return first;
}

/**
 * See if the recursive flag was passed on the command line
 * @param argc number of command line parameters
 * @param argv command line parameters
 * @returns true(1) if -r was passed, false(0) otherwise
 */
int ipfs_import_is_recursive(int argc, char** argv) {
	for(int i = 0; i < argc; i++) {
		if (strcmp(argv[i], "-r") == 0)
			return 1;
	}
	return 0;
}

/**
 * called from the command line to import multiple files or directories
 * @param argc the number of arguments
 * @param argv the arguments
 */
int ipfs_import_files(struct CliArguments* args) {
	/*
	 * Param 0: ipfs
	 * param 1: add
	 * param 2: -r (optional)
	 * param 3: directoryname
	 */
	struct IpfsNode* local_node = NULL;
	char* repo_path = NULL;
	int retVal = 0;
	struct FileList* first = NULL;
	struct FileList* current = NULL;
	char* path = NULL;
	char* filename = NULL;
	struct HashtableNode* directory_entry = NULL;

	int recursive = ipfs_import_is_recursive(args->argc, args->argv);

	const char* ignore_rules_path = NULL;
	int no_ignore = 0;
	for (int i = args->verb_index + 1; i < args->argc; i++) {
		if (strcmp(args->argv[i], "--ignore-rules-path") == 0 && i + 1 < args->argc)
			ignore_rules_path = args->argv[i + 1];
		else if (strncmp(args->argv[i], "--ignore-rules-path=", 20) == 0)
			ignore_rules_path = args->argv[i] + 20;
		else if (strcmp(args->argv[i], "--no-ignore") == 0)
			no_ignore = 1;
	}

	// parse the command line
	first = ipfs_import_get_filelist(args);

	// open the repo
	if (!ipfs_repo_get_directory(args->argc, args->argv, &repo_path)) {
		fprintf(stderr, "Repo does not exist: %s\n", repo_path);
		goto exit;
	}
	if (!ipfs_node_offline_new(repo_path, &local_node)) {
		fprintf(stderr, "Error: unable to open IPFS repo at %s\n", repo_path);
		goto exit;
	}

	/** disabling for the time being
	if (local_node->mode == MODE_API_AVAILABLE) {
		// do this through the API
		struct HttpRequest* request = ipfs_core_http_request_new();
		request->command = "add";
		struct HttpParam* recursive_param = ipfs_core_http_param_new();
		recursive_param->name = strdup("recursive");
		recursive_param->value = strdup((recursive ? "true" : "false"));
		libp2p_utils_vector_add(request->params, recursive_param);
		current = first;
		while (current != NULL) {
			libp2p_utils_vector_add(request->arguments, current->file_name);
			current = current->next;
		}
		uint8_t* result = NULL;
		size_t result_size = 0;
		if (!ipfs_core_http_request_post(local_node, request, &result, &result_size, data, data_size)) {

		}

	} else {
	*/
		// No daemon is running. Do this without using the API
		// import the file(s)
		current = first;
		ipfs_import_ignore_begin(current != NULL ? current->file_name : NULL, ignore_rules_path, no_ignore);
		while (current != NULL) {
			if (current->file_name[0] != '-') { // not a switch
				os_utils_split_filename(current->file_name, &path, &filename);
				size_t bytes_written = 0;
				if (!ipfs_import_file(NULL, current->file_name, &directory_entry, local_node, &bytes_written, recursive))
					goto exit;
				/* kubo parity: add pins by default (offline path; the
				 * daemon path pins in the HTTP add handler). A pin failure
				 * is logged, not fatal. */
				if (!ipfs_pin_add(local_node->repo, directory_entry->hash, directory_entry->hash_size, Recursive))
					fprintf(stderr, "warning: pin failed for the imported root\n");
				ipfs_import_print_node_results(directory_entry, filename);
				// cleanup
				if (path != NULL) {
					free(path);
					path = NULL;
				}
				if (filename != NULL) {
					free(filename);
					filename = NULL;
				}
				if (directory_entry != NULL) {
					ipfs_hashtable_node_free(directory_entry);
					directory_entry = NULL;
				}
			}
			current = current->next;
		}
	// } uncomment this line when the api is up and running with file transfer

	retVal = 1;
	exit:
	ipfs_import_ignore_end();
	if (local_node != NULL)
		ipfs_node_free(local_node);
	// free file list
	current = first;
	while (current != NULL) {
		first = current->next;
		free(current);
		current = first;
	}
	if (path != NULL)
		free(path);
	if (filename != NULL)
		free(filename);
	if (directory_entry != NULL)
		ipfs_hashtable_node_free(directory_entry);
	//if (repo_path != NULL)
	//	free(repo_path);
	return retVal;
}
