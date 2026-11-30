/* Cross-implementation NIP-01 interop probe: signs and verifies nostr events
 * via c-libnostr so test/scripts/test_nostr_interop.sh can round-trip them
 * against JS nostr-tools (helia/nostr-interop.js). A fixed created_at makes
 * the event id deterministic, so id equality across implementations is an
 * exact NIP-01 serialization check, not just a signature check.
 *
 * Usage:
 *   sign <privkey_hex> <kind> <created_at> <content>
 *       prints id=<hex>, pubkey=<hex>, sig=<hex>
 *   verify <pubkey_hex> <id_hex> <sig_hex> <kind> <created_at> <content>
 *       exit 0 if nostr_event_verify accepts, 1 otherwise
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nostr.h"

static int hex_to_bin(const char *hex, uint8_t *out, size_t out_len) {
    if (strlen(hex) != out_len * 2)
        return 0;
    for (size_t i = 0; i < out_len; i++) {
        unsigned int v;
        if (sscanf(hex + i * 2, "%2x", &v) != 1)
            return 0;
        out[i] = (uint8_t)v;
    }
    return 1;
}

static void bin_to_hex(const uint8_t *in, size_t in_len, char *out) {
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < in_len; i++) {
        out[i * 2] = digits[in[i] >> 4];
        out[i * 2 + 1] = digits[in[i] & 0x0f];
    }
    out[in_len * 2] = 0;
}

static int do_sign(const char *priv_hex, int kind, long long created_at, const char *content) {
    nostr_keypair kp;
    if (nostr_keypair_from_private_hex(&kp, priv_hex) != NOSTR_OK) {
        fprintf(stderr, "probe: bad private key\n");
        return 1;
    }
    nostr_event *ev = NULL;
    if (nostr_event_create(&ev) != NOSTR_OK || !ev) {
        fprintf(stderr, "probe: nostr_event_create failed\n");
        return 1;
    }
    ev->kind = (uint16_t)kind;
    ev->created_at = (int64_t)created_at;
    ev->content = strdup(content);
    if (nostr_event_sign(ev, &kp.privkey) != NOSTR_OK) {
        fprintf(stderr, "probe: nostr_event_sign failed\n");
        nostr_event_destroy(ev);
        return 1;
    }
    char id_hex[NOSTR_ID_SIZE * 2 + 1];
    char sig_hex[NOSTR_SIG_SIZE * 2 + 1];
    char pub_hex[129];
    bin_to_hex(ev->id, NOSTR_ID_SIZE, id_hex);
    bin_to_hex(ev->sig, NOSTR_SIG_SIZE, sig_hex);
    if (nostr_key_to_hex(&kp.pubkey, pub_hex, sizeof(pub_hex)) != NOSTR_OK) {
        fprintf(stderr, "probe: nostr_key_to_hex failed\n");
        nostr_event_destroy(ev);
        return 1;
    }
    printf("id=%s\npubkey=%s\nsig=%s\n", id_hex, pub_hex, sig_hex);
    nostr_event_destroy(ev);
    return 0;
}

static int do_verify(const char *pub_hex, const char *id_hex, const char *sig_hex,
                     int kind, long long created_at, const char *content) {
    nostr_event *ev = NULL;
    if (nostr_event_create(&ev) != NOSTR_OK || !ev) {
        fprintf(stderr, "probe: nostr_event_create failed\n");
        return 1;
    }
    int ok = hex_to_bin(id_hex, ev->id, NOSTR_ID_SIZE) &&
             hex_to_bin(sig_hex, ev->sig, NOSTR_SIG_SIZE) &&
             nostr_key_from_hex(pub_hex, &ev->pubkey) == NOSTR_OK;
    if (!ok) {
        fprintf(stderr, "probe: bad hex fields\n");
        nostr_event_destroy(ev);
        return 1;
    }
    ev->kind = (uint16_t)kind;
    ev->created_at = (int64_t)created_at;
    ev->content = strdup(content);
    nostr_error_t err = nostr_event_verify(ev);
    nostr_event_destroy(ev);
    if (err != NOSTR_OK) {
        fprintf(stderr, "probe: verify rejected (%d)\n", err);
        return 1;
    }
    return 0;
}

int main(int argc, char **argv) {
    if (nostr_init() != NOSTR_OK) {
        fprintf(stderr, "probe: nostr_init failed\n");
        return 1;
    }
    int rc = 1;
    if (argc == 6 && strcmp(argv[1], "sign") == 0) {
        rc = do_sign(argv[2], atoi(argv[3]), strtoll(argv[4], NULL, 10), argv[5]);
    } else if (argc == 8 && strcmp(argv[1], "verify") == 0) {
        rc = do_verify(argv[2], argv[3], argv[4], atoi(argv[5]), strtoll(argv[6], NULL, 10), argv[7]);
    } else {
        fprintf(stderr, "usage: %s sign <privkey_hex> <kind> <created_at> <content>\n"
                        "       %s verify <pubkey_hex> <id_hex> <sig_hex> <kind> <created_at> <content>\n",
                argv[0], argv[0]);
    }
    nostr_cleanup();
    return rc;
}
