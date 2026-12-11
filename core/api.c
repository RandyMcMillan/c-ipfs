/**
 * Methods for lightweight/specific HTTP for API communication.
 */
#define _GNU_SOURCE
#define __USE_GNU
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <stdio.h>
#include <arpa/inet.h>
#include <sys/uio.h>

#include <fcntl.h>

#include "libp2p/net/p2pnet.h"
#include "libp2p/os/memstream.h"
#include "libp2p/utils/logger.h"
#include "libp2p/utils/urlencode.h"
#include "ipfs/core/api.h"
#include "ipfs/cid/cid.h"
#include "ipfs/namesys/resolver.h"
#include "ipfs/dnslink/dnslink.h"
#include "ipfs/namesys/namesys.h"
#include "ipfs/importer/exporter.h"
#include "ipfs/merkledag/node.h"
#include "ipfs/blocks/block.h"
#include "ipfs/blocks/blockstore.h"
#include "ipfs/core/http_request.h"

/* Forward declaration from core/api_gzip.c */
int api_handle_post_request(const char* content_encoding, const unsigned char* body, size_t body_len);

//pthread_mutex_t conns_lock;
//int conns_count;

struct ApiContext api_list;

/**
 * Write two strings on one write.
 * @param fd file descriptor to write.
 * @param str1 first string to write.
 * @param str2 second string to write.
 */
size_t write_dual(int fd, char* str1, char* str2) {
	struct iovec iov[2];

	iov[0].iov_base = str1;
	iov[0].iov_len = strlen(str1);
	iov[1].iov_base = str2;
	iov[1].iov_len = strlen(str2);

	return writev(fd, iov, 2);
}

int find_chunk(char* buf, const size_t buf_size, size_t* pos, size_t* size) {
	char* p = NULL;

	*size = strtol(buf, &p, 16);
	if (!p || p < buf || p > (buf + 10)) {
		return 0;
	}
	*pos = (int)(p - buf);
	if (p[0] == '\r' && p[1] == '\n') {
		*pos += 2;
		return 1;
	}
	return 0;
}

int read_chunked(int fd, struct s_request* req, char* already, size_t already_size) {
	char buf[MAX_READ], *p;
	size_t pos, nsize, buf_size = 0, r;

	if (already_size > 0) {
		if (already_size <= sizeof(buf)) {
			memcpy(buf, already, already_size);
			buf_size += already_size;
			already_size = 0;
		} else {
			memcpy(buf, already, sizeof(buf));
			already += sizeof(buf);
			buf_size += sizeof(buf);
			already_size -= sizeof(buf);
		}
	}

	while (buf_size) {
		if (!find_chunk(buf, buf_size, &pos, &nsize)) {
			libp2p_logger_error("api", "fail find_chunk.\n");
			libp2p_logger_error("api", "nsize = %d.\n", nsize);
			return 0;
		}
		if (nsize == 0) {
			break;
		}
		p = realloc(req->buf, req->size + nsize);
		if (!p) {
			libp2p_logger_error("api", "fail realloc.\n");
			return 0;
		}
		req->buf = p;
		req->size += nsize;

	CPCHUNK:
		r = nsize;
		buf_size -= pos;
		if (r > buf_size) {
			r = buf_size;
		}
		memcpy(req->buf + req->body + req->body_size, buf + pos, r);
		req->body_size += r;
		nsize -= r;
		buf_size -= r;
		if (buf_size > 0) {
			memmove(buf, buf + pos + r, buf_size);
		}
		pos = 0;
		if (already_size > 0) {
			r = sizeof(buf) - buf_size;
			if (already_size <= r) {
				memcpy(buf, already, already_size);
				buf_size += already_size;
				already_size = 0;
			} else {
				memcpy(buf, already, r);
				already += r;
				buf_size += r;
				already_size -= r;
			}
		}

		if (socket_read_select4(fd, 5) > 0) {
			r = sizeof(buf) - buf_size;
			r = read(fd, buf + buf_size, r);
			buf_size += r;
			if (r == 0 && nsize == 0) {
				break;
			}

			if (r <= 0) {
				libp2p_logger_error("api", "read fail.\n");
				return 0;
			}
		}

		if (nsize > 0)
			goto CPCHUNK; // still have data to transfer on current chunk.

		if (memcmp(buf, "\r\n", 2) != 0) {
			libp2p_logger_error("api", "fail CRLF.\n");
			return 0;
		}
	}
	return 1;
}

/* Returns Content-Length from the header block, or (size_t)-1 when absent
 * (e.g. raw streams that signal end-of-body by closing the connection). */
static size_t request_content_length(const struct s_request* req) {
	if (req->buf == NULL || req->header < 0 || req->body <= req->header)
		return (size_t)-1;
	const char* end = req->buf + req->body;
	for (const char* h = req->buf + req->header; h < end && *h != '\0';) {
		if (strncasecmp(h, "Content-Length:", 15) == 0)
			return (size_t)strtoul(h + 15, NULL, 10);
		const char* nl = strchr(h, '\n');
		if (nl == NULL || nl >= end)
			break;
		h = nl + 1;
	}
	return (size_t)-1;
}

int read_all(int fd, struct s_request* req, char* already, size_t alread_size) {
	char buf[MAX_READ], *p;
	size_t size = 0;
	size_t expected = request_content_length(req);

	if (alread_size > 0) {
		if (expected != (size_t)-1 && alread_size > expected)
			alread_size = expected;
		p = realloc(req->buf, req->size + alread_size);
		if (!p) {
			return 0;
		}
		req->buf = p;
		req->size += alread_size;
		memcpy(req->buf + req->body + req->body_size, already, alread_size);
		req->body_size += alread_size;
	}
	/* Stop as soon as Content-Length bytes are in hand: a keep-alive client
	 * (curl, reqwest, kubo) does not close the socket after the body, so
	 * waiting for EOF parked every multi-segment POST for 5s in select. */
	while (expected == (size_t)-1 || req->body_size < expected) {
		if (socket_read_select4(fd, 5) <= 0) {
			break;
		}
		size = read(fd, buf, sizeof buf);
		if (size <= 0) {
			break;
		}
		if (expected != (size_t)-1 && size > expected - req->body_size)
			size = expected - req->body_size;
		p = realloc(req->buf, req->size + size);
		if (!p) {
			return 0;
		}
		req->buf = p;
		req->size += size;
		memcpy(req->buf + req->body + req->body_size, buf, size);
		req->body_size += size;
	}
	return expected == (size_t)-1 || req->body_size >= expected;
}

/**
 * Find a token in a string array.
 * @param string array and token string.
 * @returns the pointer after where the token was found or NULL if it fails.
 */
char* str_tok(char* str, char* tok) {
	char* p = strstr(str, tok);
	if (p) {
		p += strlen(tok);
		while (*p == ' ')
			p++;
	}
	return p;
}

