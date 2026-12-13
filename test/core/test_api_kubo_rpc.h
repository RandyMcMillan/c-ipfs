#include "../test_helper.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "ipfs/core/api_kubo_rpc.h"
#include "ipfs/core/ipfs_node.h"
#include "ipfs/pubsub/pubsub.h"

struct rpc_test_ctx {
	struct IpfsNode* node;
	int port;
};

static void* rpc_server_thread(void* arg) {
	struct rpc_test_ctx* ctx = (struct rpc_test_ctx*)arg;
	ipfs_start_http_rpc_server(ctx->node, ctx->port);
	return NULL;
}

static int rpc_request(int port, const char* req, char* out, size_t out_len) {
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0)
		return 0;
	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = inet_addr("127.0.0.1");
	addr.sin_port = htons(port);
	if (connect(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
		close(fd);
		return 0;
	}
	if (write(fd, req, strlen(req)) != (ssize_t)strlen(req)) {
		close(fd);
		return 0;
	}
	shutdown(fd, SHUT_WR);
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

int test_api_kubo_rpc_id(void) {
	const char* ipfs_path = "./tmp/test_api_kubo_rpc";
	{
		char cmd[512];
		snprintf(cmd, sizeof(cmd), "rm -rf %s", ipfs_path);
		system(cmd);
	}

	char* peer_id = NULL;
	if (!drop_and_build_repository_without_bootstrap(ipfs_path, 0, &peer_id)) {
		return 0;
	}

	struct IpfsNode* local_node = NULL;
	if (!ipfs_node_offline_new(ipfs_path, &local_node)) {
		if (peer_id)
			free(peer_id);
		return 0;
	}
	if (peer_id)
		free(peer_id);

	int port = 18011;
	struct rpc_test_ctx ctx = {local_node, port};
	pthread_t tid;
	if (pthread_create(&tid, NULL, rpc_server_thread, &ctx) != 0) {
		ipfs_node_free(local_node);
		return 0;
	}

	/* Give the server a moment to bind. */
	usleep(500000);

	char buf[4096];
	int ok = 0;
	if (rpc_request(port, "GET /api/v0/id HTTP/1.1\r\nHost: localhost\r\n\r\n", buf, sizeof(buf))) {
		if (strstr(buf, "HTTP/1.1 200 OK") && strstr(buf, "ID") && local_node->identity->peer->id) {
			if (strstr(buf, local_node->identity->peer->id)) {
				ok = 1;
			}
		}
	}

	ipfs_stop_http_rpc_server();
	pthread_join(tid, NULL);
	ipfs_node_free(local_node);
	return ok;
}

int test_api_kubo_rpc_version(void) {
	const char* ipfs_path = "./tmp/test_api_kubo_rpc_version";
	{
		char cmd[512];
		snprintf(cmd, sizeof(cmd), "rm -rf %s", ipfs_path);
		system(cmd);
	}

	char* peer_id = NULL;
	if (!drop_and_build_repository_without_bootstrap(ipfs_path, 0, &peer_id)) {
		return 0;
	}
	if (peer_id)
		free(peer_id);

	struct IpfsNode* local_node = NULL;
	if (!ipfs_node_offline_new(ipfs_path, &local_node)) {
		return 0;
	}

	int port = 18012;
	struct rpc_test_ctx ctx = {local_node, port};
	pthread_t tid;
	if (pthread_create(&tid, NULL, rpc_server_thread, &ctx) != 0) {
		ipfs_node_free(local_node);
		return 0;
	}

	usleep(500000);

	char buf[4096];
	int ok = 0;
	if (rpc_request(port, "GET /api/v0/version HTTP/1.1\r\nHost: localhost\r\n\r\n", buf, sizeof(buf))) {
		ok = strstr(buf, "HTTP/1.1 200 OK") && strstr(buf, "Version");
	}

	ipfs_stop_http_rpc_server();
	pthread_join(tid, NULL);
	ipfs_node_free(local_node);
	return ok;
}

int test_api_kubo_rpc_config_show_proof(void) {
	const char* ipfs_path = getenv("IPFS_RPC_PROOF_REPO");
	const char* out_path = getenv("IPFS_RPC_PROOF_OUT");
	if (!ipfs_path || !*ipfs_path || !out_path || !*out_path)
		return 0;

	char* peer_id = NULL;
	if (!drop_and_build_repository_without_bootstrap(ipfs_path, 0, &peer_id))
		return 0;
	struct IpfsNode* local_node = NULL;
	if (!ipfs_node_offline_new(ipfs_path, &local_node)) {
		free(peer_id);
		return 0;
	}
	free(peer_id);
	if (!ipfs_http_rpc_start(local_node, "/ip4/127.0.0.1/tcp/0", 1)) {
		ipfs_node_free(local_node);
		return 0;
	}

	int ok = 0;
	char bound_addr[128];
	unsigned int port = 0;
	static char response[65536];
	if (ipfs_http_rpc_bound_addr(local_node, bound_addr, sizeof(bound_addr)) &&
	    sscanf(bound_addr, "/ip4/127.0.0.1/tcp/%u", &port) == 1 && port > 0 &&
	    rpc_request((int)port, "GET /api/v0/config/show HTTP/1.1\r\nHost: localhost\r\n\r\n",
	                response, sizeof(response))) {
		FILE* f = fopen(out_path, "w");
		if (f) {
			ok = fputs(response, f) >= 0;
			fclose(f);
		}
	}
	ipfs_http_rpc_stop(local_node);
	ipfs_node_free(local_node);
	return ok;
}

/* Regression for SECURITY-REVIEW.md Finding 1 (shipped 0.4.4): config/show
 * must redact the identity PrivKey. Runs only with IPFS_RPC_PROOF_REPO set
 * (same opt-in as the audit's proof test); loopback only. */
int test_api_kubo_rpc_config_show_redacted(void) {
	const char* ipfs_path = getenv("IPFS_RPC_PROOF_REPO");
	if (!ipfs_path || !*ipfs_path)
		return 0;

	char* peer_id = NULL;
	if (!drop_and_build_repository_without_bootstrap(ipfs_path, 0, &peer_id))
		return 0;
	struct IpfsNode* local_node = NULL;
	if (!ipfs_node_offline_new(ipfs_path, &local_node)) {
		free(peer_id);
		return 0;
	}
	free(peer_id);
	if (!ipfs_http_rpc_start(local_node, "/ip4/127.0.0.1/tcp/0", 1)) {
		ipfs_node_free(local_node);
		return 0;
	}

	int ok = 0;
	char bound_addr[128];
	unsigned int port = 0;
	static char response[65536];
	if (ipfs_http_rpc_bound_addr(local_node, bound_addr, sizeof(bound_addr)) &&
	    sscanf(bound_addr, "/ip4/127.0.0.1/tcp/%u", &port) == 1 && port > 0 &&
	    rpc_request((int)port, "GET /api/v0/config/show HTTP/1.1\r\nHost: localhost\r\n\r\n",
	                response, sizeof(response))) {
		const char* pk = strstr(response, "\"PrivKey\"");
		const char* rd = pk != NULL ? strstr(pk, "<redacted>") : NULL;
		/* the PrivKey field must be present (kubo shape) but its value
         * replaced; a bare PrivKey with no redaction marker = leak */
		ok = (pk != NULL && rd != NULL);
	}
	ipfs_http_rpc_stop(local_node);
	ipfs_node_free(local_node);
	return ok;
}

static int rpc_pubsub_post(unsigned int port, const char* topic, const char* content_type,
                           const char* body, char* resp, size_t resp_cap) {
	char head[1024];
	int hl = snprintf(head, sizeof(head),
	                  "POST /api/v0/pubsub/pub?arg=%s HTTP/1.1\r\n"
	                  "Host: 127.0.0.1\r\n"
	                  "Content-Type: %s\r\n"
	                  "Content-Length: %zu\r\n"
	                  "Connection: close\r\n\r\n",
	                  topic, content_type, strlen(body));
	if (hl <= 0 || (size_t)hl >= sizeof(head))
		return 0;
	char req[8192];
	int n = snprintf(req, sizeof(req), "%s%s", head, body);
	if (n <= 0 || (size_t)n >= sizeof(req))
		return 0;
	return rpc_request((int)port, req, resp, resp_cap);
}

static int hub_expect_one(uint64_t sid, const char* expect, size_t expect_len) {
	uint8_t* data = NULL;
	size_t len = 0;
	char* from = NULL;
	int64_t r = ipfs_pubsub_local_next(sid, 1500, &data, &len, &from, NULL, NULL);
	int ok = r == 1 && len == expect_len &&
	         (expect_len == 0 || (data != NULL && memcmp(data, expect, expect_len) == 0));
	if (!ok)
		fprintf(stderr, "hub_expect_one: got r=%lld len=%zu, expected len=%zu\n",
		        (long long)r, len, expect_len);
	free(data);
	free(from);
	return ok;
}

/* Regression for the gnostr-pool/pleblottery soak finding: multi-part
 * reqwest bodies used to fall back to publishing the raw MIME envelope. */
int test_api_kubo_rpc_pubsub_multipart(void) {
	const char* ipfs_path = "./tmp/test_api_kubo_rpc_mp";
	{
		char cmd[512];
		snprintf(cmd, sizeof(cmd), "rm -rf %s", ipfs_path);
		system(cmd);
	}
	char* peer_id = NULL;
	if (!drop_and_build_repository_without_bootstrap(ipfs_path, 0, &peer_id))
		return 0;
	free(peer_id);
	struct IpfsNode* node = NULL;
	if (!ipfs_node_offline_new(ipfs_path, &node))
		return 0;
	if (!ipfs_http_rpc_start(node, "/ip4/127.0.0.1/tcp/0", 1)) {
		ipfs_node_free(node);
		return 0;
	}
	uint64_t sid = ipfs_pubsub_local_subscribe(node, "mp-topic");
	char bound[128];
	unsigned int port = 0;
	int ok = sid != 0 &&
	         ipfs_http_rpc_bound_addr(node, bound, sizeof(bound)) &&
	         sscanf(bound, "/ip4/127.0.0.1/tcp/%u", &port) == 1 && port > 0;
	char resp[4096];

	/* 1. reqwest shape: text field BEFORE the file part, another field AFTER */
	if (ok) {
		const char* body =
		        "------reqwest-b\r\n"
		        "Content-Disposition: form-data; name=\"meta\"\r\n\r\n"
		        "ignore-meta\r\n"
		        "------reqwest-b\r\n"
		        "Content-Disposition: form-data; name=\"data\"; filename=\"msg.txt\"\r\n"
		        "Content-Type: application/octet-stream\r\n\r\n"
		        "hello-reqwest-file\r\n"
		        "------reqwest-b\r\n"
		        "Content-Disposition: form-data; name=\"tail\"\r\n\r\n"
		        "ignore-tail\r\n"
		        "------reqwest-b--\r\n";
		ok = rpc_pubsub_post(port, "mp-topic", "multipart/form-data; boundary=----reqwest-b", body, resp, sizeof(resp)) &&
		     strstr(resp, "200 OK") != NULL &&
		     hub_expect_one(sid, "hello-reqwest-file", strlen("hello-reqwest-file"));
	}

	/* 2. curl -F data=@file single-part shape */
	if (ok) {
		const char* body =
		        "--curl-b\r\n"
		        "Content-Disposition: form-data; name=\"data\"; filename=\"a.bin\"\r\n"
		        "Content-Type: application/octet-stream\r\n\r\n"
		        "single-file-ok\r\n"
		        "--curl-b--\r\n";
		ok = rpc_pubsub_post(port, "mp-topic", "multipart/form-data; boundary=curl-b", body, resp, sizeof(resp)) &&
		     strstr(resp, "200 OK") != NULL &&
		     hub_expect_one(sid, "single-file-ok", strlen("single-file-ok"));
	}

	/* 3. malformed multipart (no matching boundary) must 400 and NOT publish */
	if (ok) {
		const char* body = "this is not a valid multipart envelope";
		ok = rpc_pubsub_post(port, "mp-topic", "multipart/form-data; boundary=missing-b", body, resp, sizeof(resp)) &&
		     strstr(resp, "400 Bad Request") != NULL;
		uint8_t* data = NULL;
		size_t len = 0;
		if (ok && ipfs_pubsub_local_next(sid, 150, &data, &len, NULL, NULL, NULL) != 0) {
			fprintf(stderr, "malformed multipart leaked a message into the hub\n");
			free(data);
			ok = 0;
		}
		free(data);
	}

	/* 4. raw body still works */
	if (ok) {
		const char* body = "raw-body-ok";
		ok = rpc_pubsub_post(port, "mp-topic", "application/octet-stream", body, resp, sizeof(resp)) &&
		     strstr(resp, "200 OK") != NULL &&
		     hub_expect_one(sid, "raw-body-ok", strlen("raw-body-ok"));
	}

	if (sid)
		ipfs_pubsub_local_unsubscribe(sid);
	ipfs_http_rpc_stop(node);
	ipfs_node_free(node);
	return ok;
}

/* Regression for the pleblottery soak finding: pubsub/sub emitted a bare
 * "\n" chunk on idle, breaking strict NDJSON deserializers. Kubo emits
 * nothing on idle; every emitted line must be a non-empty JSON envelope. */
int test_api_kubo_rpc_pubsub_stream_ndjson(void) {
	const char* ipfs_path = "./tmp/test_api_kubo_rpc_ndjson";
	{
		char cmd[512];
		snprintf(cmd, sizeof(cmd), "rm -rf %s", ipfs_path);
		system(cmd);
	}
	char* peer_id = NULL;
	if (!drop_and_build_repository_without_bootstrap(ipfs_path, 0, &peer_id))
		return 0;
	free(peer_id);
	struct IpfsNode* node = NULL;
	if (!ipfs_node_offline_new(ipfs_path, &node))
		return 0;
	if (!ipfs_http_rpc_start(node, "/ip4/127.0.0.1/tcp/0", 1)) {
		ipfs_node_free(node);
		return 0;
	}
	char bound[128];
	unsigned int port = 0;
	int ok = ipfs_http_rpc_bound_addr(node, bound, sizeof(bound)) &&
	         sscanf(bound, "/ip4/127.0.0.1/tcp/%u", &port) == 1 && port > 0;

	int fd = -1;
	if (ok) {
		fd = socket(AF_INET, SOCK_STREAM, 0);
		struct timeval tv = {0, 300 * 1000};
		setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		struct sockaddr_in addr;
		memset(&addr, 0, sizeof(addr));
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = inet_addr("127.0.0.1");
		addr.sin_port = htons(port);
		ok = connect(fd, (struct sockaddr*)&addr, sizeof(addr)) == 0;
	}
	if (ok) {
		const char* req = "GET /api/v0/pubsub/sub?arg=ndjson-topic HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
		ok = write(fd, req, strlen(req)) == (ssize_t)strlen(req);
	}

	char stream[8192];
	size_t slen = 0;
	/* read headers */
	while (ok && slen < sizeof(stream) - 1) {
		ssize_t n = read(fd, stream + slen, sizeof(stream) - 1 - slen);
		if (n <= 0) {
			ok = 0;
			break;
		}
		slen += (size_t)n;
		stream[slen] = '\0';
		if (strstr(stream, "\r\n\r\n") != NULL)
			break;
	}
	if (ok)
		ok = strstr(stream, "200 OK") != NULL;
	char* body_start = ok ? strstr(stream, "\r\n\r\n") + 4 : NULL;

	/* 2.5s idle: zero body bytes may arrive (no bare-newline keepalives) */
	if (ok) {
		size_t before = slen;
		char extra[256];
		ssize_t n = read(fd, extra, sizeof(extra));
		ok = n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) && slen == before;
		if (!ok)
			fprintf(stderr, "pubsub/sub emitted %zd idle byte(s) — NDJSON keepalive regression\n", n);
	}

	/* publish one message and verify a single clean JSON line arrives */
	if (ok) {
		char resp[2048];
		ok = rpc_pubsub_post(port, "ndjson-topic", "application/octet-stream", "ndjson-ping", resp, sizeof(resp)) &&
		     strstr(resp, "200 OK") != NULL;
		if (!ok)
			fprintf(stderr, "ndjson pub failed: %s\n", resp);
	}
	if (ok) {
		struct timeval tv = {2, 0};
		setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		char* line = NULL;
		while (ok && slen < sizeof(stream) - 1) {
			line = strstr(body_start, "\r\n");
			if (line != NULL && strchr(line + 2, '\n') != NULL)
				break;
			ssize_t n = read(fd, stream + slen, sizeof(stream) - 1 - slen);
			if (n <= 0) {
				ok = 0;
				break;
			}
			slen += (size_t)n;
			stream[slen] = '\0';
		}
		ok = ok && line != NULL && strstr(line + 2, "{\"from\":\"") == line + 2 &&
		     strstr(line + 2, "\n") != NULL &&
		     strstr(line + 2, "\n\n") == NULL;
		if (!ok)
			fprintf(stderr, "ndjson stream mismatch: %s\n", body_start);
	}

	if (fd >= 0)
		close(fd);
	ipfs_http_rpc_stop(node);
	ipfs_node_free(node);
	return ok;
}

