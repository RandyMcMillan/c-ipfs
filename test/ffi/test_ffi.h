#ifndef TEST_FFI_H
#define TEST_FFI_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <netdb.h>
#include <resolv.h>
#include <dirent.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include "ipfs/ffi/ffi.h"
#include "ipfs/transport/dnsaddr_resolver.h"
#include "libp2p/os/utils.h"

static void rmrf(const char* path) {
	char cmd[1024];
	snprintf(cmd, sizeof(cmd), "rm -rf \"%s\"", path);
	system(cmd);
}

int test_ffi_version(void) {
	const char* v = ipfs_ffi_version();
	if (!v || strlen(v) == 0)
		return 0;
	return 1;
}

int test_ffi_init_repo_and_node_lifecycle(void) {
	const char* tmp = "./tmp/test-ffi-lifecycle";
	rmrf(tmp);

	if (ipfs_ffi_init_repo(tmp) != 0) {
		fprintf(stderr, "init repo failed: %s\n", ipfs_ffi_last_error());
		return 0;
	}

	uint64_t handle = ipfs_ffi_node_start(tmp, 0);
	if (handle == 0) {
		fprintf(stderr, "node start failed: %s\n", ipfs_ffi_last_error());
		return 0;
	}

	char* peer_id = ipfs_ffi_node_peer_id(handle);
	if (!peer_id || strlen(peer_id) == 0) {
		if (peer_id)
			ipfs_ffi_free_string(peer_id);
		ipfs_ffi_node_stop(handle);
		return 0;
	}
	ipfs_ffi_free_string(peer_id);

	if (ipfs_ffi_node_stop(handle) != 0) {
		return 0;
	}
	return 1;
}

int test_ffi_init_repo_relative_and_existing_dirs(void) {
	const char* base = "./tmp/test-ffi-rel";
	rmrf(base);
	if (!os_mkdir((char*)base))
		return 0;
	char child[512];
	snprintf(child, sizeof(child), "%s/child", base);
	if (!os_mkdir(child))
		return 0;

	char dotdot[512];
	snprintf(dotdot, sizeof(dotdot), "%s/child/..", base);
	if (ipfs_ffi_init_repo(dotdot) != 0) {
		fprintf(stderr, "init child/.. failed: %s\n", ipfs_ffi_last_error());
		return 0;
	}
	char cfg[512];
	snprintf(cfg, sizeof(cfg), "%s/config", base);
	if (!os_utils_file_exists(cfg))
		return 0;
	rmrf(base);

	if (!os_mkdir((char*)base))
		return 0;
	char sub[512];
	snprintf(sub, sizeof(sub), "%s/datastore", base);
	if (!os_mkdir(sub))
		return 0;
	snprintf(sub, sizeof(sub), "%s/blockstore", base);
	if (!os_mkdir(sub))
		return 0;
	if (ipfs_ffi_init_repo(base) != 0) {
		fprintf(stderr, "init over empty subdirs failed: %s\n", ipfs_ffi_last_error());
		return 0;
	}
	rmrf(base);

	if (!os_mkdir((char*)base))
		return 0;
	snprintf(sub, sizeof(sub), "%s/datastore", base);
	if (!os_mkdir(sub))
		return 0;
	char marker[512];
	snprintf(marker, sizeof(marker), "%s/data.mdb", sub);
	FILE* f = fopen(marker, "wb");
	if (!f)
		return 0;
	fputs("existing", f);
	fclose(f);
	if (ipfs_ffi_init_repo(base) == 0) {
		fprintf(stderr, "init over non-empty datastore unexpectedly succeeded\n");
		return 0;
	}
	snprintf(cfg, sizeof(cfg), "%s/config", base);
	if (os_utils_file_exists(cfg)) {
		fprintf(stderr, "failed init left partial config behind\n");
		return 0;
	}
	snprintf(cfg, sizeof(cfg), "%s/repo.lock", base);
	if (os_utils_file_exists(cfg)) {
		fprintf(stderr, "failed init left partial repo.lock behind\n");
		return 0;
	}
	rmrf(base);
	return 1;
}

static int ffi_unixfs_progress_calls = 0;
static size_t ffi_unixfs_progress_last_total = 0;

static void ffi_unixfs_progress_cb(size_t imported, size_t total, void* user_data) {
	(void)imported;
	(void)user_data;
	ffi_unixfs_progress_calls++;
	ffi_unixfs_progress_last_total = total;
}

