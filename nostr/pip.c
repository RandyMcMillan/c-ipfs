#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "ipfs/nostr/pip.h"
#include "ipfs/crypto/hex.h"
#include "ipfs/repo/fsrepo/jsmn.h"
#include "ipfs/nostr/kind.h"
#include "ipfs/nostr/tag.h"

int ipfs_nostr_pip_manifest_create(void *ctx, struct NostrKey *key,
                               struct NostrPipManifest *m,
                               struct NostrEvent *ev)
{
    unsigned char buf[32768];
    char content[4096];

    snprintf(content, sizeof(content),
             "{"
             "\"protocol\":\"nostr-dag-transfer\","
             "\"version\":1,"
             "\"type\":\"manifest\","
             "\"root\":\"%s\","
             "\"sha256\":\"%s\","
             "\"size\":%llu,"
             "\"packets\":%d,"
             "\"depth\":%d,"
             "\"mtu\":%d,"
             "\"encoding\":\"%s\","
             "\"path\":\"%s\""
             "}",
             m->root, m->sha256, (unsigned long long)m->size,
             m->packets, m->depth, m->mtu,
             m->encoding, m->path);

    ipfs_nostr_event_init(ev);
    ev->kind = NOSTR_KIND_PIP_MANIFEST;
    ipfs_nostr_event_set_content(ev, content);
    /* discoverability: the same ipfs tag the kind-1064 announcement uses,
     * plus the checksum, so relays/clients can index manifests by CID */
    ipfs_nostr_tags_add(&ev->tags, "ipfs", m->root);
    ipfs_nostr_tags_add(&ev->tags, "sha256", m->sha256);
    memcpy(ev->pubkey, key->pubkey, 32);
    if (!ipfs_nostr_event_commit(ev, buf, sizeof(buf)))
        return 0;
    return ipfs_nostr_event_sign(ctx, key, ev);
}

int ipfs_nostr_pip_attest_create(void *ctx, struct NostrKey *key,
                             const char *root_id,
                             const char *sha256_hex,
                             const char *manifest_id,
                             struct NostrEvent *ev)
{
    unsigned char buf[32768];
    char content[2048];

    snprintf(content, sizeof(content),
             "{"
             "\"protocol\":\"nostr-dag-transfer\","
             "\"version\":1,"
             "\"type\":\"attest\","
             "\"root_id\":\"%s\","
             "\"sha256\":\"%s\","
             "\"manifest_id\":\"%s\""
             "}",
             root_id, sha256_hex, manifest_id);

    ipfs_nostr_event_init(ev);
    ev->kind = NOSTR_KIND_PIP_ATTEST;
    ipfs_nostr_event_set_content(ev, content);
    if (manifest_id)
        ipfs_nostr_tags_add_event_ref(&ev->tags, manifest_id);
    memcpy(ev->pubkey, key->pubkey, 32);
    if (!ipfs_nostr_event_commit(ev, buf, sizeof(buf)))
        return 0;
    return ipfs_nostr_event_sign(ctx, key, ev);
}

int ipfs_nostr_pip_seal_create(void *ctx, struct NostrKey *key,
                           const char *root_id,
                           const char *sha256_hex,
                           const char **attest_ids, int num_attests,
                           struct NostrEvent *ev)
{
    unsigned char buf[32768];
    char content[8192];
    char *p = content;
    char *end = content + sizeof(content);

    p += snprintf(p, end - p,
                  "{"
                  "\"protocol\":\"nostr-dag-transfer\","
                  "\"version\":1,"
                  "\"type\":\"seal\","
                  "\"root_id\":\"%s\","
                  "\"sha256\":\"%s\","
                  "\"attest_ids\":[",
                  root_id, sha256_hex);

    for (int i = 0; i < num_attests && p < end; i++) {
        if (i > 0) p += snprintf(p, end - p, ",");
        p += snprintf(p, end - p, "\"%s\"", attest_ids[i]);
    }
    p += snprintf(p, end - p, "]}");

    ipfs_nostr_event_init(ev);
    ev->kind = NOSTR_KIND_PIP_SEAL;
    ipfs_nostr_event_set_content(ev, content);
    memcpy(ev->pubkey, key->pubkey, 32);
    if (!ipfs_nostr_event_commit(ev, buf, sizeof(buf)))
        return 0;
    return ipfs_nostr_event_sign(ctx, key, ev);
}

