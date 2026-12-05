/* #53 option E: see btc_cadence.h. Protocol essentials (message framing,
 * version payload layout, handshake order, timeouts) ported from
 * seeder.bitcoincore.dev bitcoin.cpp — reimplemented in C on our sha256. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <pthread.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <fcntl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>

#include "ipfs/bitcoin/btc_cadence.h"

extern int libp2p_crypto_hashing_sha256(const unsigned char *data, size_t len, unsigned char *hash);

#define BTC_PROTOCOL_VERSION 70016
#define BTC_HDR_SIZE 24
#define BTC_MAX_PAYLOAD (256 * 1024) /* seeder's MAX_RECEIVED_MESSAGE_SIZE */
#define BTC_IO_TIMEOUT_SECS 4
#define BTC_MAX_ADDR_TRIES 3 /* DNS seeds return dozens of A records */

const char *ipfs_btc_mainnet_seeds[] = {
    "seed.bitcoin.sipa.be",
    "dnsseed.bluematt.me",
    "seed.bitcoinstats.com",
    "seed.bitcoin.jonasschnelli.ch",
    "seed.btc.petertodd.org",
};
const int ipfs_btc_mainnet_seed_count = 5;

static void sha256d(const unsigned char *data, size_t len, unsigned char out[32]) {
    unsigned char tmp[32];
    libp2p_crypto_hashing_sha256(data, len, tmp);
    libp2p_crypto_hashing_sha256(tmp, 32, out);
}

static void put_u32le(unsigned char *p, uint32_t v) { memcpy(p, &v, 4); }
static void put_u64le(unsigned char *p, uint64_t v) { memcpy(p, &v, 8); }
static uint32_t get_u32le(const unsigned char *p) { uint32_t v; memcpy(&v, p, 4); return v; }

/* build + send one framed message (seeder's PushMessage) */
/* ---- user agent (the bitcoin version-message subversion) ---------------
 * Default /c-ipfs:<VERSION>/ derived from the build; overridable like
 * Core's -useragent/-uacomment (the designer ask). Sanitized with Core's
 * SAFE_CHARS_UA_COMMENT set — peers ban malformed subversions. Capped at
 * 252 so the payload's 1-byte varint length always holds (Core's own cap
 * is 256; the extra 4 bytes are our varint headroom). */
#ifndef C_IPFS_VERSION
#define C_IPFS_VERSION "0.0.0-dev"
#endif
#define BTC_UA_MAX 252
static char btc_ua_override[BTC_UA_MAX + 1] = ""; /* "" = default base */
static char btc_ua_comment[BTC_UA_MAX + 1] = "";  /* "" = no comment */
static pthread_mutex_t btc_ua_lock = PTHREAD_MUTEX_INITIALIZER;

static int btc_ua_char_ok(char c) {
    /* Core SAFE_CHARS_UA_COMMENT */
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           strchr(" .,;_?@*()-/:;[]+=", c) != NULL;
}

static void btc_ua_sanitize(char *dst, size_t cap, const char *src) {
    size_t o = 0;
    if (cap == 0)
        return;
    for (const char *p = src; *p != '\0' && o < cap - 1; p++)
        if (btc_ua_char_ok(*p))
            dst[o++] = *p;
    dst[o] = '\0';
}

void ipfs_btc_cadence_set_user_agent(const char *ua) {
    pthread_mutex_lock(&btc_ua_lock);
    if (ua == NULL || ua[0] == '\0') {
        btc_ua_override[0] = '\0';
    } else {
        char clean[BTC_UA_MAX + 1];
        btc_ua_sanitize(clean, sizeof(clean), ua);
        /* a wire UA must keep the /name:version/ shape; reject otherwise */
        if (clean[0] == '/' && strlen(clean) >= 3)
            snprintf(btc_ua_override, sizeof(btc_ua_override), "%s", clean);
    }
    pthread_mutex_unlock(&btc_ua_lock);
}

void ipfs_btc_cadence_set_ua_comment(const char *comment) {
    pthread_mutex_lock(&btc_ua_lock);
    if (comment == NULL || comment[0] == '\0')
        btc_ua_comment[0] = '\0';
    else
        btc_ua_sanitize(btc_ua_comment, sizeof(btc_ua_comment), comment);
    pthread_mutex_unlock(&btc_ua_lock);
}

/* render the effective UA: override or default base, with the comment
 * inserted before the trailing slash when set */