int test_ffi_unixfs_add_and_cat(void) {
	const char* tmp = "./tmp/test-ffi-unixfs";
	rmrf(tmp);

	if (ipfs_ffi_init_repo(tmp) != 0)
		return 0;

	uint64_t handle = ipfs_ffi_node_start(tmp, 0);
	if (handle == 0)
		return 0;

	const char* data = "hello from ffi test";
	size_t len = strlen(data);
	char* cid = ipfs_ffi_unixfs_add_bytes(handle, (const uint8_t*)data, len);
	if (!cid || strlen(cid) == 0) {
		if (cid)
			ipfs_ffi_free_string(cid);
		ipfs_ffi_node_stop(handle);
		return 0;
	}

	uint8_t* out = NULL;
	size_t out_len = 0;
	if (ipfs_ffi_unixfs_cat(handle, cid, &out, &out_len) != 0) {
		ipfs_ffi_free_string(cid);
		ipfs_ffi_node_stop(handle);
		return 0;
	}

	int ret = (out_len == len && memcmp(out, data, len) == 0);
	if (out)
		ipfs_ffi_free_buffer(out);
	ipfs_ffi_free_string(cid);
	ipfs_ffi_node_stop(handle);
	return ret;
}

int test_ffi_block_put_get_stat(void) {
	const char* tmp = "./tmp/test-ffi-block";
	rmrf(tmp);

	if (ipfs_ffi_init_repo(tmp) != 0)
		return 0;

	uint64_t handle = ipfs_ffi_node_start(tmp, 0);
	if (handle == 0)
		return 0;

	const char* data = "raw block data";
	size_t len = strlen(data);
	char* cid = ipfs_ffi_block_put(handle, (const uint8_t*)data, len);
	if (!cid || strlen(cid) == 0) {
		if (cid)
			ipfs_ffi_free_string(cid);
		ipfs_ffi_node_stop(handle);
		return 0;
	}

	int64_t size = ipfs_ffi_block_stat(handle, cid);
	if (size != (int64_t)len) {
		ipfs_ffi_free_string(cid);
		ipfs_ffi_node_stop(handle);
		return 0;
	}

	uint8_t* out = NULL;
	size_t out_len = 0;
	if (ipfs_ffi_block_get(handle, cid, &out, &out_len) != 0) {
		ipfs_ffi_free_string(cid);
		ipfs_ffi_node_stop(handle);
		return 0;
	}

	int ret = (out_len == len && memcmp(out, data, len) == 0);
	if (out)
		ipfs_ffi_free_buffer(out);
	ipfs_ffi_free_string(cid);
	ipfs_ffi_node_stop(handle);
	return ret;
}

int test_ffi_node_id(void) {
	const char* tmp = "./tmp/test-ffi-node-id";
	rmrf(tmp);

	if (ipfs_ffi_init_repo(tmp) != 0)
		return 0;

	uint64_t handle = ipfs_ffi_node_start(tmp, 0);
	if (handle == 0)
		return 0;

	char* info = ipfs_ffi_node_id(handle);
	if (!info || strlen(info) == 0) {
		if (info)
			ipfs_ffi_free_string(info);
		ipfs_ffi_node_stop(handle);
		return 0;
	}

	int ret = (strstr(info, "\"id\"") != NULL);
	ipfs_ffi_free_string(info);
	ipfs_ffi_node_stop(handle);
	return ret;
}

/* #49 phase 4: generic in-process command dispatch through the HTTP
 * command processor — the pool orchestrator's run_command_on_node. */
int test_ffi_run_command_on_node(void) {
	const char* tmp = "./tmp/test-ffi-run-command";
	rmrf(tmp);

	if (ipfs_ffi_init_repo(tmp) != 0)
		return 0;

	uint64_t handle = ipfs_ffi_node_start(tmp, 0);
	if (handle == 0)
		return 0;

	int ret = 1;
	char* out = NULL;

	/* plain command (the pool's binding shape: repo_path, handle, argc, argv) */
	out = ipfs_ffi_run_command_on_node(NULL, handle, 1, (char*[]){"version"});
	if (out == NULL || strstr(out, "Version") == NULL)
		ret = 0;
	if (out) {
		ipfs_ffi_free_string(out);
		out = NULL;
	}

	/* command + sub-command family */
	if (ret) {
		out = ipfs_ffi_run_command_on_node(NULL, handle, 2, (char*[]){"stats", "repo"});
		if (out == NULL || strstr(out, "RepoSize") == NULL)
			ret = 0;
		if (out) {
			ipfs_ffi_free_string(out);
			out = NULL;
		}
	}

	/* pubsub family (the pool's surface) */
	if (ret) {
		out = ipfs_ffi_run_command_on_node(NULL, handle, 2, (char*[]){"pubsub", "ls"});
		if (out == NULL || strstr(out, "Strings") == NULL)
			ret = 0;
		if (out) {
			ipfs_ffi_free_string(out);
			out = NULL;
		}
	}

	/* unknown command must fail (NULL), not crash */
	if (ret && ipfs_ffi_run_command_on_node(NULL, handle, 1, (char*[]){"no-such-command"}) != NULL)
		ret = 0;

	ipfs_ffi_node_stop(handle);
	return ret;
}


