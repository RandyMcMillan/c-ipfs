#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "ipfs/nostr/nostr_client.h"
#include "libp2p/net/ws.h"

/* Minimal NIP-01 relay client over the v2 WebSocket transport (wss via
 * libwebsockets + BoringSSL — the same stack the /ws libp2p transport
 * uses). Text frames are required by the nostr spec. */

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
    char buf[4096];
    int ok = -1;
    time_t deadline = time(NULL) + 10;
    while (time(NULL) < deadline) {
        int n = relay_read(s, buf, sizeof(buf), 1000);
        if (n < 0)
            break;
        if (n == 0)
            continue;
        if (strstr(buf, "\"OK\"") != NULL) {
            const char *p = strchr(buf, ',');
            if (p != NULL) {
                p = strchr(p + 1, ',');
                if (p != NULL) {
                    ok = strstr(p, "true") != NULL ? 0 : 1;
                    const char *m = strchr(p + 1, ',');
                    if (m != NULL && ok != 0)
                        fprintf(stderr, "relay says: %s\n", m + 1);
                }
            }
            if (ok == -1)
                ok = 0;
            break;
        }
        if (strstr(buf, "\"NOTICE\"") != NULL)
            fprintf(stderr, "relay notice: %s\n", buf);
    }
    s->close(s);
    return ok;
}

char *ipfs_nostr_relay_query_single(const char *relay_url, const char *filter_json) {
    struct relay_url ru;
    if (relay_url == NULL || filter_json == NULL || !parse_relay_url(relay_url, &ru))
        return NULL;
    struct Libp2pV2Stream *s = libp2p_net_ws_dial_ex(ru.host, ru.port, ru.tls);
    if (s == NULL)
        return NULL;
    libp2p_net_ws_stream_set_text(s, 1);

    /* ["REQ","cipfs",<filter>] ... first EVENT wins, EOSE ends */
    size_t msg_cap = strlen(filter_json) + 24;
    char *msg = (char *)malloc(msg_cap);
    if (msg == NULL) {
        s->close(s);
        return NULL;
    }
    snprintf(msg, msg_cap, "[\"REQ\",\"cipfs\",%s]", filter_json);
    ssize_t w = s->write(s, (unsigned char *)msg, strlen(msg));
    free(msg);
    if (w <= 0) {
        s->close(s);
        return NULL;
    }
    char *result = NULL;
    char buf[65536];
    time_t deadline = time(NULL) + 15;
    while (time(NULL) < deadline && result == NULL) {
        int n = relay_read(s, buf, sizeof(buf), 1000);
        if (n < 0)
            break;
        if (n == 0)
            continue;
        if (strstr(buf, "\"EVENT\"") != NULL) {
            /* extract the event object: the third array element */
            const char *p = strchr(buf, ',');
            if (p != NULL) {
                p = strchr(p + 1, ',');
                if (p != NULL) {
                    p++;
                    /* strip the trailing ] of the REQ envelope */
                    size_t len = strlen(p);
                    while (len > 0 && (p[len-1] == ']' || p[len-1] == '\n' || p[len-1] == ' '))
                        len--;
                    result = (char *)malloc(len + 1);
                    if (result != NULL) {
                        memcpy(result, p, len);
                        result[len] = '\0';
                    }
                }
            }
        } else if (strstr(buf, "\"EOSE\"") != NULL) {
            break;
        }
    }
    s->close(s);
    return result;
}

/* Extract every complete event object from a read buffer that may hold
 * several concatenated ws messages (the v2 ws stream read is not
 * frame-aligned — one read can carry ["EVENT",..]["EVENT",..][..EOSE..]).
 * Balanced-brace walk, string/escape aware; a truncated tail is dropped. */
static int nostr_scan_events(const char *buf, ipfs_nostr_event_cb cb, void *ctx) {
    int count = 0;
    const char *p = buf;
    while ((p = strstr(p, "[\"EVENT\"")) != NULL) {
        const char *q = strchr(p, ',');
        if (q == NULL)
            break;
        q = strchr(q + 1, ',');
        if (q == NULL)
            break;
        q++;
        while (*q == ' ')
            q++;
        if (*q != '{') {
            p = q;
            continue;
        }
        int depth = 0, in_str = 0, esc = 0;
        const char *r = q;
        for (; *r; r++) {
            char c = *r;
            if (esc) { esc = 0; continue; }
            if (in_str) {
                if (c == '\\') esc = 1;
                else if (c == '"') in_str = 0;
                continue;
            }
            if (c == '"') in_str = 1;
            else if (c == '{') depth++;
            else if (c == '}') {
                depth--;
                if (depth == 0) { r++; break; }
            }
        }
        if (depth != 0)
            break;
        size_t len = (size_t)(r - q);
        char *event = (char *)malloc(len + 1);
        if (event == NULL)
            break;
        memcpy(event, q, len);
        event[len] = '\0';
        if (cb != NULL)
            cb(event, ctx);
        free(event);
        count++;
        p = r;
    }
    return count;
}

