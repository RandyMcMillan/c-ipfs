/*
 * crawl.c — nostr relay crawler: phase-1 NIP-11 harvest, phase-2 r-tag
 * discovery, phase-3 scoring (probe history / latency / event counts) +
 * CAR/IPNS directory export.
 *
 * See docs/PLAN_NOSTR_CRAWLER.md. Fetches NIP-11 relay-information
 * documents over HTTP(S) with curl (thread pool for concurrency), parses
 * them with the vendored jsmn tokenizer (repo/fsrepo/jsmn) into c-libnostr's
 * nostr_relay_info_t document (c-libnostr has the struct + serialization
 * but no JSON reader without its optional cJSON feature), and persists a
 * JSON record per relay into an LMDB catalog keyed crawl/relay/<url>.
 * The raw NIP-11 document is stored alongside the parsed fields so later
 * phases can re-read fields this parser skips (limitation, retention, fees).
 *
 * Debug scope: crawl (DEBUG_crawl=true) — fetch/parse/store milestones.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <sys/stat.h>
#include <time.h>
#include <netdb.h>
#include <resolv.h>
#include <arpa/nameser.h>
#include <arpa/inet.h>
#include <netinet/in.h>

#include <curl/curl.h>
#include "lmdb.h"

#include "ipfs/nostr/crawl.h"
#include "ipfs/nostr/nostr_client.h"
#include "ipfs/nostr/store.h"
#include "ipfs/repo/fsrepo/jsmn.h"
#include "ipfs/util/thread_pool.h"
#include "libp2p/utils/debug.h"
#include "nostr_relay_protocol.h"

#define CRAWL_MAX_URL 512
#define CRAWL_MAX_FIELD 512
#define CRAWL_MAX_NIPS 128
#define CRAWL_KEY_PREFIX "crawl/relay/"
#define CRAWL_DB_MAPSIZE ((size_t)16 * 1024 * 1024) /* mirrors repo/fsrepo/lmdb_datastore.c */
#define CRAWL_MAX_WORKERS 32
#define CRAWL_DEFAULT_WORKERS 8
#define CRAWL_DEFAULT_TIMEOUT_MS 5000L

/* Built-in seed set (docs/PLAN_NOSTR_CRAWLER.md phase 1): aligned with
 * gnostr/crawler/src/relays.yaml plus our own syd1 relay. Used when
 * --relays is not given, alongside <repo>/nostr/relays.yaml, the online
 * bootstrap lists (unless --offline), and the existing LMDB catalog. */
static const char* crawl_seed_relays[] = {
        "wss://relay.primal.net",
        "wss://nostr-pub.semisol.dev",
        "wss://nostr.land",
        "wss://relay.nostrplebs.com",
        "wss://auth.nostr1.com",
        "wss://nostr.mom",
        "wss://nostr.oxtr.dev",
        "wss://relay.bullishbounty.com",
        "wss://relay.ditto.pub",
        "wss://nos.lol",
        "wss://nostr-kyomu-haskell.onrender.com",
        "wss://nostr-relay.amethyst.name",
        "wss://relay.bitcoindistrict.org",
        "wss://nostr.wine",
        "wss://relay.divine.video",
        "wss://soloco.nl",
        "wss://haven.calva.dev",
        "wss://groups.fiatjaf.com",
        "wss://bitcoiner.social",
        "wss://ditto.pub/relay",
        "wss://relay.nostr.band",
        "wss://relay.bitcoinpark.com",
        "wss://purplepag.es",
        "wss://pyramid.fiatjaf.com",
        "wss://nostr-03.dorafactory.org",
        "wss://relay.mostr.pub",
        "wss://nostr.bitcoiner.social",
        "wss://relay.nostr.net",
        "wss://theforest.nostr1.com",
        "wss://relay.momostr.pink",
        "wss://eden.nostr.land",
        "wss://premium.primal.net",
        "wss://nostr-01.yakihonne.com",
        "wss://offchain.pub",
        "wss://bitcoinmaximalists.online",
        "wss://nostr21.com",
        "wss://relay.plebstr.com",
        "wss://nostr-pub.wellorder.net",
        "wss://nostrelites.org",
        "wss://relay.damus.io",
        "wss://relay.snort.social",
        "wss://wot.sovbit.host",
        "wss://lightning.red",
        "wss://relay.sharegap.net",
        "wss://herbstmeister.com",
        "wss://ngit.danconwaydev.com",
        "wss://blossom.gnostr.cloud",
        "wss://relay.ngit.dev",
        "wss://inner.sebastix.social",
        "wss://top.testrelay.top",
        "wss://nostr.bond",
        "wss://shu04.shugur.net",
        "wss://shu05.shugur.net",
        "ws://209.38.92.146:7777",
        NULL};

static const char* crawl_online_sources[] = {
        "https://raw.githubusercontent.com/permissionlesstech/bitchat/refs/heads/main/relays/online_relays_gps.csv",
        "https://raw.githubusercontent.com/sesseor/nostr-relays-list/main/relays.txt",
        NULL};

/* ------------------------------------------------------------------ */
/* flat URL list (relays.yml / shitlist.yaml shape)                    */
/* ------------------------------------------------------------------ */

struct crawl_urls {
	char** items;
	size_t count;
	size_t cap;
};

static void crawl_urls_free(struct crawl_urls* l) {
	if (!l)
		return;
	for (size_t i = 0; i < l->count; i++)
		free(l->items[i]);
	free(l->items);
	memset(l, 0, sizeof(*l));
}

static int crawl_urls_add(struct crawl_urls* l, const char* s) {
	if (l->count == l->cap) {
		size_t ncap = l->cap ? l->cap * 2 : 16;
		char** nitems = realloc(l->items, ncap * sizeof(char*));
		if (!nitems)
			return 0;
		l->items = nitems;
		l->cap = ncap;
	}
	l->items[l->count] = strdup(s);
	if (!l->items[l->count])
		return 0;
	l->count++;
	return 1;
}

static int crawl_is_relay_url(const char* s) {
	return strncmp(s, "wss://", 6) == 0 || strncmp(s, "ws://", 5) == 0 ||
	       strncmp(s, "https://", 8) == 0 || strncmp(s, "http://", 7) == 0;
}

/* Load a flat YAML-ish list: one entry per line, '#' starts a comment
 * (whole-line or trailing), blank lines skipped, optional "- " list marker
 * tolerated. For relay files only URL-looking lines are kept; shitlist
 * files keep every entry verbatim (gnostr matches substrings). */
static int crawl_load_list(const char* path, struct crawl_urls* l, int urls_only) {
	FILE* f = fopen(path, "r");
	if (!f) {
		fprintf(stderr, "crawl: cannot open %s: %s\n", path, strerror(errno));
		return 0;
	}
	char line[1024];
	while (fgets(line, sizeof(line), f)) {
		char* s = line;
		while (isspace((unsigned char)*s))
			s++;
		if (*s == '\0' || *s == '#')
			continue;
		if (*s == '-' && isspace((unsigned char)s[1]))
			s++;
		while (isspace((unsigned char)*s))
			s++;
		char* end = s + strlen(s);
		while (end > s && isspace((unsigned char)end[-1]))
			*--end = '\0';
		char* hash = strchr(s, '#');
		if (hash) {
			end = hash;
			while (end > s && isspace((unsigned char)end[-1]))
				*--end = '\0';
		}
		if (*s == '\0')
			continue;
		if (urls_only && !crawl_is_relay_url(s))
			continue;
		if (!crawl_urls_add(l, s)) {
			fclose(f);
			fprintf(stderr, "crawl: out of memory loading %s\n", path);
			return 0;
		}
	}
	fclose(f);
	return 1;
}

/* gnostr shitlist semantics: any relay URL containing an entry is skipped */
static int crawl_shitlisted(const char* url, const struct crawl_urls* shitlist) {
	for (size_t i = 0; i < shitlist->count; i++) {
		if (strstr(url, shitlist->items[i]))
			return 1;
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* NIP-11 fetch (curl easy handle, mirrored from cmd/ipfs/nostr.c sync) */
/* ------------------------------------------------------------------ */

/* derive the NIP-11 probe URL: ws(s):// -> http(s)://, http(s) kept as-is */
static int crawl_nip11_url(const char* relay, char* out, size_t out_size) {
	if (strncmp(relay, "wss://", 6) == 0)
		snprintf(out, out_size, "https://%s", relay + 6);
	else if (strncmp(relay, "ws://", 5) == 0)
		snprintf(out, out_size, "http://%s", relay + 5);
	else if (crawl_is_relay_url(relay))
		snprintf(out, out_size, "%s", relay);
	else
		return 0;
	return 1;
}

struct crawl_fetch {
	char url[CRAWL_MAX_URL];
	long http_status;
	long timeout_ms;
	long latency_ms; /* CURLINFO_TOTAL_TIME of the fetch (probe latency) */
	char* body;
	size_t body_len;
	size_t body_cap;
	int ok;
	char err[16]; /* "" on success, else crawl_classify_probe() token */
};

/* Classify a NIP-11 probe outcome into a short stable token persisted as
 * "last_error" in the catalog ("" = healthy):
 *   auth       401/402/403/407 — paywall, NIP-42 auth, or WAF block (the
 *              websocket endpoint may still work; not necessarily dead)
 *   gone       404/410/451 — permanently gone / no relay at this URL
 *   rate-limit 429
 *   server     5xx (including Cloudflare 520-530 origin errors)
 *   http       other non-200 status
 *   dns        CURLE_COULDNT_RESOLVE_HOST (NXDOMAIN / dead domain)
 *   tls        TLS handshake or certificate verification failure
 *   timeout    CURLE_OPERATION_TIMEDOUT
 *   network    connect/reset/proxy/other transport failure
 *   bad-doc    HTTP 200 with an empty or unparseable NIP-11 body (set by
 *              the caller, not by curl) */
const char* crawl_classify_probe(int curl_code, long http_status) {
	if (curl_code == CURLE_OK) {
		if (http_status == 200)
			return "";
		if (http_status == 401 || http_status == 402 ||
		    http_status == 403 || http_status == 407)
			return "auth";
		if (http_status == 404 || http_status == 410 || http_status == 451)
			return "gone";
		if (http_status == 429)
			return "rate-limit";
		if (http_status >= 500 && http_status < 600)
			return "server";
		return "http";
	}
	switch ((CURLcode)curl_code) {
	case CURLE_COULDNT_RESOLVE_HOST:
		return "dns";
	case CURLE_OPERATION_TIMEDOUT:
		return "timeout";
	case CURLE_SSL_CONNECT_ERROR:
	case CURLE_PEER_FAILED_VERIFICATION: /* also covers CURLE_SSL_CACERT (60) */
	case CURLE_SSL_CERTPROBLEM:
	case CURLE_USE_SSL_FAILED:
	case CURLE_SSL_ENGINE_INITFAILED:
	case CURLE_SSL_CACERT_BADFILE:
	case CURLE_SSL_ISSUER_ERROR:
	case CURLE_SSL_PINNEDPUBKEYNOTMATCH:
	case CURLE_SSL_INVALIDCERTSTATUS:
		return "tls";
	default:
		return "network";
	}
}

static size_t crawl_write_cb(void* ptr, size_t size, size_t nmemb, void* userdata) {
	struct crawl_fetch* f = userdata;
	size_t n = size * nmemb;
	if (f->body_len + n + 1 > f->body_cap) {
		size_t ncap = f->body_cap ? f->body_cap * 2 : 8192;
		while (ncap < f->body_len + n + 1)
			ncap *= 2;
		char* nbody = realloc(f->body, ncap);
		if (!nbody)
			return 0;
		f->body = nbody;
		f->body_cap = ncap;
	}
	memcpy(f->body + f->body_len, ptr, n);
	f->body_len += n;
	f->body[f->body_len] = '\0';
	return n;
}

/* one thread-pool work item: fetch a single relay's NIP-11 document.
 * Failures are classified into f->err and logged under DEBUG_crawl; the
 * per-crawl summary line reports the aggregate counts. */
static void crawl_fetch_one(void* arg) {
	struct crawl_fetch* f = arg;
	char probe[CRAWL_MAX_URL + 16];
	if (!crawl_nip11_url(f->url, probe, sizeof(probe))) {
		snprintf(f->err, sizeof(f->err), "network");
		DBG_SCOPE("crawl", "probe %s: unsupported relay URL scheme\n", f->url);
		return;
	}

	CURL* curl = curl_easy_init();
	if (!curl) {
		snprintf(f->err, sizeof(f->err), "network");
		DBG_SCOPE("crawl", "probe %s: curl init failed\n", f->url);
		return;
	}
	struct curl_slist* headers = NULL;
	headers = curl_slist_append(headers, "Accept: application/nostr+json");
	curl_easy_setopt(curl, CURLOPT_URL, probe);
	curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
	curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, crawl_write_cb);
	curl_easy_setopt(curl, CURLOPT_WRITEDATA, f);
	curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
	curl_easy_setopt(curl, CURLOPT_USERAGENT, "c-ipfs-nostr-crawl/1.0");
	curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, f->timeout_ms);
	CURLcode res = curl_easy_perform(curl);
	if (res == CURLE_OK) {
		double total_secs = 0;
		curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &f->http_status);
		curl_easy_getinfo(curl, CURLINFO_TOTAL_TIME, &total_secs);
		f->latency_ms = (long)(total_secs * 1000.0);
	} else {
		f->http_status = 0;
	}
	curl_easy_cleanup(curl);
	curl_slist_free_all(headers);

	if (res != CURLE_OK || f->http_status != 200) {
		const char* cls = crawl_classify_probe((int)res, f->http_status);
		snprintf(f->err, sizeof(f->err), "%s", cls);
		if (res != CURLE_OK)
			DBG_SCOPE("crawl", "probe %s: %s (%s)\n", f->url, cls, curl_easy_strerror(res));
		else
			DBG_SCOPE("crawl", "probe %s: %s (HTTP %ld)\n", f->url, cls, f->http_status);
		return;
	}
	if (!f->body || f->body_len == 0) {
		snprintf(f->err, sizeof(f->err), "bad-doc");
		DBG_SCOPE("crawl", "probe %s: empty NIP-11 document\n", f->url);
		return;
	}
	f->ok = 1;
	f->err[0] = '\0';
	DBG_SCOPE("crawl", "fetched %s (%zu bytes)\n", f->url, f->body_len);
}

