#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <poll.h>
#include <pthread.h>

#include "ipfs/core/api_kubo_rpc.h"
#include "ipfs/core/api.h"
#include "ipfs/core/http_request.h"
#include "libp2p/utils/urlencode.h"
#include "libp2p/utils/logger.h"

#define DEFAULT_HTTP_RPC_PORT 5011
#define HTTP_RESP_404 "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n"
#define HTTP_RESP_403 "HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
#define HTTP_RPC_MAX_REQUEST (32 * 1024 * 1024)

/* api.c's multipart helpers (global there) */
extern char* boundary_find(char* str, char* boundary, char** filename, char** contenttype);
extern size_t boundary_size(char* str, char* boundary, size_t limit);

static char* find_bytes(char* hay, size_t hay_len, const char* needle, size_t nlen) {
	if (nlen == 0 || hay_len < nlen)
		return NULL;
	for (size_t i = 0; i + nlen <= hay_len; i++)
		if (memcmp(hay + i, needle, nlen) == 0)
			return hay + i;
	return NULL;
}

/* header lookup in the raw request head (case-insensitive name); returns the
 * value start or NULL. Value runs to end of line (caller bounds it). */
static const char* header_value(char* head, size_t head_len, const char* name) {
	size_t nlen = strlen(name);
	char* p = head;
	char* end = head + head_len;
	while (p < end) {
		char* eol = find_bytes(p, (size_t)(end - p), "\r\n", 2);
		if (!eol)
			break;
		if ((size_t)(eol - p) > nlen && strncasecmp(p, name, nlen) == 0 && p[nlen] == ':') {
			const char* v = p + nlen + 1;
			while (v < eol && (*v == ' ' || *v == '\t'))
				v++;
			return v;
		}
		p = eol + 2;
	}
	return NULL;
}

static int raw_ensure(int fd, char* raw, size_t cap, size_t* pos, size_t* len) {
	if (*pos < *len)
		return 1;
	ssize_t r = read(fd, raw, cap);
	if (r <= 0)
		return 0;
	*pos = 0;
	*len = (size_t)r;
	return 1;
}

static int read_exact_body(int fd, char* raw, size_t raw_cap, size_t* raw_pos, size_t* raw_len,
                           char* dst, size_t n) {
	size_t got = 0;
	while (got < n) {
		if (!raw_ensure(fd, raw, raw_cap, raw_pos, raw_len))
			return 0;
		size_t avail = *raw_len - *raw_pos;
		size_t take = (n - got < avail) ? (n - got) : avail;
		memcpy(dst + got, raw + *raw_pos, take);
		*raw_pos += take;
		got += take;
	}
	return 1;
}

static int read_crlf_line(int fd, char* raw, size_t raw_cap, size_t* raw_pos, size_t* raw_len,
                          char* line, size_t line_cap) {
	size_t n = 0;
	while (n < line_cap) {
		if (!raw_ensure(fd, raw, raw_cap, raw_pos, raw_len))
			return -1;
		char c = raw[(*raw_pos)++];
		if (c == '\r') {
			if (!raw_ensure(fd, raw, raw_cap, raw_pos, raw_len))
				return -1;
			if (raw[(*raw_pos)++] != '\n')
				return -1;
			line[n] = '\0';
			return (int)n;
		}
		line[n++] = c;
	}
	return -1;
}

/* Decode an HTTP/1.1 Transfer-Encoding: chunked body into *buf + *len. */
static int read_chunked_into(int fd, char** buf, size_t* cap, size_t* len,
                             char* raw, size_t raw_cap, size_t* raw_pos, size_t* raw_len) {
	char line[1024];
	for (;;) {
		int ll = read_crlf_line(fd, raw, raw_cap, raw_pos, raw_len, line, sizeof(line));
		if (ll < 0)
			return 0;
		char* semi = strchr(line, ';');
		if (semi)
			*semi = '\0';
		if (line[0] == '\0')
			return 0;
		char* end = NULL;
		unsigned long long sz = strtoull(line, &end, 16);
		if (end == line || *end != '\0' || sz > HTTP_RPC_MAX_REQUEST)
			return 0;
		if (sz == 0) {
			do {
				ll = read_crlf_line(fd, raw, raw_cap, raw_pos, raw_len, line, sizeof(line));
				if (ll < 0)
					return 0;
			} while (ll > 0);
			return 1;
		}
		if (*len + sz + 2 > HTTP_RPC_MAX_REQUEST)
			return 0;
		if (*len + (size_t)sz + 2 > *cap) {
			size_t ncap = *cap;
			while (ncap < *len + (size_t)sz + 2)
				ncap *= 2;
			if (ncap > HTTP_RPC_MAX_REQUEST)
				ncap = HTTP_RPC_MAX_REQUEST;
			char* nb = (char*)realloc(*buf, ncap);
			if (!nb)
				return 0;
			*buf = nb;
			*cap = ncap;
		}
		if (!read_exact_body(fd, raw, raw_cap, raw_pos, raw_len, *buf + *len, (size_t)sz))
			return 0;
		*len += (size_t)sz;
		char crlf[2];
		if (!read_exact_body(fd, raw, raw_cap, raw_pos, raw_len, crlf, 2) ||
		    crlf[0] != '\r' || crlf[1] != '\n')
			return 0;
	}
}

