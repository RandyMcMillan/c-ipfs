/*
 * crawl_export.c — phase-3 relay directory export (docs/PLAN_NOSTR_CRAWLER.md).
 *
 * Renders the scored crawl catalog into <repo>/nostr/crawl-export/
 * (relays.json + index.html), imports the directory through an offline node
 * (the directory itself becomes content-addressed content), writes
 * <repo>/nostr/relay-directory.car, and optionally publishes the repo's
 * IPNS name at the root.
 *
 * Lives in the CLI (not nostr/crawl.c) because the node-side headers
 * (ipfs_node.h et al.) cannot share a translation unit with crawl.c's
 * c-libnostr headers — the old libp2p tree and c-libnostr both define
 * struct MultiAddress. The catalog crosses the boundary as JSON via
 * ipfs_nostr_crawl_catalog_json().
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>

#include "ipfs/core/ipfs_node.h"
#include "ipfs/core/http_request.h"
#include "ipfs/importer/importer.h"
#include "ipfs/merkledag/node.h"
#include "ipfs/car/car.h"
#include "ipfs/cid/cid.h"
#include "ipfs/namesys/publisher.h"
#include "ipfs/nostr/crawl.h"
#include "ipfs/nostr/event.h"
#include "ipfs/nostr/kind.h"
#include "ipfs/nostr/nostr_client.h"
#include "ipfs/cmd/ipfs/nostr.h"
#include "ipfs/crypto/security.h"
#include "libp2p/utils/vector.h"

#define EXPORT_MAX_HEALTHY 512
#define EXPORT_MAX_KIND10002_TAGS (NOSTR_MAX_TAGS - 1)

static int export_mkdir_p(const char* dir)
{
	char tmp[1100];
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

/* HTML-escape into out */
static size_t export_html_escape(const char* in, char* out, size_t out_size)
{
	size_t o = 0;
	for (const char* p = in; *p && o + 8 < out_size; p++) {
		unsigned char c = (unsigned char)*p;
		switch (c) {
		case '<': out[o++] = '&'; out[o++] = 'l'; out[o++] = 't'; out[o++] = ';'; break;
		case '>': out[o++] = '&'; out[o++] = 'g'; out[o++] = 't'; out[o++] = ';'; break;
		case '&': out[o++] = '&'; out[o++] = 'a'; out[o++] = 'm'; out[o++] = 'p'; out[o++] = ';'; break;
		case '"': out[o++] = '&'; out[o++] = 'q'; out[o++] = 'u'; out[o++] = 'o'; out[o++] = 't'; out[o++] = ';'; break;
		default: out[o++] = (char)c;
		}
	}
	out[o] = '\0';
	return o;
}

/* crude but sufficient: pull the per-relay objects out of the catalog JSON
 * for the HTML table by re-escaping field values. Fields are crawl-produced
 * (bounded, escaped at JSON level); the HTML escape handles the rest. */