int test_ffi_empty_add_cat(void) {
	const char* tmp = "./tmp/test-ffi-empty";
	rmrf(tmp);

	if (ipfs_ffi_init_repo(tmp) != 0)
		return 0;

	uint64_t handle = ipfs_ffi_node_start(tmp, 0);
	if (handle == 0)
		return 0;

	char* cid = ipfs_ffi_unixfs_add_bytes(handle, (const uint8_t*)"", 0);
	if (!cid || strlen(cid) == 0) {
		if (cid)
			ipfs_ffi_free_string(cid);
		ipfs_ffi_node_stop(handle);
		return 0;
	}

	uint8_t* out = NULL;
	size_t out_len = 0;
	if (ipfs_ffi_unixfs_cat(handle, cid, &out, &out_len) != 0) {
		ipfs_ffi_free_string(cid);
		ipfs_ffi_node_stop(handle);
		return 0;
	}

	int ret = (out_len == 0);
	if (out)
		ipfs_ffi_free_buffer(out);
	ipfs_ffi_free_string(cid);
	ipfs_ffi_node_stop(handle);
	return ret;
}

int test_ffi_nostr_generate_key(void) {
	char* sk = ipfs_ffi_nostr_generate_key();
	if (!sk || strlen(sk) != 64) {
		if (sk)
			ipfs_ffi_free_string(sk);
		return 0;
	}
	ipfs_ffi_free_string(sk);
	return 1;
}

int test_ffi_nostr_get_public_key(void) {
	char* sk = ipfs_ffi_nostr_generate_key();
	if (!sk)
		return 0;
	char* pk = ipfs_ffi_nostr_get_public_key(sk);
	if (!pk || strlen(pk) != 64) {
		ipfs_ffi_free_string(sk);
		if (pk)
			ipfs_ffi_free_string(pk);
		return 0;
	}
	ipfs_ffi_free_string(sk);
	ipfs_ffi_free_string(pk);
	return 1;
}

int test_ffi_nostr_event_sign_and_verify(void) {
	char* sk = ipfs_ffi_nostr_generate_key();
	if (!sk)
		return 0;
	char* json = ipfs_ffi_nostr_event_sign(sk, "hello nostr ffi", 1);
	if (!json || strlen(json) == 0) {
		ipfs_ffi_free_string(sk);
		if (json)
			ipfs_ffi_free_string(json);
		return 0;
	}
	if (strstr(json, "\"id\"") == NULL || strstr(json, "\"sig\"") == NULL) {
		ipfs_ffi_free_string(sk);
		ipfs_ffi_free_string(json);
		return 0;
	}
	int64_t ok = ipfs_ffi_nostr_event_verify(json);
	ipfs_ffi_free_string(sk);
	ipfs_ffi_free_string(json);
	return ok == 1;
}

int test_ffi_unixfs_add_bytes_with_progress(void) {
	const char* tmp = "./tmp/test-ffi-unixfs-progress";
	rmrf(tmp);

	ffi_unixfs_progress_calls = 0;
	ffi_unixfs_progress_last_total = 0;

	if (ipfs_ffi_init_repo(tmp) != 0)
		return 0;

	uint64_t handle = ipfs_ffi_node_start(tmp, 0);
	if (handle == 0)
		return 0;

	const char* data = "progress from ffi test";
	size_t len = strlen(data);
	char* cid = ipfs_ffi_unixfs_add_bytes_with_progress(handle,
	                                                    (const uint8_t*)data,
	                                                    len,
	                                                    ffi_unixfs_progress_cb,
	                                                    NULL);
	if (!cid || strlen(cid) == 0) {
		if (cid)
			ipfs_ffi_free_string(cid);
		ipfs_ffi_node_stop(handle);
		return 0;
	}

	int ok = (ffi_unixfs_progress_calls == 2 &&
	          ffi_unixfs_progress_last_total == len);

	ipfs_ffi_free_string(cid);
	ipfs_ffi_node_stop(handle);
	return ok;
}

