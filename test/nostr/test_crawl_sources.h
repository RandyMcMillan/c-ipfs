#pragma once

#include <stdio.h>
#include <string.h>
#include <curl/curl.h>

#include "ipfs/nostr/crawl.h"

int test_nostr_crawl_source_parsing(void)
{
	struct {
		const char* line;
		int ok;
		const char* expect;
	} cases[] = {
		{"wss://nos.lol/", 1, "wss://nos.lol"},
		{"  - wss://relay.damus.io/  # comment", 1, "wss://relay.damus.io"},
		{"wss://relay.primal.net,37.139.10.2,US", 1, "wss://relay.primal.net"},
		{"nos.lol", 1, "wss://nos.lol"},
		{"\"wss://offchain.pub/\"", 1, "wss://offchain.pub"},
		{"//relay.nostr.band/", 1, "wss://relay.nostr.band"},
		{"ws://209.38.92.146:7777/", 1, "ws://209.38.92.146:7777"},
		{"wss://127.0.0.1:7777", 1, "wss://127.0.0.1:7777"},
		{"wss://10.1.2.3", 0, NULL},
		{"wss://172.16.0.1", 0, NULL},
		{"wss://192.168.1.5", 0, NULL},
		{"wss://100.64.0.1", 0, NULL},
		{"wss://-badhost.example", 0, NULL},
		/* upstream sesseor list ships "relação" double-encoded as UTF-8 */
		{"wss://rela\xC3\x83\xC2\xA7\xC3\x83\xC2\xA3o.0xchat.com", 0, NULL},
		{"wss://rela\xC3\xA7\xC3\xA3o.0xchat.com", 0, NULL},
		{"wss://xn--relao-dra1a.0xchat.com", 1, "wss://xn--relao-dra1a.0xchat.com"},
		{"wss://relay.example.com:0", 0, NULL},
		{"wss://relay.example.com:99999", 0, NULL},
		{"wss://relay.example.com:abc", 0, NULL},
		{"wss://relay.example.com:", 0, NULL},
		{"wss://bad..host.com", 0, NULL},
		{"wss://badlabel-.com", 0, NULL},
		{"wss://ditto.pub/relay/", 1, "wss://ditto.pub/relay"},
		{"ws://[::1]:7777/", 1, "ws://[::1]:7777"},
		{"singleword", 0, NULL},
		{"# comment only", 0, NULL},
		{"", 0, NULL},
	};
	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		char out[512] = {0};
		int got = crawl_parse_relay_line(cases[i].line, out, sizeof(out));
		if (got != cases[i].ok ||
		    (got && strcmp(out, cases[i].expect) != 0)) {
			fprintf(stderr, "crawl_parse_relay_line(%s) -> %d '%s', expected %d '%s'\n",
			        cases[i].line, got, out, cases[i].ok,
			        cases[i].expect ? cases[i].expect : "");
			return 0;
		}
	}
	return 1;
}

static int expect_seed_urls(const char* label, const char* text,
                            size_t nexpect, const char* const* expect)
{
	char** urls = NULL;
	size_t count = 0;
	if (!ipfs_nostr_crawl_parse_seed_text(text, strlen(text), &urls, &count)) {
		fprintf(stderr, "%s: parse_seed_text returned 0\n", label);
		return 0;
	}
	int ok = count == nexpect;
	for (size_t i = 0; ok && i < nexpect; i++) {
		if (strcmp(urls[i], expect[i]) != 0) {
			fprintf(stderr, "%s: urls[%zu] = '%s', expected '%s'\n",
			        label, i, urls[i], expect[i]);
			ok = 0;
		}
	}
	if (!ok && count == nexpect)
		fprintf(stderr, "%s: count = %zu, expected %zu\n", label, count, nexpect);
	ipfs_nostr_crawl_free_string_list(urls, count);
	return ok;
}