static int export_write_html(FILE* hf, const char* catalog_json)
{
	fprintf(hf, "<!doctype html><html><head><meta charset=utf-8>"
	            "<title>c-ipfs nostr relay directory</title>"
	            "<style>body{font-family:monospace;background:#111;color:#ddd;padding:2em}"
	            "table{border-collapse:collapse;width:100%%}"
	            "td,th{border:1px solid #444;padding:4px 8px;text-align:left}"
	            "th{background:#222}td:nth-child(2){word-break:break-all}</style>"
	            "</head><body><h1>c-ipfs nostr relay directory</h1>"
	            "<p>generated %lld · content-addressed via IPFS — relays.json in this"
	            " directory carries the machine-readable records</p>"
	            "<table><tr><th>#</th><th>relay</th><th>software</th><th>name</th>"
	            "<th>up</th><th>latency</th><th>events</th><th>last seen</th></tr>\n",
	        (long long)time(NULL));

	/* walk the "relays":[ ... ] array objects at brace-depth 1 */
	const char* p = strstr(catalog_json, "\"relays\":[");
	if (p == NULL) {
		fprintf(hf, "</table></body></html>\n");
		return 0;
	}
	p += strlen("\"relays\":[");
	size_t idx = 0;
	while (*p) {
		while (*p && (*p == ' ' || *p == ',' || *p == '\n' || *p == '\t'))
			p++;
		if (*p != '{')
			break;
		const char* obj_start = p;
		int depth = 0;
		while (*p) {
			if (*p == '{') depth++;
			else if (*p == '}') { depth--; if (depth == 0) { p++; break; } }
			p++;
		}
		size_t obj_len = (size_t)(p - obj_start);
		char obj[4096];
		if (obj_len >= sizeof(obj))
			obj_len = sizeof(obj) - 1;
		memcpy(obj, obj_start, obj_len);
		obj[obj_len] = '\0';

		char e_url[1024] = "-", e_sw[512] = "-", e_name[512] = "-";
		char up[16] = "-", lat[24] = "-", ev[16] = "-", seen[24] = "-";
		const char* f;
		if ((f = strstr(obj, "\"url\":\"")) != NULL) {
			f += 7;
			size_t o = 0;
			while (*f && *f != '"' && o < sizeof(e_url) - 1)
				e_url[o++] = *f++;
			e_url[o] = '\0';
		}
		if ((f = strstr(obj, "\"software\":\"")) != NULL) {
			f += 12;
			size_t o = 0;
			while (*f && *f != '"' && o < sizeof(e_sw) - 1)
				e_sw[o++] = *f++;
			e_sw[o] = '\0';
		}
		if ((f = strstr(obj, "\"name\":\"")) != NULL) {
			f += 8;
			size_t o = 0;
			while (*f && *f != '"' && o < sizeof(e_name) - 1)
				e_name[o++] = *f++;
			e_name[o] = '\0';
		}
		if ((f = strstr(obj, "\"uptime_pct\":")) != NULL)
			snprintf(up, sizeof(up), "%ld%%", strtol(f + 13, NULL, 10));
		if ((f = strstr(obj, "\"latency_ms\":")) != NULL) {
			long ms = strtol(f + 13, NULL, 10);
			if (ms >= 0)
				snprintf(lat, sizeof(lat), "%ld ms", ms);
		}
		if ((f = strstr(obj, "\"events_seen\":")) != NULL)
			snprintf(ev, sizeof(ev), "%ld", strtol(f + 14, NULL, 10));
		if ((f = strstr(obj, "\"last_seen\":")) != NULL)
			snprintf(seen, sizeof(seen), "%lld", (long long)strtoll(f + 12, NULL, 10));

		char h_url[2048], h_sw[1024], h_name[1024];
		export_html_escape(e_url, h_url, sizeof(h_url));
		export_html_escape(e_sw, h_sw, sizeof(h_sw));
		export_html_escape(e_name, h_name, sizeof(h_name));
		fprintf(hf, "<tr><td>%zu</td><td>%s</td><td>%s</td><td>%s</td>"
		            "<td>%s</td><td>%s</td><td>%s</td><td>%s</td></tr>\n",
		        ++idx, h_url, h_sw, h_name, up, lat, ev, seen);
	}
	fprintf(hf, "</table></body></html>\n");
	return idx > 0;
}

/* minimal JSON string escape (quotes/backslash) for aggregated values */
static void export_json_escape_str(const char* in, char* out, size_t cap)
{
	size_t o = 0;
	for (const char* p = in; *p && o + 2 < cap; p++) {
		if (*p == '"' || *p == '\\') {
			if (o + 3 >= cap)
				break;
			out[o++] = '\\';
		}
		out[o++] = *p;
	}
	out[o] = '\0';
}

/* asmap.json (relay-swarm phase 6): aggregate the scored catalog by
 * originating ASN — the censorship-resistance / sync-efficiency view of
 * the relay swarm (place replicas in distinct ASes; prefer low
 * AS-diversity peers for sync). Relays without an ASN are counted under
 * "unresolved". */
struct asmap_group {
	char asn[24];
	int count;
	char urls[4096];
	size_t urls_len;
};