int test_ffi_git_init_and_head(void) {
	const char* tmp = "./tmp/test-ffi-git";
	rmrf(tmp);

	if (ipfs_ffi_git_init(tmp, 0) != 0)
		return 0;

	/* create a commit so HEAD exists */
	char cmd[1024];
	snprintf(cmd, sizeof(cmd), "cd \"%s\" && git config user.email \"test@test.com\" && git config user.name \"Test\" && echo hello > file.txt && git add file.txt && git -c commit.gpgsign=false commit -m \"init\" >/dev/null 2>&1", tmp);
	if (system(cmd) != 0) {
		rmrf(tmp);
		return 0;
	}

	uint64_t handle = ipfs_ffi_git_open(tmp);
	if (handle == 0) {
		rmrf(tmp);
		return 0;
	}

	char* head = ipfs_ffi_git_repo_head(handle);
	if (!head || strlen(head) != 40) {
		if (head)
			ipfs_ffi_free_string(head);
		ipfs_ffi_git_repo_free(handle);
		rmrf(tmp);
		return 0;
	}

	ipfs_ffi_free_string(head);
	ipfs_ffi_git_repo_free(handle);
	rmrf(tmp);
	return 1;
}

int test_ffi_git_clone(void) {
	const char* src = "./tmp/test-ffi-git-src";
	const char* dst = "./tmp/test-ffi-git-dst";
	rmrf(src);
	rmrf(dst);

	if (ipfs_ffi_git_init(src, 0) != 0)
		return 0;

	char cmd[2048];
	snprintf(cmd, sizeof(cmd), "cd \"%s\" && git config user.email \"test@test.com\" && git config user.name \"Test\" && echo hello > file.txt && git add file.txt && git -c commit.gpgsign=false commit -m \"init\" >/dev/null 2>&1", src);
	if (system(cmd) != 0) {
		rmrf(src);
		return 0;
	}

	if (ipfs_ffi_git_clone(src, dst, 0) != 0) {
		rmrf(src);
		rmrf(dst);
		return 0;
	}

	uint64_t handle = ipfs_ffi_git_open(dst);
	if (handle == 0) {
		rmrf(src);
		rmrf(dst);
		return 0;
	}

	char* head = ipfs_ffi_git_repo_head(handle);
	if (!head || strlen(head) != 40) {
		if (head)
			ipfs_ffi_free_string(head);
		ipfs_ffi_git_repo_free(handle);
		rmrf(src);
		rmrf(dst);
		return 0;
	}

	ipfs_ffi_free_string(head);
	ipfs_ffi_git_repo_free(handle);
	rmrf(src);
	rmrf(dst);
	return 1;
}

/* Shell-free recursive remove (no symlinks followed): never pass a path
 * containing $(...) to system("rm -rf ..."). Uses lstat/opendir rather than
 * nftw so glibc/musl feature-test macros never hide the declaration. */
static void rmrf_literal(const char* path) {
	struct stat st;
	if (lstat(path, &st) != 0)
		return;
	if (!S_ISDIR(st.st_mode)) {
		remove(path);
		return;
	}
	DIR* d = opendir(path);
	if (d != NULL) {
		struct dirent* ent;
		while ((ent = readdir(d)) != NULL) {
			if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
				continue;
			char child[1024];
			if (snprintf(child, sizeof(child), "%s/%s", path, ent->d_name) < (int)sizeof(child))
				rmrf_literal(child);
		}
		closedir(d);
	}
	rmdir(path);
}

int test_ffi_git_no_shell_injection(void) {
	const char* marker_init = "./ffi_pwned_init";
	const char* marker_head = "./ffi_pwned_head";
	const char* marker_ext = "./ffi_pwned_ext";
	const char* marker_url = "./ffi_pwned_url";
	remove(marker_init);
	remove(marker_head);
	remove(marker_ext);
	remove(marker_url);

	/* $(...) inside system("git init \"%s\"") used to execute. */
	const char* inject_dir = "./tmp/ffi-git-$(touch ffi_pwned_init)";
	rmrf_literal(inject_dir);
	int ok = 0;
	if (ipfs_ffi_git_init(inject_dir, 0) != 0)
		goto exit;
	if (access(marker_init, F_OK) == 0)
		goto exit;

	/* popen("git -C \"%s\" rev-parse HEAD") used to expand $(...) too. */
	uint64_t h = ipfs_ffi_git_open("./tmp/ffi-head-$(touch ffi_pwned_head)");
	if (h == 0)
		goto exit;
	char* head = ipfs_ffi_git_repo_head(h);
	ipfs_ffi_git_repo_free(h);
	if (head != NULL) {
		ipfs_ffi_free_string(head);
		goto exit;
	}
	if (access(marker_head, F_OK) == 0)
		goto exit;

	/* Unquoted url in system("git clone %s ...") used to split on ';'. */
	if (ipfs_ffi_git_clone("nonexistent-dir;touch ffi_pwned_url", "./tmp/ffi-clone-dst", 0) == 0)
		goto exit;
	if (access(marker_url, F_OK) == 0)
		goto exit;

	/* ext:: transport and leading-option URLs are rejected before spawn. */
	if (ipfs_ffi_git_clone("ext::sh -c 'touch ffi_pwned_ext'", "./tmp/ffi-clone-dst", 0) == 0)
		goto exit;
	if (access(marker_ext, F_OK) == 0)
		goto exit;
	if (ipfs_ffi_git_clone("--upload-pack=touch ffi_pwned_ext", "./tmp/ffi-clone-dst", 0) == 0)
		goto exit;
	if (access(marker_ext, F_OK) == 0)
		goto exit;

	ok = 1;
exit:
	rmrf_literal(inject_dir);
	rmrf("./tmp/ffi-clone-dst");
	remove(marker_init);
	remove(marker_head);
	remove(marker_ext);
	remove(marker_url);
	return ok;
}