/**
 * Find a token in a binary array.
 * @param array, size of array, token and size of token.
 * @returns the pointer after where the token was found or NULL if it fails.
 */
char* bin_tok(char* bin, size_t limit, char* tok, size_t tok_size) {
	if (!bin || !tok || tok_size == 0 || limit < tok_size)
		return NULL;
	char* p = memmem(bin, limit, tok, tok_size);
	if (p) {
		p += tok_size;
	}
	return p;
}

/**
 * Check if header contain a especific value.
 * @param request structure, header name and value to check.
 * @returns the pointer where the value was found or NULL if it fails.
 */
char* header_value_cmp(struct s_request* req, char* header, char* value) {
	char* p = str_tok(req->buf + req->header, header);
	if (p) {
		if (strstart(p, value)) {
			return p;
		}
	}
	return NULL;
}

/**
 * Lookup for boundary at buffer string.
 * @param body buffer string, boundary id, filename and content-type string.
 * @returns the pointer where the multipart start.
 */
char* boundary_find(char* str, char* boundary, char** filename, char** contenttype) {
	char* p = str_tok(str, "--");
	while (p) {
		if (strstart(p, boundary)) {
			/* Parse headers to extract filename and content-type */
			char* hdr_start = p + strlen(boundary);
			while (*hdr_start == '\r' || *hdr_start == '\n')
				hdr_start++;
			char* body = strstr(hdr_start, "\r\n\r\n");
			if (body) {
				*body = '\0';
				if (filename) {
					char* fn = strstr(hdr_start, "filename=\"");
					if (fn) {
						fn += 10;
						char* end = strchr(fn, '"');
						if (end) {
							*end = '\0';
							*filename = fn;
						}
					}
				}
				if (contenttype) {
					char* ct = strstr(hdr_start, "Content-Type:");
					if (ct) {
						ct += 13;
						while (*ct == ' ')
							ct++;
						char* end = strstr(ct, "\r\n");
						if (end)
							*end = '\0';
						*contenttype = ct;
					}
				}
				return body + 4; /* skip CRLF CRLF */
			}
			break;
		}
		p = str_tok(str, "--");
	}
	return NULL;
}

/**
 * Return the size of boundary.
 * @param boundary buffer, boundary id.
 * @returns the size of boundary or 0 if fails.
 */
size_t boundary_size(char* str, char* boundary, size_t limit) {
	if (!str || !boundary || limit < 4)
		return 0;
	size_t blen = strlen(boundary);
	size_t off = 0;
	while (off + 4 <= limit) {
		char* p = bin_tok(str + off, limit - off, "\r\n--", 4);
		if (!p)
			return 0;
		size_t after_off = (size_t)(p - str); /* just past "\r\n--" */
		size_t rem = limit - after_off;
		if (rem >= blen && memcmp(p, boundary, blen) == 0) {
			const char* after = p + blen;
			size_t tail = rem - blen;
			/* closing "\r\n--<b>--\r\n" (or "--" at EOF) or next part "\r\n--<b>\r\n" */
			if ((tail >= 2 && memcmp(after, "--", 2) == 0) ||
			    (tail >= 2 && memcmp(after, "\r\n", 2) == 0)) {
				return after_off - 4;
			}
		}
		off = after_off;
	}
	return 0;
}

struct ApiConnectionParam {
	int index;
	struct IpfsNode* this_node;
};

/**
 * Serve gateway requests for /ipfs/<cid> paths.
 * @param fd the client socket
 * @param path the HTTP path (e.g. "/ipfs/Qm...")
 * @param local_node the IPFS node context
 * @returns 1 on success, 0 on failure
 */

static int api_serve_gateway_internal(int fd, const char* path, const char* query, const char* range, const char* accept, int is_head, int keep_alive, struct IpfsNode* local_node);

int ipfs_core_api_serve_gateway(int fd, const char* path, struct IpfsNode* local_node) {
	return api_serve_gateway_internal(fd, path, NULL, NULL, NULL, 0, 0, local_node);
}

int ipfs_core_api_serve_gateway_ex(int fd, const char* path, const char* query, const char* range, int is_head, struct IpfsNode* local_node) {
	return api_serve_gateway_internal(fd, path, query, range, NULL, is_head, 0, local_node);
}

int ipfs_core_api_serve_gateway_ex2(int fd, const char* path, const char* query, const char* range, int is_head, int keep_alive, struct IpfsNode* local_node) {
	return api_serve_gateway_internal(fd, path, query, range, NULL, is_head, keep_alive, local_node);
}

static const char* gateway_query_value(const char* query, const char* key) {
	if (!query || !key)
		return NULL;
	size_t key_len = strlen(key);
	const char* p = query;
	while (*p) {
		const char* amp = strchr(p, '&');
		size_t len = amp ? (size_t)(amp - p) : strlen(p);
		if (len > key_len && strncasecmp(p, key, key_len) == 0 && p[key_len] == '=') {
			return p + key_len + 1;
		}
		p = amp ? amp + 1 : p + len;
	}
	return NULL;
}

