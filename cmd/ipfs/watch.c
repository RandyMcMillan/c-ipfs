/* ipfswatch: kubo-semantics filesystem watcher (see watch.h).
 * Poll-based (mtime+size snapshots) — portable, no new dependencies. */
#include <stdio.h>
#ifndef C_IPFS_VERSION
#define C_IPFS_VERSION "0.0.0-dev"
#endif

#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include <curl/curl.h>

#include "ipfs/cmd/ipfs/watch.h"
#include "ipfs/importer/ignore.h"

#define WATCH_MAX_FILES 4096 /* CLI root args cap */
#define WATCH_INIT_CAP 1024  /* file table grows from here, doubling */
#define WATCH_MAX_PATH 1024

struct watch_entry {
    char path[WATCH_MAX_PATH];
    time_t mtime;
    off_t size;
    int seen; /* scratch flag for the current scan */
};

struct watch_state {
    struct watch_entry* entries; /* heap, grown on demand (was a fixed
                                  * 4096-entry table that silently
                                  * truncated larger trees) */
    size_t count;
    size_t cap;
    size_t* index;      /* open-addressing path->entry+1 slots, 0 = empty */
    size_t index_cap;   /* power of two */
    const char** roots;
    int root_count;
};

static void watch_usage(FILE* out) {
    fprintf(out,
        "USAGE\n"
        "  ipfswatch [--api <host:port>] [--interval <ms>] [--once] [--no-ignore] <path>...\n"
        "\n"
        "  Watches paths and adds changed files to the node via the daemon's\n"
        "  HTTP API, printing one {\"Name\",\"Hash\",\"Size\"} line per add.\n"
        "  .ipfsignore files are honored at any depth (gitignore subset;\n"
        "  deeper files override shallower), reloaded on change; rules\n"
        "  files themselves are never added (#35).\n"
        "\n"
        "OPTIONS\n"
        "  --api <host:port>   daemon API (default 127.0.0.1:5011)\n"
        "  --interval <ms>     poll interval (default 1000)\n"
        "  --once              add every file under the paths once, then exit\n"
        "  --no-ignore         disable .ipfsignore rules (.ipfsignore is still skipped)\n");
}

/* per-root .ipfsignore state — our #35 convention (kubo has experimental
 * --ignore-rules-path but never auto-reads the file; probe-verified
 * 2026-12-04): the rules file lives at the walk root, patterns filter the
 * walk, and edits are picked up on the next scan (mtime+size per cycle;
 * stat follows a symlinked .ipfsignore, e.g. -> .gitignore). */
struct watch_ignore {
    struct IpfsIgnoreRules* rules;
    time_t mtime;
    off_t size;
    size_t root_len;
    int no_ignore;
};

/* nested per-directory .ipfsignore (gitignore alignment): a frame per
 * rules-bearing directory on the current scan path. Loaded fresh each
 * scan (rules files are rare; no cache/reload bookkeeping needed) and
 * consulted deepest-first, falling through to the root rules. */
struct watch_frame {
    struct IpfsIgnoreRules* rules;
    struct watch_frame* parent;
};

static void watch_scan_dir(struct watch_state* st, const char* dir, struct watch_ignore* ig, struct watch_frame** top);

static void watch_ignore_refresh(struct watch_ignore* ig, const char* root) {
    ig->root_len = strlen(root);
    if (ig->no_ignore)
        return;
    char p[WATCH_MAX_PATH];
    int n = snprintf(p, sizeof(p), "%s/.ipfsignore", root);
    if (n <= 0 || (size_t)n >= sizeof(p))
        return;
    struct stat sb;
    time_t mt = 0;
    off_t sz = 0;
    /* stat, not lstat: a symlinked .ipfsignore (e.g. -> .gitignore) must
     * work, and the TARGET's mtime is what should drive reloads */
    if (stat(p, &sb) == 0 && S_ISREG(sb.st_mode)) {
        mt = sb.st_mtime;
        sz = sb.st_size;
    }
    if (mt == ig->mtime && sz == ig->size)
        return;
    ig->mtime = mt;
    ig->size = sz;
    if (ig->rules != NULL) {
        ipfs_ignore_rules_free(ig->rules);
        ig->rules = NULL;
    }
    if (mt != 0) {
        ig->rules = ipfs_ignore_rules_new();
        if (ig->rules != NULL)
            ipfs_ignore_rules_load_file(ig->rules, p, "");
    }
}

