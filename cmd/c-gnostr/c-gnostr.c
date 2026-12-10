/* c-gnostr — generate nostr events. Mirrors nostril(1) flag-for-flag
 * (PLAN_CGNOSTR phase 2) on the c-ipfs nostr/ + crypto/ + root secp256k1
 * stack. Event parity with upstream jb55/nostril is gated by
 * test/scripts/test_cgnostr_parity.sh: identical inputs (fixed --sec,
 * --created-at, tags, content, kind) must produce identical event ids,
 * and both sides' signatures must verify.
 *
 * Differences from nostril, deliberate:
 *  - --giftwrap-to is phase 2b (clear error, tracked in PLAN_CGNOSTR)
 *  - --version prints the c-ipfs version
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>

#include <secp256k1.h>
#include <secp256k1_extrakeys.h>

#include "ipfs/nostr/event.h"
#include "ipfs/nostr/kind.h"
#include "ipfs/nostr/giftwrap.h"
#include "ipfs/nostr/nip04.h"
#include "ipfs/crypto/hex.h"
#include "ipfs/crypto/random.h"

#ifndef C_IPFS_VERSION
#define C_IPFS_VERSION "dev"
#endif

struct cgnostr_args {
	const char *content;
	const char *sec_hex;
	const char *dm_pubkey;
	const char *giftwrap_pubkey;
	long long created_at;      /* -1 = now */
	int kind;                  /* -1 = default (1, or 4 with --dm) */
	int envelope;
	int difficulty;            /* -1 = none */
	int mine_pubkey;
};

static void usage(FILE *out)
{
	fprintf(out,
"c-gnostr %s — generate nostr events (nostril-compatible)\n"
"\n"
"  OPTIONS\n"
"\n"
"      --content <string>              the content of the note\n"
"      --dm <hex pubkey>               make an encrypted dm to said pubkey. sets kind and tags.\n"
"      --giftwrap-to <hex pubkey>      make an encrypted giftwrap to said pubkey. (phase 2b: not yet)\n"
"      --envelope                      wrap in [\"EVENT\",...] for easy relaying\n"
"      --kind <number>                 set kind\n"
"      --created-at <unix timestamp>   set a specific created-at time\n"
"      --sec <hex seckey>              set the secret key for signing, otherwise one will be randomly generated\n"
"      --pow <difficulty>              number of leading 0 bits of the id to mine\n"
"      --mine-pubkey                   mine a pubkey instead of id\n"
"      --tag <key> <value>             add a tag\n"
"      --tagn <N> <tags * N...>        add a tag with N elements. eg: `--tagn 3 a b c`, `--tagn 0`\n"
"      --tags <json>                   set tags from a raw JSON array of arrays\n"
"      -e <event_id>                   shorthand for --tag e <event_id>\n"
"      -p <pubkey>                     shorthand for --tag p <pubkey>\n"
"      -t <hashtag>                    shorthand for --tag t <hashtag>\n"
"      --version                       print version\n"
"      --help                          this text\n", C_IPFS_VERSION);
}

static int hex32(const char *hex, unsigned char out[32])
{
	if (strlen(hex) != 64)
		return 0;
	for (int i = 0; i < 32; i++) {
		unsigned int b;
		if (sscanf(hex + 2 * i, "%2x", &b) != 1)
			return 0;
		out[i] = (unsigned char)b;
	}
	return 1;
}

static void to_hex(const unsigned char *in, size_t n, char *out)
{
	for (size_t i = 0; i < n; i++)
		sprintf(out + 2 * i, "%02x", in[i]);
	out[2 * n] = '\0';
}

static int leading_zero_bits(const unsigned char *id)
{
	int bits = 0;
	for (int i = 0; i < 32; i++) {
		if (id[i] == 0) {
			bits += 8;
			continue;
		}
		for (int b = 7; b >= 0; b--) {
			if (id[i] & (1 << b))
				return bits;
			bits++;
		}
	}
	return bits;
}

/* parse a raw JSON array-of-arrays of strings: [["k","v",...],...] into
 * the event's tags. Minimal by design: strings with \" and \\ escapes,
 * no other JSON. */