/* Read the whole request: headers, then either Content-Length bytes or a
 * Transfer-Encoding: chunked body (curl -F file=@/dev/stdin and streaming
 * Go/Rust HTTP clients send chunked when the body size is not known up
 * front; previously only Content-Length was honored, dropping the body). */
static char* read_full_request(int fd, size_t* out_len) {
	size_t cap = 16384, len = 0, need = 0;
	int have_headers = 0;
	char* buf = (char*)malloc(cap);
	if (!buf)
		return NULL;
	for (;;) {
		if (len + 4096 > cap) {
			if (cap >= HTTP_RPC_MAX_REQUEST)
				break;
			cap *= 2;
			if (cap > HTTP_RPC_MAX_REQUEST)
				cap = HTTP_RPC_MAX_REQUEST;
			char* nb = (char*)realloc(buf, cap);
			if (!nb) {
				free(buf);
				return NULL;
			}
			buf = nb;
		}
		ssize_t r = read(fd, buf + len, cap - len);
		if (r <= 0)
			break;
		len += (size_t)r;
		if (!have_headers) {
			char* he = find_bytes(buf, len, "\r\n\r\n", 4);
			if (he) {
				have_headers = 1;
				size_t head_len = (size_t)(he - buf) + 4;
				const char* te = header_value(buf, head_len, "Transfer-Encoding");
				if (te) {
					size_t te_len = 0;
					while (te[te_len] && te[te_len] != '\r' && te[te_len] != '\n')
						te_len++;
					if (te_len >= 7 && strncasecmp(te + te_len - 7, "chunked", 7) == 0) {
						size_t raw_cap = cap;
						char* raw = (char*)malloc(raw_cap);
						if (!raw) {
							free(buf);
							return NULL;
						}
						size_t raw_len = len - head_len, raw_pos = 0;
						memcpy(raw, buf + head_len, raw_len);
						len = head_len;
						int ok = read_chunked_into(fd, &buf, &cap, &len, raw, raw_cap, &raw_pos, &raw_len);
						free(raw);
						if (!ok) {
							free(buf);
							return NULL;
						}
						*out_len = len;
						return buf;
					}
				}
				size_t content_length = 0;
				const char* cl = header_value(buf, head_len, "Content-Length");
				if (cl)
					content_length = (size_t)strtoul(cl, NULL, 10);
				need = head_len + content_length;
			}
		}
		if (have_headers && len >= need)
			break;
	}
	if (len == 0) {
		free(buf);
		return NULL;
	}
	*out_len = len;
	return buf;
}

/* multipart/form-data: extract the first part's content (kubo's pubsub pub
 * uploads the message as a file part).
 * Returns 1 when a part was extracted (including a valid empty part, where
 * *out_data is non-NULL and *out_len == 0), 0 when the request is not
 * multipart/form-data, and -1 when it IS multipart but malformed — callers
 * MUST reject -1 with 400 rather than publishing the raw MIME envelope. */
static int multipart_first_part(char* head, size_t head_len, char* body, size_t body_len,
                                uint8_t** out_data, size_t* out_len, char** fname_out) {
	const char* ct = header_value(head, head_len, "Content-Type");
	if (!ct || strncasecmp(ct, "multipart/form-data", 19) != 0)
		return 0;
	const char* b = strstr(ct, "boundary=");
	if (!b)
		return -1;
	b += 9;
	char boundary[128];
	size_t i = 0;
	if (*b == '"')
		b++;
	while (b[i] && b[i] != '"' && b[i] != '\r' && b[i] != '\n' && b[i] != ';' && b[i] != ' ' && i < sizeof(boundary) - 1) {
		boundary[i] = b[i];
		i++;
	}
	boundary[i] = '\0';
	if (i == 0)
		return -1;
	/* Walk parts: prefer the first file part (filename="..."), matching
     * kubo's FormFile("data") when a form carries extra text fields before
     * the file; fall back to the first part when none has a filename. */
	size_t cursor = 0;
	char* chosen = NULL;
	char* chosen_fname = NULL;
	size_t chosen_len = 0;
	int parts = 0;
	while (cursor < body_len) {
		char* content = boundary_find(body + cursor, boundary, fname_out, NULL);
		if (!content || content < body || (size_t)(content - body) >= body_len)
			break;
		char* part_fname = fname_out != NULL ? *fname_out : NULL;
		if (fname_out != NULL)
			*fname_out = NULL;
		size_t rem = body_len - (size_t)(content - body);
		size_t clen = boundary_size(content, boundary, rem);
		if (clen == 0) {
			/* Distinguish a valid empty part ("\r\n--<boundary>") from a
             * missing terminator: boundary_size returns 0 for both. */
			if (rem < 4 + i || memcmp(content, "\r\n--", 4) != 0 ||
			    memcmp(content + 4, boundary, i) != 0) {
				if (chosen == NULL)
					return -1;
				break;
			}
		}
		parts++;
		if (chosen == NULL || (chosen_fname == NULL && part_fname != NULL)) {
			chosen = content;
			chosen_fname = part_fname;
			chosen_len = clen;
		}
		if (part_fname != NULL)
			break; /* first file part wins */
		if (clen == 0)
			break;
		cursor = (size_t)(content - body) + clen;
	}
	if (parts == 0 || chosen == NULL)
		return -1;
	uint8_t* out = (uint8_t*)malloc(chosen_len > 0 ? chosen_len : 1);
	if (!out)
		return -1;
	if (chosen_len > 0)
		memcpy(out, chosen, chosen_len);
	if (fname_out != NULL)
		*fname_out = chosen_fname;
	*out_data = out;
	*out_len = chosen_len;
	return 1;
}

