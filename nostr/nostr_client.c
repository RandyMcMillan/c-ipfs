#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "ipfs/nostr/nostr_client.h"
#include "libp2p/net/ws.h"

/* Minimal NIP-01 relay client over the v2 WebSocket transport (wss via
 * libwebsockets + BoringSSL — the same stack the /ws libp2p transport
 * uses). Text frames are required by the nostr spec. */

#define NOSTR_CLIENT_RX_MAX (4 * 1024 * 1024)

/* Incremental JSON root-value framer. ws_dial_stream_read returns whatever
 * TCP chunk LWS_CALLBACK_CLIENT_RECEIVE just appended — NOT a whole
 * websocket message — so a 1.5 KB+ EVENT/NEG-MSG frame routinely splits
 * across two reads over WAN. Feeding each read straight into a JSON scanner
 * dropped the first half (unbalanced braces) and the second half (no
 * ["EVENT" prefix). Buffer across reads and emit only complete root values. */
struct ipfs_nostr_rx {
    char* buf;
    size_t len;
    size_t cap;
    int (*on_msg)(const char* msg, size_t len, void* ctx);
    void* ctx;
};

struct ipfs_nostr_rx* ipfs_nostr_rx_new(int (*on_msg)(const char* msg, size_t len, void* ctx),
                                        void* ctx) {
    struct ipfs_nostr_rx* rx = (struct ipfs_nostr_rx*)calloc(1, sizeof(*rx));
    if (rx != NULL) {
        rx->on_msg = on_msg;
        rx->ctx = ctx;
    }
    return rx;
}

void ipfs_nostr_rx_free(struct ipfs_nostr_rx* rx) {
    if (rx == NULL)
        return;
    free(rx->buf);
    free(rx);
}

/* Length of the complete JSON value starting at s[0] (whitespace skipped),
 * or 0 when the buffer ends before the value closes. String/escape aware so
 * brackets inside event content do not affect nesting depth. */

/* Build the REQ filter clause from a caller filter string. Accepts either a
 * single filter object ("{...}") — emitted as-is — or a filter array
 * ("[f1,f2,...]") whose outer brackets are stripped so the elements become
 * the NIP-01 REQ varargs. Returns a malloc'd clause or NULL. */
static char *req_filter_clause(const char *filter_json) {
    while (*filter_json == ' ' || *filter_json == '\t' ||
           *filter_json == '\r' || *filter_json == '\n')
        filter_json++;
    if (*filter_json == '{')
        return strdup(filter_json);            /* single object */
    if (*filter_json == '[') {
        const char *end = filter_json + strlen(filter_json);
        while (end > filter_json &&
               (end[-1] == ' ' || end[-1] == '\t' ||
                end[-1] == '\r' || end[-1] == '\n' || end[-1] == ']'))
            end--;
        size_t n = (size_t)(end - filter_json);
        char *out = (char *)malloc(n + 1);
        if (out == NULL) return NULL;
        memcpy(out, filter_json + 1, n - 1);   /* drop the leading '[' */
        out[n - 1] = '\0';
        return out;
    }
    return strdup(filter_json);                /* fallback */
}