static void crawl_log_probe_summary(const struct crawl_fetch* fetches, size_t total) {
	static const char* keys[] = {
	        "server", "auth", "gone", "tls", "dns",
	        "timeout", "rate-limit", "network", "http", "bad-doc"};
	int counts[sizeof(keys) / sizeof(keys[0])] = {0};
	int ok_n = 0, fail_n = 0;
	for (size_t i = 0; i < total; i++) {
		if (fetches[i].ok) {
			ok_n++;
			continue;
		}
		fail_n++;
		const char* e = fetches[i].err;
		for (size_t k = 0; k < sizeof(keys) / sizeof(keys[0]); k++) {
			if (strcmp(e, keys[k]) == 0) {
				counts[k]++;
				break;
			}
		}
	}
	char line[512];
	size_t o = (size_t)snprintf(line, sizeof(line),
	                            "crawl: probes: %d ok, %d failed", ok_n, fail_n);
	int first = 1;
	for (size_t k = 0; k < sizeof(keys) / sizeof(keys[0]) && o < sizeof(line); k++) {
		if (counts[k] == 0)
			continue;
		int n = snprintf(line + o, sizeof(line) - o, "%s%s=%d",
		                 first ? " (" : ", ", keys[k], counts[k]);
		if (n > 0)
			o += (size_t)n;
		first = 0;
	}
	if (!first && o < sizeof(line))
		snprintf(line + o, sizeof(line) - o, ")");
	fprintf(stderr, "%s\n", line);
}

/* ------------------------------------------------------------------ */
/* jsmn parsing into c-libnostr's nostr_relay_info_t                    */
/* ------------------------------------------------------------------ */

/* parsed relay record: fixed buffers back info's const char* fields so the
 * c-libnostr document stays valid for the lifetime of the struct */
struct crawl_meta {
	char url[CRAWL_MAX_URL];
	char discovered_from[CRAWL_MAX_URL]; /* seed relays: empty */
	int64_t fetched_at;
	/* phase-3 scoring: probe history + latency + harvest volume. Upserts
	 * (re-crawls, failed probes) carry the previous values forward. */
	long probes_ok;
	long probes_fail;
	long latency_ms;         /* last successful NIP-11 fetch, -1 = never */
	long events_seen;        /* events harvested from this relay (discover) */
	char last_error[16];     /* "" when the latest probe succeeded, else class */
	nostr_relay_info_t info; /* c-libnostr NIP-11 document */
	char name[CRAWL_MAX_FIELD];
	char description[1024];
	char pubkey[128];
	char contact[320];
	char software[256];
	char version[128];
	char* raw; /* strdup of the fetched document (owned) */
};

static void crawl_meta_init(struct crawl_meta* m) {
	memset(m, 0, sizeof(*m));
	nostr_relay_info_init(&m->info);
	m->info.name = m->name;
	m->info.description = m->description;
	m->info.pubkey = m->pubkey;
	m->info.contact = m->contact;
	m->info.software = m->software;
	m->info.version = m->version;
}

static void crawl_meta_free(struct crawl_meta* m) {
	if (!m)
		return;
	nostr_relay_info_free(&m->info);
	free(m->raw);
}

/* tokens consumed by the subtree rooted at idx (nested objects/arrays).
 * NOTE: this vendored jsmn (repo/fsrepo/jsmn) gives key strings size=1
 * (a key carries its value) and object size = pair count — so no object
 * doubling here; walk `size` child subtrees for both objects and arrays. */
static int crawl_tok_skip(const jsmntok_t* t, int idx, int ntok) {
	if (idx >= ntok)
		return 0;
	int children = t[idx].size;
	int used = 1;
	int j = idx + 1;
	for (int c = 0; c < children && j < ntok; c++) {
		int step = crawl_tok_skip(t, j, ntok);
		if (step == 0)
			return used;
		used += step;
		j += step;
	}
	return used;
}

/* parse, growing the token buffer until jsmn stops asking for more */
static int crawl_json_parse(const char* js, size_t len, jsmntok_t** toks_out, int* ntok_out) {
	size_t cap = 64;
	for (;;) {
		jsmntok_t* toks = malloc(cap * sizeof(jsmntok_t));
		if (!toks)
			return 0;
		jsmn_parser p;
		jsmn_init(&p);
		int r = jsmn_parse(&p, js, len, toks, cap);
		if (r >= 0) {
			*toks_out = toks;
			*ntok_out = r;
			return 1;
		}
		free(toks);
		if (r != JSMN_ERROR_NOMEM || cap > 65536)
			return 0;
		cap *= 2;
	}
}

/* copy a string token with the common JSON escapes decoded */
static int crawl_tok_str(const char* js, const jsmntok_t* t, int idx,
                         char* out, size_t out_size) {
	if (idx < 0 || out_size == 0)
		return 0;
	const char* s = js + t[idx].start;
	const char* end = js + t[idx].end;
	size_t o = 0;
	while (s < end && o + 1 < out_size) {
		if (*s == '\\' && s + 1 < end) {
			s++;
			switch (*s) {
			case '"':
				out[o++] = '"';
				break;
			case '\\':
				out[o++] = '\\';
				break;
			case '/':
				out[o++] = '/';
				break;
			case 'b':
				out[o++] = '\b';
				break;
			case 'f':
				out[o++] = '\f';
				break;
			case 'n':
				out[o++] = '\n';
				break;
			case 'r':
				out[o++] = '\r';
				break;
			case 't':
				out[o++] = '\t';
				break;
			default:
				out[o++] = *s;
				break; /* \uXXXX and unknown: verbatim */
			}
			s++;
		} else {
			out[o++] = *s++;
		}
	}
	out[o] = '\0';
	return 1;
}

/* fill m->info (c-libnostr document) + fixed field buffers from the raw
 * NIP-11 JSON; needs at least one recognized field to accept the document */
static int crawl_parse_nip11(struct crawl_meta* m) {
	jsmntok_t* toks = NULL;
	int ntok = 0;
	if (!crawl_json_parse(m->raw, strlen(m->raw), &toks, &ntok))
		return 0;
	if (ntok < 1 || toks[0].type != JSMN_OBJECT) {
		free(toks);
		return 0;
	}

	int recognized = 0;
	int i = 1;
	while (i < ntok) {
		if (toks[i].type != JSMN_STRING)
			break;
		char key[64];
		crawl_tok_str(m->raw, toks, i, key, sizeof(key));
		int v = i + 1;
		if (v >= ntok)
			break;
		if (strcmp(key, "name") == 0 && toks[v].type == JSMN_STRING) {
			crawl_tok_str(m->raw, toks, v, m->name, sizeof(m->name));
			recognized++;
		} else if (strcmp(key, "description") == 0 && toks[v].type == JSMN_STRING) {
			crawl_tok_str(m->raw, toks, v, m->description, sizeof(m->description));
			recognized++;
		} else if (strcmp(key, "pubkey") == 0 && toks[v].type == JSMN_STRING) {
			crawl_tok_str(m->raw, toks, v, m->pubkey, sizeof(m->pubkey));
			recognized++;
		} else if (strcmp(key, "contact") == 0 && toks[v].type == JSMN_STRING) {
			crawl_tok_str(m->raw, toks, v, m->contact, sizeof(m->contact));
			recognized++;
		} else if (strcmp(key, "software") == 0 && toks[v].type == JSMN_STRING) {
			crawl_tok_str(m->raw, toks, v, m->software, sizeof(m->software));
			recognized++;
		} else if (strcmp(key, "version") == 0 && toks[v].type == JSMN_STRING) {
			crawl_tok_str(m->raw, toks, v, m->version, sizeof(m->version));
			recognized++;
		} else if (strcmp(key, "supported_nips") == 0 && toks[v].type == JSMN_ARRAY) {
			int32_t tmp[CRAWL_MAX_NIPS];
			size_t cnt = 0;
			int j = v + 1;
			for (int e = 0; e < toks[v].size && j < ntok && cnt < CRAWL_MAX_NIPS; e++) {
				if (toks[j].type == JSMN_PRIMITIVE) {
					char num[16];
					crawl_tok_str(m->raw, toks, j, num, sizeof(num));
					tmp[cnt++] = (int32_t)strtol(num, NULL, 10);
				}
				j += crawl_tok_skip(toks, j, ntok);
			}
			nostr_relay_info_set_nips(&m->info, tmp, cnt);
			recognized++;
		}
		i = v + crawl_tok_skip(toks, v, ntok);
	}
	free(toks);

	if (!recognized)
		DBG_SCOPE("crawl", "%s: no recognized NIP-11 fields\n", m->url);
	return recognized > 0;
}

/* ------------------------------------------------------------------ */
/* record serialization + LMDB catalog                                */
/* ------------------------------------------------------------------ */

/* escape a string for embedding in a JSON record */
static size_t crawl_json_escape(const char* in, char* out, size_t out_size) {
	size_t o = 0;
	for (const char* s = in; *s && o + 3 < out_size; s++) {
		unsigned char c = (unsigned char)*s;
		switch (c) {
		case '"':
			out[o++] = '\\';
			out[o++] = '"';
			break;
		case '\\':
			out[o++] = '\\';
			out[o++] = '\\';
			break;
		case '\b':
			out[o++] = '\\';
			out[o++] = 'b';
			break;
		case '\f':
			out[o++] = '\\';
			out[o++] = 'f';
			break;
		case '\n':
			out[o++] = '\\';
			out[o++] = 'n';
			break;
		case '\r':
			out[o++] = '\\';
			out[o++] = 'r';
			break;
		case '\t':
			out[o++] = '\\';
			out[o++] = 't';
			break;
		default:
			out[o++] = (char)c;
		}
	}
	out[o] = '\0';
	return o;
}

/* build the persisted record: parsed fields + the raw NIP-11 document */
static char* crawl_record_build(const struct crawl_meta* m, size_t* out_len) {
	char e_url[CRAWL_MAX_URL * 2], e_name[CRAWL_MAX_FIELD * 2], e_pubkey[256];
	char e_contact[640], e_software[512], e_version[256], e_from[CRAWL_MAX_URL * 2];
	crawl_json_escape(m->url, e_url, sizeof(e_url));
	crawl_json_escape(m->name, e_name, sizeof(e_name));
	crawl_json_escape(m->pubkey, e_pubkey, sizeof(e_pubkey));
	crawl_json_escape(m->contact, e_contact, sizeof(e_contact));
	crawl_json_escape(m->software, e_software, sizeof(e_software));
	crawl_json_escape(m->version, e_version, sizeof(e_version));
	crawl_json_escape(m->discovered_from, e_from, sizeof(e_from));

	size_t raw_len = m->raw ? strlen(m->raw) : 2;
	size_t cap = raw_len + sizeof(e_url) + sizeof(e_name) + sizeof(e_pubkey) +
	             sizeof(e_contact) + sizeof(e_software) + sizeof(e_version) +
	             sizeof(e_from) + CRAWL_MAX_NIPS * 12 + 544;
	char* rec = malloc(cap);
	if (!rec)
		return NULL;

	size_t o = 0;
	o += snprintf(rec + o, cap - o,
	              "{\"url\":\"%s\",\"fetched_at\":%lld,"
	              "\"probes_ok\":%ld,\"probes_fail\":%ld,"
	              "\"latency_ms\":%ld,\"events_seen\":%ld,\"last_error\":\"%s\","
	              "\"discovered_from\":\"%s\","
	              "\"name\":\"%s\",\"pubkey\":\"%s\",\"contact\":\"%s\","
	              "\"software\":\"%s\",\"version\":\"%s\","
	              "\"supported_nips\":[",
	              e_url, (long long)m->fetched_at,
	              m->probes_ok, m->probes_fail, m->latency_ms, m->events_seen,
	              m->last_error,
	              e_from, e_name, e_pubkey,
	              e_contact, e_software, e_version);
	for (size_t i = 0; i < m->info.supported_nips_count && o < cap; i++)
		o += snprintf(rec + o, cap - o, "%s%d", i ? "," : "",
		              (int)m->info.supported_nips[i]);
	o += snprintf(rec + o, cap - o, "],\"raw\":%s}", m->raw ? m->raw : "{}");
	*out_len = o;
	return rec;
}

struct crawl_db {
	MDB_env* env;
	MDB_dbi dbi;
	char path[1024];
};

