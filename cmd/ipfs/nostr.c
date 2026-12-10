#include "ipfs/repo/init.h"
#include <sys/stat.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <secp256k1.h>
#include <secp256k1_schnorrsig.h>
#include <curl/curl.h>

#include "ipfs/cmd/ipfs/nostr.h"
#include "ipfs/core/ipfs_node.h"
#include "ipfs/core/http_request.h"
#include "ipfs/importer/exporter.h"
#include "ipfs/crypto/security.h"
#include "ipfs/nostr/crawl.h"
#include "ipfs/nostr/event.h"
#include "ipfs/nostr/git.h"
#include "ipfs/nostr/kind.h"
#include "ipfs/nostr/pip.h"
#include "ipfs/nostr/nostr_client.h"
#include "ipfs/nostr/negentropy.h"
#include "ipfs/nostr/store.h"
#include "ipfs/nostr/nip04.h"
#include "ipfs/nostr/nip44.h"
#include "ipfs/rbsr.h"
#include "ipfs/crypto/hex.h"
#include "ipfs/crypto/sha256.h"

/* c-libp2p v2 logger: this module's -I order resolves
 * libp2p/utils/logger.h to the LEGACY stack's header, so declare the one
 * v2 entry point used here (defined in c-libp2p/v2/src/utils/logger.c). */
void libp2p_v2_logger_set_stream(void* stream);

struct sync_download_state {
    FILE *fp;
    struct sha256_ctx sha_ctx;
    size_t total;
};

static size_t sync_download_cb(void *ptr, size_t size, size_t nmemb, void *userdata) {
    struct sync_download_state *st = (struct sync_download_state *)userdata;
    size_t written = fwrite(ptr, size, nmemb, st->fp);
    sha256_update(&st->sha_ctx, (const unsigned char *)ptr, written * size);
    st->total += written * size;
    return written;
}


static const char *get_arg(int argc, char **argv, const char *key);

/* Resolve --sha256 <hex> or --hash <file-or-string> into out_hex (65).
 * --hash: a readable file hashes its bytes (streamed); anything else
 * hashes the argument's UTF-8 bytes. --sha256 wins when both are given.
 * Returns 1 with out_hex filled, 0 when neither flag is present or the
 * input is invalid. */
static int nostr_resolve_hash_arg(int argc, char** argv, char out_hex[65]) {
    const char *hex = get_arg(argc, argv, "--sha256");
    if (hex != NULL) {
        if (!ipfs_validate_hex_string(hex, 64))
            return 0;
        memcpy(out_hex, hex, 64);
        out_hex[64] = '\0';
        return 1;
    }
    const char *src = get_arg(argc, argv, "--hash");
    if (src == NULL)
        return 0;
    struct sha256_ctx ctx;
    sha256_init(&ctx);
    FILE *f = fopen(src, "rb");
    if (f != NULL) {
        unsigned char buf[65536];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
            sha256_update(&ctx, buf, n);
        fclose(f);
    } else {
        sha256_update(&ctx, (const unsigned char *)src, strlen(src));
    }
    struct sha256 digest;
    sha256_done(&ctx, &digest);
    hex_encode(digest.u.u8, 32, out_hex, 65);
    out_hex[64] = '\0';
    return 1;
}

static void print_nostr_help(FILE *out) {
    fprintf(out, "USAGE:\n");
    fprintf(out, "  ipfs nostr <subcommand> [options]\n\n");
    fprintf(out, "SUBCOMMANDS:\n");
    fprintf(out, "  note --content <text> [--kind <n>] [--tag k=v]...\n");
    fprintf(out, "       [--relay <wss://...>]...              Publish a text note (kind 1)\n");
    fprintf(out, "  publish --cid <cid> [--content <text>] [--relay <wss://...>]\n");
    fprintf(out, "                                            Publish IPFS content (kind 1064)\n");
    fprintf(out, "  provider --cid <cid> [--addr <multiaddr>] Announce provider record (kind 1065)\n");
    fprintf(out, "  pin-request --cid <cid> [--relay <url>]   Request remote pin (kind 1066)\n");
    fprintf(out, "  pin-confirm --cid <cid> --request <id>    Confirm remote pin (kind 1067)\n");
    fprintf(out, "  manifest --cid <cid> --size <n> --sha256 <h>|--hash <file|str>\n");
    fprintf(out, "                                            PIP manifest (kind 39078)\n");
    fprintf(out, "            [--path <name>] [--encoding <e>]\n");
    fprintf(out, "  attest --manifest <id> --sha256 <h> --cid <c> PIP attestation (kind 39080)\n");
    fprintf(out, "  sync --cid <cid> [--sha256 <h>]           Fetch CID via gateway and verify\n");
    fprintf(out, "       [--gateway <url>] [--output <path>]\n");
    fprintf(out, "  repo --id <id> --name <name> (--cid <cid>|--clone <url>)\n");
    fprintf(out, "       [--web <url>] [--description <text>] [--euc <commit>]\n");
    fprintf(out, "       [--maintainer <pubkey>] [--topic <t>] [--relay <wss://...>]...\n");
    fprintf(out, "                                            Announce git repo (kind 30617); --relay both\n");
    fprintf(out, "                                            tags the event and publishes to that relay\n");
    fprintf(out, "  state --repo <pubkey:id> [--refs <file>] [--raw-refs]  Publish repo state (RBSR, optionally hybrid raw refs)\n");
    fprintf(out, "  grasp --relay <url> [--relay <url>...]    Publish grasp relay list (kind 10317)\n");
    fprintf(out, "  verify --event <json>                     Weak-verify event signature\n");
    fprintf(out, "  status --event <id> --status <s>          Set status: open/merged/closed/draft\n");
    fprintf(out, "  test                                      Self-test signing + verification\n");
    fprintf(out, "  patch --repo <pubkey:id> --subject <s>    Publish a git patch (kind 1617)\n");
    fprintf(out, "          --body <text> [--euc <commit>] [--participant <pubkey>]\n");
    fprintf(out, "  issue --repo <pubkey:id> --subject <s>    Publish an issue (kind 1621)\n");
    fprintf(out, "          --body <text> [--participant <pubkey>]\n");
    fprintf(out, "  req [--author <hex>] [--kind <n>]... [--since <ts>] [--search <t>] [--limit <n>]\n");
    fprintf(out, "          [--relay <url>]...       Stream events (NIP-01 REQ) until EOSE;\n");
    fprintf(out, "                                   one event JSON per line on stdout\n");
    fprintf(out, "  negsync --relay <url> [--kind <n>]... [--author <hex>] [--since <ts>]\n");
    fprintf(out, "                                   Negentropy sync with the relay:\n");
    fprintf(out, "                                   fetch missing events, push surplus\n");
    fprintf(out, "  store-export [--output <car>] [--publish] [--relay <url>]...\n");
    fprintf(out, "                                   CAR-export the event store; print\n");
    fprintf(out, "                                   root CID, optionally announce (1064)\n");
    fprintf(out, "  store-import --car <path>      Import a store CAR (validates events,\n");
    fprintf(out, "                                   atomic replace of events.jsonl)\n");
    fprintf(out, "  dm send --to <hex pubkey> (--text <msg>|--file <path>)\n");
    fprintf(out, "          [--kind 4|44] [--relay <url>]...\n");
    fprintf(out, "                                   Encrypted DM (NIP-04 default; 44 =\n");
    fprintf(out, "                                   NIP-44); signed JSON on stdout, then\n");
    fprintf(out, "                                   published to each --relay\n");
    fprintf(out, "  dm recv [--with <hex pubkey>] [--limit <n>] [--relay <url>]...\n");
    fprintf(out, "                                   Fetch + decrypt DMs addressed to this\n");
    fprintf(out, "                                   identity (kinds 4 + 44): one\n");
    fprintf(out, "                                   \"<sender-pubkey> <kind> <plaintext>\"\n");
    fprintf(out, "                                   line per decrypted DM on stdout;\n");
    fprintf(out, "                                   --raw prints verbatim bodies\n");
    fprintf(out, "                                   (scripts/nostr-logpipe.sh reassembly)\n");
    fprintf(out, "  crawl [--relays <file>] [--shitlist <file>] [--workers N]\n");
    fprintf(out, "        [--timeout <ms>] [--limit N] [--discover] [--no-ingest]\n");
    fprintf(out, "        [--seeder <src>]... [--offline|--online] [--max-active-relays N]\n");
    fprintf(out, "        [--report] [--export] [--publish] [--relay <url>]...\n");
    fprintf(out, "                                   Harvest NIP-11 docs into the LMDB\n");
    fprintf(out, "                                   catalog (embedded 57 seeds + repo\n");
    fprintf(out, "                                   nostr/relays.yaml + --seeder sources +\n");
    fprintf(out, "                                   online lists + prior catalog;\n");
    fprintf(out, "                                   --offline skips online lists);\n");
    fprintf(out, "                                   --seeder accepts a local file, an\n");
    fprintf(out, "                                   http(s) relays.json/relays.yaml URL,\n");
    fprintf(out, "                                   a ws(s) relay (REQ kinds 10002/30166/\n");
    fprintf(out, "                                   10166), or /ipfs/<cid>[/relays.json] /\n");
    fprintf(out, "                                   /ipns/<id>/relays.json (daemon API);\n");
    fprintf(out, "                                   --discover streams per-relay REQ on up\n");
    fprintf(out, "                                   to --max-active-relays (default 50),\n");
    fprintf(out, "                                   probes new relays and ingests events\n");
    fprintf(out, "                                   into the local store; --no-ingest skips\n");
    fprintf(out, "                                   the event store;\n");
    fprintf(out, "                                   --report prints the scored catalog\n");
    fprintf(out, "                                   (uptime %% / latency / events); --export\n");
    fprintf(out, "                                   renders the directory (relays.json +\n");
    fprintf(out, "                                   relays.yaml + index.html), imports it,\n");
    fprintf(out, "                                   writes nostr/relay-directory.car;\n");
    fprintf(out, "                                   --publish also points /ipns/self at the\n");
    fprintf(out, "                                   root and signs+publishes a NIP-65 kind\n");
    fprintf(out, "                                   10002 seed list to --relay (default\n");
    fprintf(out, "                                   wss://offchain.pub)\n");
    fprintf(out, "  asmap [--prefix-map <csv>] [--output <asmap.json>] [--raw <asmap.raw>]\n");
    fprintf(out, "        [--lookup <ip>]            Build the relay AS-diversity map from the\n");
    fprintf(out, "                                   crawl catalog + optional CIDR,ASN table\n");
    fprintf(out, "                                   (Bitcoin Core binary asmap.raw codec);\n");
    fprintf(out, "                                   --lookup prints an IP's ASN and exits\n");
    fprintf(out, "\nOPTIONS:\n");
    fprintf(out, "  --seckey <hex>    Use existing 32-byte secret key (instead of generating)\n");
}