int ipfs_nostr_pip_ack_create(void *ctx, struct NostrKey *key,
                          const char *root_id,
                          const char *manifest_id,
                          const int *received, int num_received,
                          const int *missing, int num_missing,
                          int is_nak,
                          struct NostrEvent *ev)
{
    unsigned char buf[32768];
    char content[4096];
    char *p = content;
    char *end = content + sizeof(content);

    p += snprintf(p, end - p,
                  "{"
                  "\"protocol\":\"nostr-dag-transfer\","
                  "\"version\":1,"
                  "\"type\":\"%s\","
                  "\"root_id\":\"%s\","
                  "\"manifest_id\":\"%s\"",
                  is_nak ? "nak" : "ack", root_id, manifest_id);

    if (num_received > 0) {
        p += snprintf(p, end - p, ",\"received\":[");
        for (int i = 0; i < num_received && p < end; i++) {
            if (i > 0) p += snprintf(p, end - p, ",");
            p += snprintf(p, end - p, "%d", received[i]);
        }
        p += snprintf(p, end - p, "]");
    }
    if (num_missing > 0) {
        p += snprintf(p, end - p, ",\"missing\":[");
        for (int i = 0; i < num_missing && p < end; i++) {
            if (i > 0) p += snprintf(p, end - p, ",");
            p += snprintf(p, end - p, "%d", missing[i]);
        }
        p += snprintf(p, end - p, "]");
    }
    p += snprintf(p, end - p, "}");

    ipfs_nostr_event_init(ev);
    ev->kind = NOSTR_KIND_PIP_ACK;
    ipfs_nostr_event_set_content(ev, content);
    if (manifest_id)
        ipfs_nostr_tags_add_event_ref(&ev->tags, manifest_id);
    memcpy(ev->pubkey, key->pubkey, 32);
    if (!ipfs_nostr_event_commit(ev, buf, sizeof(buf)))
        return 0;
    return ipfs_nostr_event_sign(ctx, key, ev);
}

int ipfs_nostr_pip_request_create(void *ctx, struct NostrKey *key,
                              const char *root_id,
                              const char *request_id,
                              struct NostrEvent *ev)
{
    unsigned char buf[32768];
    char content[1024];

    snprintf(content, sizeof(content),
             "{"
             "\"protocol\":\"nostr-dag-transfer\","
             "\"version\":1,"
             "\"type\":\"request\","
             "\"request_id\":\"%s\","
             "\"root_id\":\"%s\""
             "}",
             request_id ? request_id : "req-0", root_id);

    ipfs_nostr_event_init(ev);
    ev->kind = NOSTR_KIND_PIP_REQUEST;
    ipfs_nostr_event_set_content(ev, content);
    memcpy(ev->pubkey, key->pubkey, 32);
    if (!ipfs_nostr_event_commit(ev, buf, sizeof(buf)))
        return 0;
    return ipfs_nostr_event_sign(ctx, key, ev);
}

/* ------------------------------------------------------------------------
 * Quorum verification
 * ---------------------------------------------------------------------- */

static int tok_is(const char *json, const jsmntok_t *t, const char *s) {
    int n = t->end - t->start;
    return n == (int)strlen(s) && memcmp(json + t->start, s, n) == 0;
}

/* Index just past the subtree rooted at container token t[i]. */
static int skip_subtree(const jsmntok_t *t, int i, int n) {
    int size = t[i].size;
    i++;
    while (size > 0 && i < n) {
        size--;
        if (t[i].size > 0)
            i = skip_subtree(t, i, n);
        else
            i++;
    }
    return i;
}

/* Find the value token of `key` among the direct children of object token
 * t[obj]. Returns NULL when absent. */
static const jsmntok_t *obj_get(const char *json, const jsmntok_t *t, int obj, int n,
                                const char *key) {
    int i = obj + 1;
    for (int k = 0; k < t[obj].size && i + 1 < n; k++) {
        if (t[i].type == JSMN_STRING && tok_is(json, &t[i], key))
            return &t[i + 1];
        /* key at i, value at i+1: skip the value's subtree */
        i++;
        if (t[i].size > 0)
            i = skip_subtree(t, i, n);
        else
            i++;
    }
    return NULL;
}