static int export_write_asmap(FILE* af, const char* catalog_json)
{
	struct asmap_group groups[256];
	int ng = 0, unresolved = 0;
	memset(groups, 0, sizeof(groups));

	const char* p = strstr(catalog_json, "\"relays\":[");
	if (p == NULL)
		return 0;
	p += strlen("\"relays\":[");
	while (*p) {
		while (*p && (*p == ' ' || *p == ',' || *p == '\n' || *p == '\t'))
			p++;
		if (*p != '{')
			break;
		const char* obj_start = p;
		int depth = 0;
		while (*p) {
			if (*p == '{') depth++;
			else if (*p == '}') { depth--; if (depth == 0) { p++; break; } }
			p++;
		}
		size_t obj_len = (size_t)(p - obj_start);
		char obj[4096];
		if (obj_len >= sizeof(obj))
			obj_len = sizeof(obj) - 1;
		memcpy(obj, obj_start, obj_len);
		obj[obj_len] = '\0';

		char url[1024] = "", asn[24] = "";
		const char* f;
		if ((f = strstr(obj, "\"url\":\"")) != NULL) {
			f += 7;
			size_t o = 0;
			while (*f && *f != '"' && o < sizeof(url) - 1)
				url[o++] = *f++;
			url[o] = '\0';
		}
		if ((f = strstr(obj, "\"asn\":\"")) != NULL) {
			f += 7;
			size_t o = 0;
			while (*f && *f != '"' && o < sizeof(asn) - 1)
				asn[o++] = *f++;
			asn[o] = '\0';
		}
		if (asn[0] == '\0') {
			unresolved++;
			continue;
		}
		int gi;
		for (gi = 0; gi < ng; gi++)
			if (strcmp(groups[gi].asn, asn) == 0)
				break;
		if (gi == ng) {
			if (ng >= 256)
				continue;
			snprintf(groups[ng].asn, sizeof(groups[ng].asn), "%s", asn);
			ng++;
		}
		struct asmap_group* g = &groups[gi];
		g->count++;
		char esc[2100];
		export_json_escape_str(url, esc, sizeof(esc));
		int n = snprintf(g->urls + g->urls_len, sizeof(g->urls) - g->urls_len,
		                 "%s\"%s\"", g->urls_len ? "," : "", esc);
		if (n > 0)
			g->urls_len += (size_t)n;
	}
	if (ng == 0)
		return 0;
	for (int i = 1; i < ng; i++) { /* insertion sort, count desc */
		struct asmap_group tmp = groups[i];
		int j = i - 1;
		while (j >= 0 && groups[j].count < tmp.count) {
			groups[j + 1] = groups[j];
			j--;
		}
		groups[j + 1] = tmp;
	}
	fprintf(af, "{\"generated_at\":%lld,\"unresolved\":%d,\"asns\":[",
	        (long long)time(NULL), unresolved);
	for (int i = 0; i < ng; i++)
		fprintf(af, "%s{\"asn\":\"%s\",\"relays\":%d,\"urls\":[%s]}",
		        i ? "," : "", groups[i].asn, groups[i].count, groups[i].urls);
	fprintf(af, "]}\n");
	return 1;
}

/* Collect relay URLs that have passed at least one NIP-11 probe
 * (uptime_pct > 0), preserving the catalog's score order. Relays whose
 * latest probe is permanently dead (gone / dns) are excluded even on the
 * no-history fallback pass; transient server/timeout/tls and auth/paywall
 * relays are kept since their websocket endpoint may still serve. */
static int export_collect_healthy(const char* catalog_json, char (*urls)[512], int max_urls)
{
	int n = 0;
	for (int pass = 0; pass < 2 && n == 0; pass++) {
		const char* p = strstr(catalog_json, "\"relays\":[");
		if (p == NULL)
			break;
		p += strlen("\"relays\":[");
		while (*p && n < max_urls) {
			while (*p && (*p == ' ' || *p == ',' || *p == '\n' || *p == '\t'))
				p++;
			if (*p != '{')
				break;
			const char* obj_start = p;
			int depth = 0;
			while (*p) {
				if (*p == '{') depth++;
				else if (*p == '}') { depth--; if (depth == 0) { p++; break; } }
				p++;
			}
			size_t obj_len = (size_t)(p - obj_start);
			char obj[4096];
			if (obj_len >= sizeof(obj))
				obj_len = sizeof(obj) - 1;
			memcpy(obj, obj_start, obj_len);
			obj[obj_len] = '\0';

			const char* f = strstr(obj, "\"last_error\":\"");
			if (f != NULL &&
			    (strncmp(f + 14, "gone\"", 5) == 0 || strncmp(f + 14, "dns\"", 4) == 0))
				continue;
			long up = -1;
			f = strstr(obj, "\"uptime_pct\":");
			if (f != NULL)
				up = strtol(f + 13, NULL, 10);
			if (pass == 0 && up <= 0)
				continue;
			f = strstr(obj, "\"url\":\"");
			if (f == NULL)
				continue;
			f += 7;
			size_t o = 0;
			while (*f && *f != '"' && o < sizeof(urls[n]) - 1)
				urls[n][o++] = *f++;
			urls[n][o] = '\0';
			if (o > 0)
				n++;
		}
	}
	return n;
}

/* Sign and publish a NIP-65 kind-10002 seed directory from the crawl
 * catalog (plus a kind-1064 pointer to the IPFS/IPNS directory). */
