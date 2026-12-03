/* Dedicated HTTP gateway listener (Addresses.Gateway).
 *
 * The gateway request handler (api_serve_gateway_internal in core/api.c —
 * /ipfs/<cid> and /ipns/<name> with Range/HEAD/content-type/DNSLink) was
 * only reachable on the API port and in-process tests; nothing bound the
 * configured Gateway address, so browsers/tools expecting the classic
 * :8080-style endpoint found nothing (#18). This is a deliberately small
 * accept loop: parse the request line + Range header, hand the fd to the
 * existing handler (which writes the whole response), close.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <netinet/in.h>

#include "ipfs/core/gateway.h"
#include "ipfs/core/api.h"
#include "ipfs/core/blossom.h"

struct gateway_conn_param {
	int socket;
	struct IpfsNode* this_node;
};
#include "ipfs/core/ipfs_node.h"
#include "libp2p/utils/logger.h"

#define GATEWAY_MAX_HEAD 8192

static void *gateway_connection_thread(void *arg) {
	struct gateway_conn_param* params = (struct gateway_conn_param*)arg;
	int fd = params->socket;
	struct IpfsNode* node = params->this_node;
	free(params);

	char head[GATEWAY_MAX_HEAD + 1];
	size_t got = 0;
	/* Read until end of headers (\r\n\r\n) or the cap. Browsers and curl
	 * send the whole head in one segment on LAN; loop for slow clients. */
	while (got < GATEWAY_MAX_HEAD) {
		ssize_t r = recv(fd, head + got, GATEWAY_MAX_HEAD - got, 0);
		if (r <= 0)
			break;
		got += (size_t)r;
		head[got] = 0;
		if (strstr(head, "\r\n\r\n") != NULL || strstr(head, "\n\n") != NULL)
			break;
	}
	if (got == 0) {
		close(fd);
		return NULL;
	}
	head[got] = 0;

	/* Request line: METHOD SP PATH SP HTTP/... */
	char method[8] = "";
	char target[4096] = "";
	if (sscanf(head, "%7s %4095s", method, target) != 2) {
		const char* bad = "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\n\r\n";
		(void)!write(fd, bad, strlen(bad));
		close(fd);
		return NULL;
	}
	int is_head = (strcmp(method, "HEAD") == 0);

	/* Blossom routes (#39): PUT /upload, GET|HEAD|DELETE /<sha256>,
	 * GET /list/<pubkey>. Handles its own body reads + responses. */
	{
		char btarget[4096];
		snprintf(btarget, sizeof(btarget), "%s", target);
		char* q = strchr(btarget, '?');
		if (q != NULL)
			*q = 0;
		const char* hdr_end = strstr(head, "\r\n\r\n");
		long body_start = hdr_end != NULL ? (long)(hdr_end - head) + 4 : -1;
		if (ipfs_blossom_try_handle(fd, method, btarget, head, body_start, got, node)) {
			close(fd);
			return NULL;
		}
	}

	if (strcmp(method, "GET") != 0 && !is_head) {
		const char* na = "HTTP/1.1 405 Method Not Allowed\r\nAllow: GET, HEAD\r\nContent-Length: 0\r\n\r\n";
		(void)!write(fd, na, strlen(na));
		close(fd);
		return NULL;
	}

	/* Range header (case-insensitive scan of the head). */
	char range[256] = "";
	{
		const char* p = head;
		while ((p = strchr(p, '\n')) != NULL) {
			p++;
			if (*p == '\r' || *p == '\n' || *p == 0)
				break;
			if (strncasecmp(p, "Range:", 6) == 0) {
				p += 6;
				while (*p == ' ' || *p == '\t') p++;
				size_t n = 0;
				while (p[n] != 0 && p[n] != '\r' && p[n] != '\n' && n < sizeof(range) - 1) {
					range[n] = p[n];
					n++;
				}
				range[n] = 0;
				break;
			}
		}
	}

	/* Split path?query. */
	char* query = strchr(target, '?');
	if (query != NULL)
		*query++ = 0;

	if (!ipfs_core_api_serve_gateway_ex(fd, target, query, range[0] ? range : NULL, is_head, node)) {
		const char* nf = "HTTP/1.1 404 Not Found\r\nContent-Length: 9\r\n\r\nnot found";
		(void)!write(fd, nf, strlen(nf));
	}
	close(fd);
	return NULL;
}

void *ipfs_gateway_listen_thread(void *arg) {
	struct IpfsNode* local_node = (struct IpfsNode*)arg;
	const char* gw = NULL;
	if (local_node->repo && local_node->repo->config &&
	    local_node->repo->config->addresses && local_node->repo->config->addresses->gateway)
		gw = local_node->repo->config->addresses->gateway;
	if (gw == NULL) {
		libp2p_logger_info("gateway", "No Addresses.Gateway configured; gateway listener disabled.\n");
		return NULL;
	}

	/* /ip4/<ip>/tcp/<port> */
	char ip[64];
	unsigned int port = 0;
	if (sscanf(gw, "/ip4/%63[^/]/tcp/%u", ip, &port) != 2 || port == 0) {
		libp2p_logger_error("gateway", "Unsupported Gateway address '%s' (need /ip4/<ip>/tcp/<port>).\n", gw);
		return NULL;
	}
	if (strcmp(ip, "0.0.0.0") == 0)
		strcpy(ip, "0.0.0.0");

	int s = socket(AF_INET, SOCK_STREAM, 0);
	if (s < 0) {
		libp2p_logger_error("gateway", "socket() failed.\n");
		return NULL;
	}
	int one = 1;
	setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons((uint16_t)port);
	if (inet_pton(AF_INET, ip, &addr.sin_addr) != 1) {
		libp2p_logger_error("gateway", "Bad gateway IP '%s'.\n", ip);
		close(s);
		return NULL;
	}
	if (bind(s, (struct sockaddr*)&addr, sizeof(addr)) < 0 || listen(s, 16) < 0) {
		libp2p_logger_error("gateway", "bind/listen on %s:%u failed (in use?).\n", ip, port);
		close(s);
		return NULL;
	}
	libp2p_logger_info("gateway", "HTTP gateway listening on %s:%u (/ipfs/, /ipns/)\n", ip, port);

	for (;;) {
		int fd = accept(s, NULL, NULL);
		if (fd < 0)
			break;
		struct gateway_conn_param* params = (struct gateway_conn_param*)malloc(sizeof(struct gateway_conn_param));
		if (params == NULL) {
			close(fd);
			continue;
		}
		params->socket = fd;
		params->this_node = local_node;
		/* Blossom PUTs run the unixfs importer on this thread; its chunk
		 * frames (256KB) overflow the default 512KB secondary-thread
		 * stack on macOS. Give gateway connections room. */
		pthread_attr_t attr;
		pthread_attr_init(&attr);
		pthread_attr_setstacksize(&attr, 8L * 1024L * 1024L);
		pthread_t tid;
		if (pthread_create(&tid, &attr, gateway_connection_thread, params) == 0)
			pthread_detach(tid);
		else {
			free(params);
			close(fd);
		}
		pthread_attr_destroy(&attr);
	}
	close(s);
	return NULL;
}