static size_t nostr_json_value_span(const char* s, size_t n) {
    size_t i = 0;
    while (i < n && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n'))
        i++;
    if (i >= n)
        return n; /* whitespace only: consumed */
    if (s[i] != '[' && s[i] != '{') {
        /* not JSON: skip to the next plausible root opener */
        size_t j = i + 1;
        while (j < n && s[j] != '[' && s[j] != '{')
            j++;
        return j;
    }
    int depth = 0, in_str = 0, esc = 0;
    for (size_t j = i; j < n; j++) {
        char c = s[j];
        if (in_str) {
            if (esc)
                esc = 0;
            else if (c == '\\')
                esc = 1;
            else if (c == '"')
                in_str = 0;
            continue;
        }
        if (c == '"') {
            in_str = 1;
        } else if (c == '[' || c == '{') {
            depth++;
        } else if (c == ']' || c == '}') {
            if (--depth == 0)
                return j + 1;
        }
    }
    return 0;
}

int ipfs_nostr_rx_feed(struct ipfs_nostr_rx* rx, const char* data, size_t len) {
    if (rx == NULL || (data == NULL && len > 0))
        return -1;
    if (len == 0)
        return 0;
    if (rx->len + len > NOSTR_CLIENT_RX_MAX)
        return -1;
    if (rx->len + len + 1 > rx->cap) {
        size_t ncap = rx->cap ? rx->cap : 65536;
        while (ncap < rx->len + len + 1)
            ncap *= 2;
        char* nb = (char*)realloc(rx->buf, ncap);
        if (nb == NULL)
            return -1;
        rx->buf = nb;
        rx->cap = ncap;
    }
    memcpy(rx->buf + rx->len, data, len);
    rx->len += len;
    rx->buf[rx->len] = '\0';

    size_t pos = 0;
    int delivered = 0;
    while (pos < rx->len) {
        size_t span = nostr_json_value_span(rx->buf + pos, rx->len - pos);
        if (span == 0)
            break; /* incomplete tail: wait for more bytes */
        const char* start = rx->buf + pos;
        while ((size_t)(start - rx->buf) < pos + span &&
               (*start == ' ' || *start == '\t' || *start == '\r' || *start == '\n'))
            start++;
        size_t mlen = (size_t)(rx->buf + pos + span - start);
        pos += span;
        if (mlen == 0)
            continue;
        delivered++;
        if (rx->on_msg != NULL && rx->on_msg(start, mlen, rx->ctx) != 0)
            break;
    }
    if (pos > 0) {
        memmove(rx->buf, rx->buf + pos, rx->len - pos);
        rx->len -= pos;
        rx->buf[rx->len] = '\0';
    }
    return delivered;
}

struct relay_url {
    char host[256];
    uint16_t port;
    int tls;
};

static int parse_relay_url(const char *url, struct relay_url *out) {
    const char *p = url;
    if (strncmp(p, "wss://", 6) == 0) { out->tls = 1; p += 6; out->port = 443; }
    else if (strncmp(p, "ws://", 5) == 0) { out->tls = 0; p += 5; out->port = 80; }
    else return 0;
    size_t h = 0;
    while (p[h] != '\0' && p[h] != ':' && p[h] != '/' && h + 1 < sizeof(out->host)) {
        out->host[h] = p[h];
        h++;
    }
    out->host[h] = '\0';
    if (h == 0)
        return 0;
    p += h;
    if (*p == ':') {
        p++;
        int port = atoi(p);
        if (port <= 0 || port > 65535)
            return 0;
        out->port = (uint16_t)port;
    }
    return 1;
}

/* read one WS message with a deadline; returns bytes read or <= 0 */
static int relay_read(struct Libp2pV2Stream *s, char *buf, size_t cap, int timeout_ms) {
    int waited = 0;
    while (waited < timeout_ms) {
        ssize_t n = s->read(s, (unsigned char *)buf, cap - 1);
        if (n > 0) {
            buf[n] = '\0';
            return (int)n;
        }
        if (n == 0) { /* no data yet */
            struct timespec ts = { 0, 50 * 1000 * 1000 };
            nanosleep(&ts, NULL);
            waited += 50;
            continue;
        }
        return -1;
    }
    return 0;
}

char *ipfs_nostr_sign_event(void *event_json, const char *secp256k1_privkey) {
    (void)event_json;
    (void)secp256k1_privkey;
    return NULL;
}

/* Extract the third element (the event object) of ["EVENT", "<sub>", {...}]
 * from a complete, NUL-terminated envelope. Returns malloc'd JSON or NULL. */
static char* nostr_envelope_event(const char* msg, size_t len) {
    const char* end = msg + len;
    const char* p = msg;
    for (int comma = 0; comma < 2; comma++) {
        p = memchr(p, ',', (size_t)(end - p));
        if (p == NULL)
            return NULL;
        p++;
    }
    while (p < end && (*p == ' ' || *p == '\t'))
        p++;
    if (p >= end || *p != '{')
        return NULL;
    size_t span = nostr_json_value_span(p, (size_t)(end - p));
    if (span == 0 || span > (size_t)(end - p))
        return NULL;
    char* obj = (char*)malloc(span + 1);
    if (obj == NULL)
        return NULL;
    memcpy(obj, p, span);
    obj[span] = '\0';
    return obj;
}

struct publish_rx_ctx {
    int ok;
};

static int publish_on_msg(const char* msg, size_t len, void* vctx) {
    struct publish_rx_ctx* pc = vctx;
    char* m = strndup(msg, len);
    if (m == NULL)
        return 0;
    int stop = 0;
    if (strncmp(m, "[\"OK\"", 5) == 0) {
        const char* p = strchr(m, ',');
        if (p != NULL)
            p = strchr(p + 1, ',');
        if (p != NULL) {
            pc->ok = strstr(p, "true") != NULL ? 0 : 1;
            const char* r = strchr(p + 1, ',');
            if (r != NULL && pc->ok != 0)
                fprintf(stderr, "relay says: %s\n", r + 1);
        }
        if (pc->ok == -1)
            pc->ok = 0;
        stop = 1;
    } else if (strncmp(m, "[\"NOTICE\"", 9) == 0) {
        fprintf(stderr, "relay notice: %s\n", m);
    }
    free(m);
    return stop;
}

int ipfs_nostr_relay_publish(const char *relay_url, const char *signed_event_json) {
    struct relay_url ru;
    if (relay_url == NULL || signed_event_json == NULL || !parse_relay_url(relay_url, &ru))
        return -1;
    struct Libp2pV2Stream *s = libp2p_net_ws_dial_ex(ru.host, ru.port, ru.tls);
    if (s == NULL)
        return -1;
    libp2p_net_ws_stream_set_text(s, 1);

    /* ["EVENT", <event>] */
    size_t msg_cap = strlen(signed_event_json) + 16;
    char *msg = (char *)malloc(msg_cap);
    if (msg == NULL) {
        s->close(s);
        return -1;
    }
    snprintf(msg, msg_cap, "[\"EVENT\",%s]", signed_event_json);
    ssize_t w = s->write(s, (unsigned char *)msg, strlen(msg));
    free(msg);
    if (w <= 0) {
        s->close(s);
        return -1;
    }

    /* expect ["OK", <id>, true|false, "msg"] within 10s; the message goes
     * to stderr so rejections explain themselves */
    struct publish_rx_ctx pc = { -1 };
    struct ipfs_nostr_rx* rx = ipfs_nostr_rx_new(publish_on_msg, &pc);
    if (rx == NULL) {
        s->close(s);
        return -1;
    }
    char buf[4096];
    time_t deadline = time(NULL) + 10;
    while (time(NULL) < deadline) {
        int n = relay_read(s, buf, sizeof(buf), 1000);
        if (n < 0)
            break;
        if (n == 0)
            continue;
        if (ipfs_nostr_rx_feed(rx, buf, (size_t)n) > 0 && pc.ok != -1)
            break;
    }
    ipfs_nostr_rx_free(rx);
    s->close(s);
    return pc.ok;
}

struct single_rx_ctx {
    char* result;
};

static int single_on_msg(const char* msg, size_t len, void* vctx) {
    struct single_rx_ctx* sc = vctx;
    if (len >= 8 && memcmp(msg, "[\"EVENT\"", 8) == 0) {
        sc->result = nostr_envelope_event(msg, len);
        return sc->result != NULL;
    }
    return len >= 7 && memcmp(msg, "[\"EOSE\"", 7) == 0;
}

char *ipfs_nostr_relay_query_single(const char *relay_url, const char *filter_json) {
    struct relay_url ru;
    if (relay_url == NULL || filter_json == NULL || !parse_relay_url(relay_url, &ru))
        return NULL;
    struct Libp2pV2Stream *s = libp2p_net_ws_dial_ex(ru.host, ru.port, ru.tls);
    if (s == NULL)
        return NULL;
    libp2p_net_ws_stream_set_text(s, 1);

    /* ["REQ","cipfs",<filter|filters>] ... first EVENT wins, EOSE ends */
    char *clause = req_filter_clause(filter_json);
    if (clause == NULL) { s->close(s); return NULL; }
    size_t msg_cap = strlen(clause) + 24;
    char *msg = (char *)malloc(msg_cap);
    if (msg == NULL) { free(clause); s->close(s); return NULL; }
    snprintf(msg, msg_cap, "[\"REQ\",\"cipfs\",%s]", clause);
    free(clause);
    ssize_t w = s->write(s, (unsigned char *)msg, strlen(msg));
    free(msg);
    if (w <= 0) {
        s->close(s);
        return NULL;
    }
    struct single_rx_ctx sc = { NULL };
    struct ipfs_nostr_rx* rx = ipfs_nostr_rx_new(single_on_msg, &sc);
    if (rx == NULL) {
        s->close(s);
        return NULL;
    }
    char buf[65536];
    time_t deadline = time(NULL) + 15;
    while (time(NULL) < deadline && sc.result == NULL) {
        int n = relay_read(s, buf, sizeof(buf), 1000);
        if (n < 0)
            break;
        if (n == 0)
            continue;
        ipfs_nostr_rx_feed(rx, buf, (size_t)n);
    }
    ipfs_nostr_rx_free(rx);
    s->close(s);
    return sc.result;
}

struct query_rx_ctx {
    ipfs_nostr_event_cb cb;
    void* cb_ctx;
    int count;
    int done;
};

static int query_on_msg(const char* msg, size_t len, void* vctx) {
    struct query_rx_ctx* qc = vctx;
    if (len >= 8 && memcmp(msg, "[\"EVENT\"", 8) == 0) {
        char* ev = nostr_envelope_event(msg, len);
        if (ev != NULL) {
            if (qc->cb != NULL)
                qc->cb(ev, qc->cb_ctx);
            free(ev);
            qc->count++;
        }
        return 0;
    }
    if (len >= 7 && memcmp(msg, "[\"EOSE\"", 7) == 0) {
        qc->done = 1;
        return 1;
    }
    if (len >= 9 && memcmp(msg, "[\"NOTICE\"", 9) == 0) {
        char* m = strndup(msg, len);
        if (m != NULL) {
            fprintf(stderr, "relay notice: %s\n", m);
            free(m);
        }
    }
    return 0;
}

int ipfs_nostr_relay_query(const char *relay_url, const char *filter_json,
                           ipfs_nostr_event_cb cb, void *ctx, int timeout_sec) {
    struct relay_url ru;
    if (relay_url == NULL || filter_json == NULL || !parse_relay_url(relay_url, &ru))
        return -1;
    struct Libp2pV2Stream *s = libp2p_net_ws_dial_ex(ru.host, ru.port, ru.tls);
    if (s == NULL)
        return -1;
    libp2p_net_ws_stream_set_text(s, 1);

    /* ["REQ","cipfs-req",<filter|filters>] — events stream until EOSE */
    char *clause = req_filter_clause(filter_json);
    if (clause == NULL) { s->close(s); return -1; }
    size_t msg_cap = strlen(clause) + 28;
    char *msg = (char *)malloc(msg_cap);
    if (msg == NULL) { free(clause); s->close(s); return -1; }
    snprintf(msg, msg_cap, "[\"REQ\",\"cipfs-req\",%s]", clause);
    free(clause);
    ssize_t w = s->write(s, (unsigned char *)msg, strlen(msg));
    free(msg);
    if (w <= 0) {
        s->close(s);
        return -1;
    }

    struct query_rx_ctx qc = { cb, ctx, 0, 0 };
    struct ipfs_nostr_rx* rx = ipfs_nostr_rx_new(query_on_msg, &qc);
    if (rx == NULL) {
        s->close(s);
        return -1;
    }
    char buf[65536];
    int wait_sec = timeout_sec > 0 ? timeout_sec : 20;
    time_t deadline = time(NULL) + wait_sec;
    while (time(NULL) < deadline && !qc.done) {
        int n = relay_read(s, buf, sizeof(buf), 1000);
        if (n < 0)
            break;
        if (n == 0)
            continue;
        if (ipfs_nostr_rx_feed(rx, buf, (size_t)n) < 0)
            break;
    }
    ipfs_nostr_rx_free(rx);
    /* best-effort CLOSE; the relay does not owe us a reply */
    const char *close_msg = "[\"CLOSE\",\"cipfs-req\"]";
    s->write(s, (unsigned char *)close_msg, strlen(close_msg));
    s->close(s);
    return qc.count;
}

/* Extract the third element of ["NEG-MSG","sub","hex"] — the payload hex.
 * An empty payload ("") is a valid, complete extraction. */
static int neg_extract_payload(const char *buf, char *hex_out, size_t hex_cap) {
	const char *p = strchr(buf, ',');
	if (p == NULL)
		return 0;
	p = strchr(p + 1, ',');
	if (p == NULL)
		return 0;
	p++;
	while (*p == ' ')
		p++;
	if (*p != '"')
		return 0;
	p++;
	size_t n = 0;
	while (p[n] != '"' && p[n] != ']' && p[n] != '\0' && n + 1 < hex_cap) {
		hex_out[n] = p[n];
		n++;
	}
	hex_out[n] = '\0';
	return 1;
}

struct neg_rx_ctx {
    struct Libp2pV2Stream* stream;
    ipfs_nostr_neg_step step;
    void* step_ctx;
    int rc;
    int complete;
    char their[524288];
};

static int neg_on_msg(const char* msg, size_t len, void* vctx) {
    struct neg_rx_ctx* nc = vctx;
    if (len >= 10 && memcmp(msg, "[\"NEG-ERR\"", 10) == 0) {
        char* m = strndup(msg, len);
        if (m != NULL) {
            fprintf(stderr, "relay NEG-ERR: %s\n", m);
            free(m);
        }
        nc->rc = -2;
        return 1;
    }
    if (len < 10 || memcmp(msg, "[\"NEG-MSG\"", 10) != 0)
        return 0;
    char* m = strndup(msg, len);
    if (m == NULL || !neg_extract_payload(m, nc->their, sizeof(nc->their))) {
        free(m);
        nc->rc = -1;
        return 1;
    }
    free(m);
    char* ours = nc->step(nc->their, nc->step_ctx);
    if (ours == NULL) {
        nc->complete = 1;
        return 1; /* sync complete (empty response) */
    }
    size_t olen = strlen(ours);
    size_t ncap = olen + 32;
    char* nmsg = (char*)malloc(ncap);
    if (nmsg == NULL) {
        free(ours);
        nc->rc = -1;
        return 1;
    }
    snprintf(nmsg, ncap, "[\"NEG-MSG\",\"cipfs\",\"%s\"]", ours);
    free(ours);
    ssize_t w = nc->stream->write(nc->stream, (unsigned char*)nmsg, strlen(nmsg));
    free(nmsg);
    if (w <= 0)
        nc->rc = -1;
    return nc->rc != 0;
}

/* One NEG-OPEN/NEG-MSG exchange on an already-dialed stream. with_idsize
 * selects the strfry >=0.9.6 form (["NEG-OPEN",sub,filter,32,hex]); without
 * it the legacy 4-element form goes on the wire. Returns 0 on completed
 * reconciliation, -1 on dial/EOF/deadline failure, -2 on protocol error,
 * -3 when the relay rejected the open (NEG-ERR, NOTICE, or CLOSED). */
static int neg_sync_attempt(struct Libp2pV2Stream *s, const char *filter_json,
                            const char *initial_hex, int with_idsize,
                            ipfs_nostr_neg_step step, void *ctx)
{
	size_t cap = strlen(filter_json) + strlen(initial_hex) + 40;
	char *msg = (char *)malloc(cap);
	if (msg == NULL)
		return -1;
	if (with_idsize)
		snprintf(msg, cap, "[\"NEG-OPEN\",\"cipfs\",%s,32,\"%s\"]", filter_json, initial_hex);
	else
		snprintf(msg, cap, "[\"NEG-OPEN\",\"cipfs\",%s,\"%s\"]", filter_json, initial_hex);
	ssize_t w = s->write(s, (unsigned char *)msg, strlen(msg));
	free(msg);
	if (w <= 0)
		return -1;

    struct neg_rx_ctx* nc = (struct neg_rx_ctx*)calloc(1, sizeof(*nc));
    if (nc == NULL)
        return -1;
    nc->stream = s;
    nc->step = step;
    nc->step_ctx = ctx;
    struct ipfs_nostr_rx* rx = ipfs_nostr_rx_new(neg_on_msg, nc);
    if (rx == NULL) {
        free(nc);
        return -1;
    }
	char buf[65536];
	time_t deadline = time(NULL) + 60;
	while (!nc->complete && nc->rc == 0) {
		int n = relay_read(s, buf, sizeof(buf), 1000);
		if (n < 0)
			break;
		if (n == 0) {
			if (time(NULL) > deadline)
				break;
			continue;
		}
		if (ipfs_nostr_rx_feed(rx, buf, (size_t)n) < 0) {
			nc->rc = -1;
			break;
		}
	}
    if (!nc->complete && nc->rc == 0)
        nc->rc = -1; /* EOF or deadline before reconciliation finished */
    int rc = nc->rc;
    ipfs_nostr_rx_free(rx);
    free(nc);
	const char *close_msg = "[\"NEG-CLOSE\",\"cipfs\"]";
	s->write(s, (unsigned char *)close_msg, strlen(close_msg));
	return rc;
}

int ipfs_nostr_relay_neg_sync(const char *relay_url, const char *filter_json,
                              const char *initial_hex,
                              ipfs_nostr_neg_step step, void *ctx) {
	struct relay_url ru;
	if (relay_url == NULL || filter_json == NULL || initial_hex == NULL || step == NULL ||
	    !parse_relay_url(relay_url, &ru))
		return -1;
	struct Libp2pV2Stream *s = libp2p_net_ws_dial_ex(ru.host, ru.port, ru.tls);
	if (s == NULL)
		return -1;
	libp2p_net_ws_stream_set_text(s, 1);
	int rc = neg_sync_attempt(s, filter_json, initial_hex, 1, step, ctx);
	s->close(s);
	if (rc != -2 && rc != -3)
		return rc;
	/* The relay rejected the 5-element open (NEG-ERR/-3 fast-fail, or the
	 * CLOSED/NOTICE forms of it). strfry <0.9.6 and c-ipfs <=0.6.7 relays
	 * only parse the 4-element form — fall back once so a new client can
	 * still sync old relays (cross-version interop). */
	s = libp2p_net_ws_dial_ex(ru.host, ru.port, ru.tls);
	if (s == NULL)
		return rc;
	libp2p_net_ws_stream_set_text(s, 1);
	int rc2 = neg_sync_attempt(s, filter_json, initial_hex, 0, step, ctx);
	s->close(s);
	return rc2;
}