int test_ffi_libp2p_host_new_close(void) {
	uint64_t handle = ipfs_ffi_libp2p_host_new();
	if (handle == 0)
		return 0;
	if (ipfs_ffi_libp2p_host_close(handle) != 0)
		return 0;
	return 1;
}

int test_ffi_libp2p_host_peer_id(void) {
	uint64_t handle = ipfs_ffi_libp2p_host_new();
	if (handle == 0)
		return 0;
	char* id = ipfs_ffi_libp2p_host_peer_id(handle);
	if (!id || strlen(id) == 0 || strncmp(id, "Qm", 2) != 0) {
		if (id)
			ipfs_ffi_free_string(id);
		ipfs_ffi_libp2p_host_close(handle);
		return 0;
	}
	ipfs_ffi_free_string(id);
	ipfs_ffi_libp2p_host_close(handle);
	return 1;
}

int test_ffi_libp2p_host_listening_addrs(void) {
	uint64_t handle = ipfs_ffi_libp2p_host_new();
	if (handle == 0)
		return 0;
	char* addrs = ipfs_ffi_libp2p_host_listening_addrs(handle);
	if (!addrs || strlen(addrs) == 0 || strstr(addrs, "/ip4/127.0.0.1/tcp/") == NULL) {
		if (addrs)
			ipfs_ffi_free_string(addrs);
		ipfs_ffi_libp2p_host_close(handle);
		return 0;
	}
	ipfs_ffi_free_string(addrs);
	ipfs_ffi_libp2p_host_close(handle);
	return 1;
}

int test_ffi_libp2p_host_connect_self(void) {
	uint64_t handle = ipfs_ffi_libp2p_host_new();
	if (handle == 0)
		return 0;
	char* addrs = ipfs_ffi_libp2p_host_listening_addrs(handle);
	if (!addrs) {
		ipfs_ffi_libp2p_host_close(handle);
		return 0;
	}
	/* Try to connect to our own listen address (should succeed) */
	int64_t ret = ipfs_ffi_libp2p_host_connect(handle, addrs);
	ipfs_ffi_free_string(addrs);
	ipfs_ffi_libp2p_host_close(handle);
	return ret == 0;
}

/* ---------------------------------------------------------------------------
 * #49 phase 5: start_api / start_gateway on FFI node handles
 * --------------------------------------------------------------------------- */

#include <unistd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <netinet/in.h>
#include <arpa/inet.h>

static int ffi_http_get(uint16_t port, const char* path, char* out, size_t out_len) {
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0)
		return 0;
	struct timeval tv = {.tv_sec = 5, .tv_usec = 0};
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = inet_addr("127.0.0.1");
	addr.sin_port = htons(port);
	if (connect(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
		close(fd);
		return 0;
	}
	/* This helper reads until EOF rather than parsing Content-Length, so
	 * ask for close explicitly (HTTP/1.1 defaults to keep-alive). */
	char req[512];
	int rn = snprintf(req, sizeof(req), "GET %s HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n", path);
	if (write(fd, req, (size_t)rn) != rn) {
		close(fd);
		return 0;
	}
	size_t total = 0;
	for (;;) {
		if (total >= out_len - 1)
			break;
		ssize_t n = read(fd, out + total, out_len - 1 - total);
		if (n <= 0)
			break;
		total += (size_t)n;
	}
	out[total] = '\0';
	close(fd);
	return 1;
}

static int ffi_port_closed(uint16_t port) {
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0)
		return 0;
	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = inet_addr("127.0.0.1");
	addr.sin_port = htons(port);
	int rc = connect(fd, (struct sockaddr*)&addr, sizeof(addr));
	close(fd);
	return rc != 0;
}

static int ffi_parse_port(const char* multiaddr, uint16_t* port, char* ip, size_t ip_len) {
	unsigned int p = 0;
	if (sscanf(multiaddr, "/ip4/%63[^/]/tcp/%u", ip, &p) != 2 || p == 0 || p > 65535)
		return 0;
	(void)ip_len;
	*port = (uint16_t)p;
	return 1;
}