/* Browser CSRF / CORS gate: requests without Origin (curl/reqwest/CLI) pass;
 * non-loopback Origins get 403 before dispatch (including pubsub/sub); allowed
 * loopback or CIPFS_API_ALLOW_ORIGIN origins are echoed instead of ACAO: *. */
int test_api_kubo_rpc_origin_check(void) {
	const char* ipfs_path = "./tmp/test_api_kubo_rpc_origin";
	{
		char cmd[512];
		snprintf(cmd, sizeof(cmd), "rm -rf %s", ipfs_path);
		system(cmd);
	}
	char* peer_id = NULL;
	if (!drop_and_build_repository_without_bootstrap(ipfs_path, 0, &peer_id))
		return 0;
	free(peer_id);
	struct IpfsNode* node = NULL;
	if (!ipfs_node_offline_new(ipfs_path, &node))
		return 0;
	if (!ipfs_http_rpc_start(node, "/ip4/127.0.0.1/tcp/0", 1)) {
		ipfs_node_free(node);
		return 0;
	}
	uint64_t sid = ipfs_pubsub_local_subscribe(node, "origin-topic");
	char bound[128];
	unsigned int port = 0;
	int ok = sid != 0 &&
	         ipfs_http_rpc_bound_addr(node, bound, sizeof(bound)) &&
	         sscanf(bound, "/ip4/127.0.0.1/tcp/%u", &port) == 1 && port > 0;

	const char* saved_allow = getenv("CIPFS_API_ALLOW_ORIGIN");
	char* saved_copy = saved_allow ? strdup(saved_allow) : NULL;
	unsetenv("CIPFS_API_ALLOW_ORIGIN");
	char resp[4096];

	/* 1. No Origin header: accepted, and no wildcard ACAO emitted. */
	if (ok) {
		ok = rpc_pubsub_post(port, "origin-topic", "text/plain", "no-origin-ok", resp, sizeof(resp)) &&
		     strstr(resp, "200 OK") != NULL &&
		     strstr(resp, "Access-Control-Allow-Origin") == NULL &&
		     hub_expect_one(sid, "no-origin-ok", strlen("no-origin-ok"));
	}
	/* 2. Cross-site Origin POST is 403 and never reaches the hub. */
	if (ok) {
		const char* req =
		        "POST /api/v0/pubsub/pub?arg=origin-topic HTTP/1.1\r\n"
		        "Host: 127.0.0.1\r\n"
		        "Origin: https://evil.example\r\n"
		        "Content-Type: text/plain\r\n"
		        "Content-Length: 12\r\n\r\n"
		        "csrf-blocked";
		ok = rpc_request((int)port, req, resp, sizeof(resp)) &&
		     strstr(resp, "403 Forbidden") != NULL;
		uint8_t* data = NULL;
		size_t len = 0;
		if (ok && ipfs_pubsub_local_next(sid, 150, &data, &len, NULL, NULL, NULL) != 0) {
			fprintf(stderr, "cross-site Origin POST leaked a message into the hub\n");
			free(data);
			ok = 0;
		}
	}
	/* 3. Cross-site Origin on pubsub/sub is rejected before streaming starts. */
	if (ok) {
		const char* req =
		        "GET /api/v0/pubsub/sub?arg=origin-topic HTTP/1.1\r\n"
		        "Host: 127.0.0.1\r\n"
		        "Origin: https://evil.example\r\n\r\n";
		ok = rpc_request((int)port, req, resp, sizeof(resp)) &&
		     strstr(resp, "403 Forbidden") != NULL;
	}
	/* 4. Loopback Origins (localhost / 127.0.0.1) are echoed, not "*". */
	if (ok) {
		const char* req =
		        "GET /api/v0/id HTTP/1.1\r\n"
		        "Host: localhost\r\n"
		        "origin: http://localhost:8080\r\n\r\n";
		ok = rpc_request((int)port, req, resp, sizeof(resp)) &&
		     strstr(resp, "200 OK") != NULL &&
		     strstr(resp, "Access-Control-Allow-Origin: http://localhost:8080\r\n") != NULL &&
		     strstr(resp, "Vary: Origin\r\n") != NULL &&
		     strstr(resp, "Access-Control-Allow-Origin: *") == NULL;
	}
	if (ok) {
		const char* req =
		        "GET /api/v0/id HTTP/1.1\r\n"
		        "Host: localhost\r\n"
		        "Origin: http://127.0.0.1:5000\r\n\r\n";
		ok = rpc_request((int)port, req, resp, sizeof(resp)) &&
		     strstr(resp, "200 OK") != NULL &&
		     strstr(resp, "Access-Control-Allow-Origin: http://127.0.0.1:5000\r\n") != NULL;
	}
	/* 5. Prefix lookalikes and sandboxed "null" origins are rejected. */
	if (ok) {
		const char* req =
		        "GET /api/v0/id HTTP/1.1\r\n"
		        "Host: localhost\r\n"
		        "Origin: http://localhost.evil.example\r\n\r\n";
		ok = rpc_request((int)port, req, resp, sizeof(resp)) &&
		     strstr(resp, "403 Forbidden") != NULL;
	}
	if (ok) {
		const char* req =
		        "GET /api/v0/id HTTP/1.1\r\n"
		        "Host: localhost\r\n"
		        "Origin: null\r\n\r\n";
		ok = rpc_request((int)port, req, resp, sizeof(resp)) &&
		     strstr(resp, "403 Forbidden") != NULL;
	}
	/* 6. CIPFS_API_ALLOW_ORIGIN opts in one explicit origin. */
	if (ok) {
		setenv("CIPFS_API_ALLOW_ORIGIN", "https://randymcmillan.github.io", 1);
		const char* req =
		        "GET /api/v0/id HTTP/1.1\r\n"
		        "Host: localhost\r\n"
		        "Origin: https://randymcmillan.github.io\r\n\r\n";
		ok = rpc_request((int)port, req, resp, sizeof(resp)) &&
		     strstr(resp, "200 OK") != NULL &&
		     strstr(resp, "Access-Control-Allow-Origin: https://randymcmillan.github.io\r\n") != NULL;
		const char* bad =
		        "GET /api/v0/id HTTP/1.1\r\n"
		        "Host: localhost\r\n"
		        "Origin: https://evil.example\r\n\r\n";
		ok = ok && rpc_request((int)port, bad, resp, sizeof(resp)) &&
		     strstr(resp, "403 Forbidden") != NULL;
	}

	if (saved_copy) {
		setenv("CIPFS_API_ALLOW_ORIGIN", saved_copy, 1);
		free(saved_copy);
	} else {
		unsetenv("CIPFS_API_ALLOW_ORIGIN");
	}
	ipfs_pubsub_local_unsubscribe(sid);
	ipfs_http_rpc_stop(node);
	ipfs_node_free(node);
	return ok;
}