static void export_publish_seed_directory(const char* repo_path, const char* catalog_json,
                                          const char* dir_cid_b58,
                                          const char* const* relays, int nrelays)
{
	char (*urls)[512] = calloc(EXPORT_MAX_KIND10002_TAGS, sizeof(*urls));
	if (urls == NULL)
		return;
	int n = export_collect_healthy(catalog_json, urls, EXPORT_MAX_KIND10002_TAGS);

	void* ctx = ipfs_nostr_context_new();
	struct NostrEvent* ev = (struct NostrEvent*)calloc(1, sizeof(*ev));
	struct NostrKey key;
	char* json = (char*)malloc(65536);
	unsigned char* nbuf = (unsigned char*)malloc(32768);
	if (ctx == NULL || ev == NULL || json == NULL || nbuf == NULL ||
	    !ipfs_cli_nostr_load_identity(ctx, repo_path, &key, NULL)) {
		free(urls);
		free(ev);
		free(json);
		free(nbuf);
		if (ctx != NULL)
			ipfs_nostr_context_free(ctx);
		return;
	}

	ipfs_nostr_event_init(ev);
	ipfs_nostr_event_set_kind(ev, NOSTR_KIND_RELAY_LIST_METADATA);
	ipfs_nostr_event_set_content(ev, "c-ipfs healthy nostr relay seed directory");
	for (int i = 0; i < n; i++)
		ipfs_nostr_tags_add(&ev->tags, "r", urls[i]);
	memcpy(ev->pubkey, key.pubkey, 32);

	int ok = ipfs_nostr_event_commit(ev, nbuf, 32768) &&
	         ipfs_nostr_event_sign(ctx, &key, ev) &&
	         ipfs_nostr_event_to_json(ev, json, 65536);
	if (ok) {
		printf("%s\n", json);
		const char* defaults[] = { "wss://offchain.pub" };
		const char* const* targets = nrelays > 0 ? relays : defaults;
		int ntargets = nrelays > 0 ? nrelays : 1;
		int accepted = 0;
		for (int i = 0; i < ntargets; i++) {
			int pr = ipfs_nostr_relay_publish(targets[i], json);
			fprintf(stderr, "crawl: kind-10002 %s: %s\n", targets[i],
			        pr == 0 ? "published (relay OK)" :
			        pr == 1 ? "relay rejected the event" : "publish failed (connect/timeout)");
			if (pr == 0)
				accepted++;
		}
		printf("crawl: kind-10002 seed directory (%d relays) accepted by %d/%d relay(s)\n",
		       n, accepted, ntargets);
	} else {
		fprintf(stderr, "crawl: failed to sign/serialize kind-10002 seed directory\n");
	}

	if (n > 0) {
		ipfs_nostr_event_init(ev);
		ipfs_nostr_event_set_kind(ev, NOSTR_KIND_IPFS_CONTENT);
		ipfs_nostr_event_set_content(ev, "c-ipfs nostr relay directory");
		ipfs_nostr_tags_add_cid(&ev->tags, dir_cid_b58);
		memcpy(ev->pubkey, key.pubkey, 32);
		if (ipfs_nostr_event_commit(ev, nbuf, 32768) &&
		    ipfs_nostr_event_sign(ctx, &key, ev) &&
		    ipfs_nostr_event_to_json(ev, json, 65536)) {
			const char* defaults[] = { "wss://offchain.pub" };
			const char* const* targets = nrelays > 0 ? relays : defaults;
			int ntargets = nrelays > 0 ? nrelays : 1;
			for (int i = 0; i < ntargets; i++)
				ipfs_nostr_relay_publish(targets[i], json);
		}
	}

	ipfs_crypto_secure_wipe(key.seckey, sizeof(key.seckey));
	free(urls);
	free(ev);
	free(json);
	free(nbuf);
	ipfs_nostr_context_free(ctx);
}