static size_t watch_hash(const char* s) {
    size_t h = 1469598103934665603ULL; /* FNV-1a */
    while (*s != '\0') {
        h ^= (unsigned char)*s++;
        h *= 1099511628211ULL;
    }
    return h;
}

/* index of path in st->entries, or -1 */
static long watch_find(const struct watch_state* st, const char* path) {
    if (st->index == NULL || st->index_cap == 0)
        return -1;
    size_t mask = st->index_cap - 1;
    size_t slot = watch_hash(path) & mask;
    while (st->index[slot] != 0) {
        size_t ei = st->index[slot] - 1;
        if (strcmp(st->entries[ei].path, path) == 0)
            return (long)ei;
        slot = (slot + 1) & mask;
    }
    return -1;
}

static void watch_index_insert(struct watch_state* st, size_t entry_i) {
    if (st->index == NULL || (st->count + 1) * 2 > st->index_cap) {
        size_t ncap = st->index_cap ? st->index_cap * 2 : 2048;
        size_t* ni = (size_t*)calloc(ncap, sizeof(*ni));
        if (ni == NULL)
            return; /* degraded: watch_find misses, watch_note still caps dup work */
        for (size_t i = 0; i < st->count; i++) {
            size_t mask = ncap - 1;
            size_t slot = watch_hash(st->entries[i].path) & mask;
            while (ni[slot] != 0)
                slot = (slot + 1) & mask;
            ni[slot] = i + 1;
        }
        free(st->index);
        st->index = ni;
        st->index_cap = ncap;
    }
    size_t mask = st->index_cap - 1;
    size_t slot = watch_hash(st->entries[entry_i].path) & mask;
    while (st->index[slot] != 0)
        slot = (slot + 1) & mask;
    st->index[slot] = entry_i + 1;
}

/* per-cycle reset: keep the allocations, drop the contents */
static void watch_state_reset(struct watch_state* st) {
    st->count = 0;
    if (st->index != NULL)
        memset(st->index, 0, st->index_cap * sizeof(*st->index));
}

static void watch_note(struct watch_state* st, const char* path, const struct stat* sb) {
    if (watch_find(st, path) >= 0)
        return; /* overlapping roots: already noted this scan */
    if (st->count == st->cap) {
        size_t ncap = st->cap ? st->cap * 2 : WATCH_INIT_CAP;
        struct watch_entry* ne = (struct watch_entry*)realloc(st->entries, ncap * sizeof(*ne));
        if (ne == NULL) {
            static int warned = 0;
            if (!warned) {
                fprintf(stderr, "ipfswatch: out of memory past %zu file(s); the rest are invisible\n", st->cap);
                warned = 1;
            }
            return;
        }
        st->entries = ne;
        st->cap = ncap;
    }
    snprintf(st->entries[st->count].path, WATCH_MAX_PATH, "%s", path);
    st->entries[st->count].mtime = sb->st_mtime;
    st->entries[st->count].size = sb->st_size;
    st->entries[st->count].seen = 1;
    watch_index_insert(st, st->count);
    st->count++;
}

/* entering dir: push its .ipfsignore when present (the root's own file is
 * the base ruleset and is skipped here). Rules are scoped to the directory
 * by loading them with base_rel = the dir's root-relative path. */
static struct watch_frame* watch_frame_push(struct watch_ignore* ig, const char* dir, struct watch_frame* top) {
    if (ig->no_ignore)
        return top;
    const char* rel = dir + ig->root_len;
    while (*rel == '/')
        rel++;
    if (*rel == '\0')
        return top;
    char p[WATCH_MAX_PATH];
    int n = snprintf(p, sizeof(p), "%s/.ipfsignore", dir);
    if (n <= 0 || (size_t)n >= sizeof(p))
        return top;
    struct stat sb;
    if (stat(p, &sb) != 0 || !S_ISREG(sb.st_mode))
        return top;
    struct IpfsIgnoreRules* rules = ipfs_ignore_rules_new();
    if (rules == NULL)
        return top;
    if (ipfs_ignore_rules_load_file(rules, p, rel) < 0) {
        ipfs_ignore_rules_free(rules);
        return top;
    }
    struct watch_frame* f = (struct watch_frame*)calloc(1, sizeof(*f));
    if (f == NULL) {
        ipfs_ignore_rules_free(rules);
        return top;
    }
    f->rules = rules;
    f->parent = top;
    return f;
}