static uint64_t ffi_boot_node(const char* path) {
	rmrf(path);
	if (ipfs_ffi_init_repo(path) != 0)
		return 0;
	return ipfs_ffi_node_start(path, 0);
}

int test_ffi_start_api_gateway(void) {
	const char* tmp_a = "./tmp/test-ffi-api-a";
	const char* tmp_b = "./tmp/test-ffi-api-b";
	const char* tmp_c = "./tmp/test-ffi-api-c";
	uint64_t a = 0, b = 0, c = 0;
	char *addr_a = NULL, *addr_b = NULL, *gw_b = NULL, *api_addrs = NULL;
	char *pid_a = NULL, *pid_b = NULL;
	int ok = 0;
	char buf[8192];
	char ip[64];
	uint16_t port_a = 0, port_b = 0, gw_port = 0;

	a = ffi_boot_node(tmp_a);
	b = ffi_boot_node(tmp_b);
	if (!a || !b)
		goto out;

	/* two nodes, each on an ephemeral loopback API port */
	addr_a = ipfs_ffi_node_start_api(a, "/ip4/127.0.0.1/tcp/0");
	addr_b = ipfs_ffi_node_start_api(b, "/ip4/127.0.0.1/tcp/0");
	if (!addr_a || !addr_b)
		goto out;
	if (!ffi_parse_port(addr_a, &port_a, ip, sizeof(ip)) || strcmp(ip, "127.0.0.1") != 0)
		goto out;
	if (!ffi_parse_port(addr_b, &port_b, ip, sizeof(ip)) || strcmp(ip, "127.0.0.1") != 0)
		goto out;
	if (port_a == port_b)
		goto out;

	/* api_addrs reports the LIVE bound addr, not the config default */
	api_addrs = ipfs_ffi_node_api_addrs(a);
	if (!api_addrs || !strstr(api_addrs, addr_a))
		goto out;

	/* /api/v0/id on both, distinct peer ids */
	pid_a = ipfs_ffi_node_peer_id(a);
	pid_b = ipfs_ffi_node_peer_id(b);
	if (!pid_a || !pid_b || strcmp(pid_a, pid_b) == 0)
		goto out;
	if (!ffi_http_get(port_a, "/api/v0/id", buf, sizeof(buf)))
		goto out;
	if (!strstr(buf, "200 OK") || !strstr(buf, pid_a))
		goto out;
	if (!ffi_http_get(port_b, "/api/v0/id", buf, sizeof(buf)))
		goto out;
	if (!strstr(buf, "200 OK") || !strstr(buf, pid_b))
		goto out;

	/* pubsub ls on both (the pool's dashboard call) */
	if (!ffi_http_get(port_a, "/api/v0/pubsub/ls", buf, sizeof(buf)))
		goto out;
	if (!strstr(buf, "200 OK") || !strstr(buf, "Strings"))
		goto out;
	if (!ffi_http_get(port_b, "/api/v0/pubsub/ls", buf, sizeof(buf)))
		goto out;
	if (!strstr(buf, "200 OK") || !strstr(buf, "Strings"))
		goto out;

	/* gateway on B: add content via FFI, fetch it back over HTTP */
	gw_b = ipfs_ffi_node_start_gateway(b, "/ip4/127.0.0.1/tcp/0");
	if (!gw_b)
		goto out;
	if (!ffi_parse_port(gw_b, &gw_port, ip, sizeof(ip)))
		goto out;
	{
		const char* payload = "phase5 gateway payload";
		char* cid = ipfs_ffi_unixfs_add_bytes(b, (const uint8_t*)payload, strlen(payload));
		if (!cid)
			goto out;
		char path[256];
		snprintf(path, sizeof(path), "/ipfs/%s", cid);
		ipfs_ffi_free_string(cid);
		if (!ffi_http_get(gw_port, path, buf, sizeof(buf)))
			goto out;
		if (!strstr(buf, "200 OK") || !strstr(buf, payload))
			goto out;
	}

	/* add_static: serve a file through the FFI-started gateway (#49 item b) */
	{
		const char* sdir = "./tmp/test-ffi-static";
		rmrf(sdir);
		if (mkdir(sdir, 0755) != 0)
			goto out;
		FILE* f = fopen("./tmp/test-ffi-static/index.html", "w");
		if (!f)
			goto out;
		fputs("static-ok", f);
		fclose(f);
		if (ipfs_ffi_node_add_static(b, "/static", sdir) != 0)
			goto out;
		if (!ffi_http_get(gw_port, "/static/", buf, sizeof(buf)))
			goto out;
		if (!strstr(buf, "200 OK") || !strstr(buf, "static-ok"))
			goto out;
		/* traversal refused */
		if (!ffi_http_get(gw_port, "/static/../test_ffi.h", buf, sizeof(buf)))
			goto out;
		if (!strstr(buf, "403"))
			goto out;
	}

	/* get_logs: drain semantics (#49 item b) */
	{
		extern void libp2p_v2_logger_info(const char*, const char*, ...);
		libp2p_v2_logger_info("ffi-test", "get_logs marker");
		char* logs = ipfs_ffi_get_logs();
		if (!logs || !strstr(logs, "get_logs marker")) {
			if (logs)
				ipfs_ffi_free_string(logs);
			goto out;
		}
		ipfs_ffi_free_string(logs);
		logs = ipfs_ffi_get_logs(); /* drained: the marker is gone */
		if (!logs || strstr(logs, "get_logs marker")) {
			if (logs)
				ipfs_ffi_free_string(logs);
			goto out;
		}
		ipfs_ffi_free_string(logs);
	}

	/* clean stop: node_stop tears the listeners down (ports refuse) */
	ipfs_ffi_node_stop(a);
	a = 0;
	if (!ffi_port_closed(port_a))
		goto out;
	ipfs_ffi_node_stop(b);
	b = 0;
	if (!ffi_port_closed(port_b) || !ffi_port_closed(gw_port))
		goto out;

	/* loopback guard: non-loopback API bind refused without the opt-in */
	c = ffi_boot_node(tmp_c);
	if (!c)
		goto out;
	if (ipfs_ffi_node_start_api(c, "/ip4/0.0.0.0/tcp/0") != NULL)
		goto out;
	if (strstr(ipfs_ffi_last_error(), "non-loopback") == NULL)
		goto out;
	setenv("IPFS_FFI_ALLOW_NON_LOOPBACK_API", "1", 1);
	char* addr_c = ipfs_ffi_node_start_api(c, "/ip4/0.0.0.0/tcp/0");
	unsetenv("IPFS_FFI_ALLOW_NON_LOOPBACK_API");
	if (!addr_c || strncmp(addr_c, "/ip4/0.0.0.0/tcp/", 17) != 0) {
		if (addr_c)
			ipfs_ffi_free_string(addr_c);
		goto out;
	}
	ipfs_ffi_free_string(addr_c);
	ipfs_ffi_node_stop(c);
	c = 0;

	ok = 1;
out:
	if (addr_a)
		ipfs_ffi_free_string(addr_a);
	if (addr_b)
		ipfs_ffi_free_string(addr_b);
	if (gw_b)
		ipfs_ffi_free_string(gw_b);
	if (api_addrs)
		ipfs_ffi_free_string(api_addrs);
	if (pid_a)
		ipfs_ffi_free_string(pid_a);
	if (pid_b)
		ipfs_ffi_free_string(pid_b);
	if (a)
		ipfs_ffi_node_stop(a);
	if (b)
		ipfs_ffi_node_stop(b);
	if (c)
		ipfs_ffi_node_stop(c);
	return ok;
}

