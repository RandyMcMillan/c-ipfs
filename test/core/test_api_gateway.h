#include "../test_helper.h"
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <sys/socket.h>
#include <fcntl.h>

#include "ipfs/core/api.h"
#include "ipfs/core/ipfs_node.h"
#include "ipfs/importer/importer.h"
#include "ipfs/merkledag/merkledag.h"
#include "ipfs/namesys/publisher.h"
#include "ipfs/dnslink/dnslink.h"
#include "ipfs/cid/cid.h"

static char* test_dnslink_expected_path = NULL;

static int test_dnslink_mock_lookup(char*** txt, char* name) {
	(void)name;
	if (!test_dnslink_expected_path)
		return 1;
	char* record = malloc(strlen(test_dnslink_expected_path) + 10);
	if (!record)
		return 1;
	sprintf(record, "dnslink=%s", test_dnslink_expected_path);
	*txt = calloc(2, sizeof(char*));
	if (!*txt) {
		free(record);
		return 1;
	}
	(*txt)[0] = record;
	(*txt)[1] = NULL;
	return 0;
}

int test_api_gateway_cat(void) {
	const char* ipfs_path = "./tmp/test_api_gateway";
	{
		char cmd[512];
		snprintf(cmd, sizeof(cmd), "rm -rf %s", ipfs_path);
		system(cmd);
	}

	const char* src = "./tmp/test_api_gateway_src.txt";
	FILE* f = fopen(src, "w");
	if (!f)
		return 0;
	fputs("gateway-content", f);
	fclose(f);

	char* peer_id = NULL;
	if (!drop_and_build_repository_without_bootstrap(ipfs_path, 0, &peer_id)) {
		fprintf(stderr, "DROP FAIL\n");
		return 0;
	}
	if (peer_id)
		free(peer_id);

	struct IpfsNode* local_node = NULL;
	if (!ipfs_node_offline_new(ipfs_path, &local_node)) {
		fprintf(stderr, "OFFLINE FAIL\n");
		return 0;
	}
	size_t bytes_written = 0;
	struct HashtableNode* node = NULL;
	ipfs_import_file(NULL, src, &node, local_node, &bytes_written, 0);
	if (!node) {
		ipfs_node_free(local_node);
		return 0;
	}

	char hash[256] = "";
	ipfs_cid_hash_to_base58(node->hash, node->hash_size, (unsigned char*)hash, 256);

	char path[320] = "";
	snprintf(path, sizeof(path), "/ipfs/%s", hash);

	int sv[2];
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
		ipfs_hashtable_node_free(node);
		ipfs_node_free(local_node);
		return 0;
	}

	int ret = ipfs_core_api_serve_gateway(sv[1], path, local_node);

	close(sv[1]);
	shutdown(sv[0], SHUT_WR);

	char buf[4096] = "";
	size_t total = 0;
	for (;;) {
		if (total >= sizeof(buf) - 1)
			break;
		ssize_t n = read(sv[0], buf + total, sizeof(buf) - 1 - total);
		if (n <= 0)
			break;
		total += (size_t)n;
	}
	close(sv[0]);

	int ok = 0;
	if (ret && strstr(buf, "HTTP/1.1 200 OK") && strstr(buf, "gateway-content")) {
		ok = 1;
	}

	ipfs_hashtable_node_free(node);
	ipfs_node_free(local_node);
	return ok;
}