static void watch_frame_pop(struct watch_frame** top) {
    struct watch_frame* f = *top;
    if (f == NULL)
        return;
    *top = f->parent;
    ipfs_ignore_rules_free(f->rules);
    free(f);
}

static void watch_scan_path(struct watch_state* st, const char* path, struct watch_ignore* ig, struct watch_frame** top) {
    struct stat sb;
    if (lstat(path, &sb) != 0)
        return;
    if (ig != NULL) {
        const char* rel = path + ig->root_len;
        while (*rel == '/')
            rel++;
        /* the rules file itself is never added, at any depth (#35
         * convention — keeps CID parity with kubo adding the same
         * pre-filtered tree) */
        const char* bn = strrchr(rel, '/');
        bn = bn != NULL ? bn + 1 : rel;
        if (strcmp(bn, ".ipfsignore") == 0)
            return;
        if (!ig->no_ignore && *rel != '\0') {
            /* deepest rules file with a decision wins (gitignore nested
             * precedence); the root rules decide last */
            int decided = -1;
            if (top != NULL) {
                for (const struct watch_frame* f = *top; f != NULL; f = f->parent) {
                    decided = ipfs_ignore_match_state(f->rules, rel, S_ISDIR(sb.st_mode));
                    if (decided >= 0)
                        break;
                }
            }
            if (decided < 0 && ig->rules != NULL)
                decided = ipfs_ignore_match(ig->rules, rel, S_ISDIR(sb.st_mode)) ? 1 : 0;
            if (decided == 1)
                return;
        }
    }
    if (S_ISDIR(sb.st_mode))
        watch_scan_dir(st, path, ig, top);
    else if (S_ISREG(sb.st_mode))
        watch_note(st, path, &sb);
}

static void watch_scan_dir(struct watch_state* st, const char* dir, struct watch_ignore* ig, struct watch_frame** top) {
    int pushed = 0;
    if (ig != NULL && top != NULL) {
        struct watch_frame* before = *top;
        *top = watch_frame_push(ig, dir, *top);
        pushed = (*top != before);
    }
    DIR* d = opendir(dir);
    if (d == NULL) {
        if (pushed)
            watch_frame_pop(top);
        return;
    }
    struct dirent* de;
    char child[WATCH_MAX_PATH];
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
            continue;
        int n = snprintf(child, sizeof(child), "%s/%s", dir, de->d_name);
        if (n <= 0 || (size_t)n >= sizeof(child))
            continue;
        watch_scan_path(st, child, ig, top);
    }
    closedir(d);
    if (pushed)
        watch_frame_pop(top);
}

/* accumulate the daemon's response JSON (and echo it to stdout) */
struct watch_resp { char buf[1024]; size_t len; };
static size_t watch_collect_cb(char* ptr, size_t size, size_t nmemb, void* userdata) {
    struct watch_resp* r = (struct watch_resp*)userdata;
    size_t n = size * nmemb;
    fwrite(ptr, size, nmemb, stdout);
    if (r != NULL && r->len + n < sizeof(r->buf) - 1) {
        memcpy(r->buf + r->len, ptr, n);
        r->len += n;
        r->buf[r->len] = '\0';
    }
    return n;
}