static int parse_raw_tags(struct NostrEvent *ev, const char *json)
{
	const char *p = json;
	while (*p == ' ' || *p == '\n') p++;
	if (*p++ != '[') return 0;
	for (;;) {
		while (*p == ' ' || *p == '\n' || *p == ',') p++;
		if (*p == ']') return 1;
		if (*p++ != '[') return 0;
		struct NostrTag *t;
		if (ev->tags.num_tags >= NOSTR_MAX_TAGS) return 0;
		t = &ev->tags.tags[ev->tags.num_tags++];
		t->num_elems = 0;
		for (;;) {
			while (*p == ' ' || *p == '\n' || *p == ',') p++;
			if (*p == ']') { p++; break; }
			if (*p++ != '"') return 0;
			if (t->num_elems >= NOSTR_MAX_TAG_ELEMS) return 0;
			char *dst = t->elems[t->num_elems];
			size_t room = NOSTR_TAG_STR_LEN - 1, n = 0;
			while (*p && *p != '"') {
				char c = *p++;
				if (c == '\\') {
					char e = *p++;
					switch (e) {
					case '"': c = '"'; break;
					case '\\': c = '\\'; break;
					case 'n': c = '\n'; break;
					case 't': c = '\t'; break;
					default: return 0;
					}
				}
				if (n < room) dst[n++] = c;
			}
			if (*p++ != '"') return 0;
			dst[n] = '\0';
			t->num_elems++;
		}
	}
}

/* build + sign the event; when difficulty >= 0, grind a ["nonce","N"] tag
 * (nostril's shape) until the id has >= difficulty leading zero bits. */
static int build_and_sign(void *ctx, struct NostrKey *key,
                          struct cgnostr_args *a,
                          struct NostrTags *user_tags, int kind,
                          const char *content, struct NostrEvent *ev)
{
	long long nonce = 0;
	unsigned char nbuf[65536];
	for (;;) {
		ipfs_nostr_event_init(ev);
		ev->kind = kind;
		ipfs_nostr_event_set_content(ev, content ? content : "");
		ev->created_at = (uint64_t)(a->created_at >= 0 ? a->created_at
							    : (long long)time(NULL));
		memcpy(&ev->tags, user_tags, sizeof(ev->tags));
		if (a->difficulty >= 0) {
			char num[24];
			snprintf(num, sizeof(num), "%lld", nonce);
			if (!ipfs_nostr_tags_add_n(&ev->tags, 3, "nonce", num, ""))
				return 0;
		}
		memcpy(ev->pubkey, key->pubkey, 32);
		if (!ipfs_nostr_event_commit(ev, nbuf, sizeof(nbuf)))
			return 0;
		if (a->difficulty >= 0) {
			if (leading_zero_bits(ev->id) < a->difficulty) {
				nonce++;
				continue;
			}
			fprintf(stderr, "mined id with %d leading zero bits after %lld attempts\n",
				a->difficulty, nonce + 1);
		}
		return ipfs_nostr_event_sign(ctx, key, ev);
	}
}