int test_api_gateway_ipns(void) {
	const char* ipfs_path = "./tmp/test_api_gateway_ipns";
	{
		char cmd[512];
		snprintf(cmd, sizeof(cmd), "rm -rf %s", ipfs_path);
		system(cmd);
	}

	const char* src = "./tmp/test_api_gateway_ipns_src.txt";
	FILE* f = fopen(src, "w");
	if (!f)
		return 0;
	fputs("gateway-ipns-content", f);
	fclose(f);

	char* peer_id = NULL;
	if (!drop_and_build_repository_without_bootstrap(ipfs_path, 0, &peer_id)) {
		fprintf(stderr, "DROP FAIL\n");
		if (peer_id)
			free(peer_id);
		return 0;
	}
	if (!peer_id || strlen(peer_id) == 0) {
		if (peer_id)
			free(peer_id);
		return 0;
	}

	struct IpfsNode* local_node = NULL;
	if (!ipfs_node_offline_new(ipfs_path, &local_node)) {
		fprintf(stderr, "OFFLINE FAIL\n");
		free(peer_id);
		return 0;
	}
	size_t bytes_written = 0;
	struct HashtableNode* node = NULL;
	ipfs_import_file(NULL, src, &node, local_node, &bytes_written, 0);
	if (!node) {
		ipfs_node_free(local_node);
		free(peer_id);
		return 0;
	}
	char hash[256] = "";
	ipfs_cid_hash_to_base58(node->hash, node->hash_size, (unsigned char*)hash, 256);
	ipfs_hashtable_node_free(node);

	char path_prefix[640];
	snprintf(path_prefix, sizeof(path_prefix), "/ipfs/%s", hash);
	if (!ipfs_namesys_publisher_publish(local_node, path_prefix)) {
		fprintf(stderr, "PUBLISH FAIL\n");
		ipfs_node_free(local_node);
		free(peer_id);
		return 0;
	}

	char gateway_path[512];
	snprintf(gateway_path, sizeof(gateway_path), "/ipns/%s", peer_id);

	int sv[2];
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
		ipfs_node_free(local_node);
		free(peer_id);
		return 0;
	}

	int ret = ipfs_core_api_serve_gateway(sv[1], gateway_path, local_node);
	close(sv[1]);
	shutdown(sv[0], SHUT_WR);

	char buf[4096] = "";
	size_t total = 0;
	for (;;) {
		if (total >= sizeof(buf) - 1)
			break;
		ssize_t n = read(sv[0], buf + total, sizeof(buf) - 1 - total);
		if (n <= 0)
			break;
		total += (size_t)n;
	}
	close(sv[0]);

	ipfs_node_free(local_node);
	free(peer_id);

	int ok = ret && strstr(buf, "HTTP/1.1 200 OK") && strstr(buf, "gateway-ipns-content");
	return ok;
}

int test_api_gateway_directory_redirect(void) {
	const char* ipfs_path = "./tmp/test_api_gateway_dir_redirect";
	{
		char cmd[512];
		snprintf(cmd, sizeof(cmd), "rm -rf %s", ipfs_path);
		system(cmd);
	}

	const char* src_dir = "./tmp/test_api_gateway_dir_redirect_src";
	{
		char cmd[512];
		snprintf(cmd, sizeof(cmd), "rm -rf %s && mkdir -p %s", src_dir, src_dir);
		system(cmd);
		char file_path[512];
		snprintf(file_path, sizeof(file_path), "%s/file.txt", src_dir);
		FILE* f = fopen(file_path, "w");
		if (!f)
			return 0;
		fputs("directory-file-content", f);
		fclose(f);
	}

	char* peer_id = NULL;
	if (!drop_and_build_repository_without_bootstrap(ipfs_path, 0, &peer_id)) {
		fprintf(stderr, "DROP FAIL\n");
		return 0;
	}
	if (peer_id)
		free(peer_id);

	struct IpfsNode* local_node = NULL;
	if (!ipfs_node_offline_new(ipfs_path, &local_node)) {
		fprintf(stderr, "OFFLINE FAIL\n");
		return 0;
	}
	size_t bytes_written = 0;
	struct HashtableNode* node = NULL;
	ipfs_import_file(NULL, src_dir, &node, local_node, &bytes_written, 1);
	if (!node) {
		ipfs_node_free(local_node);
		return 0;
	}

	char hash[256] = "";
	ipfs_cid_hash_to_base58(node->hash, node->hash_size, (unsigned char*)hash, 256);
	ipfs_hashtable_node_free(node);

	char path[320] = "";
	snprintf(path, sizeof(path), "/ipfs/%s", hash);

	int sv[2];
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
		ipfs_node_free(local_node);
		return 0;
	}

	int ret = ipfs_core_api_serve_gateway(sv[1], path, local_node);
	close(sv[1]);
	shutdown(sv[0], SHUT_WR);

	char buf[4096] = "";
	size_t total = 0;
	for (;;) {
		if (total >= sizeof(buf) - 1)
			break;
		ssize_t n = read(sv[0], buf + total, sizeof(buf) - 1 - total);
		if (n <= 0)
			break;
		total += (size_t)n;
	}
	close(sv[0]);

	int ok = 0;
	if (ret && strstr(buf, "HTTP/1.1 301") && strstr(buf, "Moved Permanently")) {
		char expected[340];
		snprintf(expected, sizeof(expected), "Location: %s/", path);
		if (strstr(buf, expected)) {
			ok = 1;
		}
	}

	ipfs_node_free(local_node);
	return ok;
}