static int crawl_mkdir_p(const char* dir) {
	char tmp[1024];
	snprintf(tmp, sizeof(tmp), "%s", dir);
	for (char* p = tmp + 1; *p; p++) {
		if (*p == '/') {
			*p = '\0';
			if (mkdir(tmp, 0755) != 0 && errno != EEXIST)
				return 0;
			*p = '/';
		}
	}
	if (mkdir(tmp, 0755) != 0 && errno != EEXIST)
		return 0;
	return 1;
}

/* open (and optionally create) the catalog at <repo>/nostr/crawl; env
 * configuration mirrors repo/fsrepo/lmdb_datastore.c */
static int crawl_db_open(const char* repo_path, int create, struct crawl_db* db) {
	memset(db, 0, sizeof(*db));
	snprintf(db->path, sizeof(db->path), "%s/nostr/crawl", repo_path);
	if (!crawl_mkdir_p(db->path)) {
		fprintf(stderr, "crawl: cannot create %s: %s\n", db->path, strerror(errno));
		return 0;
	}
	if (mdb_env_create(&db->env) != MDB_SUCCESS) {
		db->env = NULL;
		return 0;
	}
	if (mdb_env_set_maxdbs(db->env, 1) != MDB_SUCCESS ||
	    mdb_env_set_mapsize(db->env, CRAWL_DB_MAPSIZE) != MDB_SUCCESS ||
	    mdb_env_open(db->env, db->path, 0, 0664) != MDB_SUCCESS) {
		if (!create)
			fprintf(stderr, "crawl: no catalog at %s (run `ipfs nostr crawl` first)\n", db->path);
		else
			fprintf(stderr, "crawl: cannot open catalog at %s\n", db->path);
		mdb_env_close(db->env);
		db->env = NULL;
		return 0;
	}
	MDB_txn* txn = NULL;
	if (mdb_txn_begin(db->env, NULL, 0, &txn) != MDB_SUCCESS ||
	    mdb_dbi_open(txn, "crawl", MDB_CREATE, &db->dbi) != MDB_SUCCESS ||
	    mdb_txn_commit(txn) != MDB_SUCCESS) {
		if (txn)
			mdb_txn_abort(txn);
		mdb_env_close(db->env);
		db->env = NULL;
		return 0;
	}
	DBG_SCOPE("crawl", "catalog opened at %s\n", db->path);
	return 1;
}

static void crawl_db_close(struct crawl_db* db) {
	if (db->env)
		mdb_env_close(db->env);
	db->env = NULL;
}

/* raw put: plain put overwrites in place — re-crawls are idempotent */
static int crawl_db_put_key(struct crawl_db* db, const char* key, size_t key_len,
                            const char* val, size_t val_len) {
	MDB_val k = {key_len, (void*)key};
	MDB_val v = {val_len, (void*)val};
	MDB_txn* txn = NULL;
	if (mdb_txn_begin(db->env, NULL, 0, &txn) != MDB_SUCCESS)
		return 0;
	int rc = mdb_put(txn, db->dbi, &k, &v, 0);
	if (rc != MDB_SUCCESS || mdb_txn_commit(txn) != MDB_SUCCESS) {
		if (txn)
			mdb_txn_abort(txn);
		return 0;
	}
	DBG_SCOPE("crawl", "stored %.*s (%zu bytes)\n", (int)key_len, key, val_len);
	return 1;
}

/* defined below (record parsing lives after the db layer) */
static void crawl_record_field(const char* rec, const jsmntok_t* toks, int ntok,
                               int obj, const char* field, char* out, size_t out_size);
static int crawl_record_fetched_at(const char* rec, const jsmntok_t* toks, int ntok, int obj);
static int crawl_db_put(struct crawl_db* db, const char* url, const char* rec, size_t rec_len);

/* direct get of one catalog record (malloc'd, NUL-terminated) */
static int crawl_db_get(struct crawl_db* db, const char* url, char** out, size_t* out_len) {
	char key[sizeof(CRAWL_KEY_PREFIX) + CRAWL_MAX_URL];
	snprintf(key, sizeof(key), "%s%s", CRAWL_KEY_PREFIX, url);
	MDB_txn* txn = NULL;
	if (mdb_txn_begin(db->env, NULL, MDB_RDONLY, &txn) != MDB_SUCCESS)
		return 0;
	MDB_val k = {strlen(key), key}, v;
	int rc = mdb_get(txn, db->dbi, &k, &v);
	if (rc != MDB_SUCCESS) {
		mdb_txn_abort(txn);
		return 0;
	}
	char* rec = malloc(v.mv_size + 1);
	if (!rec) {
		mdb_txn_abort(txn);
		return 0;
	}
	memcpy(rec, v.mv_data, v.mv_size);
	rec[v.mv_size] = '\0';
	mdb_txn_abort(txn);
	*out = rec;
	*out_len = v.mv_size;
	return 1;
}

/* numeric record field, 0 when absent (records are machine-written) */
static long crawl_record_long(const char* rec, const jsmntok_t* toks, int ntok,
                              int obj, const char* field) {
	int i = obj + 1;
	while (i < ntok) {
		if (toks[i].type != JSMN_STRING)
			break;
		char key[64];
		crawl_tok_str(rec, toks, i, key, sizeof(key));
		int v = i + 1;
		if (v >= ntok)
			break;
		if (strcmp(key, field) == 0 && toks[v].type == JSMN_PRIMITIVE) {
			char num[24];
			crawl_tok_str(rec, toks, v, num, sizeof(num));
			return strtol(num, NULL, 10);
		}
		i = v + crawl_tok_skip(toks, v, ntok);
	}
	return 0;
}

/* extract the raw embedded NIP-11 document (any JSON value) */
static char* crawl_record_raw(const char* rec, const jsmntok_t* toks, int ntok, int obj) {
	int i = obj + 1;
	while (i < ntok) {
		if (toks[i].type != JSMN_STRING)
			break;
		char key[64];
		crawl_tok_str(rec, toks, i, key, sizeof(key));
		int v = i + 1;
		if (v >= ntok)
			break;
		if (strcmp(key, "raw") == 0) {
			int len = toks[v].end - toks[v].start;
			char* out = malloc((size_t)len + 1);
			if (!out)
				return NULL;
			memcpy(out, rec + toks[v].start, (size_t)len);
			out[len] = '\0';
			return out;
		}
		i = v + crawl_tok_skip(toks, v, ntok);
	}
	return NULL;
}

/* load a record back into meta (document fields + scores + raw) so
 * re-crawls and failed probes can upsert without losing history */
static int crawl_db_load_meta(struct crawl_db* db, const char* url, struct crawl_meta* m) {
	char* rec = NULL;
	size_t len = 0;
	if (!crawl_db_get(db, url, &rec, &len))
		return 0;
	jsmntok_t* toks = NULL;
	int ntok = 0;
	int ok = crawl_json_parse(rec, len, &toks, &ntok) && ntok >= 1 &&
	         toks[0].type == JSMN_OBJECT;
	if (!ok) {
		free(toks);
		free(rec);
		return 0;
	}
	crawl_record_field(rec, toks, ntok, 0, "url", m->url, sizeof(m->url));
	crawl_record_field(rec, toks, ntok, 0, "discovered_from",
	                   m->discovered_from, sizeof(m->discovered_from));
	crawl_record_field(rec, toks, ntok, 0, "name", m->name, sizeof(m->name));
	crawl_record_field(rec, toks, ntok, 0, "pubkey", m->pubkey, sizeof(m->pubkey));
	crawl_record_field(rec, toks, ntok, 0, "contact", m->contact, sizeof(m->contact));
	crawl_record_field(rec, toks, ntok, 0, "software", m->software, sizeof(m->software));
	crawl_record_field(rec, toks, ntok, 0, "version", m->version, sizeof(m->version));
	m->fetched_at = crawl_record_fetched_at(rec, toks, ntok, 0);
	m->probes_ok = crawl_record_long(rec, toks, ntok, 0, "probes_ok");
	m->probes_fail = crawl_record_long(rec, toks, ntok, 0, "probes_fail");
	m->latency_ms = crawl_record_long(rec, toks, ntok, 0, "latency_ms");
	m->events_seen = crawl_record_long(rec, toks, ntok, 0, "events_seen");
	crawl_record_field(rec, toks, ntok, 0, "last_error",
	                   m->last_error, sizeof(m->last_error));
	m->raw = crawl_record_raw(rec, toks, ntok, 0);
	free(toks);
	free(rec);
	return 1;
}

/* upsert a failed probe: bump probes_fail, stamp the attempt + classified
 * error, keep the last good document; creates a minimal record when new */
static void crawl_score_probe_fail(struct crawl_db* db, const char* url, const char* err) {
	struct crawl_meta m;
	crawl_meta_init(&m);
	if (!crawl_db_load_meta(db, url, &m)) {
		snprintf(m.url, sizeof(m.url), "%s", url);
		m.raw = strdup("{}");
		m.latency_ms = -1;
	}
	m.probes_fail++;
	m.fetched_at = time(NULL);
	snprintf(m.last_error, sizeof(m.last_error), "%s",
	         (err != NULL && err[0] != '\0') ? err : "network");
	size_t rec_len = 0;
	char* rec = crawl_record_build(&m, &rec_len);
	if (rec) {
		crawl_db_put(db, url, rec, rec_len);
		free(rec);
	}
	crawl_meta_free(&m);
}

/* catalog record put under the crawl/relay/ keyspace */
static int crawl_db_put(struct crawl_db* db, const char* url, const char* rec, size_t rec_len) {
	char key[CRAWL_MAX_URL + 16];
	size_t key_len = (size_t)snprintf(key, sizeof(key), "%s%s", CRAWL_KEY_PREFIX, url);
	return crawl_db_put_key(db, key, key_len, rec, rec_len);
}

/* collect the catalog's relay URLs (prefix stripped) into a list — used by
 * discovery to skip candidates we already know about */
static int crawl_db_load_urls(struct crawl_db* db, struct crawl_urls* urls) {
	MDB_txn* txn = NULL;
	MDB_cursor* cur = NULL;
	size_t prefix_len = strlen(CRAWL_KEY_PREFIX);
	if (mdb_txn_begin(db->env, NULL, MDB_RDONLY, &txn) != MDB_SUCCESS)
		return 0;
	if (mdb_cursor_open(txn, db->dbi, &cur) != MDB_SUCCESS) {
		mdb_txn_abort(txn);
		return 0;
	}
	MDB_val k, v;
	while (mdb_cursor_get(cur, &k, &v, MDB_NEXT) == MDB_SUCCESS) {
		if (k.mv_size <= prefix_len || strncmp(k.mv_data, CRAWL_KEY_PREFIX, prefix_len) != 0)
			continue;
		char url[CRAWL_MAX_URL];
		size_t len = k.mv_size - prefix_len;
		if (len >= sizeof(url))
			continue;
		memcpy(url, (const char*)k.mv_data + prefix_len, len);
		url[len] = '\0';
		if (!crawl_urls_add(urls, url)) {
			mdb_cursor_close(cur);
			mdb_txn_commit(txn);
			return 0;
		}
	}
	mdb_cursor_close(cur);
	mdb_txn_commit(txn);
	return 1;
}

/* ------------------------------------------------------------------ */
/* catalog rendering (shared by crawl + --report)                     */
/* ------------------------------------------------------------------ */

struct crawl_rows {
	char** url;
	char** software;
	char** name;
	char** from; /* DISCOVERED-FROM column; empty for seed relays */
	char** last_error;
	int64_t* fetched_at;
	long* probes_ok;
	long* probes_fail;
	long* latency_ms;
	long* events_seen;
	size_t count;
	size_t cap;
};

static void crawl_rows_free(struct crawl_rows* r) {
	for (size_t i = 0; i < r->count; i++) {
		free(r->url[i]);
		free(r->software[i]);
		free(r->name[i]);
		free(r->from[i]);
		free(r->last_error[i]);
	}
	free(r->url);
	free(r->software);
	free(r->name);
	free(r->from);
	free(r->last_error);
	free(r->fetched_at);
	free(r->probes_ok);
	free(r->probes_fail);
	free(r->latency_ms);
	free(r->events_seen);
	memset(r, 0, sizeof(*r));
}

static int crawl_rows_add(struct crawl_rows* r, const char* url,
                          const char* software, const char* name,
                          const char* from, const char* last_error,
                          int64_t fetched_at,
                          long probes_ok, long probes_fail, long latency_ms,
                          long events_seen) {
	if (r->count == r->cap) {
		size_t ncap = r->cap ? r->cap * 2 : 16;
		char** nurl = realloc(r->url, ncap * sizeof(char*));
		if (!nurl)
			return 0;
		r->url = nurl;
		char** nsw = realloc(r->software, ncap * sizeof(char*));
		if (!nsw)
			return 0;
		r->software = nsw;
		char** nname = realloc(r->name, ncap * sizeof(char*));
		if (!nname)
			return 0;
		r->name = nname;
		char** nfrom = realloc(r->from, ncap * sizeof(char*));
		if (!nfrom)
			return 0;
		r->from = nfrom;
		char** nerr = realloc(r->last_error, ncap * sizeof(char*));
		if (!nerr)
			return 0;
		r->last_error = nerr;
		int64_t* nft = realloc(r->fetched_at, ncap * sizeof(int64_t));
		if (!nft)
			return 0;
		r->fetched_at = nft;
		long* npo = realloc(r->probes_ok, ncap * sizeof(long));
		if (!npo)
			return 0;
		r->probes_ok = npo;
		long* npf = realloc(r->probes_fail, ncap * sizeof(long));
		if (!npf)
			return 0;
		r->probes_fail = npf;
		long* nlat = realloc(r->latency_ms, ncap * sizeof(long));
		if (!nlat)
			return 0;
		r->latency_ms = nlat;
		long* nev = realloc(r->events_seen, ncap * sizeof(long));
		if (!nev)
			return 0;
		r->events_seen = nev;
		r->cap = ncap;
	}
	r->url[r->count] = strdup(url);
	r->software[r->count] = strdup(software);
	r->name[r->count] = strdup(name);
	r->from[r->count] = strdup(from);
	r->last_error[r->count] = strdup(last_error != NULL ? last_error : "");
	if (!r->url[r->count] || !r->software[r->count] ||
	    !r->name[r->count] || !r->from[r->count] || !r->last_error[r->count])
		return 0;
	r->fetched_at[r->count] = fetched_at;
	r->probes_ok[r->count] = probes_ok;
	r->probes_fail[r->count] = probes_fail;
	r->latency_ms[r->count] = latency_ms;
	r->events_seen[r->count] = events_seen;
	r->count++;
	return 1;
}

