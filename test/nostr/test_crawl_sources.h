#pragma once

#include <stdio.h>
#include <string.h>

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