int test_api_gateway_directory_index(void) {
	const char* ipfs_path = "./tmp/test_api_gateway_dir_index";
	{
		char cmd[512];
		snprintf(cmd, sizeof(cmd), "rm -rf %s", ipfs_path);
		system(cmd);
	}

	const char* src_dir = "./tmp/test_api_gateway_dir_index_src";
	{
		char cmd[512];
		snprintf(cmd, sizeof(cmd), "rm -rf %s && mkdir -p %s", src_dir, src_dir);
		system(cmd);
		char index_path[512];
		snprintf(index_path, sizeof(index_path), "%s/index.html", src_dir);
		FILE* f = fopen(index_path, "w");
		if (!f)
			return 0;
		fputs("<h1>index-html-content</h1>", f);
		fclose(f);
	}

	char* peer_id = NULL;
	if (!drop_and_build_repository_without_bootstrap(ipfs_path, 0, &peer_id)) {
		fprintf(stderr, "DROP FAIL\n");
		return 0;
	}
	if (peer_id)
		free(peer_id);

	struct IpfsNode* local_node = NULL;
	if (!ipfs_node_offline_new(ipfs_path, &local_node)) {
		fprintf(stderr, "OFFLINE FAIL\n");
		return 0;
	}
	size_t bytes_written = 0;
	struct HashtableNode* node = NULL;
	ipfs_import_file(NULL, src_dir, &node, local_node, &bytes_written, 1);
	if (!node) {
		ipfs_node_free(local_node);
		return 0;
	}

	char hash[256] = "";
	ipfs_cid_hash_to_base58(node->hash, node->hash_size, (unsigned char*)hash, 256);
	ipfs_hashtable_node_free(node);

	char path[340] = "";
	snprintf(path, sizeof(path), "/ipfs/%s/", hash);

	int sv[2];
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
		ipfs_node_free(local_node);
		return 0;
	}

	int ret = ipfs_core_api_serve_gateway(sv[1], path, local_node);
	close(sv[1]);
	shutdown(sv[0], SHUT_WR);

	char buf[4096] = "";
	size_t total = 0;
	for (;;) {
		if (total >= sizeof(buf) - 1)
			break;
		ssize_t n = read(sv[0], buf + total, sizeof(buf) - 1 - total);
		if (n <= 0)
			break;
		total += (size_t)n;
	}
	close(sv[0]);

	int ok = ret && strstr(buf, "HTTP/1.1 200 OK") && strstr(buf, "index-html-content");

	ipfs_node_free(local_node);
	return ok;
}

