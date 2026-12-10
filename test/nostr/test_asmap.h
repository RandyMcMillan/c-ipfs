#pragma once

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ipfs/nostr/asmap.h"

static int asmap_hex_eq(const uint8_t* data, size_t len, const char* hex)
{
	if (strlen(hex) != len * 2)
		return 0;
	for (size_t i = 0; i < len; i++) {
		unsigned int b = 0;
		if (sscanf(hex + i * 2, "%2x", &b) != 1 || data[i] != (uint8_t)b)
			return 0;
	}
	return 1;
}

int test_asmap_prefix_and_raw_codec(void)
{
	/* Reference vectors produced by the test-only Python oracle
	 * (bitcoin-asmap-quorum/contrib/asmap/asmap.py to_binary(fill=False)). */
	struct {
		const char* name;
		const char* cidrs[6];
		uint32_t asns[6];
		int n;
		const char* hex;
	} vec[] = {
		{"single", {"10.0.0.0/8"}, {64500}, 1,
		 "fb03ec0fb03fc0fe00fb03ec0fb03fc0fe00fb03ec0fb0fffffefffb43c9fb19"},
		{"nested",
		 {"10.0.0.0/8", "10.1.0.0/16", "10.1.2.0/24", "192.168.0.0/16", "2001:db8::/32"},
		 {64500, 64501, 64502, 64502, 64510}, 5,
		 "8b2e6d0fec0fb03fc0fe00fb03ec0fb03fc0fe00fb03ec0fb0fffffeff0db81fea793fef0ff8bc5ff60792f7eb7e81fd2be4fdba07f607dc1f76ff0e79ff02"},
		{"split", {"0.0.0.0/1", "128.0.0.0/1"}, {13335, 24940}, 2,
		 "fb03ec0fb03fc0fe00fb03ec0fb03fc0fe00fb03ec0fb0fffffeff67419b0cad01"},
	};
	for (size_t v = 0; v < sizeof(vec) / sizeof(vec[0]); v++) {
		struct IpfsAsmap* m = ipfs_asmap_new();
		if (m == NULL)
			return 0;
		for (int i = 0; i < vec[v].n; i++)
			ipfs_asmap_insert_cidr(m, vec[v].cidrs[i], vec[v].asns[i]);
		size_t raw_len = 0;
		uint8_t* raw = ipfs_asmap_encode_raw(m, &raw_len);
		if (raw == NULL || !asmap_hex_eq(raw, raw_len, vec[v].hex)) {
			fprintf(stderr, "asmap vector %s mismatch (len=%zu)\n", vec[v].name, raw_len);
			free(raw);
			ipfs_asmap_free(m);
			return 0;
		}
		struct IpfsAsmap* dec = ipfs_asmap_decode_raw(raw, raw_len);
		free(raw);
		if (dec == NULL) {
			fprintf(stderr, "asmap vector %s failed decode\n", vec[v].name);
			ipfs_asmap_free(m);
			return 0;
		}
		for (int i = 0; i < vec[v].n; i++) {
			/* Check lookup at the network base address of each inserted CIDR. */
			char ip[64];
			snprintf(ip, sizeof(ip), "%s", vec[v].cidrs[i]);
			char* sl = strchr(ip, '/');
			if (sl) *sl = '\0';
			if (ipfs_asmap_lookup(dec, ip) != vec[v].asns[i] ||
			    ipfs_asmap_lookup(m, ip) != vec[v].asns[i]) {
				fprintf(stderr, "asmap lookup mismatch on %s\n", ip);
				ipfs_asmap_free(dec);
				ipfs_asmap_free(m);
				return 0;
			}
		}
		ipfs_asmap_free(dec);
		ipfs_asmap_free(m);
	}

	/* Longest-prefix-match + input validation edge cases. */
	struct IpfsAsmap* m = ipfs_asmap_new();
	ipfs_asmap_insert_cidr(m, "0.0.0.0/0", 100);
	ipfs_asmap_insert_cidr(m, "10.0.0.0/8", 200);
	ipfs_asmap_insert_cidr(m, "10.1.0.0/16", 300);
	ipfs_asmap_insert_cidr(m, "10.1.2.99/24", 400); /* host bits masked */
	ipfs_asmap_insert_cidr(m, "2001:db8::/32", 500);
	int ok = ipfs_asmap_lookup(m, "8.8.8.8") == 100 &&
	         ipfs_asmap_lookup(m, "10.9.9.9") == 200 &&
	         ipfs_asmap_lookup(m, "10.1.9.9") == 300 &&
	         ipfs_asmap_lookup(m, "10.1.2.55") == 400 &&
	         ipfs_asmap_lookup(m, "2001:db8::1") == 500 &&
	         ipfs_asmap_lookup(m, "2001:db9::1") == 0 &&
	         ipfs_asmap_lookup(m, "not-an-ip") == 0 &&
	         !ipfs_asmap_insert_cidr(m, "10.0.0.0/33", 1) &&
	         !ipfs_asmap_insert_cidr(m, "10.0.0.0/-1", 1) &&
	         !ipfs_asmap_insert_cidr(m, "10.0.0.0/8/1", 1) &&
	         !ipfs_asmap_insert_cidr(m, "10.0.0.0/", 1) &&
	         !ipfs_asmap_insert_cidr(m, "10.0.0.0/8", 33521665u);
	/* insert(asn=0) marks unassigned; remove_cidr reverts to the enclosing /16. */
	struct IpfsAsmap* z = ipfs_asmap_new();
	ipfs_asmap_insert_cidr(z, "10.1.0.0/16", 300);
	ipfs_asmap_insert_cidr(z, "10.1.2.0/24", 400);
	ipfs_asmap_insert_cidr(z, "10.1.2.0/24", 0);
	ok = ok && ipfs_asmap_lookup(z, "10.1.2.55") == 0;
	ipfs_asmap_free(z);
	ok = ok && ipfs_asmap_remove_cidr(m, "10.1.2.0/24") &&
	     ipfs_asmap_lookup(m, "10.1.2.55") == 300;
	/* Malformed binary streams are rejected. */
	const uint8_t bad_jump[] = {0x02, 0x00};
	const uint8_t bad_pad[] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
	struct IpfsAsmap* b1 = ipfs_asmap_decode_raw(bad_jump, sizeof(bad_jump));
	struct IpfsAsmap* b2 = ipfs_asmap_decode_raw(bad_pad, sizeof(bad_pad));
	if (b1 != NULL || b2 != NULL)
		ok = 0;
	ipfs_asmap_free(b1);
	ipfs_asmap_free(b2);
	ipfs_asmap_free(m);
	if (!ok) {
		fprintf(stderr, "asmap prefix/validation checks failed\n");
		return 0;
	}

	/* Sparse longer-prefix-then-shorter-prefix must not leave unassigned
	 * holes inside the enclosing prefix (caught by differential fuzz). */
	struct IpfsAsmap* s1 = ipfs_asmap_new();
	struct IpfsAsmap* s2 = ipfs_asmap_new();
	ipfs_asmap_insert_cidr(s1, "::/1", 7534);
	ipfs_asmap_insert_cidr(s1, "28fa:9dec::/30", 9285);
	ipfs_asmap_insert_cidr(s1, "8000::/7", 55473);
	ipfs_asmap_insert_cidr(s2, "28fa:9dec::/30", 9285);
	ipfs_asmap_insert_cidr(s2, "8000::/7", 55473);
	ipfs_asmap_insert_cidr(s2, "::/1", 7534);
	size_t l1 = 0, l2 = 0;
	uint8_t* r1 = ipfs_asmap_encode_raw(s1, &l1);
	uint8_t* r2 = ipfs_asmap_encode_raw(s2, &l2);
	struct IpfsAsmap* d2 = r2 != NULL ? ipfs_asmap_decode_raw(r2, l2) : NULL;
	int sparse_ok = r1 != NULL && r2 != NULL && l1 == l2 &&
	                memcmp(r1, r2, l1) == 0 && d2 != NULL &&
	                ipfs_asmap_lookup(s2, "173.9.62.132") == 7534 &&
	                ipfs_asmap_lookup(d2, "173.9.62.132") == 7534 &&
	                ipfs_asmap_lookup(d2, "28fa:9dec::1") == 9285 &&
	                ipfs_asmap_lookup(d2, "8100::1") == 55473;
	free(r1);
	free(r2);
	ipfs_asmap_free(s1);
	ipfs_asmap_free(s2);
	ipfs_asmap_free(d2);
	if (!sparse_ok) {
		fprintf(stderr, "asmap sparse enclosing-prefix regression failed\n");
		return 0;
	}

	/* Deterministic random round-trips across trie shapes + ASNs. */
	uint32_t seed = 0x9e3779b9u;
	for (int trial = 0; trial < 120; trial++) {
		struct IpfsAsmap* r = ipfs_asmap_new();
		for (int e = 0; e < 24; e++) {
			seed = seed * 1664525u + 1013904223u;
			uint32_t a = (seed >> 8) & 0xffu;
			uint32_t b = (seed >> 16) & 0xffu;
			int plen = 8 + (int)((seed >> 24) % 17);
			uint32_t asn = (seed % 7 == 0) ? 0 : (1u + (seed % 1000000u));
			char cidr[40];
			snprintf(cidr, sizeof(cidr), "%u.%u.0.0/%d", a, b, plen);
			ipfs_asmap_insert_cidr(r, cidr, asn);
		}
		size_t rlen = 0;
		uint8_t* raw = ipfs_asmap_encode_raw(r, &rlen);
		struct IpfsAsmap* dec = raw != NULL ? ipfs_asmap_decode_raw(raw, rlen) : NULL;
		free(raw);
		if (dec == NULL) {
			fprintf(stderr, "random asmap trial %d failed decode\n", trial);
			ipfs_asmap_free(r);
			return 0;
		}
		for (int q = 0; q < 48; q++) {
			seed = seed * 1664525u + 1013904223u;
			char ip[40];
			snprintf(ip, sizeof(ip), "%u.%u.%u.%u",
			         (seed >> 8) & 0xffu, (seed >> 16) & 0xffu, seed & 0xffu, (seed >> 24) & 0xffu);
			if (ipfs_asmap_lookup(r, ip) != ipfs_asmap_lookup(dec, ip)) {
				fprintf(stderr, "random asmap trial %d lookup mismatch on %s\n", trial, ip);
				ipfs_asmap_free(dec);
				ipfs_asmap_free(r);
				return 0;
			}
		}
		ipfs_asmap_free(dec);
		ipfs_asmap_free(r);
	}
	return 1;
}