/* base64url (unpadded) — for the pubsub topic URL arg (kubo's contract) */
static void watch_b64u(const char* in, char* out, size_t cap) {
    static const char TBL[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    size_t o = 0, tl = strlen(in);
    for (size_t i = 0; i < tl && o + 5 < cap; i += 3) {
        unsigned n = (unsigned char)in[i] << 16;
        size_t rem = tl - i;
        if (rem > 1) n |= (unsigned char)in[i + 1] << 8;
        if (rem > 2) n |= (unsigned char)in[i + 2];
        out[o++] = TBL[(n >> 18) & 63];
        out[o++] = TBL[(n >> 12) & 63];
        if (rem > 1) out[o++] = TBL[(n >> 6) & 63];
        if (rem > 2) out[o++] = TBL[n & 63];
    }
    out[o] = '\0';
}

/* #51: announce an add on the association topic as {"name","cid"} JSON */
static void watch_publish_add(const char* api, const char* topic, const char* cid_json) {
    /* pull the Hash out of the add response */
    const char* h = strstr(cid_json, "\"Hash\":\"");
    if (h == NULL)
        return;
    h += 8;
    char cid[128];
    size_t i = 0;
    while (h[i] && h[i] != '"' && i < sizeof(cid) - 1) { cid[i] = h[i]; i++; }
    cid[i] = '\0';
    if (cid[0] == '\0')
        return;
    char payload[512];
    snprintf(payload, sizeof(payload), "{\"cid\":\"%s\"}", cid);
    char enc[600];
    enc[0] = 'u';
    watch_b64u(topic, enc + 1, sizeof(enc) - 1);
    char url[768];
    snprintf(url, sizeof(url), "http://%s/api/v0/pubsub/pub?arg=%s", api, enc);
    CURL* curl = curl_easy_init();
    if (curl == NULL)
        return;
    curl_mime* mime = curl_mime_init(curl);
    curl_mimepart* part = curl_mime_addpart(mime);
    curl_mime_name(part, "file");
    curl_mime_data(part, payload, strlen(payload));
    struct curl_slist* hdrs = curl_slist_append(NULL, "Expect:");
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_MIMEPOST, mime);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);
    curl_easy_perform(curl);
    curl_slist_free_all(hdrs);
    curl_mime_free(mime);
    curl_easy_cleanup(curl);
}

/* discard sink for response bodies we swallow (NULL WRITEFUNCTION does
 * NOT discard: it makes curl fwrite() to WRITEDATA, and WRITEDATA NULL
 * segfaults in flockfile as soon as the response has a body — the
 * swarm/join crash against a live daemon). */
static size_t watch_discard_write_cb(char* ptr, size_t size, size_t nmemb, void* userdata) {
    (void)ptr; (void)userdata;
    return size * nmemb;
}

/* join the topic association via the daemon's rendezvous loop (#51) */
static void watch_join_topic(const char* api, const char* topic) {
    CURL* curl = curl_easy_init();
    if (curl == NULL)
        return;
    char* earg = curl_easy_escape(curl, topic, (int)strlen(topic));
    char url[512];
    snprintf(url, sizeof(url), "http://%s/api/v0/swarm/join?arg=%s", api, earg ? earg : topic);
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);
    struct watch_resp r; memset(&r, 0, sizeof(r));
    /* swallow the response body (stdout stays add-lines only) */
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, watch_discard_write_cb);
    curl_easy_perform(curl);
    if (earg) curl_free(earg);
    curl_easy_cleanup(curl);
    fprintf(stderr, "ipfswatch: joined topic association '%s'\n", topic);
}

static int watch_add_file_printing(const char* api, const char* path, const char* topic) {
    FILE* f = fopen(path, "rb");
    if (f == NULL)
        return 0;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (len < 0) {
        fclose(f);
        return 0;
    }
    char* buf = (char*)malloc((size_t)len + 1);
    if (buf == NULL) {
        fclose(f);
        return 0;
    }
    size_t got = fread(buf, 1, (size_t)len, f);
    fclose(f);

    const char* base = strrchr(path, '/');
    base = base ? base + 1 : path;

    CURL* curl = curl_easy_init();
    if (curl == NULL) {
        free(buf);
        return 0;
    }
    char url[256];
    snprintf(url, sizeof(url), "http://%s/api/v0/add", api);
    curl_mime* mime = curl_mime_init(curl);
    curl_mimepart* part = curl_mime_addpart(mime);
    curl_mime_name(part, "file");
    curl_mime_filename(part, base);
    curl_mime_data(part, buf, got);

    struct curl_slist* hdrs = curl_slist_append(NULL, "Expect:");
    struct watch_resp resp; memset(&resp, 0, sizeof(resp));
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_MIMEPOST, mime);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, watch_collect_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
    CURLcode rc = curl_easy_perform(curl);
    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    curl_slist_free_all(hdrs);
    curl_mime_free(mime);
    curl_easy_cleanup(curl);
    free(buf);
    if (rc == CURLE_OK && code == 200) {
        printf("\n");
        fflush(stdout);
        if (topic != NULL)
            watch_publish_add(api, topic, resp.buf);
        return 1;
    }
    fprintf(stderr, "ipfswatch: add failed for %s (curl rc=%d http=%ld)\n", path, (int)rc, code);
    return 0;
}