static int gw_fetch(struct IpfsNode* node, const char* path, int is_head, char* buf, size_t cap) {
	int sv[2];
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		return 0;
	int ret = ipfs_core_api_serve_gateway_ex(sv[1], path, NULL, NULL, is_head, node);
	close(sv[1]);
	shutdown(sv[0], SHUT_WR);
	size_t total = 0;
	while (total < cap - 1) {
		ssize_t n = read(sv[0], buf + total, cap - 1 - total);
		if (n <= 0)
			break;
		total += (size_t)n;
	}
	buf[total] = '\0';
	close(sv[0]);
	return ret;
}

int test_api_gateway_raw_module_mime_and_bytes(void) {
	const char* ipfs_path = "./tmp/test_api_gateway_raw_mod";
	system("rm -rf ./tmp/test_api_gateway_raw_mod");
	char* peer_id = NULL;
	if (!drop_and_build_repository_without_bootstrap(ipfs_path, 0, &peer_id))
		return 0;
	if (peer_id)
		free(peer_id);
	struct IpfsNode* local_node = NULL;
	if (!ipfs_node_offline_new(ipfs_path, &local_node))
		return 0;

	const char* js_body = "<!doctype html>\nimport { x } from './x.mjs';\nexport default x;\n";
	const unsigned char wasm_body[] = {0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00};
	const char* names[3] = {"index.html", "app.mjs", "mod.wasm"};
	const unsigned char* bodies[3] = {(const unsigned char*)js_body, (const unsigned char*)js_body, wasm_body};
	const size_t lens[3] = {strlen(js_body), strlen(js_body), sizeof(wasm_body)};

	struct HashtableNode* dir = NULL;
	int ok = ipfs_hashtable_node_create_directory(&dir);
	for (int i = 0; ok && i < 3; i++) {
		unsigned char digest[32];
		if (!libp2p_crypto_hashing_sha256(bodies[i], lens[i], digest)) {
			ok = 0;
			break;
		}
		struct Cid raw_cid;
		raw_cid.version = 1;
		raw_cid.codec = CID_RAW;
		raw_cid.hash = digest;
		raw_cid.hash_length = 32;
		struct Block blk;
		blk.cid = &raw_cid;
		blk.data = (unsigned char*)bodies[i];
		blk.data_length = lens[i];
		size_t written = 0;
		if (!ipfs_blockstore_put(local_node->blockstore->blockstoreContext, &blk, &written)) {
			ok = 0;
			break;
		}
		struct NodeLink* l = NULL;
		if (!ipfs_node_link_new(&l)) {
			ok = 0;
			break;
		}
		l->name = strdup(names[i]);
		l->hash = malloc(32);
		memcpy(l->hash, digest, 32);
		l->hash_size = 32;
		l->t_size = lens[i];
		l->version = 1;
		l->codec = CID_RAW;
		ok = ipfs_hashtable_node_add_link(dir, l);
	}
	size_t dw = 0;
	if (ok)
		ok = ipfs_merkledag_add(dir, local_node->repo, &dw);
	char dir_b58[256] = "";
	if (ok)
		ok = ipfs_cid_hash_to_base58(dir->hash, dir->hash_size, (unsigned char*)dir_b58, sizeof(dir_b58));
	if (dir)
		ipfs_hashtable_node_free(dir);
	if (!ok) {
		ipfs_node_free(local_node);
		return 0;
	}

	char buf[8192];
	char path[512];
	snprintf(path, sizeof(path), "/ipfs/%s/app.mjs", dir_b58);
	ok = gw_fetch(local_node, path, 0, buf, sizeof(buf));
	char* body = strstr(buf, "\r\n\r\n");
	ok = ok && strstr(buf, "HTTP/1.1 200 OK") &&
	     strstr(buf, "Content-Type: text/javascript; charset=utf-8") &&
	     body && strcmp(body + 4, js_body) == 0;

	snprintf(path, sizeof(path), "/ipfs/%s/mod.wasm", dir_b58);
	ok = ok && gw_fetch(local_node, path, 0, buf, sizeof(buf));
	body = strstr(buf, "\r\n\r\n");
	ok = ok && strstr(buf, "Content-Type: application/wasm") &&
	     body && memcmp(body + 4, wasm_body, sizeof(wasm_body)) == 0 &&
	     buf[strlen(buf)] == '\0';

	/* HEAD must report the exact Content-Length with no body */
	snprintf(path, sizeof(path), "/ipfs/%s/app.mjs", dir_b58);
	ok = ok && gw_fetch(local_node, path, 1, buf, sizeof(buf));
	char cl_expected[64];
	snprintf(cl_expected, sizeof(cl_expected), "Content-Length: %zu\r\n", strlen(js_body));
	body = strstr(buf, "\r\n\r\n");
	ok = ok && strstr(buf, cl_expected) && body && body[4] == '\0';

	/* Directory index.html raw leaf must also serve verbatim */
	snprintf(path, sizeof(path), "/ipfs/%s/", dir_b58);
	ok = ok && gw_fetch(local_node, path, 0, buf, sizeof(buf));
	body = strstr(buf, "\r\n\r\n");
	ok = ok && strstr(buf, "Content-Type: text/html; charset=utf-8") &&
	     body && strcmp(body + 4, js_body) == 0;

	ipfs_node_free(local_node);
	return ok;
}