static int api_serve_gateway_internal(int fd, const char* path, const char* query, const char* range, const char* accept, int is_head, int keep_alive, struct IpfsNode* local_node) {
	const char* request_path = path ? path : "";
	const char* conn_hdr = keep_alive ? "keep-alive" : "close";
	char* resolved = NULL;

	if (strncmp(request_path, "/ipfs/", 6) != 0 && strncmp(request_path, "/ipns/", 6) != 0)
		return 0;

	if (strncmp(request_path, "/ipns/", 6) == 0 && local_node) {
		const char* name_start = request_path + 6;
		const char* name_end = strchr(name_start, '/');
		char name[512];
		size_t name_len = name_end ? (size_t)(name_end - name_start) : strlen(name_start);
		if (name_len == 0 || name_len >= sizeof(name))
			return 0;
		memcpy(name, name_start, name_len);
		name[name_len] = '\0';

		if (ipfs_isdomain_is_domain(name)) {
			/* DNSLink resolution for /ipns/<domain>. (dnslink.c uses 0 for success) */
			char* dns_result = NULL;
			if (ipfs_dnslink_resolve(&dns_result, name) != 0) {
				libp2p_logger_error("api", "DNSLink resolution failed for %s\n", name);
				return 0;
			}
			libp2p_logger_info("api", "DNSLink resolved %s -> %s\n", name, dns_result);
			/* the TXT may name an IPNS key (dnslink=/ipns/<peer>) — the
			 * static-TXT pattern where mutability lives in IPNS. One hop. */
			if (dns_result && strncmp(dns_result, "/ipns/", 6) == 0) {
				char* ipns_resolved = NULL;
				if (ipfs_namesys_resolver_resolve(local_node, dns_result, 1, &ipns_resolved) && ipns_resolved != NULL) {
					free(dns_result);
					dns_result = ipns_resolved;
				}
			}
			if (!dns_result || strncmp(dns_result, "/ipfs/", 6) != 0) {
				free(dns_result);
				return 0;
			}
			resolved = dns_result;
			if (name_end) {
				size_t ipfs_len = strlen(resolved);
				size_t suffix_len = strlen(name_end);
				char* joined = malloc(ipfs_len + suffix_len + 1);
				if (!joined) {
					free(resolved);
					return 0;
				}
				memcpy(joined, resolved, ipfs_len);
				strcpy(joined + ipfs_len, name_end);
				free(resolved);
				resolved = joined;
			}
		} else {
			char ipns_path[512];
			if (snprintf(ipns_path, sizeof(ipns_path), "/ipns/%s", name) >= (int)sizeof(ipns_path))
				return 0;
			if (!ipfs_namesys_resolver_resolve(local_node, ipns_path, 1, &resolved))
				return 0;
			if (!resolved || strncmp(resolved, "/ipfs/", 6) != 0) {
				if (resolved)
					free(resolved);
				return 0;
			}
			if (name_end) {
				size_t ipfs_len = strlen(resolved);
				size_t suffix_len = strlen(name_end);
				char* joined = malloc(ipfs_len + suffix_len + 1);
				if (!joined) {
					free(resolved);
					return 0;
				}
				memcpy(joined, resolved, ipfs_len);
				strcpy(joined + ipfs_len, name_end);
				free(resolved);
				resolved = joined;
			}
		}
	}

	const char* root_hash = resolved ? resolved + 6 : request_path + 6;
	if (*root_hash == '\0') {
		if (resolved)
			free(resolved);
		return 0;
	}

	size_t root_hash_len = strcspn(root_hash, "/");
	char root_hash_text[512];
	if (root_hash_len == 0 || root_hash_len >= sizeof(root_hash_text)) {
		if (resolved)
			free(resolved);
		return 0;
	}
	memcpy(root_hash_text, root_hash, root_hash_len);
	root_hash_text[root_hash_len] = '\0';

	struct Cid* root_cid = NULL;
	if (!ipfs_cid_decode_hash_from_base58((unsigned char*)root_hash_text, root_hash_len, &root_cid)) {
		if (resolved)
			free(resolved);
		return 0;
	}

	const char* extra_path = root_hash + root_hash_len;
	while (*extra_path == '/')
		extra_path++;

	int target_version = root_cid->version;
	int target_codec = root_cid->codec;

	/* Raw-leaf CIDs (bafk…): serve the block directly — dag-pb traversal
	 * would misread raw bytes as protobuf links and crash. */
	if (root_cid->codec == CID_RAW && *extra_path == '\0') {
		struct Block* raw_block = NULL;
		if (local_node && local_node->blockstore &&
		    ipfs_blockstore_get(local_node->blockstore->blockstoreContext, root_cid, &raw_block) &&
		    raw_block != NULL) {
			char header[512];
			snprintf(header, sizeof(header),
			         "HTTP/1.1 200 OK\r\n"
			         "Content-Type: application/vnd.ipld.raw\r\n"
			         "Content-Length: %zu\r\n"
			         "Accept-Ranges: bytes\r\n"
			         "Access-Control-Allow-Origin: *\r\n"
			         "Connection: %s\r\n"
			         "\r\n",
			         raw_block->data_length, conn_hdr);
			write_str(fd, header);
			if (!is_head && raw_block->data_length > 0)
				write(fd, raw_block->data, raw_block->data_length);
			ipfs_block_free(raw_block);
			ipfs_cid_free(root_cid);
			if (resolved)
				free(resolved);
			return 1;
		}
		ipfs_cid_free(root_cid);
		if (resolved)
			free(resolved);
		return 0;
	}

	struct HashtableNode* node = NULL;
	if (!ipfs_exporter_get_node(local_node, root_cid->hash, root_cid->hash_length, &node)) {
		ipfs_cid_free(root_cid);
		if (resolved)
			free(resolved);
		return 0;
	}
	ipfs_cid_free(root_cid);

	if (*extra_path) {
		char* cursor = strdup(extra_path);
		if (!cursor) {
			ipfs_hashtable_node_free(node);
			if (resolved)
				free(resolved);
			return 0;
		}
		char* segment = strtok(cursor, "/");
		while (segment && *segment) {
			struct NodeLink* link = node ? node->head_link : NULL;
			struct HashtableNode* child = NULL;
			while (link) {
				if (link->name && strcmp(link->name, segment) == 0 && ipfs_exporter_get_node(local_node, link->hash, link->hash_size, &child)) {
					break;
				}
				link = link->next;
			}
			if (!child) {
				free(cursor);
				if (node)
					ipfs_hashtable_node_free(node);
				if (resolved)
					free(resolved);
				return 0;
			}
			target_version = link->version;
			target_codec = link->codec;
			if (node)
				ipfs_hashtable_node_free(node);
			node = child;
			segment = strtok(NULL, "/");
		}
		free(cursor);
	}

	unsigned char final_b58[512];
	final_b58[0] = '\0';
	ipfs_cid_hash_to_base58(node->hash, node->hash_size, final_b58, sizeof(final_b58));
	if (!final_b58[0]) {
		ipfs_hashtable_node_free(node);
		if (resolved)
			free(resolved);
		return 0;
	}

	struct Cid* final_cid = NULL;
	if (!ipfs_cid_decode_hash_from_base58(final_b58, strlen((const char*)final_b58), &final_cid)) {
		ipfs_hashtable_node_free(node);
		if (resolved)
			free(resolved);
		return 0;
	}

	int is_directory = ipfs_hashtable_node_is_directory(node);

	/* Trustless gateway: ?format=raw serves the raw block. */
	const char* format = gateway_query_value(query, "format");
	int want_raw = format && strcasecmp(format, "raw") == 0;
	if (want_raw && local_node && local_node->blockstore && local_node->blockstore->Get) {
		struct Block* raw_block = NULL;
		if (local_node->blockstore->Get(local_node->blockstore->blockstoreContext, final_cid, &raw_block)) {
			char header[512];
			snprintf(header, sizeof(header),
			         "HTTP/1.1 200 OK\r\n"
			         "Content-Type: application/vnd.ipld.raw\r\n"
			         "Content-Length: %zu\r\n"
			         "Accept-Ranges: bytes\r\n"
			         "Access-Control-Allow-Origin: *\r\n"
			         "Connection: %s\r\n"
			         "\r\n",
			         raw_block->data_length, conn_hdr);
			write_str(fd, header);
			if (!is_head && raw_block->data_length > 0)
				write(fd, raw_block->data, raw_block->data_length);
			ipfs_block_free(raw_block);
			ipfs_cid_free(final_cid);
			ipfs_hashtable_node_free(node);
			if (resolved)
				free(resolved);
			return 1;
		}
	}

	/* Directory semantics: trailing-slash redirect and index.html resolution. */
	int is_index = 0;
	if (is_directory) {
		size_t req_path_len = strlen(request_path);
		if (req_path_len > 0 && request_path[req_path_len - 1] != '/') {
			char location[1024];
			if (snprintf(location, sizeof(location), "%s/", request_path) < (int)sizeof(location)) {
				char header[1152];
				snprintf(header, sizeof(header),
				         "HTTP/1.1 301 Moved Permanently\r\n"
				         "Location: %s\r\n"
				         "Content-Type: text/html; charset=utf-8\r\n"
				         "Content-Length: 0\r\n"
				         "Access-Control-Allow-Origin: *\r\n"
				         "Connection: %s\r\n"
				         "\r\n",
				         location, conn_hdr);
				write_str(fd, header);
				ipfs_cid_free(final_cid);
				ipfs_hashtable_node_free(node);
				if (resolved)
					free(resolved);
				return 1;
			}
		}

		struct NodeLink* link = node->head_link;
		while (link) {
			if (link->name && strcmp(link->name, "index.html") == 0) {
				struct HashtableNode* index_node = NULL;
				if (ipfs_exporter_get_node(local_node, link->hash, link->hash_size, &index_node)) {
					target_version = link->version;
					target_codec = link->codec;
					ipfs_hashtable_node_free(node);
					node = index_node;
					ipfs_cid_free(final_cid);
					final_cid = NULL;
					unsigned char index_b58[512];
					index_b58[0] = '\0';
					ipfs_cid_hash_to_base58(node->hash, node->hash_size, index_b58, sizeof(index_b58));
					if (index_b58[0] &&
					    ipfs_cid_decode_hash_from_base58(index_b58, strlen((const char*)index_b58), &final_cid)) {
						is_directory = 0;
						is_index = 1;
					} else {
						ipfs_hashtable_node_free(node);
						if (resolved)
							free(resolved);
						return 0;
					}
				}
				break;
			}
			link = link->next;
		}
	}

	char* content = NULL;
	size_t content_size = 0;
	int ret = 0;
	if (is_directory) {
		FILE* mem = open_memstream(&content, &content_size);
		if (mem) {
			fprintf(mem, "<html><body><h1>Index of %s</h1><ul>\n", request_path ? request_path : "");
			for (struct NodeLink* link = node ? node->head_link : NULL; link; link = link->next) {
				const char* name = (link->name && link->name[0]) ? link->name : "unnamed";
				fprintf(mem, "<li><a href=\"./%s\">%s</a></li>\n", name, name);
			}
			fprintf(mem, "</ul></body></html>\n");
			fclose(mem);
			ret = content != NULL;
		}
	} else if (target_codec != CID_DAG_PROTOBUF) {
		/* Raw / dag-cbor leaves carry no UnixFS envelope: read the stored
		 * block bytes verbatim instead of content-sniffing them as protobuf. */
		struct Cid raw_cid;
		raw_cid.version = target_version;
		raw_cid.codec = target_codec;
		raw_cid.hash = node->hash;
		raw_cid.hash_length = node->hash_size;
		struct Block* rb = NULL;
		if (local_node && local_node->blockstore &&
		    ipfs_blockstore_get(local_node->blockstore->blockstoreContext, &raw_cid, &rb) && rb != NULL) {
			content = (char*)malloc(rb->data_length > 0 ? rb->data_length : 1);
			if (content != NULL) {
				if (rb->data_length > 0)
					memcpy(content, rb->data, rb->data_length);
				content_size = rb->data_length;
				ret = 1;
			}
			ipfs_block_free(rb);
		}
	} else {
		FILE* mem = open_memstream(&content, &content_size);
		if (mem) {
			ret = ipfs_exporter_object_cat_to_file(local_node, final_cid->hash, final_cid->hash_length, mem);
			fclose(mem);
		}
	}

	if (!ret) {
		if (content)
			free(content);
		ipfs_cid_free(final_cid);
		ipfs_hashtable_node_free(node);
		if (resolved)
			free(resolved);
		return 0;
	}

	const char* content_type = "application/octet-stream";
	if (is_directory || is_index)
		content_type = "text/html; charset=utf-8";
	const char* base_name = strrchr(request_path, '/');
	base_name = base_name ? base_name + 1 : request_path;
	const char* ext = strrchr(base_name, '.');
	if (ext && !is_directory) {
		if (strcasecmp(ext, ".html") == 0 || strcasecmp(ext, ".htm") == 0)
			content_type = "text/html; charset=utf-8";
		else if (strcasecmp(ext, ".css") == 0)
			content_type = "text/css; charset=utf-8";
		else if (strcasecmp(ext, ".js") == 0 || strcasecmp(ext, ".mjs") == 0)
			content_type = "text/javascript; charset=utf-8";
		else if (strcasecmp(ext, ".wasm") == 0)
			content_type = "application/wasm";
		else if (strcasecmp(ext, ".json") == 0 || strcasecmp(ext, ".map") == 0)
			content_type = "application/json; charset=utf-8";
		else if (strcasecmp(ext, ".txt") == 0 || strcasecmp(ext, ".md") == 0)
			content_type = "text/plain; charset=utf-8";
		else if (strcasecmp(ext, ".svg") == 0)
			content_type = "image/svg+xml";
		else if (strcasecmp(ext, ".png") == 0)
			content_type = "image/png";
		else if (strcasecmp(ext, ".jpg") == 0 || strcasecmp(ext, ".jpeg") == 0)
			content_type = "image/jpeg";
		else if (strcasecmp(ext, ".gif") == 0)
			content_type = "image/gif";
		else if (strcasecmp(ext, ".webp") == 0)
			content_type = "image/webp";
		else if (strcasecmp(ext, ".ico") == 0)
			content_type = "image/x-icon";
		else if (strcasecmp(ext, ".woff2") == 0)
			content_type = "font/woff2";
		else if (strcasecmp(ext, ".woff") == 0)
			content_type = "font/woff";
	}

	/* Content-type negotiation via Accept header. */
	if (accept && *accept) {
		if (strstr(accept, "text/html"))
			content_type = "text/html; charset=utf-8";
		else if (strstr(accept, "application/json"))
			content_type = "application/json; charset=utf-8";
		else if (strstr(accept, "text/plain"))
			content_type = "text/plain; charset=utf-8";
		else if (strstr(accept, "text/css"))
			content_type = "text/css; charset=utf-8";
		else if (strstr(accept, "application/javascript"))
			content_type = "application/javascript; charset=utf-8";
	}

	size_t range_start = 0;
	size_t range_end = 0;
	int has_range = 0;
	if (range) {
		const char* p = range;
		if (strncasecmp(p, "bytes=", 6) == 0)
			p += 6;
		while (*p == ' ')
			p++;
		if (*p == '-' && p[1] != '\0') {
			unsigned long long suffix = strtoull(p + 1, (char**)&p, 10);
			if ((*p == '\0' || *p == '\r' || *p == '\n' || *p == ' ' || *p == '\t') && suffix > 0) {
				if (suffix >= content_size) {
					range_start = 0;
				} else {
					range_start = content_size - (size_t)suffix;
				}
				range_end = content_size == 0 ? 0 : (content_size - 1);
				has_range = 1;
			}
		} else {
			char* endptr = NULL;
			unsigned long long start = strtoull(p, &endptr, 10);
			if (endptr != p && *endptr == '-') {
				const char* q = endptr + 1;
				unsigned long long end = 0;
				int valid = 0;

				range_start = (size_t)start;
				if (*q == '\0' || *q == '\r' || *q == '\n' || *q == ' ' || *q == '\t') {
					range_end = (content_size > 0) ? (content_size - 1) : 0;
					valid = 1;
				} else {
					char* range_end_ptr = NULL;
					end = strtoull(q, &range_end_ptr, 10);
					if (range_end_ptr != q && (*range_end_ptr == '\0' || *range_end_ptr == '\r' || *range_end_ptr == '\n' || *range_end_ptr == ' ' || *range_end_ptr == '\t')) {
						range_end = (size_t)end;
						valid = 1;
					}
				}
				if (valid)
					has_range = 1;
			}
		}
	}

	if (has_range && content_size > 0) {
		if (range_start >= content_size || range_end >= content_size || range_start > range_end) {
			free(content);
			ipfs_cid_free(final_cid);
			ipfs_hashtable_node_free(node);
			if (resolved)
				free(resolved);
			write_cstr(fd, HTTP_416);
			return 1;
		}
	}

	size_t response_size = content_size;
	const char* status = "200 OK";
	char range_header[128] = "";
	if (has_range) {
		response_size = range_end - range_start + 1;
		status = "206 Partial Content";
		snprintf(range_header, sizeof(range_header),
		         "Content-Range: bytes %zu-%zu/%zu\r\n", range_start, range_end, content_size);
	}

	char etag[128];
	snprintf(etag, sizeof(etag), "\"%s\"", final_b58);
	char x_ipfs_path[512];
	snprintf(x_ipfs_path, sizeof(x_ipfs_path), "%s", request_path);
	char content_location[512];
	if (resolved) {
		size_t rlen = strlen(resolved);
		const char* suffix = extra_path;
		if (snprintf(content_location, sizeof(content_location), "%s%s%s",
		             resolved, (rlen > 0 && resolved[rlen - 1] == '/' ? "" : "/"), suffix) >= (int)sizeof(content_location))
			content_location[0] = '\0';
	} else {
		snprintf(content_location, sizeof(content_location), "/ipfs/%s%s%s", final_b58,
		         (*extra_path ? "/" : ""), extra_path);
	}

	char header[1024];
	snprintf(header, sizeof(header),
	         "HTTP/1.1 %s\r\n"
	         "Content-Type: %s\r\n"
	         "Content-Length: %zu\r\n"
	         "%s"
	         "Accept-Ranges: bytes\r\n"
	         "Cache-Control: public, max-age=29030400, immutable\r\n"
	         "ETag: %s\r\n"
	         "X-Ipfs-Path: %s\r\n"
	         "X-Ipfs-Roots: %s\r\n"
	         "X-Content-Type-Options: nosniff\r\n"
	         "Access-Control-Allow-Origin: *\r\n"
	         "Connection: %s\r\n"
	         "\r\n",
	         status, content_type, response_size, range_header, etag, x_ipfs_path, final_b58, conn_hdr);
	write_str(fd, header);
	if (!is_head && response_size > 0)
		write(fd, content + range_start, response_size);
	free(content);
	ipfs_cid_free(final_cid);
	ipfs_hashtable_node_free(node);
	if (resolved)
		free(resolved);
	return 1;
}
/***
 * Take an s_request and turn it into an HttpRequest
 * @param req the incoming s_request
 * @returns the resultant HttpRequest or NULL on error
 */