/* Kubo 0.43.0 CORS preflight (OPTIONS /api/v0/...) + streaming expose headers
 * + arbitrary Host parity (LAN / SSH-tunnel clients are not Host-filtered). */
int test_api_kubo_rpc_cors_preflight(void) {
	const char* ipfs_path = "./tmp/test_api_kubo_rpc_preflight";
	{
		char cmd[512];
		snprintf(cmd, sizeof(cmd), "rm -rf %s", ipfs_path);
		system(cmd);
	}
	char* peer_id = NULL;
	if (!drop_and_build_repository_without_bootstrap(ipfs_path, 0, &peer_id))
		return 0;
	free(peer_id);
	struct IpfsNode* node = NULL;
	if (!ipfs_node_offline_new(ipfs_path, &node))
		return 0;
	if (!ipfs_http_rpc_start(node, "/ip4/127.0.0.1/tcp/0", 1)) {
		ipfs_node_free(node);
		return 0;
	}
	char bound[128];
	unsigned int port = 0;
	int ok = ipfs_http_rpc_bound_addr(node, bound, sizeof(bound)) &&
	         sscanf(bound, "/ip4/127.0.0.1/tcp/%u", &port) == 1 && port > 0;

	const char* saved_allow = getenv("CIPFS_API_ALLOW_ORIGIN");
	char* saved_copy = saved_allow ? strdup(saved_allow) : NULL;
	unsetenv("CIPFS_API_ALLOW_ORIGIN");
	char resp[4096];

	/* 1. Valid loopback preflight -> 204 + echoed origin/method/headers/Vary. */
	if (ok) {
		const char* req =
		        "OPTIONS /api/v0/add HTTP/1.1\r\n"
		        "Host: localhost\r\n"
		        "Origin: http://localhost:8080\r\n"
		        "Access-Control-Request-Method: POST\r\n"
		        "Access-Control-Request-Headers: content-type\r\n\r\n";
		ok = rpc_request((int)port, req, resp, sizeof(resp)) &&
		     strstr(resp, "204 No Content") != NULL &&
		     strstr(resp, "Access-Control-Allow-Origin: http://localhost:8080\r\n") != NULL &&
		     strstr(resp, "Access-Control-Allow-Methods: POST\r\n") != NULL &&
		     strstr(resp, "Access-Control-Allow-Headers: content-type\r\n") != NULL &&
		     strstr(resp, "Access-Control-Max-Age: 600\r\n") != NULL &&
		     strstr(resp, "Vary: Origin, Access-Control-Request-Method, Access-Control-Request-Headers\r\n") != NULL;
	}
	/* 2. Evil Origin preflight is rejected with 403 before dispatch. */
	if (ok) {
		const char* req =
		        "OPTIONS /api/v0/id HTTP/1.1\r\n"
		        "Host: localhost\r\n"
		        "Origin: https://evil.example\r\n"
		        "Access-Control-Request-Method: POST\r\n\r\n";
		ok = rpc_request((int)port, req, resp, sizeof(resp)) &&
		     strstr(resp, "403 Forbidden") != NULL;
	}
	/* 3. Unlisted request header suppresses ACAO (rs/cors/Kubo behavior). */
	if (ok) {
		const char* req =
		        "OPTIONS /api/v0/id HTTP/1.1\r\n"
		        "Host: localhost\r\n"
		        "Origin: http://localhost:8080\r\n"
		        "Access-Control-Request-Method: POST\r\n"
		        "Access-Control-Request-Headers: content-type,x-evil\r\n\r\n";
		ok = rpc_request((int)port, req, resp, sizeof(resp)) &&
		     strstr(resp, "204 No Content") != NULL &&
		     strstr(resp, "Access-Control-Allow-Origin") == NULL;
	}
	/* 4. Non-browser OPTIONS (no Origin) -> 204 without ACAO. */
	if (ok) {
		const char* req =
		        "OPTIONS /api/v0/id HTTP/1.1\r\n"
		        "Host: localhost\r\n"
		        "Access-Control-Request-Method: POST\r\n\r\n";
		ok = rpc_request((int)port, req, resp, sizeof(resp)) &&
		     strstr(resp, "204 No Content") != NULL &&
		     strstr(resp, "Access-Control-Allow-Origin") == NULL;
	}
	/* 5. POST with accepted Origin emits Kubo's streaming expose headers. */
	if (ok) {
		const char* req =
		        "POST /api/v0/version HTTP/1.1\r\n"
		        "Host: localhost\r\n"
		        "Origin: http://localhost:8080\r\n"
		        "Content-Length: 0\r\n\r\n";
		ok = rpc_request((int)port, req, resp, sizeof(resp)) &&
		     strstr(resp, "200 OK") != NULL &&
		     strstr(resp, "Access-Control-Allow-Origin: http://localhost:8080\r\n") != NULL &&
		     strstr(resp, "Access-Control-Expose-Headers: X-Stream-Output, X-Chunked-Output, X-Content-Length\r\n") != NULL;
	}
	/* 6. Arbitrary Host without Origin is accepted (Kubo 0.43.0 parity). */
	if (ok) {
		const char* req =
		        "POST /api/v0/version HTTP/1.1\r\n"
		        "Host: lan-alias.internal:5011\r\n"
		        "Content-Length: 0\r\n\r\n";
		ok = rpc_request((int)port, req, resp, sizeof(resp)) &&
		     strstr(resp, "200 OK") != NULL;
	}

	if (saved_copy) {
		setenv("CIPFS_API_ALLOW_ORIGIN", saved_copy, 1);
		free(saved_copy);
	} else {
		unsetenv("CIPFS_API_ALLOW_ORIGIN");
	}
	ipfs_http_rpc_stop(node);
	ipfs_node_free(node);
	return ok;
}