static const char* get_arg(int argc, char** argv, const char *flag) {
    for (int i = 2; i < argc - 1; i++) {
        if (strcmp(argv[i], flag) == 0) {
            return argv[i + 1];
        }
    }
    return NULL;
}

static int has_flag(int argc, char** argv, const char *flag) {
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], flag) == 0) return 1;
    }
    return 0;
}

/* Publish the signed event JSON to every `--relay <url>` occurrence.
 * Returns the number of relays attempted (0 = none given). */
static int publish_to_relays(int argc, char** argv, const char *json) {
    int attempted = 0;
    for (int i = 2; i < argc - 1; i++) {
        if (strcmp(argv[i], "--relay") == 0) {
            attempted++;
            int pr = ipfs_nostr_relay_publish(argv[i + 1], json);
            fprintf(stderr, "%s: %s\n", argv[i + 1], pr == 0 ? "published (relay OK)" :
                    pr == 1 ? "relay rejected the event" : "publish failed (connect/timeout)");
        }
    }
    return attempted;
}

/* `req` verb: one event JSON per line on stdout — composable with jq and
 * the release-ritual readback gates. */
static void req_print_event(const char *event_json, void *ctx) {
    (void)ctx;
    printf("%s\n", event_json);
}

/* Add every `--tag k=v` occurrence to the event (split on the first '='). */
static int add_cli_tags(int argc, char** argv, struct NostrEvent *ev) {
    for (int i = 2; i < argc - 1; i++) {
        if (strcmp(argv[i], "--tag") != 0) continue;
        const char *kv = argv[i + 1];
        const char *eq = strchr(kv, '=');
        if (!eq || eq == kv || !eq[1]) {
            fprintf(stderr, "Error: --tag expects k=v (got '%s')\n", kv);
            return 0;
        }
        char key[128];
        size_t klen = (size_t)(eq - kv);
        if (klen >= sizeof(key)) {
            fprintf(stderr, "Error: --tag key too long\n");
            return 0;
        }
        memcpy(key, kv, klen);
        key[klen] = '\0';
        if (!ipfs_nostr_tags_add(&ev->tags, key, eq + 1)) {
            fprintf(stderr, "Error: failed to add tag '%s'\n", key);
            return 0;
        }
    }
    return 1;
}

/* Weak verify: extract id/pubkey/sig from JSON and check schnorr signature */
static int weak_verify_json(void *ctx, const char *json)
{
    const char *id_p = strstr(json, "\"id\":\"");
    const char *pk_p = strstr(json, "\"pubkey\":\"");
    const char *sig_p = strstr(json, "\"sig\":\"");
    if (!id_p || !pk_p || !sig_p) return 0;

    unsigned char id[32], pubkey[32], sig[64];
    if (!hex_decode(id_p + 6, 64, id, 32)) return 0;
    if (!hex_decode(pk_p + 10, 64, pubkey, 32)) return 0;
    if (!hex_decode(sig_p + 7, 128, sig, 64)) return 0;

    secp256k1_xonly_pubkey xonly;
    if (!secp256k1_xonly_pubkey_parse((secp256k1_context*)ctx, &xonly, pubkey)) return 0;
    return secp256k1_schnorrsig_verify((secp256k1_context*)ctx, sig, id, 32, &xonly);
}

/* ---- `dm recv` support ---------------------------------------------------
 * Extract a JSON string field ("key":"value") and unescape it in place
 * (\" \\ \n — enough for DM text; other escapes pass through verbatim). */
static int json_extract_string(const char *json, const char *key, char *out, size_t out_cap)
{
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":\"", key);
    const char *p = strstr(json, pat);
    if (!p) return 0;
    p += strlen(pat);
    size_t o = 0;
    while (*p && *p != '"' && o + 1 < out_cap) {
        if (*p == '\\' && p[1]) {
            if (p[1] == 'n') { out[o++] = '\n'; p += 2; continue; }
            out[o++] = p[1];
            p += 2;
            continue;
        }
        out[o++] = *p++;
    }
    out[o] = 0;
    return 1;
}

static int json_extract_int(const char *json, const char *key, int *out)
{
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":", key);
    const char *p = strstr(json, pat);
    if (!p) return 0;
    p += strlen(pat);
    *out = atoi(p);
    return 1;
}

struct DmRecvCtx {
    void *secp;
    const unsigned char *seckey;
    const unsigned char *with; /* optional sender filter (32B) */
    const char *our_hex;       /* skip events not tagged p=<us> (relays often
                                * ignore the #p filter for kind 4) */
    int raw;                   /* verbatim plaintext (logpipe reassembly) */
    int ok;
    int fail;
};

/* One event JSON per call from ipfs_nostr_relay_query: decrypt and print. */
static void dm_recv_cb(const char *event_json, void *vctx)
{
    struct DmRecvCtx *rctx = (struct DmRecvCtx *)vctx;
    /* client-side p-tag gate: only events actually addressed to us */
    {
        char ptag_pat[80];
        snprintf(ptag_pat, sizeof(ptag_pat), "[\"p\",\"%s\"", rctx->our_hex);
        if (strstr(event_json, ptag_pat) == NULL)
            return;
    }
    char sender_hex[65] = {0};
    char content[60001] = {0};
    int kind = 0;
    if (!json_extract_string(event_json, "pubkey", sender_hex, sizeof(sender_hex)) ||
        !json_extract_string(event_json, "content", content, sizeof(content)) ||
        !json_extract_int(event_json, "kind", &kind))
        return;
    if (kind != 4 && kind != 44)
        return;
    unsigned char sender_pk[32];
    if (!hex_decode(sender_hex, 64, sender_pk, 32))
        return;
    if (rctx->with && memcmp(sender_pk, rctx->with, 32) != 0)
        return;

    char *plain = NULL;
    int ok = 0;
    if (kind == 4) {
        ok = ipfs_nostr_nip04_decrypt(rctx->secp, rctx->seckey, sender_pk, content, &plain);
    } else {
        static unsigned char decbuf[60000];
        unsigned char *dec = NULL;
        uint16_t dlen = 0;
        if (nip44_decrypt(rctx->secp, sender_pk, rctx->seckey,
                          content, (int)strlen(content),
                          decbuf, sizeof(decbuf), &dec, &dlen) == NIP44_OK && dec != NULL) {
            plain = (char*)malloc((size_t)dlen + 1);
            if (plain) {
                memcpy(plain, dec, dlen);
                plain[dlen] = 0;
                ok = 1;
            }
        }
    }
    if (ok && plain != NULL) {
        if (rctx->raw) {
            /* verbatim body (logpipe mode): newlines preserved, no sender
             * prefix — the caller reassembles the chunked payload */
            fputs(plain, stdout);
            if (plain[0] == 0 || plain[strlen(plain) - 1] != '\n')
                putchar('\n');
        } else {
            /* one logical line per DM: newlines in the body are escaped so
             * the output stays pipeable (one DM = one line for jq/log drains) */
            printf("%s %d ", sender_hex, kind);
            for (char *s = plain; *s; s++)
                putchar(*s == '\n' ? ' ' : *s);
            putchar('\n');
        }
        rctx->ok++;
    } else {
        fprintf(stderr, "undecryptable DM kind=%d from %s (content %zu chars)\n",
                kind, sender_hex, strlen(content));
        rctx->fail++;
    }
    if (plain) {
        ipfs_crypto_secure_wipe(plain, strlen(plain));
        free(plain);
    }
}

/* ---- negsync: negentropy set reconciliation against a relay ---- */

struct negsync_ctx {
	struct neg_state *st;
	unsigned char *have;
	size_t have_n, have_cap;
	unsigned char *need;
	size_t need_n, need_cap;
};

static void negsync_add(unsigned char **arr, size_t *n, size_t *cap,
                        const unsigned char id[32]) {
	if (*n == *cap) {
		size_t ncap = *cap == 0 ? 64 : *cap * 2;
		unsigned char *na = (unsigned char *)realloc(*arr, ncap * 32);
		if (na == NULL)
			return;
		*arr = na;
		*cap = ncap;
	}
	memcpy(*arr + *n * 32, id, 32);
	(*n)++;
}

static void negsync_have_cb(const unsigned char id[32], void *vctx) {
	struct negsync_ctx *ctx = (struct negsync_ctx *)vctx;
	negsync_add(&ctx->have, &ctx->have_n, &ctx->have_cap, id);
}

static void negsync_need_cb(const unsigned char id[32], void *vctx) {
	struct negsync_ctx *ctx = (struct negsync_ctx *)vctx;
	negsync_add(&ctx->need, &ctx->need_n, &ctx->need_cap, id);
}

