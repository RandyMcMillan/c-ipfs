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
#include <errno.h>
#include <pthread.h>
#include <poll.h>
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

/* ---------------------------------------------------------------------------
 * Listener instances (#49 phase 5b)
 *
 * Same per-node instance model as the API listener: the embedder boots N
 * in-process nodes, each optionally serving its own gateway. The daemon's
 * config-driven listener is a wrapper over this machinery.
 * --------------------------------------------------------------------------- */

#define GATEWAY_MAX_INSTANCES 8

struct gateway_instance {
	struct IpfsNode* node;
	int server_fd;
	volatile int shutting_down;
	char bound_ip[64];
	uint16_t bound_port;
	pthread_t thread;
};

static struct gateway_instance* gateway_instances[GATEWAY_MAX_INSTANCES];
static pthread_mutex_t gateway_registry_lock = PTHREAD_MUTEX_INITIALIZER;

static struct gateway_instance* gateway_instance_for_node_locked(struct IpfsNode* node)
{
	for (int i = 0; i < GATEWAY_MAX_INSTANCES; i++)
		if (gateway_instances[i] && gateway_instances[i]->node == node)
			return gateway_instances[i];
	return NULL;
}

static void* gateway_accept_loop(void* arg)
{
	struct gateway_instance* inst = (struct gateway_instance*)arg;

	while (!inst->shutting_down) {
		struct pollfd pfd = { .fd = inst->server_fd, .events = POLLIN };
		int ready = poll(&pfd, 1, 1000);
		if (ready < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (ready == 0)
			continue;
		if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))
			break; /* stop() shut the fd down */

		int fd = accept(inst->server_fd, NULL, NULL);
		if (fd < 0) {
			if (inst->shutting_down)
				break;
			continue;
		}
		struct gateway_conn_param* params = (struct gateway_conn_param*)malloc(sizeof(struct gateway_conn_param));
		if (params == NULL) {
			close(fd);
			continue;
		}
		params->socket = fd;
		params->this_node = inst->node;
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

	/* The owning thread closes — stop() only shutdown()s. */
	close(inst->server_fd);
	inst->server_fd = -1;
	return NULL;
}

int ipfs_gateway_start(struct IpfsNode* node, const char* addr, int loopback_only)
{
	if (node == NULL)
		return 0;

	const char* effective = addr;
	if (effective == NULL && node->repo && node->repo->config &&
	    node->repo->config->addresses && node->repo->config->addresses->gateway)
		effective = node->repo->config->addresses->gateway;
	if (effective == NULL) {
		libp2p_logger_info("gateway", "No Addresses.Gateway configured; gateway listener disabled.\n");
		return 0;
	}

	/* /ip4/<ip>/tcp/<port> (port 0 = ephemeral) */
	char ip[64];
	unsigned int port = 0;
	if (sscanf(effective, "/ip4/%63[^/]/tcp/%u", ip, &port) != 2 || port > 65535) {
		libp2p_logger_error("gateway", "Unsupported Gateway address '%s' (need /ip4/<ip>/tcp/<port>).\n", effective);
		return 0;
	}

	if (loopback_only && strncmp(ip, "127.", 4) != 0) {
		libp2p_logger_error("gateway", "refusing non-loopback bind %s (loopback_only set)\n", ip);
		return 0;
	}

	struct gateway_instance* inst = (struct gateway_instance*)calloc(1, sizeof(*inst));
	if (inst == NULL)
		return 0;
	inst->node = node;
	snprintf(inst->bound_ip, sizeof(inst->bound_ip), "%s", ip);

	pthread_mutex_lock(&gateway_registry_lock);
	if (gateway_instance_for_node_locked(node) != NULL) {
		pthread_mutex_unlock(&gateway_registry_lock);
		libp2p_logger_error("gateway", "node already has a gateway listener\n");
		free(inst);
		return 0;
	}
	int slot = -1;
	for (int i = 0; i < GATEWAY_MAX_INSTANCES; i++)
		if (!gateway_instances[i]) { slot = i; break; }
	if (slot < 0) {
		pthread_mutex_unlock(&gateway_registry_lock);
		libp2p_logger_error("gateway", "instance registry full (max %d)\n", GATEWAY_MAX_INSTANCES);
		free(inst);
		return 0;
	}

	int s = socket(AF_INET, SOCK_STREAM, 0);
	if (s < 0) {
		pthread_mutex_unlock(&gateway_registry_lock);
		libp2p_logger_error("gateway", "socket() failed.\n");
		free(inst);
		return 0;
	}
	int one = 1;
	setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	struct sockaddr_in sa;
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons((uint16_t)port);
	if (inet_pton(AF_INET, ip, &sa.sin_addr) != 1) {
		pthread_mutex_unlock(&gateway_registry_lock);
		libp2p_logger_error("gateway", "Bad gateway IP '%s'.\n", ip);
		close(s);
		free(inst);
		return 0;
	}
	if (bind(s, (struct sockaddr*)&sa, sizeof(sa)) < 0 || listen(s, 16) < 0) {
		pthread_mutex_unlock(&gateway_registry_lock);
		libp2p_logger_error("gateway", "bind/listen on %s:%u failed (in use?).\n", ip, port);
		close(s);
		free(inst);
		return 0;
	}
	if (port == 0) {
		struct sockaddr_in actual;
		socklen_t alen = sizeof(actual);
		if (getsockname(s, (struct sockaddr*)&actual, &alen) == 0)
			port = ntohs(actual.sin_port);
	}
	inst->server_fd = s;
	inst->bound_port = (uint16_t)port;
	gateway_instances[slot] = inst;
	pthread_mutex_unlock(&gateway_registry_lock);

	if (pthread_create(&inst->thread, NULL, gateway_accept_loop, inst) != 0) {
		pthread_mutex_lock(&gateway_registry_lock);
		for (int i = 0; i < GATEWAY_MAX_INSTANCES; i++)
			if (gateway_instances[i] == inst) gateway_instances[i] = NULL;
		pthread_mutex_unlock(&gateway_registry_lock);
		close(s);
		free(inst);
		return 0;
	}

	libp2p_logger_info("gateway", "HTTP gateway listening on %s:%u (/ipfs/, /ipns/)\n", ip, port);
	return 1;
}

int ipfs_gateway_stop(struct IpfsNode* node)
{
	pthread_mutex_lock(&gateway_registry_lock);
	struct gateway_instance* inst = gateway_instance_for_node_locked(node);
	if (inst) {
		for (int i = 0; i < GATEWAY_MAX_INSTANCES; i++)
			if (gateway_instances[i] == inst) gateway_instances[i] = NULL;
	}
	pthread_mutex_unlock(&gateway_registry_lock);
	if (inst == NULL)
		return 0;

	inst->shutting_down = 1;
	if (inst->server_fd >= 0)
		shutdown(inst->server_fd, SHUT_RDWR); /* wakes poll; owner closes */
	pthread_join(inst->thread, NULL);
	free(inst);
	return 1;
}

int ipfs_gateway_bound_addr(struct IpfsNode* node, char* out, size_t out_len)
{
	pthread_mutex_lock(&gateway_registry_lock);
	struct gateway_instance* inst = gateway_instance_for_node_locked(node);
	int ok = 0;
	if (inst) {
		int n = snprintf(out, out_len, "/ip4/%s/tcp/%u", inst->bound_ip, inst->bound_port);
		ok = (n > 0 && (size_t)n < out_len);
	}
	pthread_mutex_unlock(&gateway_registry_lock);
	return ok;
}