int ipfs_ipfswatch(int argc, char** argv) {
    const char* api = "127.0.0.1:5011";
    const char* topic = NULL;
    int interval_ms = 1000;
    int once = 0;
    int no_ignore = 0;
    const char* roots[WATCH_MAX_FILES];
    int root_count = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--api") == 0 && i + 1 < argc) {
            api = argv[++i];
        } else if (strcmp(argv[i], "--topic") == 0 && i + 1 < argc) {
            topic = argv[++i];
        } else if (strcmp(argv[i], "--interval") == 0 && i + 1 < argc) {
            interval_ms = atoi(argv[++i]);
            if (interval_ms < 50)
                interval_ms = 50;
        } else if (strcmp(argv[i], "--once") == 0) {
            once = 1;
        } else if (strcmp(argv[i], "--no-ignore") == 0) {
            no_ignore = 1;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            watch_usage(stdout);
            return 1;
        } else if (strcmp(argv[i], "--version") == 0 || strcmp(argv[i], "-version") == 0) {
            printf("ipfswatch (c-ipfs) version %s\n", C_IPFS_VERSION);
            return 1; /* nonzero = handled; main.c maps it to exit 0 */
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "ipfswatch: unknown flag %s\n", argv[i]);
            watch_usage(stderr);
            return 0;
        } else {
            if (root_count < WATCH_MAX_FILES)
                roots[root_count++] = argv[i];
        }
    }
    if (root_count == 0) {
        watch_usage(stderr);
        return 0;
    }

    curl_global_init(CURL_GLOBAL_DEFAULT);

    /* #51: join the topic association (DHT rendezvous) so related
     * watchers find each other; each add is announced on the topic */
    if (topic != NULL)
        watch_join_topic(api, topic);

    /* scan states: small structs; the file tables grow on demand */
    struct watch_state* prev = (struct watch_state*)calloc(1, sizeof(*prev));
    struct watch_state* cur = (struct watch_state*)calloc(1, sizeof(*cur));
    struct watch_ignore* igs = (struct watch_ignore*)calloc((size_t)root_count, sizeof(*igs));
    if (prev == NULL || cur == NULL || igs == NULL) {
        fprintf(stderr, "ipfswatch: out of memory\n");
        free(prev);
        free(cur);
        free(igs);
        return 0;
    }
    for (int r = 0; r < root_count; r++)
        igs[r].no_ignore = no_ignore;

    if (once) {
        for (int r = 0; r < root_count; r++) {
            struct watch_frame* top = NULL;
            watch_ignore_refresh(&igs[r], roots[r]);
            watch_scan_path(prev, roots[r], &igs[r], &top);
        }
        int ok = 1;
        for (size_t i = 0; i < prev->count; i++)
            ok &= watch_add_file_printing(api, prev->entries[i].path, topic);
        for (int r = 0; r < root_count; r++)
            if (igs[r].rules != NULL)
                ipfs_ignore_rules_free(igs[r].rules);
        free(prev->entries);
        free(prev->index);
        free(cur->entries);
        free(cur->index);
        free(igs);
        free(prev);
        free(cur);
        return ok ? 1 : 0;
    }

    /* baseline snapshot (existing files are not re-added — kubo's
     * ipfswatch adds on CHANGE) */
    for (int r = 0; r < root_count; r++) {
        struct watch_frame* top = NULL;
        watch_ignore_refresh(&igs[r], roots[r]);
        watch_scan_path(prev, roots[r], &igs[r], &top);
    }
    fprintf(stderr, "ipfswatch: watching %d path(s) via http://%s (interval %dms, %zu file(s))\n",
            root_count, api, interval_ms, prev->count);

    for (;;) {
        usleep((useconds_t)interval_ms * 1000);
        watch_state_reset(cur);
        for (int r = 0; r < root_count; r++) {
            struct watch_frame* top = NULL;
            watch_ignore_refresh(&igs[r], roots[r]);
            watch_scan_path(cur, roots[r], &igs[r], &top);
        }
        /* new or changed files */
        for (size_t i = 0; i < cur->count; i++) {
            long j = watch_find(prev, cur->entries[i].path);
            int changed = (j < 0) ||
                          (cur->entries[i].mtime != prev->entries[j].mtime ||
                           cur->entries[i].size != prev->entries[j].size);
            if (changed)
                watch_add_file_printing(api, cur->entries[i].path, topic);
        }
        struct watch_state* tmp = prev;
        prev = cur;
        cur = tmp;
    }
}