static char *negsync_step(const char *their_hex, void *vctx) {
	struct negsync_ctx *ctx = (struct negsync_ctx *)vctx;
	size_t hlen = strlen(their_hex);
	size_t msglen = hlen / 2;
	unsigned char *msg = (unsigned char *)malloc(msglen == 0 ? 1 : msglen);
	if (msg == NULL)
		return NULL;
	if (hlen % 2 != 0 || (msglen > 0 && !hex_decode(their_hex, hlen, msg, msglen))) {
		free(msg);
		return NULL;
	}
	unsigned char *out = (unsigned char *)malloc(1 << 20);
	if (out == NULL) {
		free(msg);
		return NULL;
	}
	size_t olen = neg_reconcile(ctx->st, msg, msglen, out, 1 << 20,
	                            negsync_have_cb, negsync_need_cb, ctx);
	free(msg);
	if (olen == 0) {
		free(out);
		return NULL; /* complete (or engine overflow abort) */
	}
	char *hex = (char *)malloc(olen * 2 + 1);
	if (hex != NULL)
		hex_encode(out, olen, hex, olen * 2 + 1);
	free(out);
	return hex;
}

struct negsync_fetch_ctx {
	struct NostrStore *store;
	int *count;
};

static void negsync_fetch_cb(const char *event_json, void *vctx) {
	struct negsync_fetch_ctx *fc = (struct negsync_fetch_ctx *)vctx;
	if (ipfs_nostr_store_put(fc->store, event_json) == 1)
		(*fc->count)++;
}

struct negsync_push_ctx {
	const char *relay;
	int *count;
};

static int negsync_push_cb(const char *event_json, void *vctx) {
	struct negsync_push_ctx *pc = (struct negsync_push_ctx *)vctx;
	if (ipfs_nostr_relay_publish(pc->relay, event_json) == 0)
		(*pc->count)++;
	return 0;
}

int ipfs_cli_nostr_load_identity(void* ctx, const char* home,
                                 struct NostrKey* key, int* out_is_new)
{
    if (ctx == NULL || home == NULL || key == NULL)
        return 0;
    if (out_is_new != NULL)
        *out_is_new = 0;
    char identity_path[1200];
    snprintf(identity_path, sizeof(identity_path), "%s/nostr.key", home);
    char stored[80] = {0};
    FILE *kf = fopen(identity_path, "rb");
    int loaded = 0;
    if (kf != NULL) {
        if (fread(stored, 1, sizeof(stored) - 1, kf) > 0)
            loaded = ipfs_nostr_key_from_hex(ctx, stored, key);
        fclose(kf);
    }
    if (loaded)
        return 1;
    if (!ipfs_nostr_key_generate(ctx, key)) {
        fprintf(stderr, "Error: failed to generate key\n");
        return 0;
    }
    char hex_tmp[65];
    hex_encode(key->seckey, 32, hex_tmp, sizeof(hex_tmp));
    hex_tmp[64] = '\0';
    kf = fopen(identity_path, "wb");
    if (kf != NULL) {
        fchmod(fileno(kf), 0600);
        fwrite(hex_tmp, 1, 64, kf);
        fclose(kf);
        if (out_is_new != NULL)
            *out_is_new = 1;
    }
    ipfs_crypto_secure_wipe(hex_tmp, sizeof(hex_tmp));
    return 1;
}

/* Materialize a /ipfs/... or /ipns/... --seeder path into a temporary file
 * so crawl.c's file loader can parse it without pulling node headers into
 * the c-libnostr translation unit. Uses the running daemon's API when
 * available (bitswap + IPNS over the network), else the local blockstore. */
static char* nostr_seeder_ipfs_to_temp(struct IpfsNode* node, const char* src)
{
    char tmpl[] = "/tmp/c-ipfs-seeder-XXXXXX";
    int fd = mkstemp(tmpl);
    if (fd < 0)
        return NULL;
    FILE* out = fdopen(fd, "wb");
    if (out == NULL) {
        close(fd);
        unlink(tmpl);
        return NULL;
    }
    int ok = 0;
    /* /ipfs/<cid>[/path]: local blockstore first (exporter_walk_path takes
     * "<cid>[/path]" without the "/ipfs/" prefix); daemon API on miss so
     * remote blocks still come over bitswap. */
    if (strncmp(src, "/ipfs/", 6) == 0)
        ok = ipfs_exporter_cat_path(node, src + 6, out);
    if (!ok && node->mode == MODE_API_AVAILABLE) {
        freopen(tmpl, "wb", out);
        struct HttpRequest* req = ipfs_core_http_request_new();
        if (req != NULL) {
            req->command = "cat";
            req->arguments = libp2p_utils_vector_new(1);
            libp2p_utils_vector_add(req->arguments, (void*)src);
            char* data = NULL;
            size_t data_len = 0;
            if (ipfs_core_http_request_post(node, req, &data, &data_len, "", 0) &&
                (data != NULL || data_len == 0)) {
                ok = data_len == 0 || fwrite(data, 1, data_len, out) == data_len;
            }
            free(data);
            ipfs_core_http_request_free(req);
        }
    }
    if (fclose(out) != 0)
        ok = 0;
    if (!ok) {
        unlink(tmpl);
        return NULL;
    }
    return strdup(tmpl);
}