/* Bounded per-connection workers: a slow upload, slow reader, or pubsub/sub
 * stream must not block /api/v0/id behind it on the accept thread. */
#define HTTP_RPC_MAX_WORKERS 64
/* 8MB: /api/v0/add runs the unixfs importer on the worker thread; the default
 * secondary-thread stack (512KB on macOS) overflows on large imports
 * (SIGBUS via the chkstk guard page — observed 2026-12-05) */
#define HTTP_RPC_STACK_SIZE (8L * 1024L * 1024L)

/* CORS: the RPC API is unauthenticated, so only loopback origins (or the
 * operator's CIPFS_API_ALLOW_ORIGIN, "*" to disable the check) may call it
 * from a browser. The accepted Origin is echoed back per request thread. */
static __thread char tls_cors_origin[256];

static int origin_allowed(const char* origin) {
	const char* allow = getenv("CIPFS_API_ALLOW_ORIGIN");
	if (allow && strcmp(allow, "*") == 0)
		return 1;
	if (allow && *allow && strcmp(allow, origin) == 0)
		return 1;
	const char* h = NULL;
	if (strncmp(origin, "http://", 7) == 0)
		h = origin + 7;
	else if (strncmp(origin, "https://", 8) == 0)
		h = origin + 8;
	if (!h)
		return 0;
	static const char* const hosts[] = {"localhost", "127.0.0.1", "[::1]"};
	for (size_t i = 0; i < sizeof(hosts) / sizeof(hosts[0]); i++) {
		size_t n = strlen(hosts[i]);
		if (strncmp(h, hosts[i], n) == 0 && (h[n] == '\0' || h[n] == ':'))
			return 1;
	}
	return 0;
}

/* Browsers attach Origin to cross-origin POSTs (even mode:"no-cors") and
 * fetch/EventSource reads; reject non-loopback origins before any dispatch
 * (including pubsub/sub). Non-browser clients (curl, reqwest, CLI) omit
 * Origin and are unaffected. */
static int check_request_origin(int client_fd, char* hdrs, size_t hdrs_len) {
	tls_cors_origin[0] = '\0';
	const char* ov = header_value(hdrs, hdrs_len, "Origin");
	if (!ov)
		return 1;
	const char* end = hdrs + hdrs_len;
	char origin[256];
	size_t n = 0;
	while (ov + n < end && ov[n] != '\r' && ov[n] != '\n') {
		if (n >= sizeof(origin) - 1) {
			write(client_fd, HTTP_RESP_403, strlen(HTTP_RESP_403));
			return 0;
		}
		origin[n] = ov[n];
		n++;
	}
	origin[n] = '\0';
	if (!origin_allowed(origin)) {
		write(client_fd, HTTP_RESP_403, strlen(HTTP_RESP_403));
		return 0;
	}
	snprintf(tls_cors_origin, sizeof(tls_cors_origin), "%s", origin);
	return 1;
}

static ssize_t rpc_send(int fd, const void* buf, size_t len) {
#ifdef MSG_NOSIGNAL
	return send(fd, buf, len, MSG_NOSIGNAL);
#else
	return send(fd, buf, len, 0);
#endif
}

static int send_json_response(int client_fd, int status_code, const char* content_type,
                              const uint8_t* body, size_t body_len) {
	char header[1024];
	char cors[512] = "";
	if (tls_cors_origin[0])
		snprintf(cors, sizeof(cors),
		         "Access-Control-Allow-Origin: %s\r\n"
		         "Access-Control-Allow-Headers: X-Stream-Output, X-Chunked-Output, X-Content-Length\r\n"
		         "Access-Control-Expose-Headers: X-Stream-Output, X-Chunked-Output, X-Content-Length\r\n"
		         "Vary: Origin\r\n",
		         tls_cors_origin);
	const char* status_text = (status_code == 200) ? "200 OK" :
	                          (status_code == 400) ? "400 Bad Request" :
	                          (status_code == 500) ? "500 Internal Server Error" :
	                                                 "404 Not Found";
	int header_len = snprintf(header, sizeof(header),
	                          "HTTP/1.1 %s\r\n"
	                          "Content-Type: %s\r\n"
	                          "Content-Length: %zu\r\n"
	                          "%s"
	                          "Connection: close\r\n\r\n",
	                          status_text, content_type, body_len, cors);
	if (header_len <= 0 || (size_t)header_len >= sizeof(header))
		return 0;
	if (rpc_send(client_fd, header, (size_t)header_len) != header_len)
		return 0;
	if (body_len > 0 && rpc_send(client_fd, body, body_len) != (ssize_t)body_len)
		return 0;
	return 1;
}

/* Headers rs/cors (Kubo) accepts in Access-Control-Request-Headers by default
 * plus our streaming/RPC headers. */
