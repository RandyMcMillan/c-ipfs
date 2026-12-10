/*
 * `ipfs nostr asmap` — build a relay/network AS-to-ASN map from the local
 * relay crawl catalog and/or a CIDR prefix table, emit the JSON swarm
 * diversity view and (optionally) a Bitcoin Core binary asmap.raw file.
 *
 * Lives in the CLI (like crawl_export.c) so node/crawler headers and
 * libp2p's MultiAddress never share a translation unit with c-libnostr.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "ipfs/cmd/ipfs/nostr.h"
#include "ipfs/nostr/asmap.h"
#include "ipfs/nostr/crawl.h"

struct asn_bucket {
	uint32_t asn;
	int count;
	char* urls;
	size_t urls_len;
	size_t urls_cap;
};

static int buf_reserve(char** buf, size_t* cap, size_t need)
{
	if (need <= *cap)
		return 1;
	size_t ncap = *cap ? *cap * 2 : 256;
	while (ncap < need)
		ncap *= 2;
	char* nb = (char*)realloc(*buf, ncap);
	if (nb == NULL)
		return 0;
	*buf = nb;
	*cap = ncap;
	return 1;
}

static void raw_append(char** buf, size_t* len, size_t* cap, const char* s)
{
	size_t n = strlen(s);
	if (!buf_reserve(buf, cap, *len + n + 1))
		return;
	memcpy(*buf + *len, s, n + 1);
	*len += n;
}

static void json_escape_append(char** buf, size_t* len, size_t* cap, const char* s)
{
	for (const char* p = s; *p; p++) {
		char esc[3] = {*p, '\0', '\0'};
		if (*p == '"' || *p == '\\') {
			esc[0] = '\\';
			esc[1] = *p;
		} else if ((unsigned char)*p < 0x20) {
			continue;
		}
		if (!buf_reserve(buf, cap, *len + 3))
			return;
		strcpy(*buf + *len, esc);
		*len += strlen(esc);
	}
}

static int extract_host(const char* url, char* host, size_t cap)
{
	const char* p = strstr(url, "://");
	p = p ? p + 3 : url;
	if (*p == '[') {
		const char* end = strchr(p + 1, ']');
		if (end == NULL || (size_t)(end - p - 1) >= cap)
			return 0;
		memcpy(host, p + 1, (size_t)(end - p - 1));
		host[end - p - 1] = '\0';
		return 1;
	}
	const char* end = p;
	while (*end && *end != ':' && *end != '/' && *end != '?' && *end != '#')
		end++;
	if (end == p || (size_t)(end - p) >= cap)
		return 0;
	memcpy(host, p, (size_t)(end - p));
	host[end - p] = '\0';
	return 1;
}

static uint32_t resolve_relay_asn(const struct IpfsAsmap* map, const char* host,
                                  const char* catalog_asn)
{
	uint8_t ip4[4], ip6[16];
	char ipbuf[INET6_ADDRSTRLEN];
	uint32_t asn = 0;
	if (inet_pton(AF_INET, host, ip4) == 1 || inet_pton(AF_INET6, host, ip6) == 1) {
		asn = ipfs_asmap_lookup(map, host);
	} else {
		struct addrinfo hints, *res = NULL;
		memset(&hints, 0, sizeof(hints));
		hints.ai_family = AF_INET;
		hints.ai_socktype = SOCK_STREAM;
		if (getaddrinfo(host, NULL, &hints, &res) == 0 && res != NULL) {
			struct sockaddr_in* sa = (struct sockaddr_in*)res->ai_addr;
			if (inet_ntop(AF_INET, &sa->sin_addr, ipbuf, sizeof(ipbuf)) != NULL)
				asn = ipfs_asmap_lookup(map, ipbuf);
			freeaddrinfo(res);
		}
	}
	if (asn != 0)
		return asn;
	if (catalog_asn != NULL) {
		const char* s = catalog_asn;
		if (s[0] == 'A' && s[1] == 'S')
			s += 2;
		if (*s >= '0' && *s <= '9')
			return (uint32_t)strtoul(s, NULL, 10);
	}
	return 0;
}

static int mkdir_parent(const char* path)
{
	char tmp[1200];
	if (strlen(path) >= sizeof(tmp))
		return 0;
	strcpy(tmp, path);
	char* slash = strrchr(tmp, '/');
	if (slash == NULL)
		return 1;
	*slash = '\0';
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

static int write_relay_asmap_json(const char* path, const char* catalog,
                                  const struct IpfsAsmap* map,
                                  int prefix_entries, int* out_relays,
                                  int* out_mapped, int* out_unresolved,
                                  int* out_asns)
{
	struct asn_bucket* buckets = NULL;
	size_t nb = 0, cap = 0;
	int relays = 0, mapped = 0, unresolved = 0;

	const char* p = catalog ? strstr(catalog, "\"relays\":[") : NULL;
	if (p != NULL) {
		p += strlen("\"relays\":[");
		while (*p) {
			while (*p == ' ' || *p == ',' || *p == '\n' || *p == '\t')
				p++;
			if (*p != '{')
				break;
			const char* start = p;
			int depth = 0;
			while (*p) {
				if (*p == '{') depth++;
				else if (*p == '}') { depth--; if (depth == 0) { p++; break; } }
				p++;
			}
			size_t olen = (size_t)(p - start);
			char obj[8192];
			if (olen >= sizeof(obj))
				olen = sizeof(obj) - 1;
			memcpy(obj, start, olen);
			obj[olen] = '\0';

			char url[1024] = "", casn[32] = "";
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
				while (*f && *f != '"' && o < sizeof(casn) - 1)
					casn[o++] = *f++;
				casn[o] = '\0';
			}
			if (url[0] == '\0')
				continue;
			relays++;
			char host[256];
			uint32_t asn = extract_host(url, host, sizeof(host))
			               ? resolve_relay_asn(map, host, casn) : 0;
			if (asn == 0) {
				unresolved++;
				continue;
			}
			mapped++;
			size_t i;
			for (i = 0; i < nb; i++)
				if (buckets[i].asn == asn)
					break;
			if (i == nb) {
				if (nb == cap) {
					size_t ncap = cap ? cap * 2 : 16;
					struct asn_bucket* nbuf = (struct asn_bucket*)realloc(buckets, ncap * sizeof(*nbuf));
					if (nbuf == NULL)
						break;
					buckets = nbuf;
					cap = ncap;
				}
				memset(&buckets[nb], 0, sizeof(buckets[nb]));
				buckets[nb].asn = asn;
				i = nb++;
			}
			struct asn_bucket* b = &buckets[i];
			b->count++;
			raw_append(&b->urls, &b->urls_len, &b->urls_cap, b->count > 1 ? ",\"" : "\"");
			json_escape_append(&b->urls, &b->urls_len, &b->urls_cap, url);
			raw_append(&b->urls, &b->urls_len, &b->urls_cap, "\"");
		}
	}
	for (size_t i = 1; i < nb; i++) {
		struct asn_bucket tmp = buckets[i];
		size_t j = i;
		while (j > 0 && (buckets[j - 1].count < tmp.count ||
		                 (buckets[j - 1].count == tmp.count && buckets[j - 1].asn > tmp.asn))) {
			buckets[j] = buckets[j - 1];
			j--;
		}
		buckets[j] = tmp;
	}

	int ok = 1;
	if (path != NULL) {
		FILE* af = fopen(path, "wb");
		if (af == NULL) {
			fprintf(stderr, "asmap: cannot write %s\n", path);
			ok = 0;
		} else {
			fprintf(af, "{\"generated_at\":%lld,\"prefix_entries\":%d,\"relays\":%d,"
			            "\"mapped\":%d,\"unresolved\":%d,\"asns\":[",
			        (long long)time(NULL), prefix_entries, relays, mapped, unresolved);
			for (size_t i = 0; i < nb; i++)
				fprintf(af, "%s{\"asn\":\"%u\",\"relays\":%d,\"urls\":[%s]}",
				        i ? "," : "", buckets[i].asn, buckets[i].count,
				        buckets[i].urls ? buckets[i].urls : "");
			fprintf(af, "]}\n");
			fclose(af);
		}
	}
	for (size_t i = 0; i < nb; i++)
		free(buckets[i].urls);
	free(buckets);
	if (out_relays) *out_relays = relays;
	if (out_mapped) *out_mapped = mapped;
	if (out_unresolved) *out_unresolved = unresolved;
	if (out_asns) *out_asns = (int)nb;
	return ok;
}

int ipfs_cli_nostr_asmap(const char* repo_path, const char* prefix_csv,
                         const char* output_json, const char* raw_path,
                         const char* lookup_ip)
{
	struct IpfsAsmap* map = ipfs_asmap_new();
	if (map == NULL)
		return 0;
	int prefix_entries = 0;
	if (prefix_csv != NULL) {
		prefix_entries = ipfs_asmap_load_csv(map, prefix_csv);
		if (prefix_entries < 0) {
			fprintf(stderr, "asmap: cannot read prefix map %s\n", prefix_csv);
			ipfs_asmap_free(map);
			return 0;
		}
	}
	if (lookup_ip != NULL) {
		printf("%u\n", ipfs_asmap_lookup(map, lookup_ip));
		if (output_json == NULL && raw_path == NULL && prefix_csv != NULL) {
			ipfs_asmap_free(map);
			return 1;
		}
	}

	char default_json[1200];
	if (output_json == NULL) {
		snprintf(default_json, sizeof(default_json), "%s/nostr/asmap.json", repo_path);
		output_json = default_json;
	}
	if (output_json != NULL && !mkdir_parent(output_json)) {
		fprintf(stderr, "asmap: cannot create parent directory for %s\n", output_json);
		ipfs_asmap_free(map);
		return 0;
	}
	char* catalog = ipfs_nostr_crawl_catalog_json(repo_path);
	if (catalog == NULL && output_json != NULL) {
		fprintf(stderr, "asmap: no crawl catalog at %s — run `ipfs nostr crawl` first "
		                "or pass --raw/--lookup with --prefix-map\n", repo_path);
		ipfs_asmap_free(map);
		return 0;
	}
	int relays = 0, mapped = 0, unresolved = 0, nasns = 0;
	int ok = write_relay_asmap_json(output_json, catalog, map, prefix_entries,
	                                &relays, &mapped, &unresolved, &nasns);
	free(catalog);

	size_t raw_len = 0;
	uint8_t* raw = NULL;
	if (ok && raw_path != NULL) {
		raw = ipfs_asmap_encode_raw(map, &raw_len);
		if (raw == NULL) {
			fprintf(stderr, "asmap: prefix map is empty or unencodable (nothing to write to %s)\n",
			        raw_path);
			ok = 0;
		} else if (!mkdir_parent(raw_path)) {
			fprintf(stderr, "asmap: cannot create parent directory for %s\n", raw_path);
			ok = 0;
		} else {
			FILE* rf = fopen(raw_path, "wb");
			if (rf == NULL || fwrite(raw, 1, raw_len, rf) != raw_len) {
				fprintf(stderr, "asmap: cannot write %s\n", raw_path);
				ok = 0;
			}
			if (rf != NULL)
				fclose(rf);
		}
	}
	free(raw);
	ipfs_asmap_free(map);
	if (!ok)
		return 0;
	printf("asmap: prefix_entries=%d relays=%d mapped=%d unresolved=%d asns=%d",
	       prefix_entries, relays, mapped, unresolved, nasns);
	if (output_json != NULL)
		printf(" json=%s", output_json);
	if (raw_path != NULL)
		printf(" raw=%s (%zu bytes)", raw_path, raw_len);
	printf("\n");
	return 1;
}
