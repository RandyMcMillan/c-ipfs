/* #53 option E: see btc_cadence.h. Protocol essentials (message framing,
 * version payload layout, handshake order, timeouts) ported from
 * seeder.bitcoincore.dev bitcoin.cpp — reimplemented in C on our sha256. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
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
    const char *ua = "/c-ipfs:0.1.53/";
    size_t ua_len = strlen(ua);
    if (cap < 90 + ua_len)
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

static int cmp_long(const void *a, const void *b) {
    long x = *(const long *)a, y = *(const long *)b;
    return x < y ? -1 : x > y ? 1 : 0;
}

/* one resolved address: connect, handshake, harvest start_height */
static long btc_query_addr(const struct sockaddr *sa, socklen_t slen, uint32_t magic) {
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
    long heights[BTC_MAX_CANDIDATES];
    struct btc_cand cands[BTC_MAX_CANDIDATES];
    size_t nc = btc_collect_candidates(hosts, n_hosts, port, cands, BTC_MAX_CANDIDATES);
    for (size_t i = 0; i < nc; i++) {
        long h = btc_query_addr((struct sockaddr *)&cands[i].ss, cands[i].slen, magic);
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