static int preflight_header_allowed(const char* name, size_t len) {
	static const char* const allowed[] = {
	        "origin",
	        "accept",
	        "content-type",
	        "x-requested-with",
	        "x-stream-output",
	        "x-chunked-output",
	        "x-content-length",
	        "authorization",
	        "cache-control",
	        "pragma",
	};
	for (size_t i = 0; i < sizeof(allowed) / sizeof(allowed[0]); i++)
		if (strlen(allowed[i]) == len && strncasecmp(name, allowed[i], len) == 0)
			return 1;
	return 0;
}

/* Kubo 0.43.0 parity for browser CORS preflight (OPTIONS /api/v0/...):
 * 204 No Content with Vary: Origin, Access-Control-Request-Method,
 * Access-Control-Request-Headers and the accepted origin echoed (never "*").
 * Like rs/cors, an unlisted Access-Control-Request-Headers token suppresses
 * Access-Control-Allow-Origin so the browser blocks the actual request. */
static int send_options_preflight_response(int client_fd, char* hdrs, size_t hdrs_len) {
	char allow_methods[64] = "POST, GET, OPTIONS";
	char allow_headers[256] = "";
	int origin_ok = tls_cors_origin[0] != '\0';

	const char* end = hdrs + hdrs_len;
	const char* rm = header_value(hdrs, hdrs_len, "Access-Control-Request-Method");
	if (rm && rm < end) {
		size_t n = 0;
		while (rm + n < end && rm[n] != '\r' && rm[n] != '\n') {
			if (n >= sizeof(allow_methods) - 1)
				return 0;
			allow_methods[n] = rm[n];
			n++;
		}
		allow_methods[n] = '\0';
	}

	const char* rh = header_value(hdrs, hdrs_len, "Access-Control-Request-Headers");
	if (rh && rh < end) {
		size_t n = 0;
		while (rh + n < end && rh[n] != '\r' && rh[n] != '\n') {
			if (n >= sizeof(allow_headers) - 1)
				return 0;
			allow_headers[n] = rh[n];
			n++;
		}
		allow_headers[n] = '\0';
		const char* p = allow_headers;
		while (*p) {
			while (*p == ' ' || *p == '\t')
				p++;
			const char* tok = p;
			while (*p && *p != ',')
				p++;
			const char* tend = p;
			while (tend > tok && (tend[-1] == ' ' || tend[-1] == '\t'))
				tend--;
			if (tend == tok || !preflight_header_allowed(tok, (size_t)(tend - tok)))
				origin_ok = 0;
			if (*p == ',')
				p++;
		}
	}

	char resp[1024];
	int len = 0;
	if (!origin_ok) {
		len = snprintf(resp, sizeof(resp),
		               "HTTP/1.1 204 No Content\r\n"
		               "Vary: Origin, Access-Control-Request-Method, Access-Control-Request-Headers\r\n"
		               "Content-Length: 0\r\n"
		               "Connection: close\r\n\r\n");
	} else {
		char acrh[320] = "";
		if (allow_headers[0])
			snprintf(acrh, sizeof(acrh), "Access-Control-Allow-Headers: %s\r\n", allow_headers);
		len = snprintf(resp, sizeof(resp),
		               "HTTP/1.1 204 No Content\r\n"
		               "Access-Control-Allow-Origin: %s\r\n"
		               "Access-Control-Allow-Methods: %s\r\n"
		               "%s"
		               "Access-Control-Max-Age: 600\r\n"
		               "Vary: Origin, Access-Control-Request-Method, Access-Control-Request-Headers\r\n"
		               "Content-Length: 0\r\n"
		               "Connection: close\r\n\r\n",
		               tls_cors_origin, allow_methods, acrh);
	}
	if (len <= 0 || (size_t)len >= sizeof(resp))
		return 0;
	return rpc_send(client_fd, resp, (size_t)len) == len;
}

static void http_request_from_query(struct HttpRequest* request, const char* query) {
	if (!query || !request)
		return;
	char* q = strdup(query);
	if (!q)
		return;
	char* p = q;
	while (*p) {
		char* amp = strchr(p, '&');
		if (amp)
			*amp++ = '\0';
		char* eq = strchr(p, '=');
		char* name = p;
		char* value = NULL;
		if (eq) {
			*eq++ = '\0';
			value = libp2p_utils_url_decode(eq);
		}
		if (strcmp(name, "arg") == 0 && value) {
			libp2p_utils_vector_add(request->arguments, value);
		} else {
			struct HttpParam* hp = ipfs_core_http_param_new();
			if (hp) {
				hp->name = strdup(name);
				hp->value = value ? value : strdup("");
				libp2p_utils_vector_add(request->params, hp);
			} else if (value) {
				free(value);
			}
		}
		p = amp ? amp : p + strlen(p);
	}
	free(q);
}

/* Handles one request on the calling worker thread. The caller owns
 * client_fd and closes it after removing it from the instance's fd table. */