/* extract one field from a stored record JSON object; empty string when absent */
static void crawl_record_field(const char* rec, const jsmntok_t* toks, int ntok,
                               int obj, const char* field, char* out, size_t out_size) {
	out[0] = '\0';
	int i = obj + 1;
	while (i < ntok) {
		if (toks[i].type != JSMN_STRING)
			break;
		char key[64];
		crawl_tok_str(rec, toks, i, key, sizeof(key));
		int v = i + 1;
		if (v >= ntok)
			break;
		if (strcmp(key, field) == 0 && toks[v].type == JSMN_STRING) {
			crawl_tok_str(rec, toks, v, out, out_size);
			return;
		}
		i = v + crawl_tok_skip(toks, v, ntok);
	}
}

static int crawl_record_fetched_at(const char* rec, const jsmntok_t* toks, int ntok, int obj) {
	int i = obj + 1;
	while (i < ntok) {
		if (toks[i].type != JSMN_STRING)
			break;
		char key[64];
		crawl_tok_str(rec, toks, i, key, sizeof(key));
		int v = i + 1;
		if (v >= ntok)
			break;
		if (strcmp(key, "fetched_at") == 0 && toks[v].type == JSMN_PRIMITIVE) {
			char num[24];
			crawl_tok_str(rec, toks, v, num, sizeof(num));
			return (int64_t)strtoll(num, NULL, 10);
		}
		i = v + crawl_tok_skip(toks, v, ntok);
	}
	return 0;
}

/* scan the crawl/relay/ prefix into rows, sorted by key (LMDB order) */
static int crawl_db_load_rows(struct crawl_db* db, struct crawl_rows* rows) {
	MDB_txn* txn = NULL;
	MDB_cursor* cur = NULL;
	if (mdb_txn_begin(db->env, NULL, MDB_RDONLY, &txn) != MDB_SUCCESS)
		return 0;
	if (mdb_cursor_open(txn, db->dbi, &cur) != MDB_SUCCESS) {
		mdb_txn_abort(txn);
		return 0;
	}
	MDB_val k, v;
	size_t prefix_len = strlen(CRAWL_KEY_PREFIX);
	while (mdb_cursor_get(cur, &k, &v, MDB_NEXT) == MDB_SUCCESS) {
		if (k.mv_size < prefix_len || strncmp(k.mv_data, CRAWL_KEY_PREFIX, prefix_len) != 0)
			continue;
		char* rec = malloc(v.mv_size + 1);
		if (!rec)
			continue;
		memcpy(rec, v.mv_data, v.mv_size);
		rec[v.mv_size] = '\0';
		jsmntok_t* toks = NULL;
		int ntok = 0;
		if (crawl_json_parse(rec, v.mv_size, &toks, &ntok) && ntok >= 1 &&
		    toks[0].type == JSMN_OBJECT) {
			char url[CRAWL_MAX_URL], software[CRAWL_MAX_FIELD], name[CRAWL_MAX_FIELD];
			char from[CRAWL_MAX_URL], last_error[16];
			crawl_record_field(rec, toks, ntok, 0, "url", url, sizeof(url));
			crawl_record_field(rec, toks, ntok, 0, "software", software, sizeof(software));
			crawl_record_field(rec, toks, ntok, 0, "name", name, sizeof(name));
			crawl_record_field(rec, toks, ntok, 0, "discovered_from", from, sizeof(from));
			crawl_record_field(rec, toks, ntok, 0, "last_error", last_error, sizeof(last_error));
			int64_t ft = crawl_record_fetched_at(rec, toks, ntok, 0);
			long po = crawl_record_long(rec, toks, ntok, 0, "probes_ok");
			long pf = crawl_record_long(rec, toks, ntok, 0, "probes_fail");
			long lat = crawl_record_long(rec, toks, ntok, 0, "latency_ms");
			long ev = crawl_record_long(rec, toks, ntok, 0, "events_seen");
			const char* disp_url = url[0] ? url : (const char*)k.mv_data + prefix_len;
			if (!crawl_rows_add(rows, disp_url, software, name, from, last_error, ft,
			                    po, pf, lat, ev)) {
				free(toks);
				free(rec);
				break;
			}
		}
		free(toks);
		free(rec);
	}
	mdb_cursor_close(cur);
	mdb_txn_commit(txn);
	return 1;
}

/* human-readable age: "5s" / "3m" / "2h" / "4d" */
static void crawl_age_str(int64_t fetched_at, time_t now, char* out, size_t out_size) {
	if (fetched_at <= 0) {
		snprintf(out, out_size, "-");
		return;
	}
	long long dt = (long long)now - (long long)fetched_at;
	if (dt < 0)
		dt = 0;
	if (dt < 60)
		snprintf(out, out_size, "%llds", dt);
	else if (dt < 3600)
		snprintf(out, out_size, "%lldm", dt / 60);
	else if (dt < 86400)
		snprintf(out, out_size, "%lldh", dt / 3600);
	else
		snprintf(out, out_size, "%lldd", dt / 86400);
}

/* two-pass renderer — column widths fit the widest value, nothing truncated */
static void crawl_rows_render(const struct crawl_rows* rows) {
	size_t w_url = strlen("RELAY"), w_sw = strlen("SOFTWARE"), w_name = strlen("NAME");
	size_t w_from = strlen("DISCOVERED-FROM"), w_probe = strlen("PROBE");
	for (size_t i = 0; i < rows->count; i++) {
		size_t l;
		l = strlen(rows->url[i]);
		if (l > w_url)
			w_url = l;
		l = strlen(rows->software[i]);
		if (l > w_sw)
			w_sw = l;
		l = strlen(rows->name[i]);
		if (l > w_name)
			w_name = l;
		l = strlen(rows->from[i]);
		if (l > w_from)
			w_from = l;
		l = strlen(rows->last_error[i]);
		if (l > w_probe)
			w_probe = l;
	}
	printf("%-4s %-*s %-*s %-*s %-*s %-5s %-6s %-6s %-.*s %s\n", "NR",
	       (int)w_url, "RELAY", (int)w_sw, "SOFTWARE",
	       (int)w_name, "NAME", (int)w_from, "DISCOVERED-FROM",
	       "UP%", "LAT(ms)", "EVTS", (int)w_probe, "PROBE", "AGE");
	for (size_t i = 0; i < rows->count; i++) {
		char age[16], up[8], lat[12];
		crawl_age_str(rows->fetched_at[i], time(NULL), age, sizeof(age));
		long attempts = rows->probes_ok[i] + rows->probes_fail[i];
		if (attempts > 0)
			snprintf(up, sizeof(up), "%ld%%", rows->probes_ok[i] * 100 / attempts);
		else
			snprintf(up, sizeof(up), "-");
		if (rows->latency_ms[i] >= 0)
			snprintf(lat, sizeof(lat), "%ld", rows->latency_ms[i]);
		else
			snprintf(lat, sizeof(lat), "-");
		const char* probe = rows->last_error[i][0] != '\0' ? rows->last_error[i] : (rows->probes_ok[i] > 0 ? "ok" : "-");
		printf("%-4zu %-*s %-*s %-*s %-*s %-5s %-6s %-6ld %-.*s %s\n", i + 1,
		       (int)w_url, rows->url[i][0] ? rows->url[i] : "-",
		       (int)w_sw, rows->software[i][0] ? rows->software[i] : "-",
		       (int)w_name, rows->name[i][0] ? rows->name[i] : "-",
		       (int)w_from, rows->from[i][0] ? rows->from[i] : "-",
		       up, lat, rows->events_seen[i], (int)w_probe, probe, age);
	}
}

static int crawl_render_db(struct crawl_db* db) {
	struct crawl_rows rows = {0};
	if (!crawl_db_load_rows(db, &rows)) {
		fprintf(stderr, "crawl: failed to read catalog at %s\n", db->path);
		return 0;
	}
	if (rows.count == 0)
		printf("(catalog empty — run `ipfs nostr crawl` first)\n");
	else
		crawl_rows_render(&rows);
	crawl_rows_free(&rows);
	return 1;
}

/* ------------------------------------------------------------------ */
/* PHASE 2 — relay discovery: r-tag harvest + candidate probe         */
/* ------------------------------------------------------------------ */

/* Validate the host[:port][/path] authority of a normalized relay URL.
 * Hostnames must be ASCII LDH labels (or punycode xn--...) — upstream lists
 * occasionally carry raw UTF-8 or mojibake ("relaÃ§Ã£o.0xchat.com") that
 * getaddrinfo can never resolve. Ports must be numeric 1..65535 and any
 * path/query printable ASCII. */
static int crawl_valid_relay_host(const char* url) {
	const char* p = strstr(url, "://");
	if (p == NULL)
		return 0;
	p += 3;
	const char* end = p;
	while (*end && *end != '/')
		end++;
	if (p == end)
		return 0;

	const char* host_start = p;
	const char* host_end = end;
	const char* port_start = NULL;
	if (*p == '[') {
		const char* close = memchr(p, ']', (size_t)(end - p));
		if (close == NULL || close == p + 1)
			return 0;
		for (const char* q = p + 1; q < close; q++) {
			unsigned char c = (unsigned char)*q;
			if (!isxdigit(c) && c != ':' && c != '.')
				return 0;
		}
		host_start = p + 1;
		host_end = close;
		if (close + 1 < end) {
			if (close[1] != ':')
				return 0;
			port_start = close + 2;
		}
	} else {
		const char* colon = memchr(p, ':', (size_t)(end - p));
		if (colon != NULL) {
			host_end = colon;
			port_start = colon + 1;
		}
		for (const char* q = host_start; q < host_end; q++) {
			unsigned char c = (unsigned char)*q;
			if (!(c < 0x80 && (isalnum(c) || c == '-' || c == '.')))
				return 0;
		}
		const char* lbl = host_start;
		for (const char* q = host_start; q <= host_end; q++) {
			if (q == host_end || *q == '.') {
				if (q == lbl || *lbl == '-' || q[-1] == '-')
					return 0;
				lbl = q + 1;
			}
		}
	}
	if (port_start != NULL) {
		if (port_start == end)
			return 0;
		long port = 0;
		for (const char* q = port_start; q < end; q++) {
			if (!isdigit((unsigned char)*q))
				return 0;
			port = port * 10 + (*q - '0');
			if (port > 65535)
				return 0;
		}
		if (port < 1)
			return 0;
	}
	for (const char* q = end; *q; q++) {
		unsigned char c = (unsigned char)*q;
		if (c < 0x21 || c >= 0x7F)
			return 0;
	}
	return 1;
}

/* normalize an r-tag value into a canonical relay URL: trim whitespace,
 * tolerate scheme-relative "//host", upgrade bare hosts to wss://, and
 * strip trailing slashes ("wss://host/" == "wss://host" for dedupe) */
static int crawl_normalize_url(const char* in, char* out, size_t out_size) {
	while (isspace((unsigned char)*in))
		in++;
	if (*in == '\0' || strlen(in) >= out_size)
		return 0;
	for (const char* p = in; *p; p++) {
		if (isspace((unsigned char)*p) || *p == '"' || *p == '<' || *p == '>' ||
		    *p == '\\' || *p == ',')
			return 0;
	}
	if (crawl_is_relay_url(in)) {
		snprintf(out, out_size, "%s", in);
	} else if (strncmp(in, "//", 2) == 0) {
		snprintf(out, out_size, "wss:%s", in);
	} else {
		/* bare host[:port][/path] → wss://; require a dotted host so
		 * single-word junk doesn't waste a probe slot */
		const char* dot = strchr(in, '.');
		if (!dot)
			return 0;
		snprintf(out, out_size, "wss://%s", in);
	}
	if (!crawl_valid_relay_host(out))
		return 0;
	size_t len = strlen(out);
	while (len > 0 && out[len - 1] == '/') {
		if (len >= 3 && out[len - 2] == '/' && out[len - 3] == ':')
			break; /* keep the "://" scheme root */
		out[--len] = '\0';
	}
	return out[0] != '\0';
}

static int crawl_urls_contains(const struct crawl_urls* l, const char* needle) {
	for (size_t i = 0; i < l->count; i++) {
		if (strcmp(l->items[i], needle) == 0)
			return 1;
	}
	return 0;
}

/* gnostr relay_io::preprocess_line + normalize_relay_entry: accepts YAML
 * ("- wss://..."), CSV ("wss://...,..."), bare hosts ("nos.lol"), strips
 * comments/quotes, upgrades bare hosts to wss://, and skips private/CGNAT
 * IPv4 relay hosts. Returns 1 with a canonical dedupable URL in out. */
