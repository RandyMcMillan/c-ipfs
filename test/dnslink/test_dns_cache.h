#ifndef TEST_DNS_CACHE_H
#define TEST_DNS_CACHE_H

#include <string.h>
#include <stdlib.h>
#include <time.h>

/* Prototypes from dnslink/dns_cache.c */
int dns_cache_get(const char *domain, char *out_path, size_t max_len);
void dns_cache_put(const char *domain, const char *resolved_path, uint32_t ttl_sec);

int test_dns_cache_put_get(void) {
    dns_cache_put("example.com", "/ipfs/QmTest", 300);
    char out[256];
    int ret = dns_cache_get("example.com", out, sizeof(out));
    return ret && strcmp(out, "/ipfs/QmTest") == 0;
}

int test_dns_cache_miss(void) {
    char out[256];
    return !dns_cache_get("nonexistent.example.com", out, sizeof(out));
}

int test_dns_cache_bounds_and_expiry(void) {
    /* Zero-length output buffer must not underflow out_path[-1] */
    dns_cache_put("zero.example.com", "/ipfs/QmZero", 300);
    if (dns_cache_get("zero.example.com", NULL, 0) != 0)
        return 0;

    /* Overlong domain / path must be rejected rather than truncated into a collision */
    char long_domain[300];
    memset(long_domain, 'a', sizeof(long_domain) - 1);
    long_domain[sizeof(long_domain) - 1] = '\0';
    dns_cache_put(long_domain, "/ipfs/QmLong", 300);
    char out[600];
    if (dns_cache_get(long_domain, out, sizeof(out)) != 0)
        return 0;

    /* Expired entry must miss and be evicted */
    dns_cache_put("expired.example.com", "/ipfs/QmOld", 1);
    if (!dns_cache_get("expired.example.com", out, sizeof(out)))
        return 0;
    struct timespec ts = { .tv_sec = 2, .tv_nsec = 0 };
    nanosleep(&ts, NULL);
    if (dns_cache_get("expired.example.com", out, sizeof(out)) != 0)
        return 0;

    return 1;
}

#endif