static void handle_http_client(int client_fd, struct IpfsNode* local_node) {
	struct timeval tv = {.tv_sec = 10, .tv_usec = 0};
	setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

	size_t bytes = 0;
	char* buffer = read_full_request(client_fd, &bytes);
	if (!buffer) {
		return;
	}

	char* line_end = find_bytes(buffer, bytes, "\r\n", 2);
	if (!line_end) {
		write(client_fd, HTTP_RESP_404, strlen(HTTP_RESP_404));
		free(buffer);
		return;
	}
	*line_end = '\0';

	char method[16] = "";
	char path[4096] = "";
	char version[16] = "";
	if (sscanf(buffer, "%15s %4095s %15s", method, path, version) != 3) {
		write(client_fd, HTTP_RESP_404, strlen(HTTP_RESP_404));
		free(buffer);
		return;
	}

	if (strncmp(path, "/api/v0/", 8) != 0) {
		write(client_fd, HTTP_RESP_404, strlen(HTTP_RESP_404));
		free(buffer);
		return;
	}

	/* Reject cross-site browser requests before any dispatch (incl. pubsub/sub).
	 * Host is intentionally not filtered: Kubo 0.43.0 accepts arbitrary Host on
	 * /api/v0 (LAN/SSH-tunnel/Tailscale clients), and a browser DNS-rebinding
	 * POST always carries the attacker's non-loopback Origin, blocked above. */
	{
		char* hdrs = line_end + 2;
		size_t hdrs_len = (size_t)(buffer + bytes - hdrs);
		char* he = find_bytes(hdrs, hdrs_len, "\r\n\r\n", 4);
		if (he)
			hdrs_len = (size_t)(he - hdrs) + 2;
		if (!check_request_origin(client_fd, hdrs, hdrs_len)) {
			free(buffer);
			return;
		}
		if (strcmp(method, "OPTIONS") == 0) {
			send_options_preflight_response(client_fd, hdrs, hdrs_len);
			free(buffer);
			return;
		}
	}

	char* query = strchr(path, '?');
	if (query)
		*query++ = '\0';

	const char* cmd_start = path + 8; /* after /api/v0/ */
	char* cmd_dup = strdup(cmd_start);
	if (!cmd_dup) {
		write(client_fd, HTTP_RESP_404, strlen(HTTP_RESP_404));
		free(buffer);
		return;
	}

	struct HttpRequest* request = ipfs_core_http_request_new();
	if (!request) {
		free(cmd_dup);
		write(client_fd, HTTP_RESP_404, strlen(HTTP_RESP_404));
		free(buffer);
		return;
	}

	request->command = cmd_dup;
	char* slash = strchr(cmd_dup, '/');
	if (slash) {
		*slash++ = '\0';
		request->sub_command = slash;
	}

	http_request_from_query(request, query);

	/* For POST, attach the body as request data (multipart first part when
     * the client uploads a file, else the raw body). Malformed multipart is
     * rejected with 400 — never fall back to publishing the MIME envelope. */
	if (strcmp(method, "POST") == 0) {
		char* body = find_bytes(line_end + 2, bytes - (size_t)(line_end + 2 - buffer), "\r\n\r\n", 4);
		if (body) {
			body += 4;
			size_t head_len = (size_t)(body - buffer);
			size_t body_len = bytes - head_len;
			if (body_len > 0) {
				char* part_fname = NULL;
				uint8_t* part_data = NULL;
				int mp = multipart_first_part(buffer, head_len, body, body_len,
				                              &part_data, &request->data_size, &part_fname);
				if (mp < 0) {
					const char* err_body = "{\"Message\":\"malformed multipart/form-data body\",\"Code\":0,\"Type\":\"error\"}";
					send_json_response(client_fd, 400, "application/json",
					                   (const uint8_t*)err_body, strlen(err_body));
					ipfs_core_http_request_free(request);
					free(buffer);
					return;
				}
				if (mp > 0) {
					request->data = part_data;
					if (part_fname != NULL)
						request->filename = strdup(part_fname);
				} else {
					request->data = (uint8_t*)malloc(body_len);
					if (request->data) {
						memcpy(request->data, body, body_len);
						request->data_size = body_len;
					}
				}
			}
		}
	}

	/* pubsub/sub is a long-lived stream; it runs on this connection's worker
	 * so ipfs_http_rpc_stop() waits for it before the node is torn down. */
	if (request->command && strcmp(request->command, "pubsub") == 0 &&
	    request->sub_command && strcmp(request->sub_command, "sub") == 0) {
		ipfs_core_http_pubsub_sub_stream(local_node, request, client_fd);
		ipfs_core_http_request_free(request);
		free(buffer);
		return;
	}

	struct HttpResponse* response = NULL;
	if (!ipfs_core_http_request_process(local_node, request, &response) || !response) {
		const char* err_body = "{\"Message\":\"Internal error\",\"Code\":0,\"Type\":\"error\"}";
		send_json_response(client_fd, 500, "application/json",
		                   (const uint8_t*)err_body, strlen(err_body));
	} else {
		send_json_response(client_fd, 200,
		                   response->content_type ? response->content_type : "application/json",
		                   response->bytes, response->bytes_size);
		ipfs_core_http_response_free(response);
	}

	ipfs_core_http_request_free(request);
	free(buffer);
}

/* ---------------------------------------------------------------------------
 * Listener instances (#49 phase 5)
 *
 * The API listener used to be a process-wide singleton (two globals: one
 * fd, one shutdown flag). The embedder model (gnostr-pool) boots N
 * in-process nodes, each needing its own loopback CoreAPI — so listeners
 * are now per-node instances in a small registry. The legacy blocking
 * entry point (daemon + older tests) is a wrapper over the same machinery.
 * --------------------------------------------------------------------------- */

#define HTTP_RPC_MAX_INSTANCES 8