int crawl_parse_relay_line(const char* line, char* out, size_t out_size) {
	if (line == NULL || out == NULL || out_size == 0)
		return 0;
	while (isspace((unsigned char)*line))
		line++;
	if (*line == '\0' || *line == '#')
		return 0;
	if (*line == '-') {
		line++;
		while (isspace((unsigned char)*line))
			line++;
	}
	char buf[CRAWL_MAX_URL];
	if (strlen(line) >= sizeof(buf))
		return 0;
	strcpy(buf, line);
	char* comma = strchr(buf, ',');
	if (comma != NULL)
		*comma = '\0';
	char* hash = strchr(buf, '#');
	if (hash != NULL)
		*hash = '\0';
	size_t len = strlen(buf);
	while (len > 0 && isspace((unsigned char)buf[len - 1]))
		buf[--len] = '\0';
	char* s = buf;
	if ((*s == '"' || *s == '\'') && len >= 2 && buf[len - 1] == *s) {
		buf[len - 1] = '\0';
		s++;
	}
	if (*s == '\0' || *s == '-')
		return 0;
	char norm[CRAWL_MAX_URL];
	if (!crawl_normalize_url(s, norm, sizeof(norm)))
		return 0;
	const char* host = strstr(norm, "://");
	host = host ? host + 3 : norm;
	if (host[0] == '-' || host[0] == '\0')
		return 0;
	if (strncmp(host, "localhost", 9) != 0 && strncmp(host, "127.", 4) != 0) {
		unsigned int a = 0, b = 0;
		if (sscanf(host, "%u.%u.", &a, &b) == 2 && a <= 255 && b <= 255) {
			if (a == 10 || (a == 172 && b >= 16 && b <= 31) ||
			    (a == 192 && b == 168) || (a == 100 && b >= 64 && b <= 127))
				return 0;
		}
	}
	if (strlen(norm) >= out_size)
		return 0;
	strcpy(out, norm);
	return 1;
}

static size_t crawl_fetch_online_list(const char* url, struct crawl_urls* out) {
	struct crawl_fetch f;
	memset(&f, 0, sizeof(f));
	CURL* curl = curl_easy_init();
	if (curl == NULL)
		return 0;
	curl_easy_setopt(curl, CURLOPT_URL, url);
	curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, crawl_write_cb);
	curl_easy_setopt(curl, CURLOPT_WRITEDATA, &f);
	curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
	curl_easy_setopt(curl, CURLOPT_USERAGENT, "c-ipfs-nostr-crawl/1.0");
	curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 8000L);
	CURLcode res = curl_easy_perform(curl);
	if (res == CURLE_OK)
		curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &f.http_status);
	curl_easy_cleanup(curl);
	if (res != CURLE_OK || f.http_status != 200 || f.body == NULL) {
		fprintf(stderr, "crawl: online source %s unavailable (%s)\n",
		        url, res != CURLE_OK ? curl_easy_strerror(res) : "HTTP error");
		free(f.body);
		return 0;
	}
	size_t added = 0;
	char* save = NULL;
	for (char* line = strtok_r(f.body, "\n", &save); line != NULL;
	     line = strtok_r(NULL, "\n", &save)) {
		char norm[CRAWL_MAX_URL];
		if (crawl_parse_relay_line(line, norm, sizeof(norm)) &&
		    !crawl_urls_contains(out, norm) && crawl_urls_add(out, norm))
			added++;
	}
	free(f.body);
	return added;
}

/* ------------------------------------------------------------------ */
/* decentralized seeders (--seeder <file|http(s)|ws(s)>)              */
/* ------------------------------------------------------------------ */

#define CRAWL_SEEDER_MAX_URLS 4096

static int crawl_seed_candidate(const struct crawl_urls* acc, const char* raw, int allow_bare) {
	if (raw == NULL || acc->count >= CRAWL_SEEDER_MAX_URLS)
		return 0;
	while (isspace((unsigned char)*raw))
		raw++;
	if (*raw == '\0' || *raw == '#')
		return 0;
	if (*raw == '-') {
		raw++;
		while (isspace((unsigned char)*raw))
			raw++;
	}
	if (strncmp(raw, "ws://", 5) != 0 && strncmp(raw, "wss://", 6) != 0 &&
	    strncmp(raw, "//", 2) != 0) {
		if (!allow_bare)
			return 0;
		/* bare host[:port][/path] only: reject URI schemes/userinfo such as
		 * git+https://... or mailto:... before the first dot */
		const char* dot = strchr(raw, '.');
		if (dot == NULL)
			return 0;
		for (const char* p = raw; p < dot; p++) {
			if (*p == ':' || *p == '/' || *p == '+' || *p == '@')
				return 0;
		}
	}
	char norm[CRAWL_MAX_URL];
	if (!crawl_parse_relay_line(raw, norm, sizeof(norm)))
		return 0;
	if (crawl_urls_contains(acc, norm))
		return 0;
	return crawl_urls_add((struct crawl_urls*)acc, norm);
}

static int crawl_seed_subtree_end(const jsmntok_t* toks, int ntok, int idx) {
	int end = idx + 1;
	while (end < ntok && toks[end].start < toks[idx].end)
		end++;
	return end;
}

/* Extract relay URLs from one JSON value subtree ([i, end)). Handles
 * relays.json ("relays":[{"url":...}]), NIP-65/66 events (["r"|"d", url]
 * tags), {"relays":{"wss://...":{...}}}, and flat {"urls":[...]}. */
static void crawl_seed_walk_json(const char* js, const jsmntok_t* toks, int ntok,
                                 struct crawl_urls* acc) {
	if (ntok < 1 || acc->count >= CRAWL_SEEDER_MAX_URLS)
		return;
	if (toks[0].type == JSMN_ARRAY) {
		if (toks[0].size >= 2 && ntok >= 3 &&
		    toks[1].type == JSMN_STRING && toks[2].type == JSMN_STRING) {
			char tag[8], val[CRAWL_MAX_URL];
			crawl_tok_str(js, toks, 1, tag, sizeof(tag));
			if (strcmp(tag, "r") == 0 || strcmp(tag, "d") == 0) {
				crawl_tok_str(js, toks, 2, val, sizeof(val));
				if (crawl_seed_candidate(acc, val, 1))
					return;
			}
		}
		int i = 1;
		while (i < ntok && acc->count < CRAWL_SEEDER_MAX_URLS) {
			if (toks[i].type == JSMN_ARRAY || toks[i].type == JSMN_OBJECT) {
				int end = crawl_seed_subtree_end(toks, ntok, i);
				crawl_seed_walk_json(js, toks + i, end - i, acc);
				i = end;
			} else {
				i++;
			}
		}
		return;
	}
	if (toks[0].type != JSMN_OBJECT)
		return;

	int i = 1;
	while (i < ntok && acc->count < CRAWL_SEEDER_MAX_URLS) {
		if (toks[i].type != JSMN_STRING || i + 1 >= ntok)
			break;
		char key[64];
		crawl_tok_str(js, toks, i, key, sizeof(key));
		int v = i + 1;
		int vend = crawl_seed_subtree_end(toks, ntok, v);
		if ((strcmp(key, "url") == 0 || strcmp(key, "relay") == 0 ||
		     strcmp(key, "relay_url") == 0) &&
		    toks[v].type == JSMN_STRING) {
			char val[CRAWL_MAX_URL];
			crawl_tok_str(js, toks, v, val, sizeof(val));
			crawl_seed_candidate(acc, val, 1);
		} else if ((strcmp(key, "relays") == 0 || strcmp(key, "urls") == 0) &&
		           toks[v].type == JSMN_ARRAY) {
			for (int j = v + 1; j < vend && acc->count < CRAWL_SEEDER_MAX_URLS;) {
				if (toks[j].type == JSMN_STRING) {
					char val[CRAWL_MAX_URL];
					crawl_tok_str(js, toks, j, val, sizeof(val));
					crawl_seed_candidate(acc, val, 0);
					j++;
				} else if (toks[j].type == JSMN_ARRAY || toks[j].type == JSMN_OBJECT) {
					int end = crawl_seed_subtree_end(toks, ntok, j);
					crawl_seed_walk_json(js, toks + j, end - j, acc);
					j = end;
				} else {
					j++;
				}
			}
		} else if (strcmp(key, "relays") == 0 && toks[v].type == JSMN_OBJECT) {
			for (int j = v + 1; j < vend && acc->count < CRAWL_SEEDER_MAX_URLS;) {
				if (toks[j].type != JSMN_STRING || j + 1 >= vend)
					break;
				char val[CRAWL_MAX_URL];
				crawl_tok_str(js, toks, j, val, sizeof(val));
				crawl_seed_candidate(acc, val, 1);
				j = crawl_seed_subtree_end(toks, ntok, j + 1);
			}
		} else if (toks[v].type == JSMN_ARRAY || toks[v].type == JSMN_OBJECT) {
			crawl_seed_walk_json(js, toks + v, vend - v, acc);
		}
		i = vend;
	}
}

int ipfs_nostr_crawl_parse_seed_text(const char* text, size_t len, char*** out_urls, size_t* out_count) {
	if (out_urls == NULL || out_count == NULL)
		return 0;
	*out_urls = NULL;
	*out_count = 0;
	if (text == NULL || len == 0)
		return 0;

	struct crawl_urls acc = {0};
	const char* p = text;
	while ((size_t)(p - text) < len && isspace((unsigned char)*p))
		p++;

	if ((size_t)(p - text) < len && (*p == '{' || *p == '[')) {
		jsmntok_t* toks = NULL;
		int ntok = 0;
		if (crawl_json_parse(p, len - (size_t)(p - text), &toks, &ntok)) {
			crawl_seed_walk_json(p, toks, ntok, &acc);
			free(toks);
		}
	} else {
		char* copy = strndup(text, len);
		if (copy != NULL) {
			char* save = NULL;
			for (char* line = strtok_r(copy, "\n", &save); line != NULL;
			     line = strtok_r(NULL, "\n", &save)) {
				if (acc.count >= CRAWL_SEEDER_MAX_URLS)
					break;
				crawl_seed_candidate(&acc, line, 1);
			}
			free(copy);
		}
	}

	if (acc.count == 0) {
		crawl_urls_free(&acc);
		return 1; /* valid input with zero usable relay URLs */
	}
	*out_urls = acc.items;
	*out_count = acc.count;
	return 1;
}

void ipfs_nostr_crawl_free_string_list(char** urls, size_t count) {
	if (urls == NULL)
		return;
	for (size_t i = 0; i < count; i++)
		free(urls[i]);
	free(urls);
}

static void crawl_seeder_event_cb(const char* event_json, void* vctx) {
	struct crawl_urls* acc = vctx;
	char** urls = NULL;
	size_t count = 0;
	if (!ipfs_nostr_crawl_parse_seed_text(event_json, strlen(event_json), &urls, &count))
		return;
	for (size_t i = 0; i < count; i++) {
		if (!crawl_urls_contains(acc, urls[i]))
			crawl_urls_add(acc, urls[i]);
	}
	ipfs_nostr_crawl_free_string_list(urls, count);
}

int ipfs_nostr_crawl_fetch_seeder(const char* source, char*** out_urls, size_t* out_count) {
	if (source == NULL || out_urls == NULL || out_count == NULL)
		return 0;
	*out_urls = NULL;
	*out_count = 0;

	if (strncmp(source, "ws://", 5) == 0 || strncmp(source, "wss://", 6) == 0) {
		struct crawl_urls acc = {0};
		int got = ipfs_nostr_relay_query(
		        source, "{\"kinds\":[10002,30166,10166],\"limit\":200}",
		        crawl_seeder_event_cb, &acc, 30);
		if (got < 0) {
			fprintf(stderr, "crawl: seeder %s query failed\n", source);
			crawl_urls_free(&acc);
			return 0;
		}
		DBG_SCOPE("crawl", "seeder %s: %d event(s), %zu relay(s)\n",
		          source, got, acc.count);
		if (acc.count > 0) {
			*out_urls = acc.items;
			*out_count = acc.count;
		} else {
			crawl_urls_free(&acc);
		}
		return 1;
	}

	char* body = NULL;
	size_t body_len = 0;
	if (strncmp(source, "http://", 7) == 0 || strncmp(source, "https://", 8) == 0) {
		struct crawl_fetch f;
		memset(&f, 0, sizeof(f));
		CURL* curl = curl_easy_init();
		if (curl == NULL)
			return 0;
		struct curl_slist* headers = NULL;
		headers = curl_slist_append(headers, "Accept: application/json, text/plain");
		curl_easy_setopt(curl, CURLOPT_URL, source);
		curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
		curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, crawl_write_cb);
		curl_easy_setopt(curl, CURLOPT_WRITEDATA, &f);
		curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
		curl_easy_setopt(curl, CURLOPT_USERAGENT, "c-ipfs-nostr-crawl/1.0");
		curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 8000L);
		CURLcode res = curl_easy_perform(curl);
		if (res == CURLE_OK)
			curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &f.http_status);
		curl_easy_cleanup(curl);
		curl_slist_free_all(headers);
		if (res != CURLE_OK || f.http_status != 200 || f.body == NULL) {
			fprintf(stderr, "crawl: seeder %s unavailable (%s)\n",
			        source, res != CURLE_OK ? curl_easy_strerror(res) : "HTTP error");
			free(f.body);
			return 0;
		}
		body = f.body;
		body_len = f.body_len;
	} else {
		FILE* fp = fopen(source, "rb");
		if (fp == NULL) {
			fprintf(stderr, "crawl: cannot open seeder %s: %s\n", source, strerror(errno));
			return 0;
		}
		size_t cap = 65536;
		body = malloc(cap + 1);
		if (body == NULL) {
			fclose(fp);
			return 0;
		}
		for (;;) {
			if (body_len == cap) {
				if (cap >= 4 * 1024 * 1024)
					break;
				cap *= 2;
				char* nb = realloc(body, cap + 1);
				if (nb == NULL) {
					free(body);
					fclose(fp);
					return 0;
				}
				body = nb;
			}
			size_t n = fread(body + body_len, 1, cap - body_len, fp);
			body_len += n;
			if (n == 0)
				break;
		}
		fclose(fp);
		body[body_len] = '\0';
	}

	int ok = ipfs_nostr_crawl_parse_seed_text(body, body_len, out_urls, out_count);
	free(body);
	return ok;
}

