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
#include <sys/stat.h>
#include <fcntl.h>
#include <time.h>
#include <netinet/in.h>

#include "ipfs/core/gateway.h"
#include "ipfs/core/api.h"
#include "ipfs/core/blossom.h"

struct gateway_instance {
	struct IpfsNode* node;
	int server_fd;
	volatile int shutting_down;
	char bound_ip[64];
	uint16_t bound_port;
	pthread_t thread;
	pthread_mutex_t conn_lock;
	pthread_cond_t conn_cond;
	int active_conns;
};

struct gateway_conn_param {
	int socket;
	struct IpfsNode* this_node;
	struct gateway_instance* inst;
};
#include "ipfs/core/ipfs_node.h"
#include "libp2p/utils/logger.h"

#define GATEWAY_MAX_HEAD 8192

static void* gateway_connection_thread_inner(void* arg);

static void* gateway_connection_thread(void* arg) {
	struct gateway_conn_param* params = (struct gateway_conn_param*)arg;
	struct gateway_instance* inst = params->inst;
	gateway_connection_thread_inner(arg);
	pthread_mutex_lock(&inst->conn_lock);
	inst->active_conns--;
	pthread_cond_broadcast(&inst->conn_cond);
	pthread_mutex_unlock(&inst->conn_lock);
	return NULL;
}

#define GATEWAY_IDLE_TIMEOUT_SECS 30
#define GATEWAY_MAX_REQS_PER_CONN 1000

static int gateway_header_has_token(const char* head, const char* name, const char* token) {
	size_t nl = strlen(name);
	size_t tl = strlen(token);
	const char* p = head;
	while ((p = strchr(p, '\n')) != NULL) {
		p++;
		if (*p == '\r' || *p == '\n' || *p == 0)
			break;
		if (strncasecmp(p, name, nl) == 0 && p[nl] == ':') {
			const char* v = p + nl + 1;
			const char* end = strchr(v, '\r');
			if (end == NULL)
				end = v + strlen(v);
			for (const char* q = v; q + tl <= end; q++) {
				if (strncasecmp(q, token, tl) == 0)
					return 1;
			}
		}
	}
	return 0;
}

static long long gateway_content_length(const char* head) {
	const char* name = "Content-Length";
	size_t nl = strlen(name);
	const char* p = head;
	while ((p = strchr(p, '\n')) != NULL) {
		p++;
		if (*p == '\r' || *p == '\n' || *p == 0)
			break;
		if (strncasecmp(p, name, nl) == 0 && p[nl] == ':')
			return strtoll(p + nl + 1, NULL, 10);
	}
	return -1;
}

static void gateway_write_simple(int fd, const char* status, const char* ctype,
                                 const char* body, size_t body_len, int keep_alive) {
	char hdr[512];
	int n = snprintf(hdr, sizeof(hdr),
	                 "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
	                 "Connection: %s\r\n\r\n",
	                 status, ctype, body_len, keep_alive ? "keep-alive" : "close");
	if (n > 0)
		(void)!write(fd, hdr, (size_t)n);
	if (body_len > 0)
		(void)!write(fd, body, body_len);
}