int ipfs_cli_crawl_export(const char* repo_path, int publish, char* out_cid, size_t out_cid_cap,
                          const char* const* relays, int nrelays)
{
	if (out_cid && out_cid_cap > 0)
		out_cid[0] = '\0';

	char* catalog = ipfs_nostr_crawl_catalog_json(repo_path);
	if (catalog == NULL) {
		fprintf(stderr, "crawl: catalog missing or empty — run `ipfs nostr crawl` first\n");
		return 0;
	}

	char dir[1100];
	snprintf(dir, sizeof(dir), "%s/nostr/crawl-export", repo_path);
	if (!export_mkdir_p(dir)) {
		fprintf(stderr, "crawl: cannot create %s\n", dir);
		free(catalog);
		return 0;
	}

	char json_path[1200];
	snprintf(json_path, sizeof(json_path), "%s/relays.json", dir);
	FILE* jf = fopen(json_path, "wb");
	if (jf == NULL) {
		fprintf(stderr, "crawl: cannot write %s\n", json_path);
		free(catalog);
		return 0;
	}
	fputs(catalog, jf);
	fputc('\n', jf);
	fclose(jf);

	char yaml_path[1200];
	snprintf(yaml_path, sizeof(yaml_path), "%s/relays.yaml", dir);
	FILE* yf = fopen(yaml_path, "wb");
	if (yf != NULL) {
		char (*healthy)[512] = calloc(EXPORT_MAX_HEALTHY, sizeof(*healthy));
		if (healthy != NULL) {
			int nhealthy = export_collect_healthy(catalog, healthy, EXPORT_MAX_HEALTHY);
			fprintf(yf, "# c-ipfs healthy relay seed list (%d relays)\n", nhealthy);
			for (int i = 0; i < nhealthy; i++)
				fprintf(yf, "- %s\n", healthy[i]);
			free(healthy);
		}
		fclose(yf);
	}

	char html_path[1200];
	snprintf(html_path, sizeof(html_path), "%s/index.html", dir);
	FILE* hf = fopen(html_path, "wb");
	if (hf == NULL) {
		fprintf(stderr, "crawl: cannot write %s\n", html_path);
		free(catalog);
		return 0;
	}
	int rows = export_write_html(hf, catalog);
	fclose(hf);

	char asmap_path[1200];
	snprintf(asmap_path, sizeof(asmap_path), "%s/asmap.json", dir);
	FILE* af = fopen(asmap_path, "wb");
	if (af != NULL) {
		if (export_write_asmap(af, catalog))
			printf("crawl: asmap %s\n", asmap_path);
		fclose(af);
	}

	if (!rows) {
		fprintf(stderr, "crawl: catalog JSON had no relay rows\n");
		free(catalog);
		return 0;
	}

	struct IpfsNode* node = NULL;
	if (!ipfs_node_offline_new(repo_path, &node)) {
		fprintf(stderr, "crawl: cannot open repo at %s\n", repo_path);
		free(catalog);
		return 0;
	}
	struct HashtableNode* root = NULL;
	size_t written = 0;
	if (!ipfs_import_file(NULL, dir, &root, node, &written, 1) || root == NULL) {
		fprintf(stderr, "crawl: directory import failed\n");
		ipfs_node_free(node);
		return 0;
	}
	char b58[128] = {0};
	if (!ipfs_cid_hash_to_base58(root->hash, root->hash_size,
	                             (unsigned char*)b58, sizeof(b58))) {
		fprintf(stderr, "crawl: root CID encoding failed\n");
		ipfs_hashtable_node_free(root);
		ipfs_node_free(node);
		return 0;
	}
	if (out_cid != NULL && out_cid_cap > 0)
		snprintf(out_cid, out_cid_cap, "%s", b58);
	printf("crawl: directory root /ipfs/%s\n", b58);
	ipfs_hashtable_node_free(root);

	char car_path[1200];
	snprintf(car_path, sizeof(car_path), "%s/nostr/relay-directory.car", repo_path);
	FILE* cf = fopen(car_path, "wb");
	if (cf != NULL) {
		struct Cid* root_cid = NULL;
		if (ipfs_cid_decode_hash_from_base58((const unsigned char*)b58, strlen(b58), &root_cid) &&
		    root_cid != NULL) {
			size_t nblocks = 0;
			if (ipfs_car_export(node->repo, root_cid, cf, &nblocks))
				printf("crawl: CAR %s (%zu blocks)\n", car_path, nblocks);
			else
				fprintf(stderr, "crawl: CAR export failed\n");
			ipfs_cid_free(root_cid);
		}
		fclose(cf);
	}

	if (publish) {
		int ok = 0, via_api = 0;
		struct HttpRequest* request = ipfs_core_http_request_new();
		if (request != NULL) {
			request->command = "name";
			request->sub_command = "publish";
			request->arguments = libp2p_utils_vector_new(1);
			libp2p_utils_vector_add(request->arguments, b58);
			char* response = NULL;
			size_t response_size = 0;
			ok = ipfs_core_http_request_post(node, request, &response, &response_size, "", 0);
			free(response);
			ipfs_core_http_request_free(request);
			via_api = ok;
		}
		if (!ok)
			ok = ipfs_namesys_publisher_publish(node, b58);
		if (ok)
			printf("crawl: published /ipns/self -> /ipfs/%s (%s)\n", b58,
			       via_api ? "daemon API, DHT-announced"
			               : "local record only; start the daemon to announce");
		else
			fprintf(stderr, "crawl: name publish failed\n");
		export_publish_seed_directory(repo_path, catalog, b58, relays, nrelays);
	}

	free(catalog);
	ipfs_node_free(node);
	return 1;
}