/* Build the relay set for crawl/discover:
 *   --relays <file> (when given), else embedded seeds + <repo>/nostr/relays.yaml
 *   + --seeder sources + online bootstrap lists (when fetch_online)
 *   + existing LMDB catalog. */
static int crawl_load_bootstrap(const char* repo_path, const char* relays_file,
                                int fetch_online, struct crawl_urls* out,
                                size_t* n_seeds, size_t* n_online, size_t* n_catalog,
                                const char* const* seeders, int nseeders, size_t* n_seeder) {
	struct crawl_urls seeds = {0}, online = {0}, catalog = {0}, seeder_urls = {0};
	char line[1024], norm[CRAWL_MAX_URL];

	if (relays_file != NULL) {
		FILE* f = fopen(relays_file, "r");
		if (f == NULL) {
			fprintf(stderr, "crawl: cannot open %s: %s\n", relays_file, strerror(errno));
			return 0;
		}
		while (fgets(line, sizeof(line), f) != NULL)
			if (crawl_parse_relay_line(line, norm, sizeof(norm)) &&
			    !crawl_urls_contains(&seeds, norm))
				crawl_urls_add(&seeds, norm);
		fclose(f);
	} else {
		for (int i = 0; crawl_seed_relays[i] != NULL; i++)
			if (crawl_parse_relay_line(crawl_seed_relays[i], norm, sizeof(norm)) &&
			    !crawl_urls_contains(&seeds, norm))
				crawl_urls_add(&seeds, norm);
		char user_yaml[1200];
		snprintf(user_yaml, sizeof(user_yaml), "%s/nostr/relays.yaml", repo_path);
		FILE* uf = fopen(user_yaml, "r");
		if (uf != NULL) {
			while (fgets(line, sizeof(line), uf) != NULL)
				if (crawl_parse_relay_line(line, norm, sizeof(norm)) &&
				    !crawl_urls_contains(&seeds, norm))
					crawl_urls_add(&seeds, norm);
			fclose(uf);
		}
		if (fetch_online) {
			for (int i = 0; crawl_online_sources[i] != NULL; i++)
				crawl_fetch_online_list(crawl_online_sources[i], &online);
		}
		struct crawl_db db;
		if (crawl_db_open(repo_path, 1, &db)) {
			struct crawl_urls cat_raw = {0};
			if (crawl_db_load_urls(&db, &cat_raw)) {
				for (size_t i = 0; i < cat_raw.count; i++)
					if (crawl_parse_relay_line(cat_raw.items[i], norm, sizeof(norm)) &&
					    !crawl_urls_contains(&catalog, norm))
						crawl_urls_add(&catalog, norm);
			}
			crawl_urls_free(&cat_raw);
			crawl_db_close(&db);
		}
	}

	for (size_t i = 0; i < seeds.count; i++)
		if (!crawl_urls_contains(out, seeds.items[i]))
			crawl_urls_add(out, seeds.items[i]);
	for (int s = 0; seeders != NULL && s < nseeders; s++) {
		char** surls = NULL;
		size_t nsurls = 0;
		if (!ipfs_nostr_crawl_fetch_seeder(seeders[s], &surls, &nsurls))
			continue;
		for (size_t i = 0; i < nsurls; i++) {
			if (crawl_urls_contains(&seeder_urls, surls[i]))
				continue;
			if (crawl_urls_add(&seeder_urls, surls[i]))
				fprintf(stderr, "crawl: seeder %s: +%s\n", seeders[s], surls[i]);
		}
		ipfs_nostr_crawl_free_string_list(surls, nsurls);
	}

	for (size_t i = 0; i < seeds.count; i++)
		if (!crawl_urls_contains(out, seeds.items[i]))
			crawl_urls_add(out, seeds.items[i]);
	for (size_t i = 0; i < seeder_urls.count; i++)
		if (!crawl_urls_contains(out, seeder_urls.items[i]))
			crawl_urls_add(out, seeder_urls.items[i]);
	for (size_t i = 0; i < online.count; i++)
		if (!crawl_urls_contains(out, online.items[i]))
			crawl_urls_add(out, online.items[i]);
	for (size_t i = 0; i < catalog.count; i++)
		if (!crawl_urls_contains(out, catalog.items[i]))
			crawl_urls_add(out, catalog.items[i]);

	if (n_seeds)
		*n_seeds = seeds.count;
	if (n_online)
		*n_online = online.count;
	if (n_catalog)
		*n_catalog = catalog.count;
	if (n_seeder)
		*n_seeder = seeder_urls.count;
	crawl_urls_free(&seeds);
	crawl_urls_free(&online);
	crawl_urls_free(&catalog);
	crawl_urls_free(&seeder_urls);
	return out->count > 0;
}

/* harvested candidate: a normalized URL + the relay it was seen on */
struct crawl_candidates {
	char** url;
	char** from;
	size_t count;
	size_t cap;
};

static void crawl_candidates_free(struct crawl_candidates* c) {
	for (size_t i = 0; i < c->count; i++) {
		free(c->url[i]);
		free(c->from[i]);
	}
	free(c->url);
	free(c->from);
	memset(c, 0, sizeof(*c));
}

static int crawl_candidates_contains(const struct crawl_candidates* c, const char* url) {
	for (size_t i = 0; i < c->count; i++) {
		if (strcmp(c->url[i], url) == 0)
			return 1;
	}
	return 0;
}

static int crawl_candidates_add(struct crawl_candidates* c, const char* url, const char* from) {
	if (c->count == c->cap) {
		size_t ncap = c->cap ? c->cap * 2 : 16;
		char** nurl = realloc(c->url, ncap * sizeof(char*));
		if (!nurl)
			return 0;
		c->url = nurl;
		char** nfrom = realloc(c->from, ncap * sizeof(char*));
		if (!nfrom)
			return 0;
		c->from = nfrom;
		c->cap = ncap;
	}
	c->url[c->count] = strdup(url);
	c->from[c->count] = strdup(from);
	if (!c->url[c->count] || !c->from[c->count])
		return 0;
	c->count++;
	return 1;
}

/* first-seen provenance for ingested events: event id → harvest relay.
 * Written to LMDB (crawl/provenance/<id>) after the pool drains — LMDB
 * takes a single write txn at a time, so batching beats pool contention. */
struct crawl_provenance {
	char** id;
	char** relay;
	size_t count;
	size_t cap;
};

static void crawl_provenance_free(struct crawl_provenance* p) {
	for (size_t i = 0; i < p->count; i++) {
		free(p->id[i]);
		free(p->relay[i]);
	}
	free(p->id);
	free(p->relay);
	memset(p, 0, sizeof(*p));
}

static int crawl_provenance_add(struct crawl_provenance* p, const char* id, const char* relay) {
	if (p->count == p->cap) {
		size_t ncap = p->cap ? p->cap * 2 : 64;
		char** nid = realloc(p->id, ncap * sizeof(char*));
		if (!nid)
			return 0;
		p->id = nid;
		char** nrelay = realloc(p->relay, ncap * sizeof(char*));
		if (!nrelay)
			return 0;
		p->relay = nrelay;
		p->cap = ncap;
	}
	p->id[p->count] = strdup(id);
	p->relay[p->count] = strdup(relay);
	if (!p->id[p->count] || !p->relay[p->count])
		return 0;
	p->count++;
	return 1;
}

/* flush collected provenance into the catalog; duplicates from earlier
 * runs overwrite with the same first-seen value (idempotent) */
static void crawl_provenance_flush(struct crawl_provenance* p, struct crawl_db* db) {
	char key[96];
	for (size_t i = 0; i < p->count; i++) {
		size_t key_len = (size_t)snprintf(key, sizeof(key),
		                                  "crawl/provenance/%s", p->id[i]);
		crawl_db_put_key(db, key, key_len, p->relay[i], strlen(p->relay[i]));
	}
}

struct crawl_harvest {
	struct crawl_candidates* candidates;
	const struct crawl_urls* current; /* normalized query set — excluded */
	const struct crawl_urls* catalog; /* normalized catalog URLs — excluded */
	const struct crawl_urls* shitlist;
	struct NostrStore* store; /* NULL = ingest disabled (--no-ingest) */
	struct crawl_provenance provenance;
	pthread_mutex_t lock; /* callback fires from pool threads */
	unsigned long events;
	unsigned long rtags;
	unsigned long rejected_dup;
	unsigned long rejected_shit;
	unsigned long rejected_bad;
	unsigned long ingested;       /* store_put returned 1 (new) */
	unsigned long ingest_dupes;   /* store_put returned 2 (already known) */
	unsigned long ingest_invalid; /* store_put returned 0 (bad sig/id) */
	unsigned long ingest_too_big;
};

/* one r-tag value: normalize, filter, dedupe, collect */
static void crawl_harvest_r(struct crawl_harvest* h, const char* from, const char* raw) {
	char norm[CRAWL_MAX_URL];
	if (!crawl_normalize_url(raw, norm, sizeof(norm))) {
		h->rejected_bad++;
		return;
	}
	if (crawl_shitlisted(norm, h->shitlist)) {
		h->rejected_shit++;
		DBG_SCOPE("crawl", "shitlisted candidate: %s\n", norm);
		return;
	}
	if (crawl_urls_contains(h->current, norm) ||
	    crawl_urls_contains(h->catalog, norm) ||
	    crawl_candidates_contains(h->candidates, norm)) {
		h->rejected_dup++;
		return;
	}
	if (!crawl_candidates_add(h->candidates, norm, from)) {
		h->rejected_bad++;
		return;
	}
	DBG_SCOPE("crawl", "candidate %s (from %s)\n", norm, from);
}

/* parse one EVENT's tags array and collect ["r", "<url>"] values; NIP-65
 * r-tags may carry a "read"/"write" marker — element [1] is the URL, the
 * rest is ignored (docs/PLAN_NOSTR_CRAWLER.md phase 2) */
static void crawl_harvest_event(struct crawl_harvest* h, const char* from,
                                const char* event_json) {
	jsmntok_t* toks = NULL;
	int ntok = 0;
	if (!crawl_json_parse(event_json, strlen(event_json), &toks, &ntok) ||
	    ntok < 1 || toks[0].type != JSMN_OBJECT)
		return;

	pthread_mutex_lock(&h->lock);
	h->events++;

	int i = 1;
	while (i < ntok) {
		if (toks[i].type != JSMN_STRING)
			break;
		char key[32];
		crawl_tok_str(event_json, toks, i, key, sizeof(key));
		int v = i + 1;
		if (v >= ntok)
			break;
		if (strcmp(key, "tags") == 0) {
			if (toks[v].type == JSMN_ARRAY) {
				int j = v + 1;
				for (int e = 0; e < toks[v].size && j < ntok; e++) {
					int step = crawl_tok_skip(toks, j, ntok);
					if (toks[j].type == JSMN_ARRAY && toks[j].size >= 2 &&
					    j + 2 < ntok && toks[j + 1].type == JSMN_STRING &&
					    toks[j + 2].type == JSMN_STRING) {
						char tag[8];
						crawl_tok_str(event_json, toks, j + 1, tag, sizeof(tag));
						if (strcmp(tag, "r") == 0) {
							char raw[CRAWL_MAX_URL];
							crawl_tok_str(event_json, toks, j + 2, raw, sizeof(raw));
							h->rtags++;
							crawl_harvest_r(h, from, raw);
						}
					}
					j += step;
				}
			}
			break; /* tags consumed — done with this event */
		}
		i = v + crawl_tok_skip(toks, v, ntok);
	}

	/* event ingest (docs/PLAN_NOSTR_CRAWLER.md phase 2): the store verifies
	 * (id recompute + schnorr) and dedups by event id internally — the same
	 * store the NIP-01 relay gate #38 serves from. Provenance (first-seen
	 * relay) is collected here and flushed to LMDB after the pool drains. */
	if (h->store) {
		if (strlen(event_json) > NOSTR_STORE_MAX_EVENT) {
			h->ingest_too_big++;
		} else {
			int rc = ipfs_nostr_store_put(h->store, event_json);
			if (rc == 1) {
				char id[65];
				if (ipfs_nostr_event_scan(event_json, id, NULL, NULL, NULL))
					crawl_provenance_add(&h->provenance, id, from);
				h->ingested++;
				DBG_SCOPE("crawl", "ingested %s from %s\n", id, from);
			} else if (rc == 2) {
				h->ingest_dupes++;
			} else {
				h->ingest_invalid++;
			}
		}
	}
	pthread_mutex_unlock(&h->lock);
	free(toks);
}