int ipfs_nostr_relay_query(const char *relay_url, const char *filter_json,
                           ipfs_nostr_event_cb cb, void *ctx) {
    struct relay_url ru;
    if (relay_url == NULL || filter_json == NULL || !parse_relay_url(relay_url, &ru))
        return -1;
    struct Libp2pV2Stream *s = libp2p_net_ws_dial_ex(ru.host, ru.port, ru.tls);
    if (s == NULL)
        return -1;
    libp2p_net_ws_stream_set_text(s, 1);

    /* ["REQ","cipfs-req",<filter>] — events stream until EOSE */
    size_t msg_cap = strlen(filter_json) + 28;
    char *msg = (char *)malloc(msg_cap);
    if (msg == NULL) {
        s->close(s);
        return -1;
    }
    snprintf(msg, msg_cap, "[\"REQ\",\"cipfs-req\",%s]", filter_json);
    ssize_t w = s->write(s, (unsigned char *)msg, strlen(msg));
    free(msg);
    if (w <= 0) {
        s->close(s);
        return -1;
    }

    int count = 0;
    char buf[65536];
    time_t deadline = time(NULL) + 20;
    while (time(NULL) < deadline) {
        int n = relay_read(s, buf, sizeof(buf), 1000);
        if (n < 0)
            break;
        if (n == 0)
            continue;
        if (strstr(buf, "\"NOTICE\"") != NULL && strstr(buf, "\"EVENT\"") == NULL) {
            fprintf(stderr, "relay notice: %s\n", buf);
            continue;
        }
        count += nostr_scan_events(buf, cb, ctx);
        if (strstr(buf, "\"EOSE\"") != NULL)
            break;
    }
    /* best-effort CLOSE; the relay does not owe us a reply */
    const char *close_msg = "[\"CLOSE\",\"cipfs-req\"]";
    s->write(s, (unsigned char *)close_msg, strlen(close_msg));
    s->close(s);
    return count;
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

	size_t cap = strlen(filter_json) + strlen(initial_hex) + 40;
	char *msg = (char *)malloc(cap);
	if (msg == NULL) {
		s->close(s);
		return -1;
	}
	snprintf(msg, cap, "[\"NEG-OPEN\",\"cipfs\",%s,\"%s\"]", filter_json, initial_hex);
	ssize_t w = s->write(s, (unsigned char *)msg, strlen(msg));
	free(msg);
	if (w <= 0) {
		s->close(s);
		return -1;
	}

	int rc = 0;
	char buf[65536];
	char their[524288];
	time_t deadline = time(NULL) + 60;
	for (;;) {
		int n = relay_read(s, buf, sizeof(buf), 1000);
		if (n < 0)
			break;
		if (n == 0) {
			if (time(NULL) > deadline) {
				rc = -1;
				break;
			}
			continue;
		}
		if (strstr(buf, "\"NEG-ERR\"") != NULL) {
			fprintf(stderr, "relay NEG-ERR: %s\n", buf);
			rc = -2;
			break;
		}
		if (strstr(buf, "\"NEG-MSG\"") == NULL)
			continue;
		if (!neg_extract_payload(buf, their, sizeof(their))) {
			rc = -1;
			break;
		}
		char *ours = step(their, ctx);
		if (ours == NULL)
			break; /* sync complete (empty response) */
		size_t olen = strlen(ours);
		size_t ncap = olen + 32;
		char *nmsg = (char *)malloc(ncap);
		if (nmsg == NULL) {
			free(ours);
			rc = -1;
			break;
		}
		snprintf(nmsg, ncap, "[\"NEG-MSG\",\"cipfs\",\"%s\"]", ours);
		free(ours);
		w = s->write(s, (unsigned char *)nmsg, strlen(nmsg));
		free(nmsg);
		if (w <= 0) {
			rc = -1;
			break;
		}
	}
	const char *close_msg = "[\"NEG-CLOSE\",\"cipfs\"]";
	s->write(s, (unsigned char *)close_msg, strlen(close_msg));
	s->close(s);
	return rc;
}