int test_api_gateway_format_raw(void) {
	const char* ipfs_path = "./tmp/test_api_gateway_raw";
	{
		char cmd[512];
		snprintf(cmd, sizeof(cmd), "rm -rf %s", ipfs_path);
		system(cmd);
	}

	const char* src = "./tmp/test_api_gateway_raw_src.txt";
	FILE* f = fopen(src, "w");
	if (!f)
		return 0;
	fputs("raw-block-content", f);
	fclose(f);

	char* peer_id = NULL;
	if (!drop_and_build_repository_without_bootstrap(ipfs_path, 0, &peer_id)) {
		fprintf(stderr, "DROP FAIL\n");
		return 0;
	}
	if (peer_id)
		free(peer_id);

	struct IpfsNode* local_node = NULL;
	if (!ipfs_node_offline_new(ipfs_path, &local_node)) {
		fprintf(stderr, "OFFLINE FAIL\n");
		return 0;
	}
	size_t bytes_written = 0;
	struct HashtableNode* node = NULL;
	ipfs_import_file(NULL, src, &node, local_node, &bytes_written, 0);
	if (!node) {
		ipfs_node_free(local_node);
		return 0;
	}

	char hash[256] = "";
	ipfs_cid_hash_to_base58(node->hash, node->hash_size, (unsigned char*)hash, 256);
	ipfs_hashtable_node_free(node);

	char path[320] = "";
	snprintf(path, sizeof(path), "/ipfs/%s", hash);

	int sv[2];
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
		ipfs_node_free(local_node);
		return 0;
	}

	int ret = ipfs_core_api_serve_gateway_ex(sv[1], path, "format=raw", NULL, 0, local_node);
	close(sv[1]);
	shutdown(sv[0], SHUT_WR);

	char buf[4096] = "";
	size_t total = 0;
	for (;;) {
		if (total >= sizeof(buf) - 1)
			break;
		ssize_t n = read(sv[0], buf + total, sizeof(buf) - 1 - total);
		if (n <= 0)
			break;
		total += (size_t)n;
	}
	close(sv[0]);

	int ok = ret && strstr(buf, "HTTP/1.1 200 OK") &&
	         strstr(buf, "Content-Type: application/vnd.ipld.raw") &&
	         strstr(buf, "raw-block-content");

	ipfs_node_free(local_node);
	return ok;
}

