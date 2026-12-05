#pragma once

#include <string.h>

#include "ipfs/bitcoin/btc_relay.h"
#include "btc_fixture.h"

/* Codec + verification tests for the #53b cadence relay, over a REAL
 * mainnet window (btc_fixture.h, captured via the production query path).
 * The fixture is buried chain data: deterministic forever. */

static size_t btc_fix_msg(unsigned char *buf, size_t cap) {
    return ipfs_btc_cadence_msg_build(buf, cap, FIX_HEIGHT, 1796500000ULL,
                                      FIX_TIP, &FIX_HEADERS[0][0], FIX_N);
}

int test_btc_cadence_msg_roundtrip() {
    unsigned char buf[4096];
    size_t len = btc_fix_msg(buf, sizeof(buf));
    if (len != 8 + 8 + 8 + 32 + 1 + FIX_N * 80)
        return 0;
    IpfsBtcCadenceMsg msg;
    if (!ipfs_btc_cadence_msg_parse(buf, len, &msg))
        return 0;
    if (msg.height != FIX_HEIGHT || msg.ts != 1796500000ULL)
        return 0;
    if (msg.n_headers != FIX_N)
        return 0;
    if (memcmp(msg.tip, FIX_TIP, 32) != 0)
        return 0;
    if (memcmp(msg.headers, FIX_HEADERS, FIX_N * 80) != 0)
        return 0;
    return 1;
}

int test_btc_cadence_msg_verify_real_window() {
    unsigned char buf[4096];
    size_t len = btc_fix_msg(buf, sizeof(buf));
    IpfsBtcCadenceMsg msg;
    if (len == 0 || !ipfs_btc_cadence_msg_verify_buf(buf, len, &msg))
        return 0;
    return msg.height == FIX_HEIGHT;
}

int test_btc_cadence_msg_rejects_tampered_pow() {
    unsigned char buf[4096];
    size_t len = btc_fix_msg(buf, sizeof(buf));
    /* flip one nonce byte (last 4 bytes of the 80-byte header) of a
     * mid-window header: the PoW check must fail */
    size_t off = 8 + 8 + 8 + 32 + 1 + (FIX_N / 2) * 80 + 79;
    buf[off] ^= 0x01;
    return ipfs_btc_cadence_msg_verify_buf(buf, len, NULL) == 0;
}

int test_btc_cadence_msg_rejects_broken_linkage() {
    unsigned char buf[4096];
    size_t len = btc_fix_msg(buf, sizeof(buf));
    /* swap two adjacent headers: each still has valid PoW, but the
     * prev-hash chain is broken */
    unsigned char *h0 = buf + 8 + 8 + 8 + 32 + 1 + 2 * 80;
    unsigned char tmp[80];
    memcpy(tmp, h0, 80);
    memcpy(h0, h0 + 80, 80);
    memcpy(h0 + 80, tmp, 80);
    return ipfs_btc_cadence_msg_verify_buf(buf, len, NULL) == 0;
}

int test_btc_cadence_msg_rejects_wrong_tip() {
    unsigned char buf[4096];
    size_t len = btc_fix_msg(buf, sizeof(buf));
    buf[8 + 8 + 8] ^= 0x01; /* first tip byte */
    return ipfs_btc_cadence_msg_verify_buf(buf, len, NULL) == 0;
}

int test_btc_cadence_msg_rejects_low_height() {
    unsigned char buf[4096];
    size_t len = ipfs_btc_cadence_msg_build(buf, sizeof(buf),
                                            (uint64_t)ipfs_btc_checkpoint_height() - 1,
                                            1796500000ULL, FIX_TIP,
                                            &FIX_HEADERS[0][0], FIX_N);
    if (len == 0)
        return 0;
    return ipfs_btc_cadence_msg_verify_buf(buf, len, NULL) == 0;
}

/* the 984800 replay class: a height the 10-minute cadence cannot reach
 * from the checkpoint is rejected even with a valid PoW window */
int test_btc_cadence_msg_rejects_implausible_height() {
    unsigned char buf[4096];
    size_t len = ipfs_btc_cadence_msg_build(buf, sizeof(buf),
                                            (uint64_t)ipfs_btc_max_plausible_height() + 1000,
                                            1796500000ULL, FIX_TIP,
                                            &FIX_HEADERS[0][0], FIX_N);
    if (len == 0)
        return 0;
    return ipfs_btc_cadence_msg_verify_buf(buf, len, NULL) == 0;
}

int test_btc_cadence_msg_rejects_bad_framing() {
    unsigned char buf[4096];
    size_t len = btc_fix_msg(buf, sizeof(buf));
    IpfsBtcCadenceMsg msg;
    if (ipfs_btc_cadence_msg_parse(buf, len - 1, &msg))
        return 0; /* truncated */
    if (ipfs_btc_cadence_msg_parse(buf, len + 1, &msg))
        return 0; /* trailing garbage (len+1 still inside buf) */
    buf[0] ^= 0x01;
    if (ipfs_btc_cadence_msg_parse(buf, len, &msg))
        return 0; /* bad magic */
    return 1;
}

/* ---- user agent knobs (--useragent/--uacomment, designer ask) ---------- */

int test_btc_ua_default_shape() {
    char ua[256];
    ipfs_btc_cadence_set_user_agent(NULL); /* ensure default */
    ipfs_btc_cadence_set_ua_comment(NULL);
    size_t n = ipfs_btc_cadence_user_agent(ua, sizeof(ua));
    if (n == 0 || n >= 0xfd)
        return 0;
    if (strncmp(ua, "/c-ipfs:", 8) != 0 || ua[n - 1] != '/')
        return 0;
    return 1;
}

int test_btc_ua_comment_inserted_before_trailing_slash() {
    char ua[256];
    ipfs_btc_cadence_set_user_agent(NULL);
    ipfs_btc_cadence_set_ua_comment("m1-test");
    size_t n = ipfs_btc_cadence_user_agent(ua, sizeof(ua));
    ipfs_btc_cadence_set_ua_comment(NULL);
    if (n == 0)
        return 0;
    return strstr(ua, "(m1-test)/") != NULL && strncmp(ua, "/c-ipfs:", 8) == 0;
}

int test_btc_ua_sanitizes_core_safe_chars() {
    char ua[256];
    ipfs_btc_cadence_set_user_agent(NULL);
    /* '<', '>', '!', '$' are outside Core's SAFE_CHARS_UA_COMMENT */
    ipfs_btc_cadence_set_ua_comment("a<b>c!$ d");
    size_t n = ipfs_btc_cadence_user_agent(ua, sizeof(ua));
    ipfs_btc_cadence_set_ua_comment(NULL);
    if (n == 0)
        return 0;
    return strstr(ua, "(abc d)/") != NULL;
}

int test_btc_ua_override_and_comment() {
    char ua[256];
    ipfs_btc_cadence_set_user_agent("/custom:1.0/");
    ipfs_btc_cadence_set_ua_comment("c1");
    size_t n = ipfs_btc_cadence_user_agent(ua, sizeof(ua));
    int ok = (n > 0 && strcmp(ua, "/custom:1.0(c1)/") == 0);
    /* an override without the /name:version/ shape is rejected */
    ipfs_btc_cadence_set_ua_comment(NULL);
    ipfs_btc_cadence_set_user_agent("no-slashes");
    n = ipfs_btc_cadence_user_agent(ua, sizeof(ua));
    ok = ok && (n > 0 && strcmp(ua, "/custom:1.0/") == 0);
    ipfs_btc_cadence_set_user_agent(NULL);
    return ok;
}