struct http_rpc_instance {
	struct IpfsNode* node;
	int server_fd;
	volatile int shutting_down;
	char bound_ip[64];
	uint16_t bound_port;
	pthread_t thread;
	int own_thread; /* 1: accept loop runs on inst->thread; 0: caller's thread (legacy) */
	pthread_mutex_t conn_lock;
	pthread_cond_t conn_cond;
	int active_conns;
	int client_fds[HTTP_RPC_MAX_WORKERS];
	int stopping;
};

static struct http_rpc_instance* rpc_instances[HTTP_RPC_MAX_INSTANCES];
static pthread_mutex_t rpc_registry_lock = PTHREAD_MUTEX_INITIALIZER;

static struct http_rpc_instance* rpc_instance_alloc(struct IpfsNode* node, int own_thread) {
	struct http_rpc_instance* inst = (struct http_rpc_instance*)calloc(1, sizeof(*inst));
	if (!inst)
		return NULL;
	inst->node = node;
	inst->own_thread = own_thread;
	inst->server_fd = -1;
	pthread_mutex_init(&inst->conn_lock, NULL);
	pthread_cond_init(&inst->conn_cond, NULL);
	return inst;
}

static void rpc_instance_free(struct http_rpc_instance* inst) {
	if (!inst)
		return;
	pthread_mutex_destroy(&inst->conn_lock);
	pthread_cond_destroy(&inst->conn_cond);
	free(inst);
}

static int rpc_worker_acquire(struct http_rpc_instance* inst, int client_fd) {
	pthread_mutex_lock(&inst->conn_lock);
	if (inst->stopping || inst->active_conns >= HTTP_RPC_MAX_WORKERS) {
		pthread_mutex_unlock(&inst->conn_lock);
		return 0;
	}
	inst->client_fds[inst->active_conns++] = client_fd;
	pthread_mutex_unlock(&inst->conn_lock);
	return 1;
}

/* Must run BEFORE close(client_fd) so stop() can never shutdown() a recycled
 * descriptor number. */
static void rpc_worker_release(struct http_rpc_instance* inst, int client_fd) {
	pthread_mutex_lock(&inst->conn_lock);
	for (int i = 0; i < inst->active_conns; i++) {
		if (inst->client_fds[i] == client_fd) {
			inst->client_fds[i] = inst->client_fds[inst->active_conns - 1];
			inst->active_conns--;
			break;
		}
	}
	if (inst->active_conns == 0)
		pthread_cond_broadcast(&inst->conn_cond);
	pthread_mutex_unlock(&inst->conn_lock);
}

struct rpc_worker_arg {
	struct http_rpc_instance* inst;
	int client_fd;
};

static void* rpc_worker_main(void* arg) {
	struct rpc_worker_arg* wa = (struct rpc_worker_arg*)arg;
	struct http_rpc_instance* inst = wa->inst;
	int client_fd = wa->client_fd;
	free(wa);

	handle_http_client(client_fd, inst->node);

	rpc_worker_release(inst, client_fd);
	close(client_fd);
	return NULL;
}

/* shutdown() (never close()) wakes blocked read/write/poll on the listener
 * and on in-flight workers while leaving descriptor ownership with them. */
static void rpc_signal_stop(struct http_rpc_instance* inst) {
	pthread_mutex_lock(&inst->conn_lock);
	inst->shutting_down = 1;
	inst->stopping = 1;
	if (inst->server_fd >= 0)
		shutdown(inst->server_fd, SHUT_RDWR);
	for (int i = 0; i < inst->active_conns; i++)
		shutdown(inst->client_fds[i], SHUT_RDWR);
	pthread_mutex_unlock(&inst->conn_lock);
}

static void rpc_wait_workers(struct http_rpc_instance* inst) {
	pthread_mutex_lock(&inst->conn_lock);
	while (inst->active_conns > 0)
		pthread_cond_wait(&inst->conn_cond, &inst->conn_lock);
	pthread_mutex_unlock(&inst->conn_lock);
}

static struct http_rpc_instance* rpc_instance_for_node_locked(struct IpfsNode* node) {
	for (int i = 0; i < HTTP_RPC_MAX_INSTANCES; i++)
		if (rpc_instances[i] && rpc_instances[i]->node == node)
			return rpc_instances[i];
	return NULL;
}

/* "/ip4/<ip>/tcp/<port>" — same minimal parse as the gateway listener.
 * port 0 is allowed (ephemeral). */
static int rpc_parse_addr(const char* addr, char* ip, size_t ip_len, uint16_t* port) {
	unsigned int p = 0;
	if (sscanf(addr, "/ip4/%63[^/]/tcp/%u", ip, &p) != 2 || p > 65535)
		return 0;
	(void)ip_len;
	*port = (uint16_t)p;
	return 1;
}