struct HttpRequest* api_build_http_request(struct s_request* req) {
	struct HttpRequest* request = ipfs_core_http_request_new();
	if (request != NULL) {
		char* segs = malloc(strlen(req->buf + req->request) + 1);
		if (segs) {
			strcpy(segs, req->buf + req->request);
			request->command = segs;
			segs = strchr(segs, '/');
			if (segs) {
				*segs++ = '\0';
				request->sub_command = segs; // sub_command can contain another level as filters/add
			}
			if (req->query) {
				segs = libp2p_utils_url_decode(req->buf + req->query);
				if (segs) {
					while (segs) {
						char *value, *name = segs;
						segs = strchr(segs, '&');
						if (segs) { // calc next to split before search for = on another parameter.
							*segs++ = '\0';
						}

						value = strchr(name, '=');
						if (value) {
							*value++ = '\0';
						}
						if (value && (strcmp(name, "arg") == 0)) {
							libp2p_utils_vector_add(request->arguments, strdup(value));
						} else {
							struct HttpParam* hp = ipfs_core_http_param_new();
							if (hp) {
								hp->name = strdup(name);
								hp->value = value ? strdup(value) : NULL;
								libp2p_utils_vector_add(request->params, hp);
							}
						}
					}
					free(segs);
				}
			}
		}
		// Copy multipart boundary content or raw body into request->data.
		// When Content-Type is multipart/form-data, never fall back to the
		// raw MIME envelope (silent payload corruption on parse failure).
		int is_multipart = header_value_cmp(req, "Content-Type:", "multipart/form-data") != NULL;
		if (req->boundary > 0 && req->boundary_size > 0) {
			request->data = (uint8_t*)malloc(req->boundary_size);
			if (request->data) {
				memcpy(request->data, req->buf + req->boundary, req->boundary_size);
				request->data_size = req->boundary_size;
			}
			if (req->filename != NULL)
				request->filename = strdup(req->filename);
		} else if (!is_multipart && req->body_size > 0) {
			request->data = (uint8_t*)malloc(req->body_size);
			if (request->data) {
				memcpy(request->data, req->buf + req->body, req->body_size);
				request->data_size = req->body_size;
			}
		}
	}
	return request;
}