int ipfs_nostr(int argc, char** argv) {
    void *ctx;
    struct NostrKey key;
    /* struct NostrEvent embeds ~2MB of tags by value (256x16x512) — a
     * stack instance made every nostr call cost ~2.2MB of stack and a
     * nested call segfaulted on an 8MB main-thread stack (chkstk,
     * measured 2026-12-09). Heap-allocate (allocated below, once the
     * early exits are past); the FFI already heap-allocates. */
    struct NostrEvent *ev = NULL;
    char json_buf[65536];
    char seckey_hex[65];
    int ret = 0;

    if (argc < 3) {
        print_nostr_help(stderr);
        return 0;
    }

    ctx = ipfs_nostr_context_new();
    if (!ctx) {
        fprintf(stderr, "Error: failed to create secp256k1 context\n");
        return 0;
    }

    /* stdout carries the signed event JSON — a failed relay dial must not
     * corrupt the pipe (v2 logger defaults to stdout). */
    libp2p_v2_logger_set_stream(stderr);

    const char *seckey_arg = get_arg(argc, argv, "--seckey");
    int identity_is_new = 0;
    char identity_path[600] = {0};
    if (seckey_arg) {
        if (!ipfs_nostr_key_from_hex(ctx, seckey_arg, &key)) {
            fprintf(stderr, "Error: invalid --seckey (expected 64 hex chars)\n");
            ipfs_nostr_context_free(ctx);
            return 0;
        }
    } else {
        /* persistent identity: one nostr key per repo home, created on
         * first use — events from this node share a stable pubkey instead
         * of a fresh random identity per invocation */
        char *home = ipfs_repo_get_home_directory(argc, argv);
        if (!ipfs_cli_nostr_load_identity(ctx, home, &key, &identity_is_new)) {
            ipfs_nostr_context_free(ctx);
            return 0;
        }
        if (identity_is_new)
            snprintf(identity_path, sizeof(identity_path), "%s/nostr.key", home);
    }
    hex_encode(key.seckey, 32, seckey_hex, sizeof(seckey_hex));
    seckey_hex[64] = '\0';

    ev = (struct NostrEvent*)calloc(1, sizeof(*ev));
    if (ev == NULL) {
        fprintf(stderr, "Error: cannot allocate NostrEvent\n");
        return 0;
    }

    const char *subcmd = argv[2];

    if (strcmp(subcmd, "note") == 0) {
        const char *content = get_arg(argc, argv, "--content");
        if (!content) {
            fprintf(stderr, "Error: --content required\n");
            goto cleanup;
        }
        ipfs_nostr_event_init(ev);
        ev->kind = NOSTR_KIND_TEXT_NOTE;
        const char *kind_s = get_arg(argc, argv, "--kind");
        if (kind_s) {
            int k = atoi(kind_s);
            if (k < 0 || k > 65535) {
                fprintf(stderr, "Error: --kind out of range (0-65535)\n");
                goto cleanup;
            }
            ev->kind = k;
        }
        ipfs_nostr_event_set_content(ev, content);
        if (!add_cli_tags(argc, argv, ev)) goto cleanup;
        memcpy(ev->pubkey, key.pubkey, 32);
        unsigned char nbuf[4096];
        if (!ipfs_nostr_event_commit(ev, nbuf, sizeof(nbuf))) {
            fprintf(stderr, "Error: failed to commit event\n");
            goto cleanup;
        }
        if (!ipfs_nostr_event_sign(ctx, &key, ev)) {
            fprintf(stderr, "Error: failed to sign event\n");
            goto cleanup;
        }
        if (!ipfs_nostr_event_to_json(ev, json_buf, sizeof(json_buf))) {
            fprintf(stderr, "Error: failed to serialize event\n");
            goto cleanup;
        }
        printf("%s\n", json_buf);
        ret = 1;
        publish_to_relays(argc, argv, json_buf);
    }
    else if (strcmp(subcmd, "publish") == 0) {
        const char *cid = get_arg(argc, argv, "--cid");
        const char *content = get_arg(argc, argv, "--content");
        if (!cid) {
            fprintf(stderr, "Error: --cid required\n");
            goto cleanup;
        }
        if (!ipfs_validate_cid(cid)) {
            fprintf(stderr, "SECURITY ERROR: Invalid CID payload format.\n");
            goto cleanup;
        }
        if (!ipfs_nostr_event_make_ipfs_content(ctx, &key, cid, content, ev)) {
            fprintf(stderr, "Error: failed to create event\n");
            goto cleanup;
        }
        if (!ipfs_nostr_event_to_json(ev, json_buf, sizeof(json_buf))) {
            fprintf(stderr, "Error: failed to serialize event\n");
            goto cleanup;
        }
        printf("%s\n", json_buf);
        ret = 1;
        publish_to_relays(argc, argv, json_buf);
    }
    else if (strcmp(subcmd, "provider") == 0) {
        const char *cid = get_arg(argc, argv, "--cid");
        const char *addr = get_arg(argc, argv, "--addr");
        if (!cid) {
            fprintf(stderr, "Error: --cid required\n");
            goto cleanup;
        }
        if (!ipfs_validate_cid(cid)) {
            fprintf(stderr, "SECURITY ERROR: Invalid CID payload format.\n");
            goto cleanup;
        }
        if (!ipfs_nostr_event_make_ipfs_provider(ctx, &key, cid, addr, ev)) {
            fprintf(stderr, "Error: failed to create provider event\n");
            goto cleanup;
        }
        if (!ipfs_nostr_event_to_json(ev, json_buf, sizeof(json_buf))) {
            fprintf(stderr, "Error: failed to serialize event\n");
            goto cleanup;
        }
        printf("%s\n", json_buf);
        ret = 1;
    }
    else if (strcmp(subcmd, "pin-request") == 0) {
        const char *cid = get_arg(argc, argv, "--cid");
        const char *relay = get_arg(argc, argv, "--relay");
        if (!cid) {
            fprintf(stderr, "Error: --cid required\n");
            goto cleanup;
        }
        if (!ipfs_validate_cid(cid)) {
            fprintf(stderr, "SECURITY ERROR: Invalid CID payload format.\n");
            goto cleanup;
        }
        if (!ipfs_nostr_event_make_ipfs_pin_request(ctx, &key, cid, relay, ev)) {
            fprintf(stderr, "Error: failed to create pin-request event\n");
            goto cleanup;
        }
        if (!ipfs_nostr_event_to_json(ev, json_buf, sizeof(json_buf))) {
            fprintf(stderr, "Error: failed to serialize event\n");
            goto cleanup;
        }
        printf("%s\n", json_buf);
        ret = 1;
    }
    else if (strcmp(subcmd, "pin-confirm") == 0) {
        const char *cid = get_arg(argc, argv, "--cid");
        const char *request_id = get_arg(argc, argv, "--request");
        if (!cid) {
            fprintf(stderr, "Error: --cid required\n");
            goto cleanup;
        }
        if (!ipfs_validate_cid(cid)) {
            fprintf(stderr, "SECURITY ERROR: Invalid CID payload format.\n");
            goto cleanup;
        }
        if (!ipfs_nostr_event_make_ipfs_pin_confirm(ctx, &key, cid, request_id, ev)) {
            fprintf(stderr, "Error: failed to create pin-confirm event\n");
            goto cleanup;
        }
        if (!ipfs_nostr_event_to_json(ev, json_buf, sizeof(json_buf))) {
            fprintf(stderr, "Error: failed to serialize event\n");
            goto cleanup;
        }
        printf("%s\n", json_buf);
        ret = 1;
    }
    else if (strcmp(subcmd, "repo") == 0) {
        const char *id = get_arg(argc, argv, "--id");
        const char *name = get_arg(argc, argv, "--name");
        const char *cid = get_arg(argc, argv, "--cid");
        const char *euc = get_arg(argc, argv, "--euc");
        const char *clone = get_arg(argc, argv, "--clone");
        const char *web = get_arg(argc, argv, "--web");
        const char *desc = get_arg(argc, argv, "--description");
        if (!id || !name || (!cid && !clone)) {
            fprintf(stderr, "Error: --id, --name, and --cid (or --clone) required\n");
            goto cleanup;
        }
        if (cid && !ipfs_validate_cid(cid)) {
            fprintf(stderr, "SECURITY ERROR: Invalid CID payload format.\n");
            goto cleanup;
        }
        struct NostrGitRepo repo = {0};
        strncpy(repo.repo_id, id, sizeof(repo.repo_id) - 1);
        strncpy(repo.name, name, sizeof(repo.name) - 1);
        if (clone) {
            strncpy(repo.clone, clone, sizeof(repo.clone) - 1);
        } else {
            snprintf(repo.clone, sizeof(repo.clone), "ipfs://%s", cid);
        }
        if (web) strncpy(repo.web, web, sizeof(repo.web) - 1);
        if (desc) strncpy(repo.description, desc, sizeof(repo.description) - 1);
        if (euc) strncpy(repo.euc, euc, sizeof(repo.euc) - 1);
        for (int i = 2; i < argc - 1 && repo.num_relays < 4; i++) {
            if (strcmp(argv[i], "--relay") == 0) {
                strncpy(repo.relays[repo.num_relays++], argv[i + 1], 511);
            }
        }
        for (int i = 2; i < argc - 1 && repo.num_maintainers < 8; i++) {
            if (strcmp(argv[i], "--maintainer") == 0) {
                strncpy(repo.maintainers[repo.num_maintainers++], argv[i + 1], 64);
            }
        }
        for (int i = 2; i < argc - 1 && repo.num_topics < 8; i++) {
            if (strcmp(argv[i], "--topic") == 0) {
                strncpy(repo.topics[repo.num_topics++], argv[i + 1], 63);
            }
        }
        if (!ipfs_nostr_git_repo_announce(ctx, &key, &repo, ev)) {
            fprintf(stderr, "Error: failed to create repo event\n");
            goto cleanup;
        }
        if (!ipfs_nostr_event_to_json(ev, json_buf, sizeof(json_buf))) {
            fprintf(stderr, "Error: failed to serialize event\n");
            goto cleanup;
        }
        printf("%s\n", json_buf);
        ret = 1;
        publish_to_relays(argc, argv, json_buf);
    }
    else if (strcmp(subcmd, "state") == 0) {
        int raw_refs_requested = 0;
        const char *repo = get_arg(argc, argv, "--repo");
        const char *refs_file = get_arg(argc, argv, "--refs");
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--raw-refs") == 0) {
                raw_refs_requested = 1;
                break;
            }
        }
        if (!repo) {
            fprintf(stderr, "Error: --repo required\n");
            goto cleanup;
        }
        const char *colon = strchr(repo, ':');
        if (!colon || (colon - repo) != 64) {
            fprintf(stderr, "Error: --repo must be <64-char-pubkey>:<repo_id>\n");
            goto cleanup;
        }
        char repo_pubkey[65];
        char repo_id[128];
        memcpy(repo_pubkey, repo, 64);
        repo_pubkey[64] = '\0';
        strncpy(repo_id, colon + 1, sizeof(repo_id) - 1);

        char rbsr_json[4096] = "{}";
        char raw_refs_json[8192] = "{}";
        int raw_refs_count = 0;
        if (refs_file && raw_refs_requested) {
            FILE *rawfp = fopen(refs_file, "r");
            if (!rawfp) {
                fprintf(stderr, "Error: cannot open %s\n", refs_file);
                goto cleanup;
            }
            char line[512];
            raw_refs_json[0] = '{';
            raw_refs_json[1] = '\0';
            size_t pos = 1;
            while (fgets(line, sizeof(line), rawfp)) {
                char refname[256];
                char hashhex[128];
                if (sscanf(line, "%255s %127s", refname, hashhex) != 2) {
                    continue;
                }
                if (raw_refs_count++) {
                    raw_refs_json[pos++] = ',';
                    raw_refs_json[pos] = '\0';
                }
                raw_refs_json[pos++] = '"';
                for (char *p = refname; *p && pos + 2 < sizeof(raw_refs_json); p++) {
                    if (*p == '"' || *p == '\\') {
                        raw_refs_json[pos++] = '\\';
                    }
                    raw_refs_json[pos++] = *p;
                }
                raw_refs_json[pos++] = '"';
                raw_refs_json[pos++] = ':';
                raw_refs_json[pos++] = '"';
                for (char *p = hashhex; *p && pos + 2 < sizeof(raw_refs_json); p++) {
                    if (*p == '"' || *p == '\\') {
                        raw_refs_json[pos++] = '\\';
                    }
                    raw_refs_json[pos++] = *p;
                }
                raw_refs_json[pos++] = '"';
                raw_refs_json[pos] = '\0';
            }
            fclose(rawfp);
            raw_refs_json[pos++] = '}';
            raw_refs_json[pos] = '\0';
        }
        if (refs_file) {
            FILE *fp = fopen(refs_file, "r");
            if (!fp) {
                fprintf(stderr, "Error: cannot open %s\n", refs_file);
                goto cleanup;
            }
            struct RbsrSet set;
            rbsr_set_init(&set);
            char line[512];
            while (fgets(line, sizeof(line), fp)) {
                char refname[256];
                char hashhex[128];
                if (sscanf(line, "%255s %127s", refname, hashhex) == 2) {
                    uint64_t hash = 0;
                    size_t hexlen = strlen(hashhex);
                    if (hexlen >= 16) {
                        /* Take first 16 hex chars as 64-bit hash */
                        char tmp[17];
                        memcpy(tmp, hashhex, 16);
                        tmp[16] = '\0';
                        unsigned char bytes[8];
                        if (hex_decode(tmp, 16, bytes, 8)) {
                            for (int i = 0; i < 8; i++) {
                                hash = (hash << 8) | bytes[i];
                            }
                        }
                    }
                    rbsr_set_add(&set, refname, hash);
                }
            }
            fclose(fp);
            rbsr_set_sort(&set);
            struct RbsrFingerprint fp_root = rbsr_fingerprint(&set, 0, UINT64_MAX);
            snprintf(rbsr_json, sizeof(rbsr_json),
                     "{\"rbsr\":{\"count\":%zu,\"xor_sum\":\"%016llx\"}}",
                     fp_root.count, (unsigned long long)fp_root.xor_sum);
            rbsr_set_free(&set);
        }

        if (!ipfs_nostr_git_state_publish(ctx, &key, repo_pubkey, repo_id, rbsr_json, raw_refs_requested ? raw_refs_json : NULL, ev)) {
            fprintf(stderr, "Error: failed to create state event\n");
            goto cleanup;
        }
        if (!ipfs_nostr_event_to_json(ev, json_buf, sizeof(json_buf))) {
            fprintf(stderr, "Error: failed to serialize event\n");
            goto cleanup;
        }
        printf("%s\n", json_buf);
        ret = 1;
        publish_to_relays(argc, argv, json_buf);
    }
    else if (strcmp(subcmd, "grasp") == 0) {
        const char *relays[4];
        int num_relays = 0;
        for (int i = 2; i < argc - 1 && num_relays < 4; i++) {
            if (strcmp(argv[i], "--relay") == 0) {
                relays[num_relays++] = argv[i + 1];
            }
        }
        if (num_relays == 0) {
            fprintf(stderr, "Error: at least one --relay required\n");
            goto cleanup;
        }
        if (!ipfs_nostr_git_grasp_publish(ctx, &key, relays, num_relays, ev)) {
            fprintf(stderr, "Error: failed to create grasp event\n");
            goto cleanup;
        }
        if (!ipfs_nostr_event_to_json(ev, json_buf, sizeof(json_buf))) {
            fprintf(stderr, "Error: failed to serialize event\n");
            goto cleanup;
        }
        printf("%s\n", json_buf);
        ret = 1;
    }
    else if (strcmp(subcmd, "req") == 0) {
        /* Dogfooded NIP-01 readback: stream events for a filter until EOSE.
         * Replaces third-party readers (the nak darwin binary silently
         * returned zero events and nearly got a healthy relay blamed). */
        char filter[2048];
        size_t flen = 0;
        int have = 0;
        flen += snprintf(filter + flen, sizeof(filter) - flen, "{");
        const char *author = get_arg(argc, argv, "--author");
        if (author != NULL) {
            flen += snprintf(filter + flen, sizeof(filter) - flen,
                             "%s\"authors\":[\"%s\"]", have ? "," : "", author);
            have = 1;
        }
        char kinds[128];
        size_t klen = 0;
        int nkinds = 0;
        for (int i = 2; i < argc - 1 && nkinds < 16; i++) {
            if (strcmp(argv[i], "--kind") == 0) {
                klen += snprintf(kinds + klen, sizeof(kinds) - klen,
                                 "%s%s", nkinds ? "," : "", argv[i + 1]);
                nkinds++;
            }
        }
        if (nkinds > 0) {
            flen += snprintf(filter + flen, sizeof(filter) - flen,
                             "%s\"kinds\":[%s]", have ? "," : "", kinds);
            have = 1;
        }
        const char *since = get_arg(argc, argv, "--since");
        if (since != NULL) {
            flen += snprintf(filter + flen, sizeof(filter) - flen,
                             "%s\"since\":%s", have ? "," : "", since);
            have = 1;
        }
        const char *search = get_arg(argc, argv, "--search");
        if (search != NULL) {
            flen += snprintf(filter + flen, sizeof(filter) - flen,
                             "%s\"search\":\"%s\"", have ? "," : "", search);
            have = 1;
        }
        const char *limit = get_arg(argc, argv, "--limit");
        snprintf(filter + flen, sizeof(filter) - flen, "%s\"limit\":%s}",
                 have ? "," : "", limit != NULL ? limit : "10");

        const char *req_relays[4];
        int nreq = 0;
        for (int i = 2; i < argc - 1 && nreq < 4; i++) {
            if (strcmp(argv[i], "--relay") == 0)
                req_relays[nreq++] = argv[i + 1];
        }
        if (nreq == 0)
            req_relays[nreq++] = "wss://offchain.pub";

        int queried = 0;
        for (int r = 0; r < nreq; r++) {
            int got = ipfs_nostr_relay_query(req_relays[r], filter, req_print_event, NULL);
            if (got < 0) {
                fprintf(stderr, "%s: query failed (connect/timeout)\n", req_relays[r]);
                continue;
            }
            fprintf(stderr, "%s: %d event(s)\n", req_relays[r], got);
            queried++;
        }
        ret = queried > 0 ? 1 : 0;
    }
    else if (strcmp(subcmd, "negsync") == 0) {
        /* Negentropy sync against a relay (strfry protocol): fetch events
         * the relay has that we lack, push the reverse. */
        const char *relays[4];
        int nrelays = 0;
        for (int i = 2; i < argc - 1 && nrelays < 4; i++) {
            if (strcmp(argv[i], "--relay") == 0)
                relays[nrelays++] = argv[i + 1];
        }
        if (nrelays == 0) {
            fprintf(stderr, "Error: negsync requires --relay <url>\n");
            ret = 0;
        } else {
            const char *author = get_arg(argc, argv, "--author");
            const char *since = get_arg(argc, argv, "--since");
            char filter[2048];
            size_t flen = 0;
            int have_f = 0;
            flen += snprintf(filter + flen, sizeof(filter) - flen, "{");
            if (author != NULL) {
                flen += snprintf(filter + flen, sizeof(filter) - flen,
                                 "%s\"authors\":[\"%s\"]", have_f ? "," : "", author);
                have_f = 1;
            }
            char kinds[128];
            size_t klen = 0;
            int nkinds = 0;
            int lkinds[16];
            for (int i = 2; i < argc - 1 && nkinds < 16; i++) {
                if (strcmp(argv[i], "--kind") == 0) {
                    klen += snprintf(kinds + klen, sizeof(kinds) - klen,
                                     "%s%s", nkinds ? "," : "", argv[i + 1]);
                    lkinds[nkinds++] = atoi(argv[i + 1]);
                }
            }
            if (nkinds > 0) {
                flen += snprintf(filter + flen, sizeof(filter) - flen,
                                 "%s\"kinds\":[%s]", have_f ? "," : "", kinds);
                have_f = 1;
            }
            if (since != NULL) {
                flen += snprintf(filter + flen, sizeof(filter) - flen,
                                 "%s\"since\":%s", have_f ? "," : "", since);
                have_f = 1;
            }
            snprintf(filter + flen, sizeof(filter) - flen, "}");

            char *home = ipfs_repo_get_home_directory(argc, argv);
            struct NostrStore *store = ipfs_nostr_store_open(home);
            if (store == NULL) {
                fprintf(stderr, "Error: cannot open nostr store in %s\n", home);
                ret = 0;
            } else {
                struct NostrFilter nf;
                memset(&nf, 0, sizeof(nf));
                nf.authors = author ? &author : NULL;
                nf.num_authors = author ? 1 : 0;
                nf.kinds = lkinds;
                nf.num_kinds = nkinds;
                nf.since = since ? atoll(since) : 0;
                struct nostr_rec *recs = NULL;
                size_t nrecs = 0;
                if (!ipfs_nostr_store_collect(store, &nf, &recs, &nrecs)) {
                    fprintf(stderr, "Error: local collect failed\n");
                    ipfs_nostr_store_free(store);
                    ret = 0;
                } else {
                    struct neg_state st;
                    neg_state_init(&st, recs, nrecs); /* takes ownership */
                    unsigned char *initial = (unsigned char *)malloc(1 << 20);
                    size_t ilen = initial ? neg_build_initial(&st, initial, 1 << 20) : 0;
                    char *ihex = NULL;
                    if (ilen > 0) {
                        ihex = (char *)malloc(ilen * 2 + 1);
                        if (ihex != NULL)
                            hex_encode(initial, ilen, ihex, ilen * 2 + 1);
                    }
                    free(initial);
                    if (ihex == NULL) {
                        fprintf(stderr, "Error: neg_build_initial failed\n");
                        neg_state_free(&st);
                        ret = 0;
                    } else {
                        struct negsync_ctx ctx;
                        memset(&ctx, 0, sizeof(ctx));
                        ctx.st = &st;
                        int rc = ipfs_nostr_relay_neg_sync(relays[0], filter, ihex,
                                                           negsync_step, &ctx);
                        free(ihex);
                        if (rc != 0) {
                            fprintf(stderr, "negsync: exchange failed (rc=%d)\n", rc);
                            ret = 0;
                        } else {
                            int fetched = 0, pushed = 0;
                            for (size_t i = 0; i < ctx.need_n; i += 200) {
                                size_t chunk = ctx.need_n - i > 200 ? 200 : ctx.need_n - i;
                                char fbuf[64 + chunk * 68];
                                size_t fo = 0;
                                fo += snprintf(fbuf + fo, sizeof(fbuf) - fo, "{\"ids\":[");
                                for (size_t j = 0; j < chunk; j++) {
                                    char idhex[65];
                                    hex_encode(ctx.need + (i + j) * 32, 32,
                                               idhex, sizeof(idhex));
                                    fo += snprintf(fbuf + fo, sizeof(fbuf) - fo,
                                                   "%s\"%s\"", j ? "," : "", idhex);
                                }
                                snprintf(fbuf + fo, sizeof(fbuf) - fo, "]}");
                                struct negsync_fetch_ctx fc = { store, &fetched };
                                ipfs_nostr_relay_query(relays[0], fbuf,
                                                       negsync_fetch_cb, &fc);
                            }
                            for (size_t i = 0; i < ctx.have_n; i += 200) {
                                size_t chunk = ctx.have_n - i > 200 ? 200 : ctx.have_n - i;
                                char idhexes[200][65];
                                const char *idptrs[200];
                                for (size_t j = 0; j < chunk; j++) {
                                    hex_encode(ctx.have + (i + j) * 32, 32,
                                               idhexes[j], sizeof(idhexes[j]));
                                    idptrs[j] = idhexes[j];
                                }
                                struct NostrFilter nf2;
                                memset(&nf2, 0, sizeof(nf2));
                                nf2.ids = idptrs;
                                nf2.num_ids = (int)chunk;
                                struct negsync_push_ctx pc = { relays[0], &pushed };
                                ipfs_nostr_store_query(store, &nf2,
                                                       negsync_push_cb, &pc);
                            }
                            fprintf(stderr,
                                "negsync: have=%zu need=%zu fetched=%d pushed=%d\n",
                                ctx.have_n, ctx.need_n, fetched, pushed);
                            ret = 1;
                        }
                        free(ctx.have);
                        free(ctx.need);
                    }
                    neg_state_free(&st);
                    ipfs_nostr_store_free(store);
                }
            }
        }
    }
    else if (strcmp(subcmd, "store-export") == 0) {
        const char *output = get_arg(argc, argv, "--output");
        const char *relays[4];
        int nrelays = 0;
        for (int i = 2; i < argc - 1 && nrelays < 4; i++) {
            if (strcmp(argv[i], "--relay") == 0)
                relays[nrelays++] = argv[i + 1];
        }
        char *home = ipfs_repo_get_home_directory(argc, argv);
        char cid_buf[128] = {0};
        ret = ipfs_cli_store_export(home, output, has_flag(argc, argv, "--publish"),
                                    relays, nrelays, cid_buf, sizeof(cid_buf));
    }
    else if (strcmp(subcmd, "store-import") == 0) {
        const char *car = get_arg(argc, argv, "--car");
        if (car == NULL) {
            fprintf(stderr, "Error: store-import requires --car <path>\n");
            ret = 0;
        } else {
            char *home = ipfs_repo_get_home_directory(argc, argv);
            ret = ipfs_cli_store_import(home, car);
        }
    }
    else if (strcmp(subcmd, "crawl") == 0) {
        /* Relay-set + NIP-11 harvest (docs/PLAN_NOSTR_CRAWLER.md phases 1-2).
         * Catalog lives at <IPFS_PATH>/nostr/crawl (created if missing). */
        const char *relays_file = get_arg(argc, argv, "--relays");
        const char *shitlist_file = get_arg(argc, argv, "--shitlist");
        const char *workers_s = get_arg(argc, argv, "--workers");
        const char *timeout_s = get_arg(argc, argv, "--timeout");
        const char *limit_s = get_arg(argc, argv, "--limit");
        const char *max_active_s = get_arg(argc, argv, "--max-active-relays");
        int workers = workers_s ? atoi(workers_s) : 8;
        long timeout_ms = timeout_s ? atol(timeout_s) : 5000;
        int limit = limit_s ? atoi(limit_s) : 200;
        int max_active = max_active_s ? atoi(max_active_s) : 50;
        int fetch_online = !has_flag(argc, argv, "--offline") ||
                           has_flag(argc, argv, "--online");
        if (workers < 1) workers = 1;
        if (timeout_ms < 250) timeout_ms = 250;
        if (limit < 1) limit = 1;
        if (max_active < 1) max_active = 50;
        char *home = ipfs_repo_get_home_directory(argc, argv);
        const char* seeders[16];
        char* temp_seeders[16] = {0};
        int nseeders = 0;
        struct IpfsNode* seeder_node = NULL;
        for (int i = 2; i < argc - 1 && nseeders < 16; i++) {
            if (strcmp(argv[i], "--seeder") != 0)
                continue;
            const char* src = argv[i + 1];
            if (strncmp(src, "/ipfs/", 6) == 0 || strncmp(src, "/ipns/", 6) == 0) {
                if (seeder_node == NULL && !ipfs_node_offline_new(home, &seeder_node)) {
                    fprintf(stderr, "crawl: cannot open repo %s to read %s\n", home, src);
                    continue;
                }
                char* tmp = nostr_seeder_ipfs_to_temp(seeder_node, src);
                if (tmp == NULL) {
                    fprintf(stderr, "crawl: cannot fetch seeder %s\n", src);
                    continue;
                }
                temp_seeders[nseeders] = tmp;
                seeders[nseeders++] = tmp;
            } else {
                seeders[nseeders++] = src;
            }
        }
        if (seeder_node != NULL)
            ipfs_node_free(seeder_node);

        if (has_flag(argc, argv, "--export")) {
            const char* xrelays[8];
            int nxrelays = 0;
            for (int i = 2; i < argc - 1 && nxrelays < 8; i++) {
                if (strcmp(argv[i], "--relay") == 0)
                    xrelays[nxrelays++] = argv[i + 1];
            }
            char root_cid[128] = {0};
            ret = ipfs_cli_crawl_export(home, has_flag(argc, argv, "--publish"),
                                        root_cid, sizeof(root_cid),
                                        xrelays, nxrelays);
        }
        else if (has_flag(argc, argv, "--report"))
            ret = ipfs_nostr_crawl_report(home);
        else if (has_flag(argc, argv, "--discover"))
            ret = ipfs_nostr_crawl_discover(home, relays_file, shitlist_file,
                                            workers, timeout_ms, limit,
                                            !has_flag(argc, argv, "--no-ingest"),
                                            fetch_online, max_active, NULL, NULL,
                                            seeders, nseeders);
        else
            ret = ipfs_nostr_crawl_run(home, relays_file, shitlist_file,
                                       workers, timeout_ms, fetch_online, NULL, NULL,
                                       seeders, nseeders);
        for (int i = 0; i < nseeders; i++) {
            if (temp_seeders[i] != NULL) {
                unlink(temp_seeders[i]);
                free(temp_seeders[i]);
            }
        }
    }
    else if (strcmp(subcmd, "asmap") == 0) {
        char *home = ipfs_repo_get_home_directory(argc, argv);
        ret = ipfs_cli_nostr_asmap(home,
                                   get_arg(argc, argv, "--prefix-map"),
                                   get_arg(argc, argv, "--output"),
                                   get_arg(argc, argv, "--raw"),
                                   get_arg(argc, argv, "--lookup"));
    }
    else if (strcmp(subcmd, "verify") == 0) {
        const char *event_json = get_arg(argc, argv, "--event");
        if (!event_json) {
            fprintf(stderr, "Error: --event required\n");
            goto cleanup;
        }
        if (weak_verify_json(ctx, event_json)) {
            printf("signature valid\n");
            ret = 1;
        } else {
            printf("signature invalid\n");
        }
    }
    else if (strcmp(subcmd, "status") == 0) {
        const char *event_id = get_arg(argc, argv, "--event");
        const char *status = get_arg(argc, argv, "--status");
        if (!event_id || !status) {
            fprintf(stderr, "Error: --event and --status required\n");
            goto cleanup;
        }
        int status_kind = 0;
        if (strcmp(status, "open") == 0) status_kind = NOSTR_KIND_GIT_STATUS_OPEN;
        else if (strcmp(status, "merged") == 0) status_kind = NOSTR_KIND_GIT_STATUS_MERGED;
        else if (strcmp(status, "closed") == 0) status_kind = NOSTR_KIND_GIT_STATUS_CLOSED;
        else if (strcmp(status, "draft") == 0) status_kind = NOSTR_KIND_GIT_STATUS_DRAFT;
        else {
            fprintf(stderr, "Error: status must be open/merged/closed/draft\n");
            goto cleanup;
        }
        if (!ipfs_nostr_git_status_publish(ctx, &key, event_id, status_kind, ev)) {
            fprintf(stderr, "Error: failed to create status event\n");
            goto cleanup;
        }
        if (!ipfs_nostr_event_to_json(ev, json_buf, sizeof(json_buf))) {
            fprintf(stderr, "Error: failed to serialize event\n");
            goto cleanup;
        }
        printf("%s\n", json_buf);
        ret = 1;
    }
    else if (strcmp(subcmd, "test") == 0) {
        int pass = 1;
        printf("=== nostr self-test ===\n");

        /* Test 1: generate key, sign, verify */
        struct NostrKey tkey;
        struct NostrEvent *tev = (struct NostrEvent*)calloc(1, sizeof(*tev));
        if (tev == NULL || !ipfs_nostr_key_generate(ctx, &tkey)) { printf("FAIL: keygen\n"); pass = 0; }
        else {
            ipfs_nostr_event_init(tev);
            tev->kind = NOSTR_KIND_TEXT_NOTE;
            strncpy(tev->content, "test", sizeof(tev->content));
            memcpy(tev->pubkey, tkey.pubkey, 32);
            unsigned char tbuf[4096];
            if (!ipfs_nostr_event_commit(tev, tbuf, sizeof(tbuf))) { printf("FAIL: commit\n"); pass = 0; }
            else if (!ipfs_nostr_event_sign(ctx, &tkey, tev)) { printf("FAIL: sign\n"); pass = 0; }
            else if (!ipfs_nostr_event_verify(ctx, tev)) { printf("FAIL: verify\n"); pass = 0; }
            else printf("PASS: sign/verify\n");
        }
        free(tev);

        /* Test 2: RBSR fingerprint */
        struct RbsrSet tset;
        rbsr_set_init(&tset);
        rbsr_set_add(&tset, "refs/heads/main", 0xdeadbeef);
        rbsr_set_add(&tset, "refs/heads/dev", 0xcafebabe);
        rbsr_set_sort(&tset);
        struct RbsrFingerprint tfp = rbsr_fingerprint(&tset, 0, UINT64_MAX);
        if (tfp.count == 2) printf("PASS: RBSR fingerprint\n");
        else { printf("FAIL: RBSR fingerprint\n"); pass = 0; }
        rbsr_set_free(&tset);

        /* Test 3: NIP-04 encrypt -> decrypt roundtrip (two throwaway keys).
         * Caught the 2026-12-09 dm recv regression where every kind-4 DM
         * read back as undecryptable through the CLI path. */
        {
            struct NostrKey k1, k2;
            char *tpayload = NULL, *tplain = NULL;
            if (!ipfs_nostr_key_generate(ctx, &k1) || !ipfs_nostr_key_generate(ctx, &k2)) {
                printf("FAIL: nip04 keygen\n"); pass = 0;
            } else if (!ipfs_nostr_nip04_encrypt(ctx, k1.seckey, k2.pubkey,
                                                 "mm-dm-roundtrip", &tpayload)) {
                printf("FAIL: nip04 encrypt\n"); pass = 0;
            } else if (!ipfs_nostr_nip04_decrypt(ctx, k2.seckey, k1.pubkey,
                                                 tpayload, &tplain)) {
                printf("FAIL: nip04 decrypt\n"); pass = 0;
            } else if (strcmp(tplain, "mm-dm-roundtrip") != 0) {
                printf("FAIL: nip04 plaintext mismatch\n"); pass = 0;
            } else {
                printf("PASS: nip04 roundtrip\n");
            }
            if (tpayload) { free(tpayload); }
            if (tplain) { ipfs_crypto_secure_wipe(tplain, strlen(tplain)); free(tplain); }
            ipfs_crypto_secure_wipe(k1.seckey, sizeof(k1.seckey));
            ipfs_crypto_secure_wipe(k2.seckey, sizeof(k2.seckey));
        }

        printf("=== %s ===\n", pass ? "ALL PASSED" : "SOME FAILED");
        ret = pass;
    }
    else if (strcmp(subcmd, "patch") == 0) {
        const char *repo = get_arg(argc, argv, "--repo");
        const char *subject = get_arg(argc, argv, "--subject");
        const char *body = get_arg(argc, argv, "--body");
        const char *euc = get_arg(argc, argv, "--euc");
        if (!repo || !subject || !body) {
            fprintf(stderr, "Error: --repo, --subject, and --body required\n");
            goto cleanup;
        }
        struct NostrGitPatch patch = {0};
        const char *colon = strchr(repo, ':');
        if (!colon || (colon - repo) != 64) {
            fprintf(stderr, "Error: --repo must be <64-char-pubkey>:<repo_id>\n");
            goto cleanup;
        }
        memcpy(patch.repo_pubkey, repo, 64);
        patch.repo_pubkey[64] = '\0';
        strncpy(patch.repo_id, colon + 1, sizeof(patch.repo_id) - 1);
        strncpy(patch.subject, subject, sizeof(patch.subject) - 1);
        strncpy(patch.body, body, sizeof(patch.body) - 1);
        if (euc) strncpy(patch.euc, euc, sizeof(patch.euc) - 1);
        for (int i = 2; i < argc - 1 && patch.num_participants < 8; i++) {
            if (strcmp(argv[i], "--participant") == 0) {
                strncpy(patch.participants[patch.num_participants++], argv[i + 1], 64);
            }
        }
        if (!ipfs_nostr_git_patch_publish(ctx, &key, &patch, ev)) {
            fprintf(stderr, "Error: failed to create patch event\n");
            goto cleanup;
        }
        if (!ipfs_nostr_event_to_json(ev, json_buf, sizeof(json_buf))) {
            fprintf(stderr, "Error: failed to serialize event\n");
            goto cleanup;
        }
        printf("%s\n", json_buf);
        ret = 1;
    }
    else if (strcmp(subcmd, "issue") == 0) {
        const char *repo = get_arg(argc, argv, "--repo");
        const char *subject = get_arg(argc, argv, "--subject");
        const char *body = get_arg(argc, argv, "--body");
        if (!repo || !subject || !body) {
            fprintf(stderr, "Error: --repo, --subject, and --body required\n");
            goto cleanup;
        }
        struct NostrGitPatch issue = {0};
        const char *colon = strchr(repo, ':');
        if (!colon || (colon - repo) != 64) {
            fprintf(stderr, "Error: --repo must be <64-char-pubkey>:<repo_id>\n");
            goto cleanup;
        }
        memcpy(issue.repo_pubkey, repo, 64);
        issue.repo_pubkey[64] = '\0';
        strncpy(issue.repo_id, colon + 1, sizeof(issue.repo_id) - 1);
        strncpy(issue.subject, subject, sizeof(issue.subject) - 1);
        strncpy(issue.body, body, sizeof(issue.body) - 1);
        for (int i = 2; i < argc - 1 && issue.num_participants < 8; i++) {
            if (strcmp(argv[i], "--participant") == 0) {
                strncpy(issue.participants[issue.num_participants++], argv[i + 1], 64);
            }
        }
        if (!ipfs_nostr_git_issue_publish(ctx, &key, &issue, ev)) {
            fprintf(stderr, "Error: failed to create issue event\n");
            goto cleanup;
        }
        if (!ipfs_nostr_event_to_json(ev, json_buf, sizeof(json_buf))) {
            fprintf(stderr, "Error: failed to serialize event\n");
            goto cleanup;
        }
        printf("%s\n", json_buf);
        ret = 1;
    }
    else if (strcmp(subcmd, "manifest") == 0) {
        const char *cid = get_arg(argc, argv, "--cid");
        char sha256_buf[65];
        const char *size_str = get_arg(argc, argv, "--size");
        const char *path = get_arg(argc, argv, "--path");
        const char *encoding = get_arg(argc, argv, "--encoding");
        /* --hash <file-or-string> computes the digest; --sha256 takes it raw */
        if (!cid || !size_str || !nostr_resolve_hash_arg(argc, argv, sha256_buf)) {
            fprintf(stderr, "Error: --cid, --size, and --sha256 <hex> or --hash <file|string> required\n");
            goto cleanup;
        }
        const char *sha256_hex = sha256_buf;
        if (!ipfs_validate_cid(cid)) {
            fprintf(stderr, "SECURITY ERROR: Invalid CID payload format.\n");
            goto cleanup;
        }
        struct NostrPipManifest m = {0};
        strncpy(m.root, cid, sizeof(m.root) - 1);
        strncpy(m.sha256, sha256_hex, sizeof(m.sha256) - 1);
        m.size = strtoull(size_str, NULL, 10);
        m.packets = 1;
        m.depth = 0;
        m.mtu = 0;
        strncpy(m.encoding, encoding ? encoding : "tar.gz", sizeof(m.encoding) - 1);
        strncpy(m.path, path ? path : "", sizeof(m.path) - 1);
        if (!ipfs_nostr_pip_manifest_create(ctx, &key, &m, ev)) {
            fprintf(stderr, "Error: failed to create manifest event\n");
            goto cleanup;
        }
        if (!ipfs_nostr_event_to_json(ev, json_buf, sizeof(json_buf))) {
            fprintf(stderr, "Error: failed to serialize event\n");
            goto cleanup;
        }
        printf("%s\n", json_buf);
        ret = 1;
        const char *mrelay = get_arg(argc, argv, "--relay");
        if (mrelay != NULL) {
            int pr = ipfs_nostr_relay_publish(mrelay, json_buf);
            fprintf(stderr, "%s: %s\n", mrelay, pr == 0 ? "published (relay OK)" :
                    pr == 1 ? "relay rejected the event" : "publish failed (connect/timeout)");
        }
    }
    else if (strcmp(subcmd, "attest") == 0) {
        const char *manifest_id = get_arg(argc, argv, "--manifest");
        const char *sha256_hex = get_arg(argc, argv, "--sha256");
        const char *root_id = get_arg(argc, argv, "--cid");
        if (!manifest_id || !sha256_hex || !root_id) {
            fprintf(stderr, "Error: --manifest, --sha256, and --cid required\n");
            goto cleanup;
        }
        if (!ipfs_validate_cid(root_id)) {
            fprintf(stderr, "SECURITY ERROR: Invalid CID payload format.\n");
            goto cleanup;
        }
        if (!ipfs_validate_hex_string(sha256_hex, 64)) {
            fprintf(stderr, "SECURITY ERROR: Invalid SHA-256 hex string.\n");
            goto cleanup;
        }
        if (!ipfs_nostr_pip_attest_create(ctx, &key, root_id, sha256_hex, manifest_id, ev)) {
            fprintf(stderr, "Error: failed to create attest event\n");
            goto cleanup;
        }
        if (!ipfs_nostr_event_to_json(ev, json_buf, sizeof(json_buf))) {
            fprintf(stderr, "Error: failed to serialize event\n");
            goto cleanup;
        }
        printf("%s\n", json_buf);
        ret = 1;
    }
    else if (strcmp(subcmd, "sync") == 0) {
        const char *cid = get_arg(argc, argv, "--cid");
        char sync_hash_buf[65];
        const char *sha256_expected = nostr_resolve_hash_arg(argc, argv, sync_hash_buf) ? sync_hash_buf : NULL;
        const char *gateway = get_arg(argc, argv, "--gateway");
        const char *output = get_arg(argc, argv, "--output");
        if (!cid) {
            fprintf(stderr, "Error: --cid required\n");
            goto cleanup;
        }
        if (!ipfs_validate_cid(cid)) {
            fprintf(stderr, "SECURITY ERROR: Invalid CID payload format.\n");
            goto cleanup;
        }
        if (sha256_expected && !ipfs_validate_hex_string(sha256_expected, 64)) {
            fprintf(stderr, "SECURITY ERROR: Invalid SHA-256 hex string.\n");
            goto cleanup;
        }

        char url[1024];
        snprintf(url, sizeof(url), "%s/ipfs/%s",
                 gateway ? gateway : "http://127.0.0.1:8080", cid);

        char outpath[512];
        if (output) {
            strncpy(outpath, output, sizeof(outpath) - 1);
            outpath[sizeof(outpath) - 1] = '\0';
        } else {
            snprintf(outpath, sizeof(outpath), "/tmp/c-ipfs-sync-%s.tar.gz", cid);
        }

        FILE *fp = fopen(outpath, "wb");
        if (!fp) {
            fprintf(stderr, "Error: cannot open %s for writing\n", outpath);
            goto cleanup;
        }

        struct sync_download_state st = {0};
        st.fp = fp;
        sha256_init(&st.sha_ctx);

        CURL *curl = curl_easy_init();
        if (!curl) {
            fprintf(stderr, "Error: failed to initialize curl\n");
            fclose(fp);
            goto cleanup;
        }
        curl_easy_setopt(curl, CURLOPT_URL, url);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, sync_download_cb);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &st);
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
        CURLcode res = curl_easy_perform(curl);
        long http_code = 0;
        if (res == CURLE_OK) {
            curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
        }
        curl_easy_cleanup(curl);
        fclose(fp);

        if (res != CURLE_OK) {
            fprintf(stderr, "Error: download failed: %s\n", curl_easy_strerror(res));
            goto cleanup;
        }

        if (http_code >= 400) {
            fprintf(stderr, "Error: download failed with HTTP status %ld\n", http_code);
            goto cleanup;
        }

        struct sha256 hash;
        sha256_done(&st.sha_ctx, &hash);
        char hash_hex[65];
        hex_encode(hash.u.u8, 32, hash_hex, sizeof(hash_hex));

        printf("Downloaded %zu bytes to %s\n", st.total, outpath);
        printf("SHA-256: %s\n", hash_hex);

        if (sha256_expected) {
            int match = 1;
            for (int i = 0; i < 64; i++) {
                char a = hash_hex[i];
                char b = sha256_expected[i];
                if (a >= 'A' && a <= 'F') a = a - 'A' + 'a';
                if (b >= 'A' && b <= 'F') b = b - 'A' + 'a';
                if (a != b) { match = 0; break; }
            }
            if (match) {
                printf("VERIFIED: SHA-256 matches expected hash\n");
                ret = 1;
            } else {
                printf("MISMATCH: expected %s\n", sha256_expected);
            }
        } else {
            ret = 1;
        }
    }
    else if (strcmp(subcmd, "dm") == 0) {
        /* NIP-04 / NIP-44 encrypted DMs. send: encrypt --text (or --file)
         * to --to, sign, print, publish per --relay. recv: REQ kinds [4,44]
         * #p=<our pubkey>, decrypt each, print sender/kind/plaintext lines. */
        const char *action = argc > 3 ? argv[3] : NULL;
        if (!action || (strcmp(action, "send") != 0 && strcmp(action, "recv") != 0)) {
            fprintf(stderr, "Error: dm expects 'send' or 'recv'\n");
            goto cleanup;
        }
        if (strcmp(action, "send") == 0) {
            const char *to_hex = get_arg(argc, argv, "--to");
            const char *text = get_arg(argc, argv, "--text");
            const char *file = get_arg(argc, argv, "--file");
            const char *kind_s = get_arg(argc, argv, "--kind");
            int kind = kind_s ? atoi(kind_s) : 4;
            if (kind != 4 && kind != 44) {
                fprintf(stderr, "Error: --kind must be 4 (NIP-04) or 44 (NIP-44)\n");
                goto cleanup;
            }
            if (!to_hex || !ipfs_validate_hex_string(to_hex, 64)) {
                fprintf(stderr, "Error: --to requires the recipient's 64-hex pubkey\n");
                goto cleanup;
            }
            if (!text && !file) {
                fprintf(stderr, "Error: --text or --file required\n");
                goto cleanup;
            }
            unsigned char to_pk[32];
            if (!hex_decode(to_hex, 64, to_pk, 32)) {
                fprintf(stderr, "Error: invalid --to pubkey\n");
                goto cleanup;
            }

            char *plaintext = NULL;
            if (file) {
                FILE *pf = fopen(file, "rb");
                if (!pf) { fprintf(stderr, "Error: cannot open %s\n", file); goto cleanup; }
                fseek(pf, 0, SEEK_END);
                long psz = ftell(pf);
                fseek(pf, 0, SEEK_SET);
                if (psz < 0 || psz > 60000) {
                    fprintf(stderr, "Error: --file must be 0-60000 bytes\n");
                    fclose(pf);
                    goto cleanup;
                }
                plaintext = (char*)malloc((size_t)psz + 1);
                if (!plaintext) { fclose(pf); goto cleanup; }
                size_t rd = fread(plaintext, 1, (size_t)psz, pf);
                plaintext[rd] = 0;
                fclose(pf);
            } else {
                plaintext = strdup(text);
                if (!plaintext) goto cleanup;
            }

            char *payload = NULL;
            int enc_ok = 0;
            if (kind == 4) {
                enc_ok = ipfs_nostr_nip04_encrypt(ctx, key.seckey, to_pk, plaintext, &payload);
            } else {
                /* nip44_encrypt returns *out pointing INTO the caller's buf
                 * (base64 is written at the cursor's end, not malloc'd) —
                 * copy it to the heap before encbuf's scope ends. */
                unsigned char encbuf[70000];
                char *inner = NULL;
                ssize_t out_len = 0;
                if (nip44_encrypt(ctx, key.seckey, to_pk,
                                  (const unsigned char*)plaintext,
                                  (uint16_t)strlen(plaintext),
                                  encbuf, sizeof(encbuf), &inner, &out_len) == NIP44_OK &&
                    inner != NULL && out_len > 0) {
                    payload = (char*)malloc((size_t)out_len + 1);
                    if (payload != NULL) {
                        memcpy(payload, inner, (size_t)out_len);
                        payload[out_len] = 0;
                        enc_ok = 1;
                    }
                }
            }
            ipfs_crypto_secure_wipe(plaintext, strlen(plaintext));
            free(plaintext);
            if (!enc_ok || !payload) {
                fprintf(stderr, "Error: encryption failed\n");
                free(payload);
                goto cleanup;
            }

            ipfs_nostr_event_init(ev);
            ev->kind = kind;
            ipfs_nostr_event_set_content(ev, payload);
            free(payload);
            char ptag[65];
            strncpy(ptag, to_hex, 64);
            ptag[64] = '\0';
            ipfs_nostr_tags_add(&ev->tags, "p", ptag);
            memcpy(ev->pubkey, key.pubkey, 32);
            unsigned char nbuf[4096];
            if (!ipfs_nostr_event_commit(ev, nbuf, sizeof(nbuf)) ||
                !ipfs_nostr_event_sign(ctx, &key, ev)) {
                fprintf(stderr, "Error: failed to sign DM\n");
                goto cleanup;
            }
            if (!ipfs_nostr_event_to_json(ev, json_buf, sizeof(json_buf))) {
                fprintf(stderr, "Error: failed to serialize DM\n");
                goto cleanup;
            }
            printf("%s\n", json_buf);
            ret = 1;
            publish_to_relays(argc, argv, json_buf);
        } else {
            /* recv: filter kinds [4,44] tagged p=<our pubkey>; --with narrows
             * to one sender (authors). Decrypts with the identity key. */
            const char *with = get_arg(argc, argv, "--with");
            const char *limit = get_arg(argc, argv, "--limit");
            unsigned char with_pk[32];
            if (with && (!ipfs_validate_hex_string(with, 64) || !hex_decode(with, 64, with_pk, 32))) {
                fprintf(stderr, "Error: --with expects a 64-hex pubkey\n");
                goto cleanup;
            }
            char our_hex[65];
            hex_encode(key.pubkey, 32, our_hex, sizeof(our_hex));
            our_hex[64] = '\0';

            struct DmRecvCtx rctx;
            rctx.secp = ctx;
            rctx.seckey = key.seckey;
            rctx.with = with ? with_pk : NULL;
            rctx.our_hex = our_hex;
            rctx.raw = has_flag(argc, argv, "--raw");
            rctx.ok = 0;
            rctx.fail = 0;

            char filter[1200];
            if (with)
                snprintf(filter, sizeof(filter),
                         "{\"kinds\":[4,44],\"authors\":[\"%s\"],\"#p\":[\"%s\"],\"limit\":%s}",
                         with, our_hex, limit ? limit : "20");
            else
                snprintf(filter, sizeof(filter),
                         "{\"kinds\":[4,44],\"#p\":[\"%s\"],\"limit\":%s}",
                         our_hex, limit ? limit : "20");

            const char *req_relays[4];
            int nreq = 0;
            for (int i = 2; i < argc - 1 && nreq < 4; i++) {
                if (strcmp(argv[i], "--relay") == 0)
                    req_relays[nreq++] = argv[i + 1];
            }
            if (nreq == 0)
                req_relays[nreq++] = "wss://offchain.pub";
            int queried = 0;
            for (int r = 0; r < nreq; r++) {
                int got = ipfs_nostr_relay_query(req_relays[r], filter, dm_recv_cb, &rctx);
                if (got < 0) {
                    fprintf(stderr, "%s: query failed (connect/timeout)\n", req_relays[r]);
                    continue;
                }
                fprintf(stderr, "%s: %d event(s)\n", req_relays[r], got);
                queried++;
            }
            fprintf(stderr, "decrypted %d DM(s), %d undecryptable\n", rctx.ok, rctx.fail);
            ret = (queried > 0 && rctx.ok > 0) ? 1 : 0;
        }
    }
    else {
        print_nostr_help(stderr);
        goto cleanup;
    }

    if (identity_is_new) {
        char pub_hex[65];
        hex_encode(key.pubkey, 32, pub_hex, sizeof(pub_hex));
        pub_hex[64] = '\0';
        fprintf(stderr, "New nostr identity %s (key saved to %s; use --seckey to override)\n",
                pub_hex, identity_path);
    }
    ipfs_crypto_secure_wipe(seckey_hex, sizeof(seckey_hex));

cleanup:
    free(ev);
    ipfs_crypto_secure_wipe(key.seckey, sizeof(key.seckey));
    ipfs_nostr_context_free(ctx);
    return ret;
}