/* copy a string token into dst (no unescape: ids/hex never need it) */
static int tok_copy(const char *json, const jsmntok_t *t, char *dst, size_t dstsz) {
    int n = t->end - t->start;
    if (t->type != JSMN_STRING || n < 0 || (size_t)n >= dstsz)
        return 0;
    memcpy(dst, json + t->start, n);
    dst[n] = '\0';
    return 1;
}

int ipfs_nostr_pip_seal_verify(void *ctx, const char *seal_json,
                               const char *attest_events_json,
                               const char **member_pubkeys, int num_members,
                               int quorum, struct NostrPipQuorumResult *out)
{
    char root_id[128] = "", sha256[65] = "";
    char attest_ids[64][65];
    int num_attest_ids = 0;
    unsigned char pubkeys[64][32];
    int distinct = 0;
    int matched = 0;
    jsmntok_t toks[1024];

    memset(out, 0, sizeof(*out));
    snprintf(out->reason, sizeof(out->reason), "seal sig invalid");
    out->seal_pubkey[0] = '\0';

    if (!seal_json || !attest_events_json)
        return 0;

    /* ---- 1. seal: verify the event itself (id recomputed + schnorr) ---- */
    struct NostrEvent *seal = calloc(1, sizeof(*seal));
    if (!seal)
        return 0;
    if (!ipfs_nostr_event_from_json(seal_json, seal)) {
        free(seal);
        return 0;
    }
    hex_encode(seal->pubkey, 32, out->seal_pubkey, sizeof(out->seal_pubkey));
    if (!ipfs_nostr_event_verify(ctx, seal)) {
        free(seal);
        return 1;
    }
    if (seal->kind != NOSTR_KIND_PIP_SEAL) {
        snprintf(out->reason, sizeof(out->reason), "seal sig invalid");
        free(seal);
        return 1;
    }

    /* ---- 2. seal content: root_id, sha256, attest_ids[] ---- */
    jsmn_parser p;
    jsmn_init(&p);
    int r = jsmn_parse(&p, seal->content, strlen(seal->content), toks, 1024);
    if (r < 1 || toks[0].type != JSMN_OBJECT) {
        free(seal);
        return 0;
    }
    {
        const jsmntok_t *v = obj_get(seal->content, toks, 0, r, "root_id");
        if (!v || !tok_copy(seal->content, v, root_id, sizeof(root_id))) { free(seal); return 0; }
        v = obj_get(seal->content, toks, 0, r, "sha256");
        if (!v || !tok_copy(seal->content, v, sha256, sizeof(sha256))) { free(seal); return 0; }
        v = obj_get(seal->content, toks, 0, r, "attest_ids");
        if (v && v->type == JSMN_ARRAY) {
            const jsmntok_t *a = v + 1;
            for (int i = 0; i < v->size && a < toks + r; i++, a++) {
                if (num_attest_ids >= 64) break;
                if (!tok_copy(seal->content, a, attest_ids[num_attest_ids], 65)) { free(seal); return 0; }
                num_attest_ids++;
            }
        }
    }
    free(seal);

    /* ---- 3. attestation events ---- */
    jsmn_init(&p);
    r = jsmn_parse(&p, attest_events_json, strlen(attest_events_json), toks, 1024);
    if (r < 1 || toks[0].type != JSMN_ARRAY)
        return 0;

    /* iterate the array's direct children (event objects), each serialised
     * back to a substring so nostr_event_from_json can parse it */
    int arr_end = toks[0].end;
    int i = 1;
    while (i < r && toks[i].start < arr_end) {
        int start = toks[i].start, end = toks[i].end;
        int size = toks[i].size;
        /* advance past this element */
        i++;
        i = size > 0 ? skip_subtree(toks, i, r) : i;
        (void)size;
        char *one = malloc(end - start + 1);
        if (!one) return 0;
        memcpy(one, attest_events_json + start, end - start);
        one[end - start] = '\0';

        struct NostrEvent att;
        if (ipfs_nostr_event_from_json(one, &att) && ipfs_nostr_event_verify(ctx, &att)) {
            /* content: type/root_id/sha256 (and optional id check) */
            jsmn_parser cp;
            jsmntok_t ct[128];
            jsmn_init(&cp);
            int cr = jsmn_parse(&cp, att.content, strlen(att.content), ct, 128);
            if (cr >= 1 && ct[0].type == JSMN_OBJECT) {
                char atype[32] = "", aroot[128] = "", asha[65] = "";
                const jsmntok_t *v = obj_get(att.content, ct, 0, cr, "type");
                if (v) tok_copy(att.content, v, atype, sizeof(atype));
                v = obj_get(att.content, ct, 0, cr, "root_id");
                if (v) tok_copy(att.content, v, aroot, sizeof(aroot));
                v = obj_get(att.content, ct, 0, cr, "sha256");
                if (v) tok_copy(att.content, v, asha, sizeof(asha));
                if (strcmp(atype, "attest") == 0 && strcmp(aroot, root_id) == 0 &&
                    strcmp(asha, sha256) == 0) {
                    int known = 0;
                    for (int k = 0; k < distinct; k++)
                        if (memcmp(pubkeys[k], att.pubkey, 32) == 0) { known = 1; break; }
                    if (!known && distinct < 64)
                        memcpy(pubkeys[distinct++], att.pubkey, 32);
                    matched++;
                }
            }
        }
        free(one);
    }
    (void)attest_ids; (void)num_attest_ids; /* parsed for callers; match is by content */
    out->attest_count = matched;
    out->distinct = distinct;
    out->quorum = quorum;
    int eff = quorum <= 0 ? 1 : quorum;
    if (matched == 0) {
        snprintf(out->reason, sizeof(out->reason), "no matching attestations");
        return 1;
    }
    if (distinct < eff) {
        snprintf(out->reason, sizeof(out->reason), "below quorum");
        return 1;
    }
    out->satisfied = 1;
    if (num_members > 0 && member_pubkeys) {
        for (int k = 0; k < distinct; k++) {
            char hex[65];
            hex_encode(pubkeys[k], 32, hex, sizeof(hex));
            int found = 0;
            for (int m = 0; m < num_members; m++) {
                if (!member_pubkeys[m]) continue;
                /* tolerate upper-case / mixed-case member lists */
                char norm[65];
                snprintf(norm, sizeof(norm), "%s", member_pubkeys[m]);
                for (char *q = norm; *q; q++) *q = (*q >= 'A' && *q <= 'F') ? *q + 32 : *q;
                if (strcmp(norm, hex) == 0) { found = 1; break; }
            }
            if (!found) {
                snprintf(out->reason, sizeof(out->reason), "attester not in membership");
                return 1;
            }
        }
    }
    out->valid = 1;
    snprintf(out->reason, sizeof(out->reason), "ok");
    return 1;
}