int test_api_gateway_head(void) {
	const char* ipfs_path = "./tmp/test_api_gateway_head";
	{
		char cmd[512];
		snprintf(cmd, sizeof(cmd), "rm -rf %s", ipfs_path);
		system(cmd);
	}

	const char* src = "./tmp/test_api_gateway_head_src.txt";
	FILE* f = fopen(src, "w");
	if (!f)
		return 0;
	fputs("head-content", f);
	fclose(f);

	char* peer_id = NULL;
	if (!drop_and_build_repository_without_bootstrap(ipfs_path, 0, &peer_id)) {
		fprintf(stderr, "DROP FAIL\n");
		return 0;
	}
	if (peer_id)
		free(peer_id);

	struct IpfsNode* local_node = NULL;
	if (!ipfs_node_offline_new(ipfs_path, &local_node)) {
		fprintf(stderr, "OFFLINE FAIL\n");
		return 0;
	}
	size_t bytes_written = 0;
	struct HashtableNode* node = NULL;
	ipfs_import_file(NULL, src, &node, local_node, &bytes_written, 0);
	if (!node) {
		ipfs_node_free(local_node);
		return 0;
	}

	char hash[256] = "";
	ipfs_cid_hash_to_base58(node->hash, node->hash_size, (unsigned char*)hash, 256);
	ipfs_hashtable_node_free(node);

	char path[320] = "";
	snprintf(path, sizeof(path), "/ipfs/%s", hash);

	int sv[2];
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
		ipfs_node_free(local_node);
		return 0;
	}

	int ret = ipfs_core_api_serve_gateway_ex(sv[1], path, NULL, NULL, 1, local_node);
	close(sv[1]);
	shutdown(sv[0], SHUT_WR);

	char buf[4096] = "";
	size_t total = 0;
	for (;;) {
		if (total >= sizeof(buf) - 1)
			break;
		ssize_t n = read(sv[0], buf + total, sizeof(buf) - 1 - total);
		if (n <= 0)
			break;
		total += (size_t)n;
	}
	close(sv[0]);

	int ok = ret && strstr(buf, "HTTP/1.1 200 OK") &&
	         strstr(buf, "Accept-Ranges: bytes") &&
	         strstr(buf, "ETag:") &&
	         strstr(buf, "X-Ipfs-Path:") &&
	         strstr(buf, "X-Ipfs-Roots:") &&
	         !strstr(buf, "head-content");

	ipfs_node_free(local_node);
	return ok;
}

int test_api_gateway_dnslink(void) {
	const char* ipfs_path = "./tmp/test_api_gateway_dnslink";
	{
		char cmd[512];
		snprintf(cmd, sizeof(cmd), "rm -rf %s", ipfs_path);
		system(cmd);
	}

	const char* src = "./tmp/test_api_gateway_dnslink_src.txt";
	FILE* f = fopen(src, "w");
	if (!f)
		return 0;
	fputs("dnslink-content", f);
	fclose(f);

	char* peer_id = NULL;
	if (!drop_and_build_repository_without_bootstrap(ipfs_path, 0, &peer_id)) {
		fprintf(stderr, "DROP FAIL\n");
		return 0;
	}
	if (peer_id)
		free(peer_id);

	struct IpfsNode* local_node = NULL;
	if (!ipfs_node_offline_new(ipfs_path, &local_node)) {
		fprintf(stderr, "OFFLINE FAIL\n");
		return 0;
	}
	size_t bytes_written = 0;
	struct HashtableNode* node = NULL;
	ipfs_import_file(NULL, src, &node, local_node, &bytes_written, 0);
	if (!node) {
		ipfs_node_free(local_node);
		return 0;
	}

	char hash[256] = "";
	ipfs_cid_hash_to_base58(node->hash, node->hash_size, (unsigned char*)hash, 256);
	ipfs_hashtable_node_free(node);

	char path_buf[320];
	snprintf(path_buf, sizeof(path_buf), "/ipfs/%s", hash);
	test_dnslink_expected_path = path_buf;

	int (*saved_lookup)(char***, char*) = ipfs_dnslink_lookup_txt;
	ipfs_dnslink_lookup_txt = test_dnslink_mock_lookup;

	char* resolved = NULL;
	int sv[2];
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
		ipfs_node_free(local_node);
		test_dnslink_expected_path = NULL;
		ipfs_dnslink_lookup_txt = saved_lookup;
		return 0;
	}

	int ret = ipfs_core_api_serve_gateway(sv[1], "/ipns/example.com", local_node);
	close(sv[1]);
	shutdown(sv[0], SHUT_WR);

	char buf[4096] = "";
	size_t total = 0;
	for (;;) {
		if (total >= sizeof(buf) - 1)
			break;
		ssize_t n = read(sv[0], buf + total, sizeof(buf) - 1 - total);
		if (n <= 0)
			break;
		total += (size_t)n;
	}
	close(sv[0]);

	int ok = ret && strstr(buf, "HTTP/1.1 200 OK") && strstr(buf, "dnslink-content");

	ipfs_node_free(local_node);
	test_dnslink_expected_path = NULL;
	ipfs_dnslink_lookup_txt = saved_lookup;
	return ok;
}