/**
 * Write bytes into chunks.
 * @param socket, buffer array, length
 * @returns 1 when success or 0 if it fails.
 */
int api_send_resp_chunks(int fd, void* buf, size_t size) {
	char head[20];
	size_t s;
	int l;
	int sent_any = 0;
	struct iovec iov[3];

	// will be reused in each write, so defined only once.
	iov[2].iov_base = "\r\n";
	iov[2].iov_len = 2;

	while (size > 0) {
		sent_any = 1;
		s = size > MAX_CHUNK ? MAX_CHUNK : size; // write only MAX_CHUNK at once
		l = snprintf(head, sizeof head, "%x\r\n", (unsigned int)s);
		if (l <= 0)
			return 0; // fail at snprintf

		iov[0].iov_base = head;
		iov[0].iov_len = l; // head length.
		iov[1].iov_base = buf;
		iov[1].iov_len = s;

		buf += s;
		size -= s;

		if (size == 0) { // last chunk
			iov[2].iov_base = "\r\n0\r\n\r\n";
			iov[2].iov_len = 7;
		}
		libp2p_logger_debug("api", "writing chunk block of %d bytes\n", s);
		if (writev(fd, iov, 3) == -1)
			return 0; // fail writing.
	}
	/* Chunked framing REQUIRES the terminal zero-length chunk. Non-empty
	 * bodies get it appended to the last chunk above; an EMPTY body skips
	 * the loop entirely and previously sent nothing — clients saw the
	 * connection close mid-message (CURLE_PARTIAL_FILE) and discarded the
	 * response. */
	if (!sent_any && write(fd, "0\r\n\r\n", 5) != 5)
		return 0;
	return 1;
}