static int rpc_bind_listen(const char* ip, uint16_t port, uint16_t* bound_port) {
	int server_fd = socket(AF_INET, SOCK_STREAM, 0);
	if (server_fd < 0)
		return -1;

	int opt = 1;
	setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons(port);
	if (inet_pton(AF_INET, ip, &addr.sin_addr) != 1) {
		close(server_fd);
		return -1;
	}

	if (bind(server_fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
		close(server_fd);
		return -1;
	}
	if (listen(server_fd, 16) < 0) {
		close(server_fd);
		return -1;
	}

	if (port == 0) {
		struct sockaddr_in actual;
		socklen_t alen = sizeof(actual);
		if (getsockname(server_fd, (struct sockaddr*)&actual, &alen) == 0)
			*bound_port = ntohs(actual.sin_port);
	} else {
		*bound_port = port;
	}
	return server_fd;
}

static void* rpc_accept_loop(void* arg) {
	struct http_rpc_instance* inst = (struct http_rpc_instance*)arg;

	while (!inst->shutting_down) {
		struct pollfd pfd = {.fd = inst->server_fd, .events = POLLIN};
		int ready = poll(&pfd, 1, 1000); /* 1s timeout to re-check the flag */
		if (ready < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (ready == 0)
			continue;
		if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))
			break; /* stop() shut the fd down */

		int client_fd = accept(inst->server_fd, NULL, NULL);
		if (client_fd >= 0) {
			if (!rpc_worker_acquire(inst, client_fd)) {
				if (!inst->shutting_down) {
					static const char busy[] =
					        "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
					(void)!write(client_fd, busy, sizeof(busy) - 1);
				}
				close(client_fd);
				continue;
			}
			struct rpc_worker_arg* wa = (struct rpc_worker_arg*)malloc(sizeof(*wa));
			pthread_t th;
			int created = 0;
			if (wa) {
				wa->inst = inst;
				wa->client_fd = client_fd;
				pthread_attr_t attr;
				pthread_attr_init(&attr);
				pthread_attr_setstacksize(&attr, HTTP_RPC_STACK_SIZE);
				created = (pthread_create(&th, &attr, rpc_worker_main, wa) == 0);
				pthread_attr_destroy(&attr);
			}
			if (!created) {
				free(wa);
				rpc_worker_release(inst, client_fd);
				close(client_fd);
			}
		} else if (inst->shutting_down) {
			break;
		}
	}

	/* The owning thread closes — stop() only shutdown()s, so the fd number
     * can never be reused under a poller on another thread. */
	close(inst->server_fd);
	pthread_mutex_lock(&inst->conn_lock);
	inst->server_fd = -1;
	pthread_mutex_unlock(&inst->conn_lock);
	return NULL;
}

int ipfs_http_rpc_start(struct IpfsNode* node, const char* addr, int loopback_only) {
	if (!node)
		return 0;

	char ip[64] = "127.0.0.1";
	uint16_t port = DEFAULT_HTTP_RPC_PORT;
	const char* effective = addr;
	if (!effective && node->repo && node->repo->config &&
	    node->repo->config->addresses && node->repo->config->addresses->api)
		effective = node->repo->config->addresses->api;
	if (effective && !rpc_parse_addr(effective, ip, sizeof(ip), &port)) {
		libp2p_logger_error("api", "http rpc: unsupported address '%s' (need /ip4/<ip>/tcp/<port>)\n", effective);
		return 0;
	}

	if (loopback_only && strncmp(ip, "127.", 4) != 0) {
		libp2p_logger_error("api", "http rpc: refusing non-loopback bind %s (writable CoreAPI; loopback only)\n", ip);
		return 0;
	}

	struct http_rpc_instance* inst = rpc_instance_alloc(node, 1);
	if (!inst)
		return 0;
	snprintf(inst->bound_ip, sizeof(inst->bound_ip), "%s", ip);

	pthread_mutex_lock(&rpc_registry_lock);
	if (rpc_instance_for_node_locked(node) != NULL) {
		pthread_mutex_unlock(&rpc_registry_lock);
		libp2p_logger_error("api", "http rpc: node already has an API listener\n");
		rpc_instance_free(inst);
		return 0;
	}
	int slot = -1;
	for (int i = 0; i < HTTP_RPC_MAX_INSTANCES; i++)
		if (!rpc_instances[i]) {
			slot = i;
			break;
		}
	if (slot < 0) {
		pthread_mutex_unlock(&rpc_registry_lock);
		libp2p_logger_error("api", "http rpc: instance registry full (max %d)\n", HTTP_RPC_MAX_INSTANCES);
		rpc_instance_free(inst);
		return 0;
	}

	inst->server_fd = rpc_bind_listen(ip, port, &inst->bound_port);
	if (inst->server_fd < 0) {
		pthread_mutex_unlock(&rpc_registry_lock);
		libp2p_logger_error("api", "http rpc: bind/listen on %s:%u failed (in use?)\n", ip, port);
		rpc_instance_free(inst);
		return 0;
	}
	rpc_instances[slot] = inst;
	pthread_mutex_unlock(&rpc_registry_lock);

	pthread_attr_t rpc_attr;
	pthread_attr_init(&rpc_attr);
	pthread_attr_setstacksize(&rpc_attr, HTTP_RPC_STACK_SIZE);
	if (pthread_create(&inst->thread, &rpc_attr, rpc_accept_loop, inst) != 0) {
		pthread_mutex_lock(&rpc_registry_lock);
		for (int i = 0; i < HTTP_RPC_MAX_INSTANCES; i++)
			if (rpc_instances[i] == inst)
				rpc_instances[i] = NULL;
		pthread_mutex_unlock(&rpc_registry_lock);
		pthread_attr_destroy(&rpc_attr);
		close(inst->server_fd);
		rpc_instance_free(inst);
		return 0;
	}
	pthread_attr_destroy(&rpc_attr);

	printf("[HTTP RPC] Listening for Kubo API requests on %s:%u\n", inst->bound_ip, inst->bound_port);
	return 1;
}