int test_nostr_crawl_seeder_parse(void)
{
	{
		const char* json =
		    "{\"generated_at\":1700000000,\"relays\":["
		    "{\"url\":\"wss://nos.lol\",\"uptime_pct\":100},"
		    "{\"url\":\"wss://relay.damus.io/\",\"uptime_pct\":90},"
		    "{\"url\":\"wss://10.0.0.1\",\"uptime_pct\":100},"
		    "{\"url\":\"https://nos.lol\"}]}";
		const char* expect[] = { "wss://nos.lol", "wss://relay.damus.io" };
		if (!expect_seed_urls("relays.json", json, 2, expect))
			return 0;
	}
	{
		const char* ev =
		    "{\"id\":\"0000000000000000000000000000000000000000000000000000000000000000\","
		    "\"pubkey\":\"0000000000000000000000000000000000000000000000000000000000000000\","
		    "\"created_at\":1700000000,\"kind\":10002,\"tags\":["
		    "[\"r\",\"wss://offchain.pub\"],"
		    "[\"r\",\"wss://nos.lol/\",\"read\"],"
		    "[\"r\",\"wss://192.168.1.9\"],"
		    "[\"p\",\"0000000000000000000000000000000000000000000000000000000000000000\"]],"
		    "\"content\":\"\",\"sig\":\"\"}";
		const char* expect[] = { "wss://offchain.pub", "wss://nos.lol" };
		if (!expect_seed_urls("kind-10002", ev, 2, expect))
			return 0;
	}
	{
		const char* json =
		    "{\"urls\":[\"wss:\\/\\/relay.primal.net\",\"wss://100.64.0.1\"],"
		    "\"relays\":{\"wss://nostr.mom\":{},\"wss://eden.nostr.land\":{\"read\":true}}}";
		const char* expect[] = {
			"wss://relay.primal.net", "wss://nostr.mom", "wss://eden.nostr.land"
		};
		if (!expect_seed_urls("urls+relays-map", json, 3, expect))
			return 0;
	}
	{
		const char* yaml =
		    "# c-ipfs seeds\n"
		    "- wss://nos.lol/\n"
		    "wss://relay.damus.io,37.139.10.2,US\n"
		    "nos.lol\n"
		    "wss://172.16.0.4\n";
		const char* expect[] = { "wss://nos.lol", "wss://relay.damus.io" };
		if (!expect_seed_urls("flat-yaml", yaml, 2, expect))
			return 0;
	}
	{
		if (!expect_seed_urls("empty", "  \n# nothing here\n", 0, NULL))
			return 0;
	}
	return 1;
}

int test_nostr_crawl_probe_classify(void)
{
	struct {
		int curl_code;
		long http_status;
		const char* expect;
	} cases[] = {
		{CURLE_OK, 200, ""},
		{CURLE_OK, 401, "auth"},
		{CURLE_OK, 402, "auth"},
		{CURLE_OK, 403, "auth"},
		{CURLE_OK, 407, "auth"},
		{CURLE_OK, 404, "gone"},
		{CURLE_OK, 410, "gone"},
		{CURLE_OK, 451, "gone"},
		{CURLE_OK, 429, "rate-limit"},
		{CURLE_OK, 500, "server"},
		{CURLE_OK, 502, "server"},
		{CURLE_OK, 503, "server"},
		{CURLE_OK, 530, "server"},
		{CURLE_OK, 301, "http"},
		{CURLE_COULDNT_RESOLVE_HOST, 0, "dns"},
		{CURLE_OPERATION_TIMEDOUT, 0, "timeout"},
		{CURLE_SSL_CONNECT_ERROR, 0, "tls"},
		{CURLE_PEER_FAILED_VERIFICATION, 0, "tls"},
		{CURLE_SSL_CACERT, 0, "tls"},
		{CURLE_COULDNT_CONNECT, 0, "network"},
		{CURLE_RECV_ERROR, 0, "network"},
	};
	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		const char* got = crawl_classify_probe(cases[i].curl_code, cases[i].http_status);
		if (strcmp(got, cases[i].expect) != 0) {
			fprintf(stderr, "crawl_classify_probe(curl=%d, http=%ld) -> '%s', expected '%s'\n",
			        cases[i].curl_code, cases[i].http_status, got, cases[i].expect);
			return 0;
		}
	}
	return 1;
}