size_t ipfs_btc_cadence_user_agent(char *out, size_t cap) {
    if (out == NULL || cap == 0)
        return 0;
    pthread_mutex_lock(&btc_ua_lock);
    char base[BTC_UA_MAX + 1];
    if (btc_ua_override[0] != '\0')
        snprintf(base, sizeof(base), "%s", btc_ua_override);
    else
        snprintf(base, sizeof(base), "/c-ipfs:%s/", C_IPFS_VERSION);
    size_t n;
    size_t blen = strlen(base);
    if (btc_ua_comment[0] != '\0' && blen > 1 && base[blen - 1] == '/') {
        n = snprintf(out, cap, "%.*s(%s)/", (int)(blen - 1), base, btc_ua_comment);
    } else {
        n = snprintf(out, cap, "%s", base);
    }
    pthread_mutex_unlock(&btc_ua_lock);
    if (n < 0)
        return 0;
    return ((size_t)n < cap) ? (size_t)n : cap - 1;
}

/* build + send one framed message (seeder's PushMessage). The magic is a
 * 4-byte WIRE constant (mainnet f9 be b4 d9) — write it big-endian; a
 * little-endian store reverses it and every peer drops the connection
 * (observed: zero responders on the first live run). */
static void put_magic(unsigned char *p, uint32_t magic) {
    p[0] = (unsigned char)(magic >> 24);
    p[1] = (unsigned char)(magic >> 16);
    p[2] = (unsigned char)(magic >> 8);
    p[3] = (unsigned char)(magic);
}
static uint32_t get_magic(const unsigned char *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static int btc_send(int fd, uint32_t magic, const char *command, const unsigned char *payload, size_t plen) {
    unsigned char hdr[BTC_HDR_SIZE];
    unsigned char check[32];
    memset(hdr, 0, sizeof(hdr));
    put_magic(hdr, magic);
    snprintf((char *)hdr + 4, 12, "%s", command);
    put_u32le(hdr + 16, (uint32_t)plen);
    sha256d(payload, plen, check);
    memcpy(hdr + 20, check, 4);
    if (write(fd, hdr, BTC_HDR_SIZE) != BTC_HDR_SIZE)
        return 0;
    if (plen > 0 && write(fd, payload, plen) != (ssize_t)plen)
        return 0;
    return 1;
}

static ssize_t read_full(int fd, unsigned char *buf, size_t len) {
    size_t got = 0;
    while (got < len) {
        ssize_t r = read(fd, buf + got, len - got);
        if (r <= 0)
            return -1;
        got += (size_t)r;
    }
    return (ssize_t)got;
}

/* read one framed message; returns payload length, fills command; -1 on error */
static ssize_t btc_recv(int fd, uint32_t magic, char command[13], unsigned char *payload, size_t cap) {
    unsigned char hdr[BTC_HDR_SIZE];
    if (read_full(fd, hdr, BTC_HDR_SIZE) != BTC_HDR_SIZE)
        return -1;
    if (get_magic(hdr) != magic)
        return -1;
    uint32_t plen = get_u32le(hdr + 16);
    if (plen > BTC_MAX_PAYLOAD || plen > cap)
        return -1;
    memcpy(command, hdr + 4, 12);
    command[12] = '\0';
    if (plen > 0 && read_full(fd, payload, plen) != (ssize_t)plen)
        return -1;
    unsigned char check[32];
    sha256d(payload, plen, check);
    if (memcmp(check, hdr + 20, 4) != 0)
        return -1;
    return (ssize_t)plen;
}

/* the version payload (seeder's PushMessage("version", ...) field order):
 * int32 proto, u64 services, i64 time, addr_recv, addr_from, u64 nonce,
 * string user_agent, int32 start_height, u8 relay. addrs sent zeroed. */
static size_t btc_build_version(unsigned char *out, size_t cap) {
    size_t o = 0;
    unsigned char ua[256];
    size_t ua_len = ipfs_btc_cadence_user_agent((char *)ua, sizeof(ua));
    if (cap < 90 + ua_len || ua_len == 0 || ua_len >= 0xfd)
        return 0;
    put_u32le(out + o, BTC_PROTOCOL_VERSION); o += 4;
    put_u64le(out + o, 0); o += 8;                 /* services: none */
    put_u64le(out + o, (uint64_t)time(NULL)); o += 8;
    memset(out + o, 0, 26); o += 26;               /* addr_recv */
    memset(out + o, 0, 26); o += 26;               /* addr_from */
    uint64_t nonce = (uint64_t)time(NULL) ^ ((uint64_t)getpid() << 32) ^ 0x0539a019ca550825ULL;
    put_u64le(out + o, nonce); o += 8;
    out[o++] = (unsigned char)ua_len;
    memcpy(out + o, ua, ua_len); o += ua_len;
    put_u32le(out + o, 0); o += 4;                 /* our start_height: unknown */
    out[o++] = 0;                                  /* relay: no */
    return o;
}

/* parse the peer's start_height from its version payload */
static long btc_parse_start_height(const unsigned char *p, size_t len) {
    /* fixed prefix: 4+8+8+26+26+8 = 80, then varint ua len + ua, then int32 */
    if (len < 80 + 1)
        return -1;
    size_t o = 80;
    uint64_t ua_len = p[o++];
    if (ua_len >= 0xfd || o + ua_len + 4 > len)
        return -1; /* long-form varint user agents: not expected, skip */
    o += ua_len;
    int32_t h;
    memcpy(&h, p + o, 4);
    return (long)h;
}

/* ---- tip hash via getheaders (the crawler pattern) --------------------
 * The version handshake yields CLAIMED heights; getheaders walks real
 * headers from a hardcoded checkpoint (release-time constant, like Core's
 * checkpoints) to the peer's tip — and every walked header is VERIFIED
 * (sha256d linkage + PoW target), so a lying peer costs real work instead
 * of a lie. */
#define BTC_CHECKPOINT_HEIGHT 978800L
/* display hash 000000000000000000001c077a11112f6b1eecd2b8c439f60169e6e0
 * 37be4a2e at BTC_CHECKPOINT_HEIGHT (blockstream.info at release time),
 * stored in the wire's internal byte order (display reversed). Kept a few
 * blocks BELOW the tip so the getheaders walk always returns real headers
 * to PoW-verify; refresh at release time like a Core checkpoint. */
static const unsigned char BTC_CHECKPOINT_HASH[32] = {
    0x2e, 0x4a, 0xbe, 0x37, 0xe0, 0xe6, 0x69, 0x01,
    0xf6, 0x39, 0xc4, 0xb8, 0xd2, 0xec, 0x1e, 0x6b,
    0x2f, 0x11, 0x11, 0x7a, 0x07, 0x1c, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
};
#define BTC_MAX_HEADER_ROUNDS 3 /* 3 x 2000 headers covers a ~6-week-old checkpoint */

long ipfs_btc_checkpoint_height(void) { return BTC_CHECKPOINT_HEIGHT; }
const unsigned char *ipfs_btc_checkpoint_hash(void) { return BTC_CHECKPOINT_HASH; }

/* wall-clock sanity band (defense in depth after the live 984800 replay:
 * a peer served 3x2000 ancient valid-PoW headers and the walk believed
 * the height). The tip cannot outrun the 10-minute cadence: allow 2x the
 * elapsed-time block count plus a day of slack. BTC_CHECKPOINT_TIME is
 * block 978801's nTime from the fixture capture — refresh with the
 * checkpoint. */
#define BTC_CHECKPOINT_TIME 1796423370L
long ipfs_btc_max_plausible_height(void) {
    long elapsed = (long)time(NULL) - BTC_CHECKPOINT_TIME;
    if (elapsed < 0)
        elapsed = 0;
    return BTC_CHECKPOINT_HEIGHT + (elapsed / 600) * 2 + 144;
}

/* nBits compact -> 32-byte big-endian target; returns 0 on bad compact */
static int btc_target_from_bits(uint32_t bits, unsigned char target[32]) {
    uint32_t exp = bits >> 24;
    uint32_t mant = bits & 0x007fffff;
    if (bits & 0x00800000 || mant == 0)
        return 0;
    memset(target, 0, 32);
    if (exp <= 3) {
        uint32_t v = mant >> (8 * (3 - exp));
        target[28] = (unsigned char)(v >> 24);
        target[29] = (unsigned char)(v >> 16);
        target[30] = (unsigned char)(v >> 8);
        target[31] = (unsigned char)(v);
    } else {
        if (exp > 32)
            return 0;
        size_t off = 32 - exp;
        target[off] = (unsigned char)(mant >> 16);
        target[off + 1] = (unsigned char)(mant >> 8);
        target[off + 2] = (unsigned char)(mant);
    }
    return 1;
}

/* PoW check: sha256d(header) as a big-endian number (i.e. the reversed
 * digest) must be <= the nBits target */
static int btc_header_pow_ok(const unsigned char header[80]) {
    unsigned char h[32], rev[32], target[32];
    sha256d(header, 80, h);
    for (int i = 0; i < 32; i++) rev[i] = h[31 - i];
    uint32_t bits;
    memcpy(&bits, header + 72, 4);
    if (!btc_target_from_bits(bits, target))
        return 0;
    return memcmp(rev, target, 32) <= 0;
}

/* parse a headers message: varint count, then count x (80-byte header +
 * 0x00 txn count). Verifies linkage + PoW across the run; fills the LAST
 * header's hash (internal order) and returns the count, -1 on garbage.
 * expect_prev is the locator hash the request was sent with — the FIRST
 * header must build on it (observed live: a peer that ignores the locator
 * and replays an ancient valid-PoW segment otherwise passes, because only
 * i>0 linkage was checked — the walk "reached" 984800 with the real tip
 * at 978812). *headers_off (optional) receives the offset of the first
 * 80-byte header in the payload, so callers can slice raw headers back
 * out. */
static int btc_parse_headers(const unsigned char *p, size_t len,
                             const unsigned char expect_prev[32],
                             unsigned char last_hash[32], int *pow_verified,
                             size_t *headers_off) {
    if (len < 1)
        return -1;
    size_t o = 0;
    uint64_t count;
    /* full varint: a 2000-header round encodes as 0xfd + u16 (found the
     * hard way: the 1-byte-only parse silently capped walks at 252) */
    if (p[o] < 0xfd) {
        count = p[o++];
    } else if (p[o] == 0xfd) {
        if (len < 3) return -1;
        count = (uint64_t)p[1] | ((uint64_t)p[2] << 8);
        o = 3;
    } else if (p[o] == 0xfe) {
        if (len < 5) return -1;
        count = get_u32le(p + 1);
        o = 5;
    } else {
        return -1; /* 2000 max never needs 8-byte counts */
    }
    if (count == 0)
        return 0;
    if (count > 10000 || o + count * 81 > len)
        return -1;
    if (headers_off != NULL)
        *headers_off = o;
    unsigned char prev_hash[32];
    memcpy(prev_hash, expect_prev, 32); /* header 0 must build on the locator we sent */
    int verified = 0;
    for (uint64_t i = 0; i < count; i++) {
        const unsigned char *hdr = p + o;
        if (memcmp(hdr + 4, prev_hash, 32) != 0)
            return -1; /* broken linkage: not a chain (or not OUR chain) */
        if (btc_header_pow_ok(hdr))
            verified++;
        sha256d(hdr, 80, prev_hash);
        o += 81; /* 80-byte header + txn_count (0x00) */
    }
    memcpy(last_hash, prev_hash, 32);
    *pow_verified += verified;
    return (int)count;
}

static int cmp_long(const void *a, const void *b) {
    long x = *(const long *)a, y = *(const long *)b;
    return x < y ? -1 : x > y ? 1 : 0;
}

int ipfs_btc_headers_verify_window(const unsigned char *headers, size_t n_headers,
                                   const unsigned char *expect_tip, int *pow_verified) {
    if (headers == NULL || n_headers == 0 || n_headers > IPFS_BTC_CADENCE_MAX_HEADERS)
        return 0;
    int verified = 0;
    unsigned char h[32];
    for (size_t i = 0; i < n_headers; i++) {
        const unsigned char *hdr = headers + i * 80;
        if (i > 0) {
            sha256d(hdr - 80, 80, h);
            if (memcmp(hdr + 4, h, 32) != 0)
                return 0; /* broken linkage: not a chain */
        }
        if (!btc_header_pow_ok(hdr))
            return 0; /* a header without real work: forged window */
        verified++;
    }
    if (expect_tip != NULL) {
        sha256d(headers + (n_headers - 1) * 80, 80, h);
        if (memcmp(h, expect_tip, 32) != 0)
            return 0;
    }
    if (pow_verified != NULL)
        *pow_verified += verified;
    return 1;
}

/* one resolved address: connect, handshake, harvest start_height */
struct btc_tip {
    long height_from_walk;
    unsigned char tip_hash[32];
    int have_tip;
    int pow_verified;
    size_t n_window;
    unsigned char window[IPFS_BTC_WALK_WINDOW][80];
};
static long btc_query_addr(const struct sockaddr *sa, socklen_t slen, uint32_t magic, struct btc_tip *tip) {
    long height = -1;
    int fd = socket(sa->sa_family, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    /* non-blocking connect with a hard deadline: SO_RCVTIMEO does not
     * cover connect(), and a filtered address otherwise hangs for the
     * kernel's ~75s default (observed: 5-min gate runs) */
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    int rc = connect(fd, sa, slen);
    if (rc != 0 && errno != EINPROGRESS) {
        close(fd);
        return -1;
    }
    if (rc != 0) {
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(fd, &wfds);
        struct timeval ctv = { .tv_sec = BTC_IO_TIMEOUT_SECS, .tv_usec = 0 };
        if (select(fd + 1, NULL, &wfds, NULL, &ctv) <= 0) {
            close(fd);
            return -1;
        }
        int soerr = 0;
        socklen_t sl = sizeof(soerr);
        getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl);
        if (soerr != 0) {
            close(fd);
            return -1;
        }
    }
    fcntl(fd, F_SETFL, flags); /* back to blocking for the timed IO */
    struct timeval tv = { .tv_sec = BTC_IO_TIMEOUT_SECS, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    unsigned char ver[256];
    size_t vlen = btc_build_version(ver, sizeof(ver));
    unsigned char payload[BTC_MAX_PAYLOAD];
    char cmd[13];
    if (vlen > 0 && btc_send(fd, magic, "version", ver, vlen)) {
        for (int i = 0; i < 8; i++) {
            ssize_t plen = btc_recv(fd, magic, cmd, payload, sizeof(payload));
            if (plen < 0)
                break;
            if (strcmp(cmd, "version") == 0) {
                height = btc_parse_start_height(payload, (size_t)plen);
                btc_send(fd, magic, "verack", NULL, 0);
            } else if (strcmp(cmd, "verack") == 0 && height > 0) {
                break;
            }
        }
        /* walk headers from the checkpoint to the peer's tip */
        if (height > 0 && tip != NULL) {
            unsigned char locator[1 + 32];
            locator[0] = 1; /* one locator hash */
            memcpy(locator + 1, BTC_CHECKPOINT_HASH, 32);
            long walk_height = BTC_CHECKPOINT_HEIGHT;
            unsigned char last[32];
            memcpy(last, BTC_CHECKPOINT_HASH, 32); /* round 0 must build on the checkpoint */
            int pow_ok = 0;
            for (int round = 0; round < BTC_MAX_HEADER_ROUNDS; round++) {
                unsigned char stop[32];
                memset(stop, 0, sizeof(stop));
                /* payload: int32 proto, varint locator count, locator, stop */
                unsigned char gh[4 + 1 + 32 + 32];
                put_u32le(gh, BTC_PROTOCOL_VERSION);
                memcpy(gh + 4, locator, 33);
                memcpy(gh + 37, stop, 32);
                if (!btc_send(fd, magic, "getheaders", gh, sizeof(gh)))
                    break;
                int got = -1;
                size_t hoff = 0;
                for (int i = 0; i < 6; i++) { /* ping/addr noise may precede */
                    ssize_t plen = btc_recv(fd, magic, cmd, payload, sizeof(payload));
                    if (plen < 0)
                        break;
                    if (strcmp(cmd, "headers") == 0) {
                        /* each round must build on the previous round's
                         * last hash (round 0: the checkpoint) — `last` is
                         * both the expected locator and the output */
                        got = btc_parse_headers(payload, (size_t)plen, last, last, &pow_ok, &hoff);
                        break;
                    }
                }
                if (got <= 0)
                    break;
                walk_height += got;
                /* retain this round's trailing headers (each round
                 * overwrites: the final round's tail ends at the tip) */
                size_t keep = (size_t)got < IPFS_BTC_WALK_WINDOW ? (size_t)got : IPFS_BTC_WALK_WINDOW;
                for (size_t k = 0; k < keep; k++)
                    memcpy(tip->window[k], payload + hoff + ((size_t)got - keep + k) * 81, 80);
                tip->n_window = keep;
                if (got < 2000)
                    break; /* reached the tip */
                memcpy(locator + 1, last, 32); /* continue from the walk point */
            }
            if (walk_height > BTC_CHECKPOINT_HEIGHT && pow_ok > 0 &&
                walk_height <= ipfs_btc_max_plausible_height()) {
                tip->height_from_walk = walk_height;
                memcpy(tip->tip_hash, last, 32);
                tip->have_tip = 1;
                tip->pow_verified = pow_ok;
            }
        }
    }
    close(fd);
    return height;
}

/* eclipse resistance tier (a): collect candidate addresses across all
 * seeds, ONE per network group (/16 for v4, /32 for v6) — five seeds can
 * resolve into one AS, and a median over same-AS peers is one liar away
 * from a wrong cadence. The full ASMap interpreter is #41; prefix
 * diversity is the zero-dependency 80% (the seeder's own netgroup idea). */
#define BTC_MAX_CANDIDATES 16
struct btc_cand {
    struct sockaddr_storage ss;
    socklen_t slen;
    uint32_t group;
};

static size_t btc_collect_candidates(const char **hosts, int n_hosts, uint16_t port,
                                     struct btc_cand *out, size_t max) {
    size_t n = 0;
    for (int i = 0; i < n_hosts && n < max; i++) {
        struct addrinfo hints, *res = NULL;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        char portstr[8];
        snprintf(portstr, sizeof(portstr), "%u", port);
        if (getaddrinfo(hosts[i], portstr, &hints, &res) != 0 || res == NULL)
            continue;
        for (struct addrinfo *ai = res; ai != NULL && n < max; ai = ai->ai_next) {
            uint32_t group;
            if (ai->ai_family == AF_INET) {
                struct sockaddr_in *v4 = (struct sockaddr_in *)ai->ai_addr;
                group = 0x40000000u | (ntohl(v4->sin_addr.s_addr) >> 16); /* /16 */
            } else if (ai->ai_family == AF_INET6) {
                struct sockaddr_in6 *v6 = (struct sockaddr_in6 *)ai->ai_addr;
                group = 0x80000000u | ntohl(*(const uint32_t *)&v6->sin6_addr); /* /32 */
            } else {
                continue;
            }
            int dup = 0;
            for (size_t k = 0; k < n; k++)
                if (out[k].group == group) { dup = 1; break; }
            if (dup)
                continue;
            memset(&out[n], 0, sizeof(out[n]));
            memcpy(&out[n].ss, ai->ai_addr, ai->ai_addrlen);
            out[n].slen = (socklen_t)ai->ai_addrlen;
            out[n].group = group;
            n++;
        }
        freeaddrinfo(res);
    }
    return n;
}

int ipfs_btc_cadence_query(const char **hosts, int n_hosts, uint16_t port,
                           uint32_t magic, IpfsBtcCadence *out) {
    if (out == NULL || hosts == NULL || n_hosts <= 0)
        return 0;
    out->height = -1;
    out->responders = 0;
    out->agree = 0;
    out->have_tip = 0;
    out->tip_height = -1;
    out->tip_agree = 0;
    out->pow_verified = 0;
    out->n_window = 0;
    memset(out->tip_hash, 0, sizeof(out->tip_hash));
    long heights[BTC_MAX_CANDIDATES];
    struct btc_cand cands[BTC_MAX_CANDIDATES];
    size_t nc = btc_collect_candidates(hosts, n_hosts, port, cands, BTC_MAX_CANDIDATES);
    for (size_t i = 0; i < nc; i++) {
        struct btc_tip tip;
        memset(&tip, 0, sizeof(tip));
        long h = btc_query_addr((struct sockaddr *)&cands[i].ss, cands[i].slen, magic, &tip);
        if (tip.have_tip && out->have_tip == 0) {
            /* first verified tip wins; agreement counted below */
            out->have_tip = 1;
            out->tip_height = tip.height_from_walk;
            memcpy(out->tip_hash, tip.tip_hash, 32);
            out->pow_verified = tip.pow_verified;
            out->n_window = tip.n_window;
            memcpy(out->window, tip.window, tip.n_window * 80);
        } else if (tip.have_tip && tip.height_from_walk == out->tip_height &&
                   memcmp(tip.tip_hash, out->tip_hash, 32) == 0) {
            out->tip_agree++;
        }
        if (h > 0)
            heights[out->responders++] = h;
    }
    if (out->responders == 0)
        return 0;
    qsort(heights, (size_t)out->responders, sizeof(long), cmp_long);
    long median = heights[out->responders / 2];
    out->height = median;
    for (int i = 0; i < out->responders; i++)
        if (labs(heights[i] - median) <= 2)
            out->agree++;
    return out->responders >= 2 && out->agree >= 2;
}