struct crawl_query_job {
	char url[CRAWL_MAX_URL];
	char filter[192];
	struct crawl_harvest* h;
	int result; /* event count, -1 on dial/timeout failure */
};

static void crawl_query_event_cb(const char* event_json, void* ctx) {
	struct crawl_query_job* j = ctx;
	crawl_harvest_event(j->h, j->url, event_json);
}

/* one thread-pool work item: streaming REQ harvest on one relay */
static void crawl_query_one(void* arg) {
	struct crawl_query_job* j = arg;
	DBG_SCOPE("crawl", "harvest %s: REQ %s\n", j->url, j->filter);
	j->result = ipfs_nostr_relay_query(j->url, j->filter, crawl_query_event_cb, j, 30);
	if (j->result < 0)
		fprintf(stderr, "%s: harvest query failed (connect/timeout)\n", j->url);
	else
		DBG_SCOPE("crawl", "harvest %s: %d event(s)\n", j->url, j->result);
}

/* ------------------------------------------------------------------ */
/* public API                                                         */
/* ------------------------------------------------------------------ */

int ipfs_nostr_crawl_run(const char* repo_path,
                         const char* relays_file,
                         const char* shitlist_file,
                         int workers,
                         long timeout_ms,
                         int fetch_online,
                         int* out_ok,
                         int* out_total,
                         const char* const* seeders,
                         int nseeders) {
	struct crawl_urls relays = {0}, shitlist = {0}, targets = {0};
	int stored = 0;
	size_t n_seeds = 0, n_online = 0, n_catalog = 0, n_seeder = 0;

	if (!crawl_load_bootstrap(repo_path, relays_file, fetch_online, &relays,
	                          &n_seeds, &n_online, &n_catalog,
	                          seeders, nseeders, &n_seeder)) {
		fprintf(stderr, "crawl: relay set is empty%s%s\n",
		        relays_file ? " (" : "", relays_file ? relays_file : "");
		crawl_urls_free(&relays);
		return 0;
	}
	fprintf(stderr, "crawl: relay set: %zu target(s) (%zu seeds/config, %zu seeder, %zu online, %zu catalog)\n",
	        relays.count, n_seeds, n_seeder, n_online, n_catalog);

	if (shitlist_file && !crawl_load_list(shitlist_file, &shitlist, 0)) {
		crawl_urls_free(&relays);
		return 0;
	}
	for (size_t i = 0; i < relays.count; i++) {
		if (crawl_shitlisted(relays.items[i], &shitlist)) {
			DBG_SCOPE("crawl", "shitlisted: %s\n", relays.items[i]);
			continue;
		}
		if (!crawl_urls_add(&targets, relays.items[i])) {
			crawl_urls_free(&relays);
			crawl_urls_free(&shitlist);
			crawl_urls_free(&targets);
			return 0;
		}
	}
	crawl_urls_free(&relays);
	crawl_urls_free(&shitlist);

	if (workers < 1)
		workers = 1;
	if (workers > CRAWL_MAX_WORKERS)
		workers = CRAWL_MAX_WORKERS;
	if (timeout_ms <= 0)
		timeout_ms = CRAWL_DEFAULT_TIMEOUT_MS;

	struct crawl_db db;
	if (!crawl_db_open(repo_path, 1, &db)) {
		crawl_urls_free(&targets);
		return 0;
	}

	struct crawl_fetch* fetches = calloc(targets.count, sizeof(struct crawl_fetch));
	if (!fetches) {
		crawl_db_close(&db);
		crawl_urls_free(&targets);
		return 0;
	}
	threadpool tp = thpool_init(workers);
	if (!tp) {
		free(fetches);
		crawl_db_close(&db);
		crawl_urls_free(&targets);
		return 0;
	}
	size_t total = targets.count;
	for (size_t i = 0; i < total; i++) {
		snprintf(fetches[i].url, sizeof(fetches[i].url), "%s", targets.items[i]);
		fetches[i].timeout_ms = timeout_ms;
		if (thpool_add_work(tp, crawl_fetch_one, &fetches[i]) != 0)
			crawl_fetch_one(&fetches[i]); /* queue full: run inline */
	}
	thpool_wait(tp);
	thpool_destroy(tp);
	crawl_urls_free(&targets);

	/* parse each fetched document and overwrite the catalog entry (LMDB put
	 * on the same key = idempotent re-crawl, no duplicate rows). Scores are
	 * upserted: a successful probe bumps probes_ok and records the fetch
	 * latency; a failed probe bumps probes_fail and keeps the last good
	 * document so uptime history survives bad runs (phase 3). */
	for (size_t i = 0; i < total; i++) {
		if (!fetches[i].ok) {
			crawl_score_probe_fail(&db, fetches[i].url, fetches[i].err);
			continue;
		}
		struct crawl_meta m;
		crawl_meta_init(&m);
		snprintf(m.url, sizeof(m.url), "%s", fetches[i].url);
		m.fetched_at = time(NULL);
		m.latency_ms = fetches[i].latency_ms;
		m.raw = strndup(fetches[i].body, fetches[i].body_len);
		if (!m.raw) {
			crawl_meta_free(&m);
			continue;
		}
		if (!crawl_parse_nip11(&m)) {
			fetches[i].ok = 0;
			snprintf(fetches[i].err, sizeof(fetches[i].err), "bad-doc");
			DBG_SCOPE("crawl", "probe %s: unparseable NIP-11 document\n", fetches[i].url);
			crawl_meta_free(&m);
			crawl_score_probe_fail(&db, fetches[i].url, "bad-doc");
			continue;
		}
		/* carry probe history / event counts / provenance forward */
		struct crawl_meta prev;
		crawl_meta_init(&prev);
		if (crawl_db_load_meta(&db, m.url, &prev)) {
			m.probes_ok = prev.probes_ok + 1;
			m.probes_fail = prev.probes_fail;
			m.events_seen = prev.events_seen;
			if (prev.discovered_from[0])
				snprintf(m.discovered_from, sizeof(m.discovered_from), "%s",
				         prev.discovered_from);
		} else {
			m.probes_ok = 1;
		}
		crawl_meta_free(&prev);
		size_t rec_len = 0;
		char* rec = crawl_record_build(&m, &rec_len);
		if (!rec || !crawl_db_put(&db, m.url, rec, rec_len)) {
			fprintf(stderr, "%s: failed to persist catalog record\n", fetches[i].url);
			free(rec);
			crawl_meta_free(&m);
			continue;
		}
		free(rec);
		crawl_meta_free(&m);
		stored++;
	}
	crawl_log_probe_summary(fetches, total);
	free(fetches);

	/* print the persisted catalog (includes entries from previous runs) */
	int rendered = crawl_render_db(&db);
	crawl_db_close(&db);
	if (out_ok)
		*out_ok = stored;
	if (out_total)
		*out_total = (int)total;
	return stored > 0 && rendered;
}

int ipfs_nostr_crawl_report(const char* repo_path) {
	struct crawl_db db;
	if (!crawl_db_open(repo_path, 0, &db))
		return 0;
	int rc = crawl_render_db(&db);
	crawl_db_close(&db);
	return rc;
}