/**
 * Pthread to take care of each client connection.
 * @param ptr an ApiConnectionParam
 * @returns nothing
 */
void* api_connection_thread(void* ptr) {
	int timeout, s, r;
	struct ApiConnectionParam* params = (struct ApiConnectionParam*)ptr;
	char resp[MAX_READ + 1], buf[MAX_READ + 1], *p, *body;
	char client[INET_ADDRSTRLEN];
	struct s_request req;
	int (*read_func)(int, struct s_request*, char*, size_t) = read_all;

	req.buf = NULL; // sanity.

	buf[MAX_READ] = '\0';

	s = params->this_node->api_context->conns[params->index]->socket;
	timeout = params->this_node->api_context->timeout;

	if (socket_read_select4(s, timeout) <= 0) {
		libp2p_logger_error("api", "Client connection timeout.\n");
		goto quit;
	}
	r = read(s, buf, sizeof buf);
	if (r <= 0) {
		// this is a common occurrence, so moved from error to debug
		libp2p_logger_debug("api", "Read from client fail.\n");
		goto quit;
	}
	buf[r] = '\0';

	p = strstr(buf, "\r\n\r\n");

	if (p) {
		body = p + 4;

		req.size = p - buf + 1;
		req.buf = malloc(req.size);
		if (!req.buf) {
			// memory allocation fail.
			libp2p_logger_error("api", "malloc fail.\n");
			write_cstr(s, HTTP_500);
			goto quit;
		}
		memcpy(req.buf, buf, req.size - 1);
		req.buf[req.size - 1] = '\0';

		req.method = 0;
		p = strchr(req.buf + req.method, ' ');
		if (!p) {
			libp2p_logger_error("api", "fail looking for space on method '%s'.\n", req.buf + req.method);
			write_cstr(s, HTTP_400);
			goto quit;
		}
		*p++ = '\0'; // End of method.
		req.path = p - req.buf;
		/* Terminate the path token at its space FIRST, then look for '?'
		 * only inside it: searching the whole buffer hit '?' in header
		 * values (Chromium's "sec-ch-ua-mobile: ?0") and mangled the
		 * path into header territory — 404/400 for every browser. */
		char* sp = strchr(p, ' ');
		if (!sp) {
			libp2p_logger_error("api", "fail looking for space on path '%s'.\n", req.buf + req.path);
			write_cstr(s, HTTP_400);
			goto quit;
		}
		*sp = '\0'; // End of path (or of query, below).
		char* q = strchr(p, '?');
		if (q) {
			*q = '\0';
			req.query = q + 1 - req.buf;
		} else {
			req.query = 0;
		}
		p = sp + 1;
		req.http_ver = p - req.buf;
		p = strchr(req.buf + req.http_ver, '\r');
		if (!p) {
			libp2p_logger_error("api", "fail looking for CR on http_ver '%s'.\n", req.buf + req.http_ver);
			write_cstr(s, HTTP_400);
			goto quit;
		}
		*p++ = '\0'; // End of http version.
		while (*p == '\r' || *p == '\n')
			p++;
		req.header = p - req.buf;
		req.body = req.size;
		req.body_size = 0;

		if (header_value_cmp(&req, "Transfer-Encoding:", "chunked")) {
			read_func = read_chunked;
		}

		/* A bare POST (no Content-Length, not chunked) has NO body: reading
		 * anyway parked every such request in a 5s select before the
		 * handler ever ran — the whole API answered in 5.01s flat. */
		size_t cl_len = request_content_length(&req);
		size_t body_expected = (cl_len == (size_t)-1) ? 0 : cl_len;
		size_t body_buffered = (size_t)(r - (body - buf));
		if (read_func == read_chunked || body_expected > body_buffered) {
			if (!read_func(s, &req, body, body_buffered)) {
				libp2p_logger_error("api", "fail read_func.\n");
				write_cstr(s, HTTP_500);
				goto quit;
			}
		} else if (body_expected > 0 && body_buffered > 0) {
			/* The whole body arrived with the headers in the first read:
			 * adopt it here — read_all never runs for single-segment
			 * requests, silently dropping small POST bodies (multipart
			 * pubsub pub 404s, #49 phase 2). Mirrors read_all's append. */
			size_t adopt = body_buffered < body_expected ? body_buffered : body_expected;
			char* nb = realloc(req.buf, req.size + adopt);
			if (!nb) {
				write_cstr(s, HTTP_500);
				goto quit;
			}
			req.buf = nb;
			memcpy(req.buf + req.body, body, adopt);
			req.size += adopt;
			req.body_size = adopt;
		}

		if (strncmp(req.buf + req.method, "GET", 3) == 0) {
			if (strcmp(req.buf + req.path, "/") == 0 ||
			    strcmp(req.buf + req.path, "/webui") == 0 ||
			    strcmp(req.buf + req.path, "/webui/") == 0) {
				char* redir;
				size_t size = sizeof(HTTP_301) + (sizeof(WEBUI_ADDR) * 2);

				redir = malloc(size);
				if (redir) {
					snprintf(redir, size, HTTP_301, WEBUI_ADDR, WEBUI_ADDR);
					redir[size - 1] = '\0'; // just in case
					write_dual(s, req.buf + req.http_ver, strchr(redir, ' '));
					free(redir);
				} else {
					write_cstr(s, HTTP_500);
				}
			} else if (cstrstart(req.buf + req.path, "/ipfs/")) {
				char* range = header_value_cmp(&req, "Range:", "bytes=");
				if (range && !strstart(range, "bytes="))
					range = NULL;
				char* accept = str_tok(req.buf + req.header, "Accept:");
				const char* query = req.query ? req.buf + req.query : NULL;
				if (!api_serve_gateway_internal(s, req.buf + req.path, query, range, accept, 0, 0, params->this_node)) {
					write_cstr(s, HTTP_404);
				}
			} else if (!cstrstart(req.buf + req.path, API_V0_START)) {
				write_cstr(s, HTTP_404);
			}
			// end of GET
		} else if (strncmp(req.buf + req.method, "HEAD", 4) == 0) {
			if (cstrstart(req.buf + req.path, "/ipfs/")) {
				const char* query = req.query ? req.buf + req.query : NULL;
				char* accept = str_tok(req.buf + req.header, "Accept:");
				if (!api_serve_gateway_internal(s, req.buf + req.path, query, NULL, accept, 1, 0, params->this_node)) {
					write_cstr(s, HTTP_404);
				}
			} else {
				write_cstr(s, HTTP_404);
			}
			// end of HEAD
		} else if (strncmp(req.buf + req.method, "OPTIONS", 7) == 0) {
			write_cstr(s, HTTP_200_OPTIONS);
			// end of OPTIONS
		} else if (strncmp(req.buf + req.method, "POST", 4) == 0) {
			/* Handle gzip-compressed or JSON POST bodies */
			char* content_encoding = header_value_cmp(&req, "Content-Encoding:", "gzip");
			if (content_encoding || header_value_cmp(&req, "Content-Type:", "application/json")) {
				api_handle_post_request(content_encoding ? "gzip" : NULL,
				                        (const unsigned char*)(req.buf + req.body), req.body_size);
			}

			p = header_value_cmp(&req, "Content-Type:", "multipart/form-data;");
			if (p) {
				p = str_tok(p, "boundary=");
				if (p) {
					char *boundary, *l;
					int len;
					if (*p == '"') {
						p++;
						l = strchr(p, '"');
					} else {
						l = p;
						while (*l != '\r' && *l != '\0')
							l++;
					}
					len = l - p;
					boundary = malloc(len + 1);
					if (boundary) {
						memcpy(boundary, p, len);
						boundary[len] = '\0';

						req.filename = NULL;
						p = boundary_find(req.buf + req.body, boundary, &req.filename, NULL);
						if (p) {
							req.boundary_size = boundary_size(p, boundary, req.size - (p - req.buf));
							if (req.boundary_size > 0) {
								req.boundary = p - req.buf;
							}
						}

						free(boundary);
					}
				}
			}

			if (req.boundary > 0) {
				libp2p_logger_debug("api", "boundary index = %d, size = %d\n", req.boundary, req.boundary_size);
			}

			libp2p_logger_debug("api", "method = '%s'\n"
			                           "path = '%s'\n"
			                           "http_ver = '%s'\n"
			                           "header {\n%s\n}\n"
			                           "body_size = %d\n",
			                    req.buf + req.method, req.buf + req.path, req.buf + req.http_ver,
			                    req.buf + req.header, req.body_size);
			// end of POST
		} else {
			// Unexpected???
			libp2p_logger_error("api", "fail unexpected '%s'.\n", req.buf + req.method);
			write_cstr(s, HTTP_500);
		}

		if (cstrstart(req.buf + req.path, API_V0_START)) {
			req.request = req.path + sizeof(API_V0_START) - 1;
			// now do something with the request we have built
			struct HttpRequest* http_request = api_build_http_request(&req);
			if (http_request != NULL) {
				/* #49 phase 2: pubsub/sub streams NDJSON on the socket until
				 * the client goes away; it writes its own headers+chunks. */
				if (ipfs_core_http_pubsub_sub_stream(params->this_node, http_request, s)) {
					ipfs_core_http_request_free(http_request);
					goto quit;
				}
				struct HttpResponse* http_response = NULL;
				if (!ipfs_core_http_request_process(params->this_node, http_request, &http_response)) {
					libp2p_logger_error("api", "ipfs_core_http_request_process returned false.\n");
					// 404
					write_str(s, HTTP_404);
				} else {
					snprintf(resp, MAX_READ + 1, "%s 200 OK\r\n"
					                             "Content-Type: %s\r\n"
					                             "Server: c-ipfs/0.0.0-dev\r\n"
					                             "X-Chunked-Output: 1\r\n"
					                             "Connection: close\r\n"
					                             "Transfer-Encoding: chunked\r\n"
					                             "\r\n",
					         req.buf + req.http_ver, http_response->content_type);
					write_str(s, resp);
					api_send_resp_chunks(s, http_response->bytes, http_response->bytes_size);
					libp2p_logger_debug("api", "resp = {\n%s\n}\n", resp);
				}
				ipfs_core_http_request_free(http_request);
				ipfs_core_http_response_free(http_response);
			} else {
				// uh oh... something went wrong converting to the HttpRequest struct
				libp2p_logger_error("api", "Unable to build HttpRequest struct.\n");
			}
		}
	} else {
		libp2p_logger_error("api", "fail looking for body.\n");
		write_cstr(s, HTTP_400);
	}

quit:
	if (req.buf)
		free(req.buf);
	if (inet_ntop(AF_INET, &(params->this_node->api_context->conns[params->index]->ipv4), client, INET_ADDRSTRLEN) == NULL)
		strcpy(client, "UNKNOW");
	libp2p_logger_debug("api", "Closing client connection %s:%d (%d).\n", client, params->this_node->api_context->conns[params->index]->port, params->index + 1);
	pthread_mutex_lock(&params->this_node->api_context->conns_lock);
	close(s);
	free(params->this_node->api_context->conns[params->index]);
	params->this_node->api_context->conns[params->index] = NULL;
	params->this_node->api_context->conns_count--;
	pthread_mutex_unlock(&params->this_node->api_context->conns_lock);
	free(params);
	return NULL;
}