/* BLOCKER A regression: init_repo_with_config with Swarm+API on tcp/0 must
 * neither segfault in api_start nor leave port 0 reported as the bound addr. */
int test_ffi_init_repo_with_config_port_zero(void) {
	const char* tmp = "./tmp/test-ffi-cfg-p0";
	rmrf(tmp);
	const char* cfg = "{\"Bootstrap\":[],\"Addresses\":{\"Swarm\":[\"/ip4/127.0.0.1/tcp/0\"],\"API\":\"/ip4/127.0.0.1/tcp/0\"}}";
	if (ipfs_ffi_init_repo_with_config(tmp, cfg) != 0) {
		fprintf(stderr, "init_repo_with_config tcp/0 failed: %s\n", ipfs_ffi_last_error());
		return 0;
	}
	uint64_t h = ipfs_ffi_node_start(tmp, 1);
	if (h == 0) {
		fprintf(stderr, "node_start tcp/0 failed: %s\n", ipfs_ffi_last_error());
		return 0;
	}
	char* api = ipfs_ffi_node_api_addrs(h);
	char ip[64];
	uint16_t port = 0;
	const char* ma = api != NULL ? strstr(api, "\"/ip4/") : NULL;
	int ok = ma != NULL && ffi_parse_port(ma + 1, &port, ip, sizeof(ip)) && port > 0;
	if (!ok)
		fprintf(stderr, "expected bound API port > 0, got %s\n", api ? api : "(null)");
	if (api)
		ipfs_ffi_free_string(api);
	/* Wait briefly for the detached swarm Listen thread to bind, then assert
     * listening_addrs reports the live ephemeral port, not config's /tcp/0. */
	char* sw = NULL;
	for (int i = 0; i < 50; i++) {
		if (sw)
			ipfs_ffi_free_string(sw);
		sw = ipfs_ffi_node_listening_addrs(h);
		if (sw && strstr(sw, "/ip4/127.0.0.1/tcp/") != NULL && strstr(sw, "/tcp/0") == NULL)
			break;
		usleep(100000);
	}
	uint16_t sw_port = 0;
	if (sw == NULL || !ffi_parse_port(sw, &sw_port, ip, sizeof(ip)) || sw_port == 0) {
		fprintf(stderr, "expected bound swarm port > 0, got %s\n", sw ? sw : "(null)");
		ok = 0;
	}
	if (sw)
		ipfs_ffi_free_string(sw);
	ipfs_ffi_node_stop(h);
	rmrf(tmp);

	/* gnostr-pool cipfs_chat.rs shape: wildcard Swarm on tcp/0 + gossipsub
     * Pubsub + MDNS off. Must bind an ephemeral swarm port without crashing. */
	const char* wild_repo = "./tmp/test-ffi-cfg-p0-wild";
	rmrf(wild_repo);
	const char* wild_cfg = "{\"Bootstrap\":[],\"Discovery\":{\"MDNS\":{\"Enabled\":false}},"
	                       "\"Pubsub\":{\"Enabled\":true,\"Router\":\"gossipsub\"},"
	                       "\"Addresses\":{\"Swarm\":[\"/ip4/0.0.0.0/tcp/0\"],\"API\":\"/ip4/127.0.0.1/tcp/0\"}}";
	if (ipfs_ffi_init_repo_with_config(wild_repo, wild_cfg) != 0) {
		fprintf(stderr, "init_repo_with_config 0.0.0.0/tcp/0 failed: %s\n", ipfs_ffi_last_error());
		return 0;
	}
	uint64_t wh = ipfs_ffi_node_start(wild_repo, 1);
	if (wh == 0) {
		fprintf(stderr, "node_start 0.0.0.0/tcp/0 failed: %s\n", ipfs_ffi_last_error());
		return 0;
	}
	char* wsw = NULL;
	for (int i = 0; i < 50; i++) {
		if (wsw)
			ipfs_ffi_free_string(wsw);
		wsw = ipfs_ffi_node_listening_addrs(wh);
		if (wsw && strstr(wsw, "/ip4/0.0.0.0/tcp/") != NULL && strstr(wsw, "/tcp/0") == NULL)
			break;
		usleep(100000);
	}
	uint16_t wport = 0;
	if (wsw == NULL || !ffi_parse_port(wsw, &wport, ip, sizeof(ip)) || wport == 0) {
		fprintf(stderr, "expected bound 0.0.0.0 swarm port > 0, got %s\n", wsw ? wsw : "(null)");
		ok = 0;
	}
	if (wsw)
		ipfs_ffi_free_string(wsw);
	ipfs_ffi_node_stop(wh);
	rmrf(wild_repo);
	return ok;
}