int ipfs_nostr_crawl_discover(const char* repo_path,
                              const char* relays_file,
                              const char* shitlist_file,
                              int workers,
                              long timeout_ms,
                              int limit,
                              int ingest,
                              int fetch_online,
                              int max_active,
                              int* out_new,
                              int* out_candidates,
                              const char* const* seeders,
                              int nseeders) {
	struct crawl_urls relays = {0}, shitlist = {0}, current = {0};
	struct crawl_urls catalog = {0}, catalog_raw = {0}, query_set = {0};
	struct crawl_candidates candidates = {0};
	struct NostrStore* store = NULL;
	int stored = 0, probes_ok = 0, probes_fail = 0;
	size_t n_seeds = 0, n_online = 0, n_catalog = 0, n_seeder = 0;

	if (!crawl_load_bootstrap(repo_path, relays_file, fetch_online, &relays,
	                          &n_seeds, &n_online, &n_catalog,
	                          seeders, nseeders, &n_seeder)) {
		fprintf(stderr, "crawl: relay set is empty%s%s\n",
		        relays_file ? " (" : "", relays_file ? relays_file : "");
		crawl_urls_free(&relays);
		return 0;
	}
	fprintf(stderr, "crawl: relay set: %zu relay(s) (%zu seeds/config, %zu seeder, %zu online, %zu catalog)\n",
	        relays.count, n_seeds, n_seeder, n_online, n_catalog);
	if (shitlist_file && !crawl_load_list(shitlist_file, &shitlist, 0)) {
		crawl_urls_free(&relays);
		return 0;
	}
	if (max_active <= 0)
		max_active = 50;

	/* current = full known set (exclusion + NIP-11 probe targets);
	 * query_set = active websocket harvest set, capped like gnostr's
	 * --max-active-relays (default 50) so wide bootstrap lists don't
	 * open hundreds of concurrent REQ streams. */
	for (size_t i = 0; i < relays.count; i++) {
		char norm[CRAWL_MAX_URL];
		if (!crawl_normalize_url(relays.items[i], norm, sizeof(norm)))
			continue;
		if (crawl_shitlisted(norm, &shitlist))
			continue;
		if (!crawl_urls_add(&current, norm)) {
			crawl_urls_free(&relays);
			crawl_urls_free(&shitlist);
			crawl_urls_free(&current);
			return 0;
		}
		if (query_set.count < (size_t)max_active &&
		    (strncmp(norm, "ws://", 5) == 0 || strncmp(norm, "wss://", 6) == 0)) {
			if (!crawl_urls_add(&query_set, norm)) {
				crawl_urls_free(&relays);
				crawl_urls_free(&shitlist);
				crawl_urls_free(&current);
				crawl_urls_free(&query_set);
				return 0;
			}
		}
	}
	crawl_urls_free(&relays);
	fprintf(stderr, "crawl: streaming harvest on %zu active relay(s)\n", query_set.count);
	if (query_set.count == 0) {
		fprintf(stderr, "crawl: no queryable (ws(s)://) relays in the set\n");
		crawl_urls_free(&shitlist);
		crawl_urls_free(&current);
		crawl_urls_free(&query_set);
		return 0;
	}

	struct crawl_db db;
	if (!crawl_db_open(repo_path, 1, &db)) {
		crawl_urls_free(&shitlist);
		crawl_urls_free(&current);
		crawl_urls_free(&query_set);
		return 0;
	}

	/* local event store (<repo>/nostr/events.jsonl) — created on demand,
	 * so a fresh IPFS_PATH works without ipfs init */
	if (ingest) {
		store = ipfs_nostr_store_open(repo_path);
		if (!store)
			fprintf(stderr, "crawl: event store unavailable — ingest disabled\n");
	}

	/* catalog URLs (normalized) so candidates we already know are skipped */
	if (!crawl_db_load_urls(&db, &catalog_raw)) {
		fprintf(stderr, "crawl: failed to read catalog at %s\n", db.path);
		crawl_db_close(&db);
		crawl_urls_free(&shitlist);
		crawl_urls_free(&current);
		crawl_urls_free(&query_set);
		return 0;
	}
	for (size_t i = 0; i < catalog_raw.count; i++) {
		char norm[CRAWL_MAX_URL];
		if (crawl_normalize_url(catalog_raw.items[i], norm, sizeof(norm)))
			crawl_urls_add(&catalog, norm); /* OOM: exclusion just gets weaker */
	}
	crawl_urls_free(&catalog_raw);

	if (workers < 1)
		workers = 1;
	if (workers > CRAWL_MAX_WORKERS)
		workers = CRAWL_MAX_WORKERS;
	if (timeout_ms <= 0)
		timeout_ms = CRAWL_DEFAULT_TIMEOUT_MS;
	if (limit < 1)
		limit = 1;
	if (limit > 1000)
		limit = 1000;

	struct crawl_harvest h = {
	        &candidates, &current, &catalog, &shitlist, store, {0}, PTHREAD_MUTEX_INITIALIZER, 0, 0, 0, 0, 0, 0, 0, 0, 0};
	char filter[192];
	/* 10002 = NIP-65 relay-list metadata (gold source: r-tags ARE relay
	 * lists); 3/1/6 = ambient r-tags; 30166/10166 = NIP-66 announcements */
	snprintf(filter, sizeof(filter),
	         "{\"kinds\":[10002,3,1,6,30166,10166],\"limit\":%d}", limit);

	struct crawl_query_job* jobs = calloc(query_set.count, sizeof(struct crawl_query_job));
	threadpool tp = NULL;
	if (!jobs || !(tp = thpool_init(workers))) {
		free(jobs);
		crawl_db_close(&db);
		crawl_urls_free(&shitlist);
		crawl_urls_free(&current);
		crawl_urls_free(&query_set);
		return 0;
	}
	for (size_t i = 0; i < query_set.count; i++) {
		snprintf(jobs[i].url, sizeof(jobs[i].url), "%s", query_set.items[i]);
		snprintf(jobs[i].filter, sizeof(jobs[i].filter), "%s", filter);
		jobs[i].h = &h;
		jobs[i].result = -1;
		if (thpool_add_work(tp, crawl_query_one, &jobs[i]) != 0)
			crawl_query_one(&jobs[i]); /* queue full: run inline */
	}
	thpool_wait(tp);
	thpool_destroy(tp);

	int queries_ok = 0;
	for (size_t i = 0; i < query_set.count; i++) {
		if (jobs[i].result >= 0) {
			queries_ok++;
			fprintf(stderr, "%s: %d event(s)\n", jobs[i].url, jobs[i].result);
		}
	}

	/* phase-3 scoring: fold the per-relay harvest volume into the catalog.
	 * Relays with no NIP-11 record yet get a minimal one — a relay we can
	 * REQ is worth listing even before its document is harvested. */
	for (size_t i = 0; i < query_set.count; i++) {
		if (jobs[i].result < 0)
			continue;
		struct crawl_meta m;
		crawl_meta_init(&m);
		if (!crawl_db_load_meta(&db, jobs[i].url, &m)) {
			snprintf(m.url, sizeof(m.url), "%s", jobs[i].url);
			m.raw = strdup("{}");
			m.latency_ms = -1;
		}
		m.events_seen += jobs[i].result;
		size_t rec_len = 0;
		char* rec = crawl_record_build(&m, &rec_len);
		if (rec) {
			crawl_db_put(&db, jobs[i].url, rec, rec_len);
			free(rec);
		}
		crawl_meta_free(&m);
	}
	free(jobs);
	crawl_urls_free(&query_set);

	fprintf(stderr, "crawl: harvest: %lu event(s), %lu r-tag(s) → %zu candidate(s) "
	                "(%lu already known, %lu shitlisted, %lu unusable)\n",
	        h.events, h.rtags, candidates.count,
	        h.rejected_dup, h.rejected_shit, h.rejected_bad);

	/* provenance collected under the pool lock — flush single-threaded;
	 * dedup-by-id across relays is the store's job (its put returns 2 for
	 * duplicates), so what lands here is exactly the once-only set */
	if (h.provenance.count > 0)
		crawl_provenance_flush(&h.provenance, &db);
	if (store)
		fprintf(stderr, "crawl: ingest: %lu stored, %lu duplicate(s), %lu invalid, "
		                "%lu oversized — store holds %zu event(s)\n",
		        h.ingested, h.ingest_dupes, h.ingest_invalid, h.ingest_too_big,
		        ipfs_nostr_store_count(store));

	if (queries_ok == 0)
		fprintf(stderr, "crawl: no relay answered the harvest REQ — "
		                "probing bootstrap NIP-11 documents only\n");

	/* Also NIP-11 probe any bootstrap/catalog-new relays we did not stream
	 * (beyond max_active) and have no stored NIP-11 document for yet. */
	for (size_t i = 0; i < current.count; i++) {
		if (!crawl_urls_contains(&catalog, current.items[i]) &&
		    !crawl_candidates_contains(&candidates, current.items[i]))
			crawl_candidates_add(&candidates, current.items[i], "");
	}

	if (candidates.count > 0) {
		/* probe new candidates with the phase-1 NIP-11 fetch — that fetch
		 * IS the liveness check (docs/PLAN_NOSTR_CRAWLER.md phase 2) */
		struct crawl_fetch* fetches = calloc(candidates.count, sizeof(struct crawl_fetch));
		if (!fetches || !(tp = thpool_init(workers))) {
			free(fetches);
			crawl_provenance_free(&h.provenance);
			if (store)
				ipfs_nostr_store_free(store);
			crawl_candidates_free(&candidates);
			crawl_db_close(&db);
			crawl_urls_free(&shitlist);
			crawl_urls_free(&current);
			crawl_urls_free(&catalog);
			return 0;
		}
		for (size_t i = 0; i < candidates.count; i++) {
			snprintf(fetches[i].url, sizeof(fetches[i].url), "%s", candidates.url[i]);
			fetches[i].timeout_ms = timeout_ms;
			if (thpool_add_work(tp, crawl_fetch_one, &fetches[i]) != 0)
				crawl_fetch_one(&fetches[i]); /* queue full: run inline */
		}
		thpool_wait(tp);
		thpool_destroy(tp);

		for (size_t i = 0; i < candidates.count; i++) {
			if (!fetches[i].ok) {
				crawl_score_probe_fail(&db, candidates.url[i], fetches[i].err);
				probes_fail++;
				continue;
			}
			struct crawl_meta m;
			crawl_meta_init(&m);
			snprintf(m.url, sizeof(m.url), "%s", candidates.url[i]);
			snprintf(m.discovered_from, sizeof(m.discovered_from), "%s",
			         candidates.from[i]);
			m.fetched_at = time(NULL);
			m.latency_ms = fetches[i].latency_ms;
			m.raw = strndup(fetches[i].body, fetches[i].body_len);
			if (!m.raw || !crawl_parse_nip11(&m)) {
				fetches[i].ok = 0;
				snprintf(fetches[i].err, sizeof(fetches[i].err), "bad-doc");
				DBG_SCOPE("crawl", "probe %s: fetched but no NIP-11 document\n",
				          candidates.url[i]);
				crawl_meta_free(&m);
				crawl_score_probe_fail(&db, candidates.url[i], "bad-doc");
				probes_fail++;
				continue;
			}
			/* earlier runs may have probed this candidate already */
			struct crawl_meta prev;
			crawl_meta_init(&prev);
			if (crawl_db_load_meta(&db, m.url, &prev)) {
				m.probes_ok = prev.probes_ok + 1;
				m.probes_fail = prev.probes_fail;
				m.events_seen = prev.events_seen;
				if (prev.discovered_from[0])
					snprintf(m.discovered_from, sizeof(m.discovered_from), "%s",
					         prev.discovered_from);
			} else {
				m.probes_ok = 1;
			}
			crawl_meta_free(&prev);
			size_t rec_len = 0;
			char* rec = crawl_record_build(&m, &rec_len);
			if (!rec || !crawl_db_put(&db, m.url, rec, rec_len)) {
				fprintf(stderr, "%s: failed to persist catalog record\n",
				        candidates.url[i]);
				free(rec);
				crawl_meta_free(&m);
				probes_fail++;
				continue;
			}
			free(rec);
			crawl_meta_free(&m);
			probes_ok++;
			stored++;
		}
		crawl_log_probe_summary(fetches, candidates.count);
		for (size_t i = 0; i < candidates.count; i++)
			free(fetches[i].body);
		free(fetches);
		fprintf(stderr, "crawl: %d new relay(s) stored\n", stored);
	} else {
		fprintf(stderr, "crawl: nothing new discovered "
		                "(all r-tags were already known or filtered)\n");
	}

	/* print the persisted catalog (now including discovered relays) */
	int rendered = crawl_render_db(&db);
	crawl_db_close(&db);
	if (out_new)
		*out_new = stored;
	if (out_candidates)
		*out_candidates = (int)candidates.count;
	crawl_provenance_free(&h.provenance);
	if (store)
		ipfs_nostr_store_free(store);
	crawl_candidates_free(&candidates);
	crawl_urls_free(&shitlist);
	crawl_urls_free(&current);
	crawl_urls_free(&catalog);
	return (stored > 0 || (probes_fail == 0 && probes_ok == 0)) && rendered;
}

/* ------------------------------------------------------------------ */
/* PHASE 3 — scored catalog export                                    */
/* ------------------------------------------------------------------ */

/* render the persisted catalog (scores included) as the relay-directory
 * JSON document (now with per-relay ASN topology). */

/* ASN topology lookup (relay-swarm phase 6): resolve a relay's host to its
 * originating ASN via the Team Cymru DNS TXT service
 * (<reversed-v4>.origin.asn.cymru.com) — no API key, UDP DNS. IPv6-only
 * hosts and resolution failures yield an empty string. Mutates the
 * process-wide _res retransmission budget (2s/1 retry); the export path
 * is single-threaded CLI use. */
static int crawl_lookup_asn(const char* url, char* asn, size_t cap) {
	if (asn != NULL && cap > 0)
		asn[0] = '\0';
	if (url == NULL || asn == NULL || cap < 8)
		return 0;

	char host[256];
	const char* p = url;
	if (strncmp(p, "ws://", 5) == 0)
		p += 5;
	else if (strncmp(p, "wss://", 6) == 0)
		p += 6;
	else if (strncmp(p, "http://", 7) == 0)
		p += 7;
	else if (strncmp(p, "https://", 8) == 0)
		p += 8;
	else
		return 0;
	size_t h = 0;
	while (p[h] != '\0' && p[h] != ':' && p[h] != '/' && h + 1 < sizeof(host)) {
		host[h] = p[h];
		h++;
	}
	host[h] = '\0';
	if (h == 0)
		return 0;

	struct addrinfo hints, *res = NULL;
	memset(&hints, 0, sizeof(hints));
	hints.ai_socktype = SOCK_STREAM;
	hints.ai_family = AF_INET; /* Cymru origin6 exists; v1 covers v4 */
	if (getaddrinfo(host, NULL, &hints, &res) != 0 || res == NULL)
		return 0;
	struct sockaddr_in* sin = (struct sockaddr_in*)res->ai_addr;
	char dq[16];
	if (inet_ntop(AF_INET, &sin->sin_addr, dq, sizeof(dq)) == NULL) {
		freeaddrinfo(res);
		return 0;
	}
	freeaddrinfo(res);

	unsigned int a, b, c, d;
	if (sscanf(dq, "%u.%u.%u.%u", &a, &b, &c, &d) != 4)
		return 0;
	char q[256];
	snprintf(q, sizeof(q), "%u.%u.%u.%u.origin.asn.cymru.com", d, c, b, a);

	_res.retrans = 2;
	_res.retry = 1;
	unsigned char resp[1500];
	int len = res_query(q, ns_c_in, ns_t_txt, resp, sizeof(resp));
	if (len < 0)
		return 0;
	/* first TXT string of the first answer: "ASnnn | prefix | cc | ..." */
	ns_msg msg;
	if (ns_initparse(resp, len, &msg) != 0)
		return 0;
	for (int i = 0; i < ns_msg_count(msg, ns_s_an); i++) {
		ns_rr rr;
		if (ns_parserr(&msg, ns_s_an, i, &rr) != 0)
			continue;
		if (ns_rr_type(rr) != ns_t_txt)
			continue;
		const unsigned char* rdata = ns_rr_rdata(rr);
		int rdlen = ns_rr_rdlen(rr);
		if (rdlen < 4)
			continue;
		char txt[256];
		int tl = rdata[0];
		if (tl > rdlen - 1)
			tl = rdlen - 1;
		if (tl >= (int)sizeof(txt))
			tl = (int)sizeof(txt) - 1;
		memcpy(txt, rdata + 1, (size_t)tl);
		txt[tl] = '\0';
		char* sp = strchr(txt, ' ');
		if (sp != NULL)
			*sp = '\0';
		snprintf(asn, cap, "%s", txt);
		return asn[0] != '\0';
	}
	return 0;
}

/* Catalog JSON: {"generated_at":...,"relays":[...]}. The import/CAR/IPNS
 * machinery lives in the CLI (cmd/ipfs/crawl_export.c) where the node-side
 * headers compile without the c-libnostr include collision. Caller frees. */
char* ipfs_nostr_crawl_catalog_json(const char* repo_path) {
	struct crawl_db db;
	if (!crawl_db_open(repo_path, 0, &db))
		return NULL;
	struct crawl_rows rows = {0};
	if (!crawl_db_load_rows(&db, &rows)) {
		crawl_db_close(&db);
		return NULL;
	}
	crawl_db_close(&db);
	if (rows.count == 0) {
		crawl_rows_free(&rows);
		return NULL;
	}

	size_t cap = 256 + rows.count * (CRAWL_MAX_URL * 2 + CRAWL_MAX_FIELD * 4 + 288);
	char* out = malloc(cap);
	if (!out) {
		crawl_rows_free(&rows);
		return NULL;
	}
	size_t o = 0;
	o += snprintf(out + o, cap - o, "{\"generated_at\":%lld,\"relays\":[",
	              (long long)time(NULL));
	for (size_t i = 0; i < rows.count; i++) {
		char e_url[CRAWL_MAX_URL * 2], e_sw[CRAWL_MAX_FIELD * 2], e_name[CRAWL_MAX_FIELD * 2];
		char e_from[CRAWL_MAX_URL * 2];
		crawl_json_escape(rows.url[i], e_url, sizeof(e_url));
		crawl_json_escape(rows.software[i], e_sw, sizeof(e_sw));
		crawl_json_escape(rows.name[i], e_name, sizeof(e_name));
		crawl_json_escape(rows.from[i], e_from, sizeof(e_from));
		char asn[24] = "";
		crawl_lookup_asn(rows.url[i], asn, sizeof(asn));
		long attempts = rows.probes_ok[i] + rows.probes_fail[i];
		long up = attempts > 0 ? rows.probes_ok[i] * 100 / attempts : -1;
		o += snprintf(out + o, cap - o,
		              "%s{\"url\":\"%s\",\"software\":\"%s\",\"name\":\"%s\","
		              "\"discovered_from\":\"%s\",\"asn\":\"%s\","
		              "\"probes_ok\":%ld,\"probes_fail\":%ld,\"uptime_pct\":%ld,"
		              "\"latency_ms\":%ld,\"events_seen\":%ld,\"last_error\":\"%s\","
		              "\"last_seen\":%lld}",
		              i ? "," : "", e_url, e_sw, e_name, e_from, asn,
		              rows.probes_ok[i], rows.probes_fail[i], up,
		              rows.latency_ms[i], rows.events_seen[i], rows.last_error[i],
		              (long long)rows.fetched_at[i]);
	}
	o += snprintf(out + o, cap - o, "]}");
	crawl_rows_free(&rows);
	return out;
}