/**
 * Close all connections stopping respectives pthreads and free allocated memory.
 */
void api_connections_cleanup(struct IpfsNode* local_node) {
	int i;

	pthread_mutex_lock(&local_node->api_context->conns_lock);
	if (local_node->api_context->conns_count > 0 && local_node->api_context->conns) {
		for (i = 0; i < local_node->api_context->max_conns; i++) {
			if (local_node->api_context->conns[i] && local_node->api_context->conns[i]->pthread) {
				pthread_cancel(local_node->api_context->conns[i]->pthread);
				close(local_node->api_context->conns[i]->socket);
				free(local_node->api_context->conns[i]);
				local_node->api_context->conns[i] = NULL;
			}
		}
		local_node->api_context->conns_count = 0;
	}
	if (local_node->api_context->conns) {
		free(local_node->api_context->conns);
		local_node->api_context->conns = NULL;
	}
	pthread_mutex_unlock(&local_node->api_context->conns_lock);
}

/**
 * Pthread to keep in background dealing with client connections.
 * @param ptr is not used.
 * @returns nothing
 */
void* api_listen_thread(void* ptr) {
	int s;
	INT_TYPE i;
	uint32_t ipv4;
	uint16_t port;
	char client[INET_ADDRSTRLEN];
	struct IpfsNode* local_node = (struct IpfsNode*)ptr;

	local_node->api_context->conns_count = 0;

	for (;;) {
		s = socket_accept4(local_node->api_context->socket, &ipv4, &port);
		if (s <= 0) {
			break;
		}
		if (local_node->api_context->conns_count >= local_node->api_context->max_conns) { // limit reached.
			libp2p_logger_error("api", "Limit of connections reached (%d).\n", local_node->api_context->max_conns);
			close(s);
			continue;
		}

		pthread_mutex_lock(&local_node->api_context->conns_lock);
		for (i = 0; i < local_node->api_context->max_conns && local_node->api_context->conns[i]; i++)
			;
		local_node->api_context->conns[i] = malloc(sizeof(struct s_conns));
		if (!local_node->api_context->conns[i]) {
			libp2p_logger_error("api", "Fail to allocate memory to accept connection.\n");
			pthread_mutex_unlock(&local_node->api_context->conns_lock);
			close(s);
			continue;
		}
		if (inet_ntop(AF_INET, &ipv4, client, INET_ADDRSTRLEN) == NULL)
			strcpy(client, "UNKNOW");
		local_node->api_context->conns[i]->socket = s;
		local_node->api_context->conns[i]->ipv4 = ipv4;
		local_node->api_context->conns[i]->port = port;
		// create a struct, which the thread is responsible to destroy
		struct ApiConnectionParam* connection_param = (struct ApiConnectionParam*)malloc(sizeof(struct ApiConnectionParam));
		if (connection_param == NULL) {
			libp2p_logger_error("api", "api_listen_thread: Unable to allocate memory.\n");
			pthread_mutex_unlock(&local_node->api_context->conns_lock);
			close(s);
			continue;
		}
		connection_param->index = i;
		connection_param->this_node = local_node;
		pthread_attr_t conn_attr;
		pthread_attr_init(&conn_attr);
		/* 8MB: /api/v0/add runs the unixfs importer on this thread; the
		 * default secondary-thread stack overflows on large imports */
		pthread_attr_setstacksize(&conn_attr, 8L * 1024L * 1024L);
		if (pthread_create(&(local_node->api_context->conns[i]->pthread), &conn_attr, api_connection_thread, (void*)connection_param)) {
			libp2p_logger_error("api", "Create pthread fail.\n");
			free(local_node->api_context->conns[i]);
			local_node->api_context->conns[i] = NULL;
			local_node->api_context->conns_count--;
			close(s);
		} else {
			local_node->api_context->conns_count++;
		}
		libp2p_logger_debug("api", "API for %s: Accept connection %s:%d (%d/%d), pthread %d.\n", local_node->identity->peer->id, client, port, local_node->api_context->conns_count, local_node->api_context->max_conns, i + 1);
		pthread_mutex_unlock(&local_node->api_context->conns_lock);
	}
	api_connections_cleanup(local_node);
	return NULL;
}