/* ------------------------------------------------------------------------
 * Membership join (kind 39082)
 * ---------------------------------------------------------------------- */

int ipfs_nostr_pip_join_create(void *ctx, struct NostrKey *key,
                               const char *root_id,
                               const char **member_pubkeys, int num,
                               struct NostrEvent *ev)
{
    unsigned char buf[32768];
    char content[8192];
    char *p = content;
    char *end = content + sizeof(content);
    int n = 0;

    p += snprintf(p, end - p,
                  "{"
                  "\"protocol\":\"nostr-dag-transfer\","
                  "\"version\":1,"
                  "\"type\":\"join\","
                  "\"root_id\":\"%s\","
                  "\"members\":[",
                  root_id);
    for (int i = 0; i < num && p < end; i++) {
        if (!member_pubkeys[i]) continue;
        if (n > 0) p += snprintf(p, end - p, ",");
        p += snprintf(p, end - p, "\"%s\"", member_pubkeys[i]);
        n++;
    }
    p += snprintf(p, end - p, "]}");

    ipfs_nostr_event_init(ev);
    ev->kind = NOSTR_KIND_PIP_JOIN;
    ipfs_nostr_event_set_content(ev, content);
    for (int i = 0; i < num; i++)
        if (member_pubkeys[i])
            ipfs_nostr_tags_add_pubkey(&ev->tags, member_pubkeys[i]);
    memcpy(ev->pubkey, key->pubkey, 32);
    if (!ipfs_nostr_event_commit(ev, buf, sizeof(buf)))
        return 0;
    return ipfs_nostr_event_sign(ctx, key, ev);
}
