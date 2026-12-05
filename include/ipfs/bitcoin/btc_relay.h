#pragma once
/* #53b: the bitcoin cadence relay. One node polls the bitcoin chain
 * (btc_cadence) and publishes {height, ts, tip, trailing PoW header
 * window} on the well-known pubsub topic; mesh peers re-verify the
 * window's proof-of-work (cheap: n sha256d) and adopt the height as
 * their cadence. No trusted issuer: the trailing window carries real
 * work, so a forged tip costs real hashpower; freshness comes from the
 * per-node monotonic last-height check and the weeble/wobble window.
 *
 * Wire format (all multi-byte fields little-endian):
 *   magic "BTCCAD01"          8 bytes
 *   height                    u64 — claimed tip height (>= checkpoint)
 *   ts                        u64 — publisher's wall clock at poll
 *   tip                       32 bytes, internal byte order
 *   n                         u8, 1..IPFS_BTC_CADENCE_MAX_HEADERS
 *   headers                   n x 80 raw headers, ending at tip
 *
 * The transport authenticates the publisher (gossipsub message
 * signatures); the payload itself is unsigned by design — its authority
 * is the proof-of-work, not the publisher's key. */
#include <stdint.h>
#include <stddef.h>

#include "ipfs/bitcoin/btc_cadence.h"

#define IPFS_BTC_CADENCE_TOPIC "btc-cadence/v1"

typedef struct {
    uint64_t height;
    uint64_t ts;
    unsigned char tip[32];
    size_t n_headers;
    unsigned char headers[IPFS_BTC_CADENCE_MAX_HEADERS][80];
} IpfsBtcCadenceMsg;

/* serialize; returns the message length, 0 on bad input / small cap */
size_t ipfs_btc_cadence_msg_build(unsigned char *out, size_t cap,
                                  uint64_t height, uint64_t ts,
                                  const unsigned char tip[32],
                                  const unsigned char *headers, size_t n_headers);

/* structural parse only (magic, lengths, bounds); returns 1 on success */
int ipfs_btc_cadence_msg_parse(const unsigned char *buf, size_t len, IpfsBtcCadenceMsg *out);

/* parse + full verification: PoW window (linkage + nBits target + tip
 * binding) and height sanity against the hardcoded checkpoint. This is
 * the only check a consumer needs before adopting the height. */
int ipfs_btc_cadence_msg_verify_buf(const unsigned char *buf, size_t len, IpfsBtcCadenceMsg *out);

/* ---- runtime (slice 3) -------------------------------------------------
 * Per-node adopted cadence state, fed by the relay poll (publisher side)
 * or the verified mesh stream (subscriber side). */
typedef struct {
    int have;              /* a cadence has been adopted */
    uint64_t height;
    unsigned char tip[32]; /* internal byte order */
    uint64_t updated;      /* local wall clock at adoption */
    char source[8];        /* "poll" | "mesh" */
} IpfsBtcCadenceState;

/* snapshot the node's adopted cadence; returns 1 when have=1 */
int ipfs_btc_cadence_state_get(void *node, IpfsBtcCadenceState *out);

/* kubo-shaped JSON for /api/v0/cadence (c-ipfs extension):
 * {"Height":N,"TipHash":"hex","Source":"poll|mesh|none","Updated":ts,
 *  "Weeble":W,"Wobble":Wo} — weeble/wobble anchored on (now, height). */
int ipfs_btc_cadence_state_json(void *node, char *out, size_t cap);

/* Start the publisher: poll bitcoin every poll_secs (<=0: default 600)
 * and publish the verified cadence on IPFS_BTC_CADENCE_TOPIC, adopting
 * it locally too. No-op (returns 0) unless IPFS_BTC_RELAY is set. */
int ipfs_btc_relay_start(void *node);

/* Start the subscriber: join IPFS_BTC_CADENCE_TOPIC, verify every
 * message, adopt strictly-fresher heights. No-op unless IPFS_BTC_CADENCE
 * is set. */
int ipfs_btc_cadence_subscribe_start(void *node);