int ipfs_http_rpc_stop(struct IpfsNode* node) {
	pthread_mutex_lock(&rpc_registry_lock);
	struct http_rpc_instance* inst = rpc_instance_for_node_locked(node);
	if (inst) {
		for (int i = 0; i < HTTP_RPC_MAX_INSTANCES; i++)
			if (rpc_instances[i] == inst)
				rpc_instances[i] = NULL;
	}
	pthread_mutex_unlock(&rpc_registry_lock);
	if (!inst)
		return 0;

	rpc_signal_stop(inst);
	if (inst->own_thread)
		pthread_join(inst->thread, NULL);
	rpc_wait_workers(inst);
	rpc_instance_free(inst);
	return 1;
}

int ipfs_http_rpc_bound_addr(struct IpfsNode* node, char* out, size_t out_len) {
	pthread_mutex_lock(&rpc_registry_lock);
	struct http_rpc_instance* inst = rpc_instance_for_node_locked(node);
	int ok = 0;
	if (inst) {
		int n = snprintf(out, out_len, "/ip4/%s/tcp/%u", inst->bound_ip, inst->bound_port);
		ok = (n > 0 && (size_t)n < out_len);
	}
	pthread_mutex_unlock(&rpc_registry_lock);
	return ok;
}

/* Legacy blocking form: the accept loop runs on the CALLER's thread until
 * ipfs_stop_http_rpc_server() signals it (daemon + older tests). */
int ipfs_start_http_rpc_server(struct IpfsNode* local_node, uint16_t port) {
	if (!local_node)
		return -1;

	struct http_rpc_instance* inst = rpc_instance_alloc(local_node, 0);
	if (!inst)
		return -1;
	/* SECURITY-REVIEW.md Finding 1 (Copilot audit, 2026-12-08): the legacy
     * RPC listener defaulted to 0.0.0.0 with no authentication, exposing
     * writable /api/v0 endpoints (and, before the config/show redaction,
     * the node private key) to any reachable client. Kubo binds its API to
     * loopback by default; do the same. An explicit IPFS_RPC_BIND
     * (e.g. IPFS_RPC_BIND=0.0.0.0) opts into a public bind for fleets that
     * genuinely need one — that is a deliberate operator choice, not a
     * default. */
	{
		const char* bind_env = getenv("IPFS_RPC_BIND");
		if (bind_env != NULL && bind_env[0] != 0 &&
		    (strcmp(bind_env, "*") == 0 || strcmp(bind_env, "all") == 0))
			snprintf(inst->bound_ip, sizeof(inst->bound_ip), "0.0.0.0");
		else if (bind_env != NULL && bind_env[0] != 0)
			snprintf(inst->bound_ip, sizeof(inst->bound_ip), "%s", bind_env);
		else
			snprintf(inst->bound_ip, sizeof(inst->bound_ip), "127.0.0.1");
	}

	pthread_mutex_lock(&rpc_registry_lock);
	if (rpc_instance_for_node_locked(local_node) != NULL) {
		pthread_mutex_unlock(&rpc_registry_lock);
		rpc_instance_free(inst);
		return -1;
	}
	int slot = -1;
	for (int i = 0; i < HTTP_RPC_MAX_INSTANCES; i++)
		if (!rpc_instances[i]) {
			slot = i;
			break;
		}
	if (slot < 0) {
		pthread_mutex_unlock(&rpc_registry_lock);
		rpc_instance_free(inst);
		return -1;
	}

	uint16_t want = port ? port : DEFAULT_HTTP_RPC_PORT;
	inst->server_fd = rpc_bind_listen(inst->bound_ip, want, &inst->bound_port);
	if (inst->server_fd < 0) {
		pthread_mutex_unlock(&rpc_registry_lock);
		rpc_instance_free(inst);
		return -1;
	}
	rpc_instances[slot] = inst;
	pthread_mutex_unlock(&rpc_registry_lock);

	printf("[HTTP RPC] Listening for Kubo API requests on port %d\n", inst->bound_port);

	rpc_accept_loop(inst);
	rpc_wait_workers(inst);

	pthread_mutex_lock(&rpc_registry_lock);
	for (int i = 0; i < HTTP_RPC_MAX_INSTANCES; i++)
		if (rpc_instances[i] == inst)
			rpc_instances[i] = NULL;
	pthread_mutex_unlock(&rpc_registry_lock);
	rpc_instance_free(inst);
	return 0;
}

void ipfs_stop_http_rpc_server(void) {
	/* Signal every legacy (caller-thread) instance; each removes and frees
     * itself when its accept loop exits. Instance-API listeners are stopped
     * via ipfs_http_rpc_stop(node) / node_stop. */
	pthread_mutex_lock(&rpc_registry_lock);
	for (int i = 0; i < HTTP_RPC_MAX_INSTANCES; i++) {
		struct http_rpc_instance* inst = rpc_instances[i];
		if (inst && !inst->own_thread)
			rpc_signal_stop(inst);
	}
	pthread_mutex_unlock(&rpc_registry_lock);
}