static void* gateway_connection_thread_inner(void* arg) {
	struct gateway_conn_param* params = (struct gateway_conn_param*)arg;
	int fd = params->socket;
	struct IpfsNode* node = params->this_node;
	struct gateway_instance* inst = params->inst;
	free(params);

	char head[GATEWAY_MAX_HEAD + 1];
	size_t buffered = 0;
	int reqs = 0;
	head[0] = 0;

	for (;;) {
		char* hdr_end = strstr(head, "\r\n\r\n");
		size_t sep_len = 4;
		if (hdr_end == NULL) {
			hdr_end = strstr(head, "\n\n");
			sep_len = 2;
		}
		time_t deadline = time(NULL) + GATEWAY_IDLE_TIMEOUT_SECS;
		while (hdr_end == NULL) {
			/* Poll in short slices so ipfs_gateway_stop() wakes idle
			 * keep-alive connections promptly. */
			if (inst->shutting_down || reqs >= GATEWAY_MAX_REQS_PER_CONN ||
			    buffered >= GATEWAY_MAX_HEAD || time(NULL) >= deadline)
				goto done;
			struct pollfd pfd = {.fd = fd, .events = POLLIN};
			int pr = poll(&pfd, 1, 250);
			if (pr < 0) {
				if (errno == EINTR)
					continue;
				goto done;
			}
			if (pr == 0)
				continue;
			if (pfd.revents & (POLLERR | POLLNVAL))
				goto done;
			ssize_t r = recv(fd, head + buffered, GATEWAY_MAX_HEAD - buffered, 0);
			if (r <= 0) {
				if (r < 0 && errno == EINTR)
					continue;
				goto done;
			}
			buffered += (size_t)r;
			head[buffered] = 0;
			hdr_end = strstr(head, "\r\n\r\n");
			sep_len = 4;
			if (hdr_end == NULL) {
				hdr_end = strstr(head, "\n\n");
				sep_len = 2;
			}
		}

		size_t head_len = (size_t)(hdr_end - head) + sep_len;
		char method[8] = "";
		char target[4096] = "";
		char http_ver[16] = "";
		if (sscanf(head, "%7s %4095s %15s", method, target, http_ver) != 3) {
			gateway_write_simple(fd, "400 Bad Request", "text/plain", "", 0, 0);
			goto done;
		}
		int is_head = (strcmp(method, "HEAD") == 0);

		int keep_alive = (reqs + 1 < GATEWAY_MAX_REQS_PER_CONN) && !inst->shutting_down;
		if (keep_alive) {
			if (strcmp(http_ver, "HTTP/1.1") == 0)
				keep_alive = !gateway_header_has_token(head, "Connection", "close");
			else
				keep_alive = gateway_header_has_token(head, "Connection", "keep-alive") &&
				             !gateway_header_has_token(head, "Connection", "close");
			if (gateway_header_has_token(head, "Transfer-Encoding", "chunked"))
				keep_alive = 0;
		}

		long long cl = gateway_content_length(head);
		if (cl < 0)
			cl = 0;
		int bodyless = (strcmp(method, "GET") == 0 || is_head || strcmp(method, "DELETE") == 0);
		if (bodyless && cl > 0)
			keep_alive = 0;
		/* PUT/POST: keep alive only when the whole body is already in our
		 * buffer, so bytes consumed from fd can never desync the next request. */
		if (!bodyless && (cl <= 0 || cl > BLOSSOM_MAX_UPLOAD ||
		                  buffered < head_len + (size_t)cl))
			keep_alive = 0;

		size_t consumed = head_len;

		/* Blossom routes (#39): PUT /upload, GET|HEAD|DELETE /<sha256>,
		 * GET /list/<pubkey>. Handles its own body reads + responses. */
		{
			char btarget[4096];
			snprintf(btarget, sizeof(btarget), "%s", target);
			char* q = strchr(btarget, '?');
			if (q != NULL)
				*q = 0;
			if (ipfs_blossom_try_handle(fd, method, btarget, target, head, (long)head_len, buffered, node)) {
				if (!bodyless)
					consumed = head_len + (size_t)cl;
				goto next_request;
			}
		}

		if (strcmp(method, "GET") != 0 && !is_head) {
			gateway_write_simple(fd, "405 Method Not Allowed", "text/plain", "", 0, keep_alive);
			goto next_request;
		}

		/* Registered static prefixes (#49): a matched prefix claims the
		 * namespace: misses inside it 404 here, never fall through to /ipfs. */
		if (ipfs_gateway_try_static_ex(fd, is_head, target, keep_alive, node))
			goto next_request;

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
					while (*p == ' ' || *p == '\t')
						p++;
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

		if (!ipfs_core_api_serve_gateway_ex2(fd, target, query, range[0] ? range : NULL, is_head, keep_alive, node))
			gateway_write_simple(fd, "404 Not Found", "text/plain", "not found", 9, keep_alive);

	next_request:
		if (!keep_alive || consumed > buffered)
			goto done;
		reqs++;
		buffered -= consumed;
		memmove(head, head + consumed, buffered);
		head[buffered] = 0;
	}

done:
	close(fd);
	return NULL;
}

/* ---- static dir serving (#49: ipfs_ffi_node_add_static) ------------------
 * Per-node (prefix -> dir) registrations served by the gateway listener.
 * GET/HEAD only; content-type by extension; ".." rejected; empty/dir paths
 * serve index.html. */
struct gateway_static_entry {
	struct IpfsNode* node;
	char prefix[128];
	char dir[512];
	struct gateway_static_entry* next;
};
static struct gateway_static_entry* gateway_statics = NULL;
static pthread_mutex_t gateway_static_lock = PTHREAD_MUTEX_INITIALIZER;
#define GATEWAY_STATIC_MAX 16