int main(int argc, char **argv)
{
	struct cgnostr_args a = {
		.content = NULL, .sec_hex = NULL, .dm_pubkey = NULL,
		.giftwrap_pubkey = NULL, .created_at = -1, .kind = -1,
		.envelope = 0, .difficulty = -1, .mine_pubkey = 0,
	};
	static struct NostrTags user_tags; /* ~2MB — keep off the stack */
	ipfs_nostr_tags_init(&user_tags);
	int have_tags = 0;

	for (int i = 1; i < argc; i++) {
		const char *arg = argv[i];
		if (!strcmp(arg, "--content") && i + 1 < argc) {
			a.content = argv[++i];
		} else if (!strcmp(arg, "--sec") && i + 1 < argc) {
			a.sec_hex = argv[++i];
		} else if (!strcmp(arg, "--kind") && i + 1 < argc) {
			a.kind = atoi(argv[++i]);
		} else if (!strcmp(arg, "--created-at") && i + 1 < argc) {
			a.created_at = atoll(argv[++i]);
		} else if (!strcmp(arg, "--envelope")) {
			a.envelope = 1;
		} else if (!strcmp(arg, "--pow") && i + 1 < argc) {
			a.difficulty = atoi(argv[++i]);
			if (a.difficulty < 0 || a.difficulty > 256) {
				fprintf(stderr, "error: --pow out of range\n");
				return 1;
			}
		} else if (!strcmp(arg, "--mine-pubkey")) {
			a.mine_pubkey = 1;
		} else if (!strcmp(arg, "--dm") && i + 1 < argc) {
			a.dm_pubkey = argv[++i];
		} else if (!strcmp(arg, "--giftwrap-to") && i + 1 < argc) {
			a.giftwrap_pubkey = argv[++i];
		} else if (!strcmp(arg, "--tag") && i + 2 < argc) {
			if (!ipfs_nostr_tags_add(&user_tags, argv[i + 1], argv[i + 2])) {
				fprintf(stderr, "error: could not add tag\n");
				return 1;
			}
			i += 2;
			have_tags = 1;
		} else if (!strcmp(arg, "--tagn") && i + 1 < argc) {
			int n = atoi(argv[++i]);
			if (n < 0 || i + n >= argc) {
				fprintf(stderr, "error: --tagn expects N elements\n");
				return 1;
			}
			if (user_tags.num_tags >= NOSTR_MAX_TAGS) return 1;
			struct NostrTag *t = &user_tags.tags[user_tags.num_tags++];
			t->num_elems = 0;
			for (int j = 0; j < n; j++) {
				if (t->num_elems >= NOSTR_MAX_TAG_ELEMS) return 1;
				snprintf(t->elems[t->num_elems], NOSTR_TAG_STR_LEN, "%s", argv[++i]);
				t->num_elems++;
			}
			have_tags = 1;
		} else if (!strcmp(arg, "--tags") && i + 1 < argc) {
			struct NostrEvent *scratch = (struct NostrEvent*)calloc(1, sizeof(*scratch));
			if (scratch == NULL) {
				fprintf(stderr, "error: out of memory\n");
				return 1;
			}
			ipfs_nostr_event_init(scratch);
			if (!parse_raw_tags(scratch, argv[++i])) {
				fprintf(stderr, "error: could not parse --tags JSON\n");
				free(scratch);
				return 1;
			}
			memcpy(&user_tags, &scratch->tags, sizeof(user_tags));
			free(scratch);
			have_tags = 1;
		} else if (!strcmp(arg, "-e") && i + 1 < argc) {
			ipfs_nostr_tags_add(&user_tags, "e", argv[++i]); have_tags = 1;
		} else if (!strcmp(arg, "-p") && i + 1 < argc) {
			ipfs_nostr_tags_add(&user_tags, "p", argv[++i]); have_tags = 1;
		} else if (!strcmp(arg, "-t") && i + 1 < argc) {
			ipfs_nostr_tags_add(&user_tags, "t", argv[++i]); have_tags = 1;
		} else if (!strcmp(arg, "--version")) {
			printf("c-gnostr %s\n", C_IPFS_VERSION);
			return 0;
		} else if (!strcmp(arg, "--help") || !strcmp(arg, "-h")) {
			usage(stdout);
			return 0;
		} else {
			fprintf(stderr, "error: unknown or incomplete option '%s'\n", arg);
			usage(stderr);
			return 1;
		}
	}
	(void)have_tags;

	void *ctx = ipfs_nostr_context_new();
	if (!ctx) {
		fprintf(stderr, "error: secp256k1 context\n");
		return 1;
	}

	/* key: --sec, or mine, or random */
	struct NostrKey key;
	if (a.sec_hex) {
		if (!ipfs_nostr_key_from_hex(ctx, a.sec_hex, &key)) {
			fprintf(stderr, "error: invalid --sec (expected 64 hex chars)\n");
			return 1;
		}
	} else {
		unsigned char sec[32];
		secp256k1_context *sctx = (secp256k1_context *)ctx;
		uint64_t attempts = 0;
		for (;;) {
			if (!fill_random(sec, sizeof(sec)) ||
			    !secp256k1_ec_seckey_verify(sctx, sec)) {
				continue;
			}
			if (!a.mine_pubkey || a.difficulty < 0)
				break;
			secp256k1_keypair kp;
			secp256k1_xonly_pubkey xo;
			unsigned char pub[32];
			if (!secp256k1_keypair_create(sctx, &kp, sec) ||
			    !secp256k1_keypair_xonly_pub(sctx, &xo, NULL, &kp))
				continue;
			secp256k1_xonly_pubkey_serialize(sctx, pub, &xo);
			attempts++;
			if (leading_zero_bits(pub) >= a.difficulty) {
				fprintf(stderr, "mined pubkey with %d leading zero bits after %llu attempts\n",
					a.difficulty, (unsigned long long)attempts);
				break;
			}
		}
		memcpy(key.seckey, sec, 32);
		secp256k1_keypair kp;
		secp256k1_xonly_pubkey xo;
		secp256k1_keypair_create(sctx, &kp, key.seckey);
		secp256k1_keypair_xonly_pub(sctx, &xo, NULL, &kp);
		secp256k1_xonly_pubkey_serialize(sctx, key.pubkey, &xo);
		if (a.mine_pubkey) {
			char sech[65], pubh[65];
			to_hex(key.seckey, 32, sech);
			to_hex(key.pubkey, 32, pubh);
			printf("sec: %s\npub: %s\n", sech, pubh);
			return 0;
		}
	}

	int kind = a.kind >= 0 ? a.kind : NOSTR_KIND_TEXT_NOTE;
	const char *content = a.content;
	char *encrypted = NULL;

	if (a.dm_pubkey) {
		unsigned char to[32];
		if (!hex32(a.dm_pubkey, to)) {
			fprintf(stderr, "error: --dm expects a 64-hex pubkey\n");
			return 1;
		}
		if (!content) {
			fprintf(stderr, "error: --dm requires --content\n");
			return 1;
		}
		if (!ipfs_nostr_nip04_encrypt(ctx, key.seckey, to, content, &encrypted)) {
			fprintf(stderr, "error: dm encryption failed\n");
			return 1;
		}
		content = encrypted;
		if (a.kind < 0)
			kind = NOSTR_KIND_ENCRYPTED_DM;
		if (!ipfs_nostr_tags_add(&user_tags, "p", a.dm_pubkey)) {
			fprintf(stderr, "error: could not add p tag\n");
			return 1;
		}
	}

	if (!a.dm_pubkey && !content) {
		fprintf(stderr, "error: --content required\n");
		usage(stderr);
		return 1;
	}

	if (a.giftwrap_pubkey) {
		unsigned char to[32];
		if (!hex32(a.giftwrap_pubkey, to)) {
			fprintf(stderr, "error: --giftwrap-to expects a 64-hex pubkey\n");
			return 1;
		}
		static struct NostrEvent rumor;
		ipfs_nostr_event_init(&rumor);
		rumor.kind = kind;
		rumor.created_at = (uint64_t)(a.created_at >= 0 ? a.created_at
							      : (long long)time(NULL));
		ipfs_nostr_event_set_content(&rumor, content ? content : "");
		memcpy(&rumor.tags, &user_tags, sizeof(user_tags));
		char wrap_json[65536];
		unsigned char wrap_sec[32];
		if (!ipfs_nostr_giftwrap(ctx, &key, to, &rumor,
					 wrap_json, sizeof(wrap_json), wrap_sec)) {
			fprintf(stderr, "error: giftwrap failed\n");
			return 1;
		}
		char wrap_sech[65];
		to_hex(wrap_sec, 32, wrap_sech);
		fprintf(stderr, "giftwrap_sec %s\n", wrap_sech);
		if (a.envelope) {
			printf("[\"EVENT\",%s]\n", wrap_json);
		} else {
			printf("%s\n", wrap_json);
		}
		return 0;
	}

	static struct NostrEvent ev;
	if (!build_and_sign(ctx, &key, &a, &user_tags, kind, content, &ev)) {
		fprintf(stderr, "error: event build/sign failed\n");
		return 1;
	}

	char json[65536];
	int n = a.envelope
		? ipfs_nostr_event_to_envelope_json(&ev, json, sizeof(json))
		: ipfs_nostr_event_to_json(&ev, json, sizeof(json));
	if (!n) {
		fprintf(stderr, "error: serialize failed\n");
		return 1;
	}
	printf("%s\n", json);
	free(encrypted);
	return 0;
}