static long rpc_now_ms(void) {
	struct timeval tv;
	gettimeofday(&tv, NULL);
	return (long)tv.tv_sec * 1000L + tv.tv_usec / 1000L;
}

/* A stalled request body must not head-of-line block /api/v0/id or pubsub,
 * and ipfs_node_free() must stop the RPC listener and drain an open pubsub/sub
 * stream without leaking the detached stream thread into freed node state. */
int test_api_kubo_rpc_concurrent_stop(void) {
	const char* ipfs_path = "./tmp/test_api_kubo_rpc_conc";
	{
		char cmd[512];
		snprintf(cmd, sizeof(cmd), "rm -rf %s", ipfs_path);
		system(cmd);
	}
	char* peer_id = NULL;
	if (!drop_and_build_repository_without_bootstrap(ipfs_path, 0, &peer_id))
		return 0;
	free(peer_id);
	struct IpfsNode* node = NULL;
	if (!ipfs_node_offline_new(ipfs_path, &node))
		return 0;
	if (!ipfs_http_rpc_start(node, "/ip4/127.0.0.1/tcp/0", 1)) {
		ipfs_node_free(node);
		return 0;
	}
	char bound[128];
	unsigned int port = 0;
	int ok = ipfs_http_rpc_bound_addr(node, bound, sizeof(bound)) &&
	         sscanf(bound, "/ip4/127.0.0.1/tcp/%u", &port) == 1 && port > 0;

	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = inet_addr("127.0.0.1");
	addr.sin_port = htons(port);

	int sub_fd = -1;
	if (ok) {
		sub_fd = socket(AF_INET, SOCK_STREAM, 0);
		struct timeval tv = {2, 0};
		setsockopt(sub_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		ok = connect(sub_fd, (struct sockaddr*)&addr, sizeof(addr)) == 0;
	}
	if (ok) {
		const char* req = "GET /api/v0/pubsub/sub?arg=conc-topic HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
		char hdrs[1024];
		size_t hl = 0;
		ok = write(sub_fd, req, strlen(req)) == (ssize_t)strlen(req);
		while (ok && hl < sizeof(hdrs) - 1) {
			ssize_t n = read(sub_fd, hdrs + hl, sizeof(hdrs) - 1 - hl);
			if (n <= 0) {
				ok = 0;
				break;
			}
			hl += (size_t)n;
			hdrs[hl] = '\0';
			if (strstr(hdrs, "\r\n\r\n") != NULL)
				break;
		}
		ok = ok && strstr(hdrs, "200 OK") != NULL;
	}

	/* Stall a POST body: Content-Length says 100 bytes, only 5 arrive. */
	int stalled_fd = -1;
	if (ok) {
		stalled_fd = socket(AF_INET, SOCK_STREAM, 0);
		ok = connect(stalled_fd, (struct sockaddr*)&addr, sizeof(addr)) == 0;
	}
	if (ok) {
		const char* partial =
		        "POST /api/v0/pubsub/pub?arg=conc-topic HTTP/1.1\r\n"
		        "Host: 127.0.0.1\r\n"
		        "Content-Length: 100\r\n\r\n"
		        "short";
		ok = write(stalled_fd, partial, strlen(partial)) == (ssize_t)strlen(partial);
		usleep(100 * 1000);
	}

	/* /api/v0/id must answer promptly despite the stalled body. */
	if (ok) {
		char resp[4096];
		long t0 = rpc_now_ms();
		ok = rpc_request((int)port, "GET /api/v0/id HTTP/1.1\r\nHost: localhost\r\n\r\n",
		                 resp, sizeof(resp)) &&
		     strstr(resp, "200 OK") != NULL;
		long dt = rpc_now_ms() - t0;
		if (!ok || dt > 1000) {
			fprintf(stderr, "concurrent /api/v0/id blocked behind stalled body: ok=%d dt=%ldms\n", ok, dt);
			ok = 0;
		}
	}

	/* pubsub/pub + pubsub/sub must also work while that body is stalled.
	 * Wire envelopes multibase-u base64url-encode data: "conc-ping" -> "uY29uYy1waW5n". */
	if (ok) {
		char resp[2048];
		long t1 = rpc_now_ms();
		ok = rpc_pubsub_post(port, "conc-topic", "application/octet-stream", "conc-ping", resp, sizeof(resp)) &&
		     strstr(resp, "200 OK") != NULL;
		char stream[4096];
		size_t sl = 0;
		while (ok && sl < sizeof(stream) - 1) {
			ssize_t n = read(sub_fd, stream + sl, sizeof(stream) - 1 - sl);
			if (n <= 0) {
				ok = 0;
				break;
			}
			sl += (size_t)n;
			stream[sl] = '\0';
			if (strstr(stream, "\"data\":\"uY29uYy1waW5n\"") != NULL)
				break;
		}
		long dt = rpc_now_ms() - t1;
		ok = ok && strstr(stream, "\"data\":\"uY29uYy1waW5n\"") != NULL && dt <= 1000;
		if (!ok)
			fprintf(stderr, "concurrent pubsub roundtrip failed (dt=%ldms): %s\n", dt, stream);
	}

	/* Free the node directly with BOTH connections still open. */
	long t_stop = rpc_now_ms();
	ipfs_node_free(node);
	long stop_dt = rpc_now_ms() - t_stop;
	if (stop_dt > 3000) {
		fprintf(stderr, "ipfs_node_free with active pubsub/sub + stalled POST took %ldms\n", stop_dt);
		ok = 0;
	}

	int probe = socket(AF_INET, SOCK_STREAM, 0);
	if (probe >= 0) {
		if (connect(probe, (struct sockaddr*)&addr, sizeof(addr)) == 0) {
			fprintf(stderr, "RPC port %u still accepting after ipfs_node_free\n", port);
			ok = 0;
		}
		close(probe);
	}
	if (sub_fd >= 0)
		close(sub_fd);
	if (stalled_fd >= 0)
		close(stalled_fd);
	return ok;
}

/* HTTP/1.1 Transfer-Encoding: chunked request bodies (curl -F file=@/dev/stdin
 * and streaming HTTP clients send chunked when body length is unknown). */
int test_api_kubo_rpc_chunked_add(void) {
	const char* ipfs_path = "./tmp/test_api_kubo_rpc_chunked";
	{
		char cmd[512];
		snprintf(cmd, sizeof(cmd), "rm -rf %s", ipfs_path);
		system(cmd);
	}
	char* peer_id = NULL;
	if (!drop_and_build_repository_without_bootstrap(ipfs_path, 0, &peer_id))
		return 0;
	free(peer_id);
	struct IpfsNode* node = NULL;
	if (!ipfs_node_offline_new(ipfs_path, &node))
		return 0;
	if (!ipfs_http_rpc_start(node, "/ip4/127.0.0.1/tcp/0", 1)) {
		ipfs_node_free(node);
		return 0;
	}
	char bound[128];
	unsigned int port = 0;
	int ok = ipfs_http_rpc_bound_addr(node, bound, sizeof(bound)) &&
	         sscanf(bound, "/ip4/127.0.0.1/tcp/%u", &port) == 1 && port > 0;

	const char* payload = "chunked-upload-payload-0123456789";
	char mp[512];
	int ml = snprintf(mp, sizeof(mp),
	                  "--chunk-b\r\nContent-Disposition: form-data; name=\"file\"; filename=\"c.txt\"\r\n"
	                  "Content-Type: application/octet-stream\r\n\r\n%s\r\n--chunk-b--\r\n",
	                  payload);
	ok = ok && ml > 0 && (size_t)ml < sizeof(mp);

	int fd = -1;
	if (ok) {
		fd = socket(AF_INET, SOCK_STREAM, 0);
		struct timeval tv = {3, 0};
		setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		struct sockaddr_in addr;
		memset(&addr, 0, sizeof(addr));
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = inet_addr("127.0.0.1");
		addr.sin_port = htons(port);
		ok = connect(fd, (struct sockaddr*)&addr, sizeof(addr)) == 0;
	}
	if (ok) {
		const char* head =
		        "POST /api/v0/add?pin=true HTTP/1.1\r\n"
		        "Host: 127.0.0.1\r\n"
		        "Content-Type: multipart/form-data; boundary=chunk-b\r\n"
		        "Transfer-Encoding: chunked\r\n\r\n";
		ok = write(fd, head, strlen(head)) == (ssize_t)strlen(head);
		/* Split the multipart envelope across awkward boundaries (13, 64, rest). */
		size_t off = 0, sizes[3] = {13, 64, (size_t)ml - 77};
		for (int i = 0; ok && i < 3; i++) {
			char ch[32];
			int cl = snprintf(ch, sizeof(ch), "%zx\r\n", sizes[i]);
			ok = write(fd, ch, (size_t)cl) == cl &&
			     write(fd, mp + off, sizes[i]) == (ssize_t)sizes[i] &&
			     write(fd, "\r\n", 2) == 2;
			off += sizes[i];
		}
		ok = ok && write(fd, "0\r\n\r\n", 5) == 5;
	}
	char resp[4096];
	char cid[64] = "";
	if (ok) {
		size_t rl = 0;
		while (rl < sizeof(resp) - 1) {
			ssize_t n = read(fd, resp + rl, sizeof(resp) - 1 - rl);
			if (n <= 0)
				break;
			rl += (size_t)n;
			resp[rl] = '\0';
		}
		close(fd);
		fd = -1;
		char* h = strstr(resp, "\"Hash\":\"");
		if (!h || !strstr(resp, "200 OK")) {
			fprintf(stderr, "chunked /add failed: %s\n", resp);
			ok = 0;
		} else {
			h += 8;
			size_t n = 0;
			while (h[n] && h[n] != '"' && n < sizeof(cid) - 1) {
				cid[n] = h[n];
				n++;
			}
			cid[n] = '\0';
		}
	}

	if (ok) {
		char cat_req[256];
		snprintf(cat_req, sizeof(cat_req),
		         "POST /api/v0/cat?arg=%s HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 0\r\n\r\n", cid);
		char cat_resp[4096];
		ok = rpc_request((int)port, cat_req, cat_resp, sizeof(cat_resp)) &&
		     strstr(cat_resp, payload) != NULL;
		if (!ok)
			fprintf(stderr, "chunked /cat mismatch: %s\n", cat_resp);
	}

	/* Chunked raw pubsub/pub body in two chunks. */
	uint64_t sid = ok ? ipfs_pubsub_local_subscribe(node, "chunk-topic") : 0;
	ok = ok && sid != 0;
	if (ok) {
		fd = socket(AF_INET, SOCK_STREAM, 0);
		struct timeval tv = {3, 0};
		setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		struct sockaddr_in addr;
		memset(&addr, 0, sizeof(addr));
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = inet_addr("127.0.0.1");
		addr.sin_port = htons(port);
		ok = connect(fd, (struct sockaddr*)&addr, sizeof(addr)) == 0;
	}
	if (ok) {
		const char* req =
		        "POST /api/v0/pubsub/pub?arg=chunk-topic HTTP/1.1\r\n"
		        "Host: 127.0.0.1\r\n"
		        "Transfer-Encoding: chunked\r\n\r\n"
		        "7\r\nchunked\r\n"
		        "4\r\n-pub\r\n"
		        "0\r\n\r\n";
		ok = write(fd, req, strlen(req)) == (ssize_t)strlen(req);
		char rbuf[1024];
		size_t rl = 0;
		while (rl < sizeof(rbuf) - 1) {
			ssize_t n = read(fd, rbuf + rl, sizeof(rbuf) - 1 - rl);
			if (n <= 0)
				break;
			rl += (size_t)n;
			rbuf[rl] = '\0';
		}
		close(fd);
		ok = strstr(rbuf, "200 OK") != NULL && hub_expect_one(sid, "chunked-pub", 11);
	}

	if (sid)
		ipfs_pubsub_local_unsubscribe(sid);
	ipfs_http_rpc_stop(node);
	ipfs_node_free(node);
	return ok;
}