int ipfs_gateway_add_static(struct IpfsNode* node, const char* prefix, const char* dir) {
	if (node == NULL || prefix == NULL || prefix[0] != '/' || dir == NULL || dir[0] == 0)
		return 0;
	if (strlen(prefix) >= 128 || strlen(dir) >= 512)
		return 0;
	struct stat st;
	if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode))
		return 0;
	pthread_mutex_lock(&gateway_static_lock);
	/* replace an existing (node, prefix) registration; else append */
	struct gateway_static_entry* e = NULL;
	int count = 0;
	for (struct gateway_static_entry* c = gateway_statics; c != NULL; c = c->next) {
		count++;
		if (c->node == node && strcmp(c->prefix, prefix) == 0)
			e = c;
	}
	if (e == NULL) {
		if (count >= GATEWAY_STATIC_MAX) {
			pthread_mutex_unlock(&gateway_static_lock);
			return 0;
		}
		e = (struct gateway_static_entry*)calloc(1, sizeof(*e));
		if (e == NULL) {
			pthread_mutex_unlock(&gateway_static_lock);
			return 0;
		}
		e->node = node;
		snprintf(e->prefix, sizeof(e->prefix), "%s", prefix);
		e->next = gateway_statics;
		gateway_statics = e;
	}
	snprintf(e->dir, sizeof(e->dir), "%s", dir);
	pthread_mutex_unlock(&gateway_static_lock);
	libp2p_logger_info("gateway", "static prefix %s -> %s\n", prefix, dir);
	return 1;
}

static const char* gateway_static_content_type(const char* path) {
	const char* dot = strrchr(path, '.');
	if (dot == NULL)
		return "application/octet-stream";
	if (strcmp(dot, ".html") == 0 || strcmp(dot, ".htm") == 0)
		return "text/html";
	if (strcmp(dot, ".js") == 0 || strcmp(dot, ".mjs") == 0)
		return "text/javascript";
	if (strcmp(dot, ".css") == 0)
		return "text/css";
	if (strcmp(dot, ".json") == 0 || strcmp(dot, ".map") == 0)
		return "application/json";
	if (strcmp(dot, ".png") == 0)
		return "image/png";
	if (strcmp(dot, ".jpg") == 0 || strcmp(dot, ".jpeg") == 0)
		return "image/jpeg";
	if (strcmp(dot, ".svg") == 0)
		return "image/svg+xml";
	if (strcmp(dot, ".ico") == 0)
		return "image/x-icon";
	if (strcmp(dot, ".woff") == 0)
		return "font/woff";
	if (strcmp(dot, ".woff2") == 0)
		return "font/woff2";
	if (strcmp(dot, ".txt") == 0)
		return "text/plain";
	if (strcmp(dot, ".wasm") == 0)
		return "application/wasm";
	return "application/octet-stream";
}

/* serve target from a registered static prefix; returns 1 when the prefix
 * matched (response written — 200 or 404), 0 when no prefix claims it */
int ipfs_gateway_try_static(int fd, int is_head, const char* target, struct IpfsNode* node) {
	return ipfs_gateway_try_static_ex(fd, is_head, target, 0, node);
}

int ipfs_gateway_try_static_ex(int fd, int is_head, const char* target, int keep_alive, struct IpfsNode* node) {
	const char* conn_hdr = keep_alive ? "keep-alive" : "close";
	const char* rel = NULL;
	char dir[512];
	dir[0] = 0;
	pthread_mutex_lock(&gateway_static_lock);
	for (struct gateway_static_entry* e = gateway_statics; e != NULL; e = e->next) {
		if (e->node != node)
			continue;
		size_t pl = strlen(e->prefix);
		if (strncmp(target, e->prefix, pl) == 0 && (target[pl] == 0 || target[pl] == '/')) {
			rel = target + pl;
			snprintf(dir, sizeof(dir), "%s", e->dir);
			break;
		}
	}
	pthread_mutex_unlock(&gateway_static_lock);
	if (rel == NULL)
		return 0;
	while (*rel == '/')
		rel++;

	char path[1024];
	if (*rel == 0 || rel[strlen(rel) - 1] == '/')
		snprintf(path, sizeof(path), "%s/%sindex.html", dir, rel);
	else
		snprintf(path, sizeof(path), "%s/%s", dir, rel);
	if (strstr(rel, "..") != NULL) {
		char bad[128];
		int bl = snprintf(bad, sizeof(bad), "HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\nConnection: %s\r\n\r\n", conn_hdr);
		(void)!write(fd, bad, (size_t)bl);
		return 1;
	}

	int f = open(path, O_RDONLY);
	struct stat st;
	if (f < 0 || fstat(f, &st) != 0 || !S_ISREG(st.st_mode)) {
		if (f >= 0)
			close(f);
		char nf[160];
		int nl = snprintf(nf, sizeof(nf), "HTTP/1.1 404 Not Found\r\nContent-Length: 9\r\nConnection: %s\r\n\r\nnot found", conn_hdr);
		(void)!write(fd, nf, (size_t)nl);
		return 1;
	}
	char hdr[512];
	int hl = snprintf(hdr, sizeof(hdr),
	                  "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nContent-Length: %lld\r\nAccess-Control-Allow-Origin: *\r\nConnection: %s\r\n\r\n",
	                  gateway_static_content_type(path), (long long)st.st_size, conn_hdr);
	if (hl > 0)
		(void)!write(fd, hdr, (size_t)hl);
	if (!is_head) {
		char buf[65536];
		ssize_t r;
		while ((r = read(f, buf, sizeof(buf))) > 0) {
			if (write(fd, buf, (size_t)r) != r)
				break;
		}
	}
	close(f);
	return 1;
}