#include <arpa/inet.h>
#include <sys/time.h>
#include <time.h>
#include "ipfs/core/gateway.h"

static int ka_read_exact(int fd, char* buf, size_t want) {
	size_t got = 0;
	while (got < want) {
		ssize_t n = read(fd, buf + got, want - got);
		if (n <= 0)
			return 0;
		got += (size_t)n;
	}
	buf[got] = 0;
	return 1;
}

static int ka_read_headers(int fd, char* buf, size_t cap) {
	size_t got = 0;
	while (got < cap - 1) {
		ssize_t n = read(fd, buf + got, 1);
		if (n <= 0)
			return 0;
		got += (size_t)n;
		buf[got] = 0;
		if (got >= 4 && strcmp(buf + got - 4, "\r\n\r\n") == 0)
			return 1;
	}
	return 0;
}

int test_api_gateway_keepalive(void) {
	const char* ipfs_path = "./tmp/test_api_gateway_keepalive";
	{
		char cmd[512];
		snprintf(cmd, sizeof(cmd), "rm -rf %s", ipfs_path);
		system(cmd);
	}
	const char* src = "./tmp/test_api_gateway_keepalive_src.txt";
	FILE* f = fopen(src, "w");
	if (!f)
		return 0;
	fputs("gateway-content", f);
	fclose(f);

	char* peer_id = NULL;
	if (!drop_and_build_repository_without_bootstrap(ipfs_path, 0, &peer_id))
		return 0;
	if (peer_id)
		free(peer_id);

	struct IpfsNode* local_node = NULL;
	if (!ipfs_node_offline_new(ipfs_path, &local_node))
		return 0;
	size_t bytes_written = 0;
	struct HashtableNode* node = NULL;
	ipfs_import_file(NULL, src, &node, local_node, &bytes_written, 0);
	if (!node) {
		ipfs_node_free(local_node);
		return 0;
	}
	char hash[256] = "";
	ipfs_cid_hash_to_base58(node->hash, node->hash_size, (unsigned char*)hash, 256);
	ipfs_hashtable_node_free(node);

	if (!ipfs_gateway_start(local_node, "/ip4/127.0.0.1/tcp/0", 1)) {
		ipfs_node_free(local_node);
		return 0;
	}
	char bound[128] = "";
	char ip[64] = "";
	unsigned int port = 0;
	if (!ipfs_gateway_bound_addr(local_node, bound, sizeof(bound)) ||
	    sscanf(bound, "/ip4/%63[^/]/tcp/%u", ip, &port) != 2) {
		ipfs_gateway_stop(local_node);
		ipfs_node_free(local_node);
		return 0;
	}

	int ok = 0;
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0)
		goto out_stop;
	struct timeval tv = {.tv_sec = 5, .tv_usec = 0};
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	struct sockaddr_in sa;
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons((uint16_t)port);
	inet_pton(AF_INET, ip, &sa.sin_addr);
	if (connect(fd, (struct sockaddr*)&sa, sizeof(sa)) != 0) {
		close(fd);
		goto out_stop;
	}

	char req[1024];
	char hdr[2048];
	char body[256];
	snprintf(req, sizeof(req), "GET /ipfs/%s HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n", hash);
	if (write(fd, req, strlen(req)) != (ssize_t)strlen(req) ||
	    !ka_read_headers(fd, hdr, sizeof(hdr)) ||
	    !strstr(hdr, "HTTP/1.1 200 OK") || !strstr(hdr, "Connection: keep-alive") ||
	    !ka_read_exact(fd, body, 15) || strcmp(body, "gateway-content") != 0)
		goto out_fd;

	snprintf(req, sizeof(req), "GET /ipfs/%s HTTP/1.1\r\nHost: 127.0.0.1\r\nRange: bytes=0-6\r\n\r\n", hash);
	if (write(fd, req, strlen(req)) != (ssize_t)strlen(req) ||
	    !ka_read_headers(fd, hdr, sizeof(hdr)) ||
	    !strstr(hdr, "HTTP/1.1 206 Partial Content") || !strstr(hdr, "Connection: keep-alive") ||
	    !ka_read_exact(fd, body, 7) || strcmp(body, "gateway") != 0)
		goto out_fd;

	/* Pipelined HEAD (keep-alive) + HTTP/1.0 GET (close) in one write. */
	snprintf(req, sizeof(req),
	         "HEAD /ipfs/%s HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n"
	         "GET /ipfs/%s HTTP/1.0\r\nConnection: close\r\n\r\n",
	         hash, hash);
	if (write(fd, req, strlen(req)) != (ssize_t)strlen(req) ||
	    !ka_read_headers(fd, hdr, sizeof(hdr)) ||
	    !strstr(hdr, "HTTP/1.1 200 OK") || !strstr(hdr, "Connection: keep-alive") ||
	    !ka_read_headers(fd, hdr, sizeof(hdr)) ||
	    !strstr(hdr, "HTTP/1.1 200 OK") || !strstr(hdr, "Connection: close") ||
	    !ka_read_exact(fd, body, 15) || strcmp(body, "gateway-content") != 0)
		goto out_fd;
	if (read(fd, body, 1) != 0)
		goto out_fd;
	close(fd);

	/* HTTP/1.0 without keep-alive defaults to close. */
	fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0)
		goto out_stop;
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	if (connect(fd, (struct sockaddr*)&sa, sizeof(sa)) != 0) {
		close(fd);
		goto out_stop;
	}
	snprintf(req, sizeof(req), "GET /ipfs/%s HTTP/1.0\r\n\r\n", hash);
	if (write(fd, req, strlen(req)) != (ssize_t)strlen(req) ||
	    !ka_read_headers(fd, hdr, sizeof(hdr)) ||
	    !strstr(hdr, "Connection: close") ||
	    !ka_read_exact(fd, body, 15) || strcmp(body, "gateway-content") != 0 ||
	    read(fd, body, 1) != 0)
		goto out_fd;
	close(fd);

	/* An idle keep-alive connection must not stall ipfs_gateway_stop(). */
	fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0)
		goto out_stop;
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	if (connect(fd, (struct sockaddr*)&sa, sizeof(sa)) != 0) {
		close(fd);
		goto out_stop;
	}
	snprintf(req, sizeof(req), "GET /ipfs/%s HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n", hash);
	if (write(fd, req, strlen(req)) != (ssize_t)strlen(req) ||
	    !ka_read_headers(fd, hdr, sizeof(hdr)) ||
	    !ka_read_exact(fd, body, 15))
		goto out_fd;
	close(fd);
	ok = 1;

out_fd:
	if (!ok)
		close(fd);
out_stop:
	{
		time_t t0 = time(NULL);
		ipfs_gateway_stop(local_node);
		if (time(NULL) - t0 > 3)
			ok = 0;
	}
	ipfs_node_free(local_node);
	return ok;
}