static int ffi_dns_query_count = 0;
static int ffi_counting_res_query(const char* dname, int class, int type, unsigned char* answer, int anslen) {
	(void)dname;
	(void)class;
	(void)type;
	(void)answer;
	(void)anslen;
	ffi_dns_query_count++;
	return -1;
}

int test_ffi_init_repo_with_config_skips_bootstrap_dns(void) {
	const char* empty_bs = "./tmp/test-ffi-cfg-empty-bs";
	const char* default_bs = "./tmp/test-ffi-cfg-default-bs";
	rmrf(empty_bs);
	rmrf(default_bs);
	ffi_dns_query_count = 0;
	ipfs_dnsaddr_resolver_set_res_query(ffi_counting_res_query);

	int rc_empty = ipfs_ffi_init_repo_with_config(
	        empty_bs, "{\"Bootstrap\":[],\"Discovery\":{\"MDNS\":{\"Enabled\":false}}}");
	int queries_empty = ffi_dns_query_count;
	ffi_dns_query_count = 0;
	int rc_default = ipfs_ffi_init_repo_with_config(
	        default_bs, "{\"Discovery\":{\"MDNS\":{\"Enabled\":false}}}");
	int queries_default = ffi_dns_query_count;

	ipfs_dnsaddr_resolver_set_res_query(NULL);
	rmrf(empty_bs);
	rmrf(default_bs);

	if (rc_empty != 0 || rc_default != 0) {
		fprintf(stderr, "init_repo_with_config failed: %s\n", ipfs_ffi_last_error());
		return 0;
	}
	if (queries_empty != 0) {
		fprintf(stderr, "expected 0 DNS queries with Bootstrap:[], got %d\n", queries_empty);
		return 0;
	}
	if (queries_default == 0) {
		fprintf(stderr, "expected default DNS bootstrap lookup when Bootstrap omitted\n");
		return 0;
	}
	return 1;
}

#endif /* TEST_FFI_H */