/* ---------------------------------------------------------------------------
 * Listener instances (#49 phase 5b)
 *
 * Same per-node instance model as the API listener: the embedder boots N
 * in-process nodes, each optionally serving its own gateway. The daemon's
 * config-driven listener is a wrapper over this machinery.
 * --------------------------------------------------------------------------- */

#define GATEWAY_MAX_INSTANCES 8

static struct gateway_instance* gateway_instances[GATEWAY_MAX_INSTANCES];
static pthread_mutex_t gateway_registry_lock = PTHREAD_MUTEX_INITIALIZER;

static struct gateway_instance* gateway_instance_for_node_locked(struct IpfsNode* node) {
	for (int i = 0; i < GATEWAY_MAX_INSTANCES; i++)
		if (gateway_instances[i] && gateway_instances[i]->node == node)
			return gateway_instances[i];
	return NULL;
}

static void* gateway_accept_loop(void* arg) {
	struct gateway_instance* inst = (struct gateway_instance*)arg;

	while (!inst->shutting_down) {
		struct pollfd pfd = {.fd = inst->server_fd, .events = POLLIN};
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
		params->inst = inst;
		pthread_mutex_lock(&inst->conn_lock);
		inst->active_conns++;
		pthread_mutex_unlock(&inst->conn_lock);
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
			pthread_mutex_lock(&inst->conn_lock);
			inst->active_conns--;
			pthread_mutex_unlock(&inst->conn_lock);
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

int ipfs_gateway_start(struct IpfsNode* node, const char* addr, int loopback_only) {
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
		if (!gateway_instances[i]) {
			slot = i;
			break;
		}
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

	pthread_mutex_init(&inst->conn_lock, NULL);
	pthread_cond_init(&inst->conn_cond, NULL);
	if (pthread_create(&inst->thread, NULL, gateway_accept_loop, inst) != 0) {
		pthread_mutex_lock(&gateway_registry_lock);
		for (int i = 0; i < GATEWAY_MAX_INSTANCES; i++)
			if (gateway_instances[i] == inst)
				gateway_instances[i] = NULL;
		pthread_mutex_unlock(&gateway_registry_lock);
		pthread_mutex_destroy(&inst->conn_lock);
		pthread_cond_destroy(&inst->conn_cond);
		close(s);
		free(inst);
		return 0;
	}

	libp2p_logger_info("gateway", "HTTP gateway listening on %s:%u (/ipfs/, /ipns/)\n", ip, port);
	return 1;
}

int ipfs_gateway_stop(struct IpfsNode* node) {
	pthread_mutex_lock(&gateway_registry_lock);
	struct gateway_instance* inst = gateway_instance_for_node_locked(node);
	if (inst) {
		for (int i = 0; i < GATEWAY_MAX_INSTANCES; i++)
			if (gateway_instances[i] == inst)
				gateway_instances[i] = NULL;
	}
	pthread_mutex_unlock(&gateway_registry_lock);
	if (inst == NULL)
		return 0;

	inst->shutting_down = 1;
	if (inst->server_fd >= 0)
		shutdown(inst->server_fd, SHUT_RDWR); /* wakes poll; owner closes */
	pthread_join(inst->thread, NULL);

	/* Connection threads are detached: drain in-flight requests before
	 * freeing the instance so a slow handler never signals a destroyed
	 * condvar or touches a freed node. */
	pthread_mutex_lock(&inst->conn_lock);
	if (inst->active_conns > 0) {
		struct timespec ts;
		clock_gettime(CLOCK_REALTIME, &ts);
		ts.tv_sec += 15;
		while (inst->active_conns > 0) {
			if (pthread_cond_timedwait(&inst->conn_cond, &inst->conn_lock, &ts) == ETIMEDOUT)
				break;
		}
	}
	int drained = (inst->active_conns == 0);
	pthread_mutex_unlock(&inst->conn_lock);
	if (drained) {
		pthread_mutex_destroy(&inst->conn_lock);
		pthread_cond_destroy(&inst->conn_cond);
		free(inst);
	} else {
		libp2p_logger_error("gateway", "stop: %d connection(s) still active after 15s; deferring instance free\n",
		                    inst->active_conns);
	}
	return 1;
}

int ipfs_gateway_bound_addr(struct IpfsNode* node, char* out, size_t out_len) {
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