struct ApiContext* api_context_new() {
	struct ApiContext* context = (struct ApiContext*)malloc(sizeof(struct ApiContext));
	if (context != NULL) {
		context->conns = NULL;
		context->conns_count = 0;
		context->ipv4 = 0;
		context->max_conns = 0;
		context->port = 0;
		context->socket = 0;
		context->timeout = 0;
		pthread_mutex_init(&context->conns_lock, NULL);
	}
	return context;
}

/**
 * Start API interface daemon.
 * @param local_node the context
 * @param max_conns.
 * @param timeout time out of client connection.
 * @returns 0 when failure or 1 if success.
 */
int api_start(struct IpfsNode* local_node, int max_conns, int timeout) {
	int s;
	size_t alloc_size = sizeof(void*) * max_conns;

	struct MultiAddress* my_address = multiaddress_new_from_string(local_node->repo->config->addresses->api);
	if (my_address == NULL) {
		libp2p_logger_error("api", "Invalid API multiaddr: %s\n", local_node->repo->config->addresses->api);
		return 0;
	}

	char* ip = NULL;
	if (!multiaddress_get_ip_address(my_address, &ip)) {
		libp2p_logger_error("api", "Unable to extract IP from API multiaddr: %s\n", local_node->repo->config->addresses->api);
		multiaddress_free(my_address);
		return 0;
	}
	int port = multiaddress_get_ip_port(my_address);
	if (port < 0 || port > 65535) {
		libp2p_logger_error("api", "Invalid API port in multiaddr: %s\n", local_node->repo->config->addresses->api);
		free(ip);
		multiaddress_free(my_address);
		return 0;
	}

	local_node->api_context = api_context_new();
	if (local_node->api_context == NULL) {
		multiaddress_free(my_address);
		return 0;
	}

	local_node->api_context->ipv4 = hostname_to_ip(ip); // api is listening only on loopback.
	if (ip != NULL)
		free(ip);
	local_node->api_context->port = port;

	if ((s = socket_listen(socket_tcp4(), &(local_node->api_context->ipv4), &(local_node->api_context->port))) <= 0) {
		libp2p_logger_error("api", "Failed to init API. port: %d\n", port);
		return 0;
	}

	local_node->api_context->socket = s;
	local_node->api_context->max_conns = max_conns;
	local_node->api_context->timeout = timeout;

	local_node->api_context->conns = malloc(alloc_size);
	if (!local_node->api_context->conns) {
		close(s);
		libp2p_logger_error("api", "Error allocating memory.\n");
		return 0;
	}
	memset(local_node->api_context->conns, 0, alloc_size);

	if (pthread_create(&local_node->api_context->api_thread, NULL, api_listen_thread, (void*)local_node)) {
		close(s);
		free(local_node->api_context->conns);
		local_node->api_context->conns = NULL;
		local_node->api_context->api_thread = 0;
		libp2p_logger_error("api", "Error creating thread for API.\n");
		return 0;
	}

	libp2p_logger_info("api", "API server listening on %d.\n", port);
	return 1;
}

/**
 * Stop API.
 * @returns 0 when failure or 1 if success.
 */
int api_stop(struct IpfsNode* local_node) {
	if (local_node->api_context->api_thread == 0)
		return 0;
	// shutdown() wakes accept() on Linux, but on macOS it fails with ENOTCONN
	// for listening sockets. Without close() the listener lingers with a full
	// backlog and later api_running() connect() probes block ~75s on macOS.
	shutdown(local_node->api_context->socket, SHUT_RDWR);
	pthread_cancel(local_node->api_context->api_thread);
	close(local_node->api_context->socket);
	local_node->api_context->socket = -1;

	api_connections_cleanup(local_node);

	local_node->api_context->api_thread = 0;

	return 1;
}
