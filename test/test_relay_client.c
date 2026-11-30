/* Relay v2 client harness.
 *
 * Modes:
 *   test_relay_client <repo> <relay-addr>                     — RESERVE, print circuit addrs, exit
 *   test_relay_client <repo> <relay-addr> connect <peer-id>   — CONNECT to a reserver, verify echo
 *   test_relay_client <repo> <relay-addr> serve               — RESERVE, then serve stop streams (echo)
 *
 * The bridge serves its buffered outbound Identify response before the
 * protocol stream's bytes, so response reads scan for a STATUS frame.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>

#include "ipfs/transport/swarm_dialer_v2_bridge.h"
#include "ipfs/repo/fsrepo/fs_repo.h"
#include "libp2p/relay/relay.h"
#include "libp2p/autonat/autonat.h"
#include "libp2p/crypto/rsa.h"
#include "libp2p/crypto/key.h"
#include "../c-libp2p/v2/include/libp2p/net/tcp.h"
#include "../c-libp2p/v2/include/libp2p/conn/yamux.h"

extern int libp2p_net_multistream_write_protocol(struct Libp2pV2Stream* stream, const char* protocol);
extern int libp2p_net_multistream_read_protocol(struct Libp2pV2Stream* stream, char* buffer, size_t max_len);
extern struct Libp2pV2Stream* libp2p_yamux_stream_open(struct YamuxSession* session);
extern struct Libp2pV2Stream* libp2p_yamux_stream_accept(struct YamuxSession* session);

static struct FSRepo *open_repo(const char *repo_path)
{
    struct FSRepo *fs_repo = NULL;
    if (!ipfs_repo_fsrepo_new(repo_path, NULL, &fs_repo)) {
        fprintf(stderr, "Failed to create FSRepo object\n");
        return NULL;
    }
    if (!ipfs_repo_fsrepo_open(fs_repo)) {
        fprintf(stderr, "Failed to open repo at %s\n", repo_path);
        ipfs_repo_fsrepo_free(fs_repo);
        return NULL;
    }
    return fs_repo;
}

/* Scan an accumulated buffer for a varint-framed HopMessage with
 * type==STATUS.  Returns 1 and fills `resp` when found. */
static int scan_for_hop_status(const uint8_t *buf, size_t got, struct relay_hop_message *resp)
{
    for (size_t off = 0; off + 2 <= got; off++) {
        uint64_t body_len = 0;
        size_t consumed = 0;
        for (size_t i = off; i < got && i - off < 10; i++) {
            uint8_t b = buf[i];
            body_len |= (uint64_t)(b & 0x7F) << (7 * (i - off));
            consumed = i - off + 1;
            if (!(b & 0x80))
                break;
        }
        if (body_len == 0 || body_len > 512 || consumed + body_len > got - off)
            continue;
        struct relay_hop_message candidate;
        if (relay_decode_hop(buf + off + consumed, (size_t)body_len, &candidate) &&
            candidate.has_type && candidate.type == RELAY_HOP_STATUS && candidate.has_status) {
            *resp = candidate;
            return 1;
        }
    }
    return 0;
}

/* Read until a STATUS frame appears (draining the bridge's buffered
 * Identify response first). */
static int read_hop_status(ipfs_v2_stream_bridge_t *bridge, struct relay_hop_message *resp)
{
    uint8_t rbuf[4096];
    size_t got = 0;
    while (got < sizeof(rbuf)) {
        ssize_t n = ipfs_v2_stream_read(bridge, rbuf + got, sizeof(rbuf) - got);
        if (n <= 0)
            break;
        got += (size_t)n;
        if (scan_for_hop_status(rbuf, got, resp))
            return 1;
    }
    fprintf(stderr, "no STATUS frame in %zu bytes\n", got);
    return 0;
}

static int negotiate_on_stream(struct Libp2pV2Stream *s, const char *proto)
{
    char msg[128];
    return libp2p_net_multistream_write_protocol(s, "/multistream/1.0.0\n") &&
           libp2p_net_multistream_read_protocol(s, msg, sizeof(msg)) &&
           strcmp(msg, "/multistream/1.0.0\n") == 0 &&
           libp2p_net_multistream_write_protocol(s, proto) &&
           libp2p_net_multistream_read_protocol(s, msg, sizeof(msg)) &&
           strcmp(msg, proto) == 0;
}

/* ------------------------------------------------------------------ */
/* RESERVE (one-shot)                                                  */
/* ------------------------------------------------------------------ */
static int buf_contains(const uint8_t *buf, size_t got, const char *needle, size_t nlen)
{
    if (got < nlen)
        return 0;
    for (size_t i = 0; i + nlen <= got; i++) {
        if (memcmp(buf + i, needle, nlen) == 0)
            return 1;
    }
    return 0;
}

static int do_reserve(struct FSRepo *fs_repo, const char *target)
{
    ipfs_v2_stream_bridge_t *bridge = NULL;
    if (ipfs_swarm_connect_v2_bridge(target, "/libp2p/circuit/relay/0.2.0/hop",
                                     &fs_repo->config->identity->private_key, &bridge) != 0 || !bridge) {
        fprintf(stderr, "relay hop dial failed\n");
        return 1;
    }
    uint8_t req[64];
    size_t req_len = relay_encode_hop_reserve_frame(req, sizeof(req));
    if (ipfs_v2_stream_write(bridge, req, req_len) != (ssize_t)req_len) {
        fprintf(stderr, "short write on RESERVE\n");
        ipfs_v2_stream_free(bridge);
        return 1;
    }
    struct relay_hop_message resp;
    if (!read_hop_status(bridge, &resp)) {
        ipfs_v2_stream_free(bridge);
        return 1;
    }
    int ok = resp.status == RELAY_STATUS_OK && resp.has_reservation && resp.reservation.addr_count > 0;
    for (size_t i = 0; ok && i < resp.reservation.addr_count; i++) {
        fprintf(stderr, "  relay addr: %.*s\n", (int)resp.reservation.addr_lens[i], resp.reservation.addrs[i]);
    }
    fprintf(stderr, ok ? "RESERVE OK with circuit addrs\n" : "RESERVE not OK (status=%d)\n", (int)resp.status);
    ipfs_v2_stream_free(bridge);
    return ok ? 0 : 1;
}

/* ------------------------------------------------------------------ */
/* CONNECT + echo verification                                         */
/* ------------------------------------------------------------------ */
static int do_connect(struct FSRepo *fs_repo, const char *target, const char *dst_peer_id)
{
    ipfs_v2_stream_bridge_t *bridge = NULL;
    if (ipfs_swarm_connect_v2_bridge(target, "/libp2p/circuit/relay/0.2.0/hop",
                                     &fs_repo->config->identity->private_key, &bridge) != 0 || !bridge) {
        fprintf(stderr, "relay hop dial failed\n");
        return 1;
    }
    uint8_t req[256];
    size_t req_len = relay_encode_hop_connect_frame((const uint8_t *)dst_peer_id, strlen(dst_peer_id),
                                                    req, sizeof(req));
    if (req_len == 0 || ipfs_v2_stream_write(bridge, req, req_len) != (ssize_t)req_len) {
        fprintf(stderr, "short write on CONNECT\n");
        ipfs_v2_stream_free(bridge);
        return 1;
    }
    struct relay_hop_message resp;
    if (!read_hop_status(bridge, &resp)) {
        ipfs_v2_stream_free(bridge);
        return 1;
    }
    if (resp.status != RELAY_STATUS_OK) {
        fprintf(stderr, "CONNECT refused: status=%d\n", (int)resp.status);
        ipfs_v2_stream_free(bridge);
        return 1;
    }
    fprintf(stderr, "CONNECT OK; testing relayed echo\n");

    const char *test = "relay-echo-check-0123456789";
    size_t test_len = strlen(test);
    if (ipfs_v2_stream_write(bridge, test, test_len) != (ssize_t)test_len) {
        fprintf(stderr, "short write on echo test\n");
        ipfs_v2_stream_free(bridge);
        return 1;
    }
    /* The bridge may still drain buffered Identify bytes before the echo —
     * accumulate and search for the payload. */
    uint8_t rbuf[4096];
    size_t got = 0;
    int echoed = 0;
    while (got < sizeof(rbuf)) {
        ssize_t n = ipfs_v2_stream_read(bridge, rbuf + got, sizeof(rbuf) - got);
        if (n <= 0)
            break;
        got += (size_t)n;
        if (buf_contains(rbuf, got, test, test_len)) {
            echoed = 1;
            break;
        }
    }
    fprintf(stderr, echoed ? "ECHO OK (%zu bytes read)\n" : "echo NOT found in %zu bytes\n", got);
    ipfs_v2_stream_free(bridge);
    return echoed ? 0 : 1;
}

/* ------------------------------------------------------------------ */
/* SERVE: reserve, then accept stop streams and echo their bytes       */
/* ------------------------------------------------------------------ */
static int do_serve(struct FSRepo *fs_repo, const char *target)
{
    ipfs_v2_stream_bridge_t *bridge = NULL;
    if (ipfs_swarm_connect_v2_bridge(target, NULL,
                                     &fs_repo->config->identity->private_key, &bridge) != 0 || !bridge) {
        fprintf(stderr, "relay dial (no protocol) failed\n");
        return 1;
    }
    struct Libp2pV2Stream *hop = libp2p_yamux_stream_open(ipfs_v2_stream_session(bridge));
    if (!hop || !negotiate_on_stream(hop, "/libp2p/circuit/relay/0.2.0/hop\n")) {
        fprintf(stderr, "hop negotiate failed\n");
        return 1;
    }
    uint8_t req[64];
    size_t req_len = relay_encode_hop_reserve_frame(req, sizeof(req));
    if (hop->write(hop, req, req_len) != (ssize_t)req_len) {
        fprintf(stderr, "reserve write failed\n");
        return 1;
    }
    /* read framed status directly off the raw stream */
    uint8_t rbuf[512];
    size_t got = 0;
    struct relay_hop_message resp;
    int ok = 0;
    while (got < sizeof(rbuf)) {
        ssize_t n = hop->read(hop, rbuf + got, sizeof(rbuf) - got);
        if (n <= 0)
            break;
        got += (size_t)n;
        if (scan_for_hop_status(rbuf, got, &resp)) {
            ok = resp.status == RELAY_STATUS_OK;
            break;
        }
    }
    if (!ok) {
        fprintf(stderr, "serve: RESERVE not OK\n");
        return 1;
    }
    fprintf(stderr, "serve: reserved; waiting for relayed connections\n");
    hop->close(hop);

    for (;;) {
        struct Libp2pV2Stream *in = libp2p_yamux_stream_accept(ipfs_v2_stream_session(bridge));
        if (!in)
            break;
        char proto[128];
        if (!libp2p_net_multistream_read_protocol(in, proto, sizeof(proto)) ||
            strcmp(proto, "/multistream/1.0.0\n") != 0 ||
            !libp2p_net_multistream_write_protocol(in, "/multistream/1.0.0\n") ||
            !libp2p_net_multistream_read_protocol(in, proto, sizeof(proto))) {
            in->close(in);
            continue;
        }
        if (strcmp(proto, "/libp2p/circuit/relay/0.2.0/stop\n") != 0) {
            in->close(in);
            continue;
        }
        libp2p_net_multistream_write_protocol(in, "/libp2p/circuit/relay/0.2.0/stop\n");
        /* read framed StopMessage, answer STATUS OK, echo bytes */
        uint8_t sbuf[512];
        size_t sgot = 0;
        struct relay_stop_message smsg;
        int sok = 0;
        while (sgot < sizeof(sbuf)) {
            ssize_t n = in->read(in, sbuf + sgot, sizeof(sbuf) - sgot);
            if (n <= 0)
                break;
            sgot += (size_t)n;
            uint64_t bl = 0;
            size_t cc = 0;
            for (size_t i = 0; i < sgot && i < 10; i++) {
                uint8_t b = sbuf[i];
                bl |= (uint64_t)(b & 0x7F) << (7 * i);
                cc = i + 1;
                if (!(b & 0x80))
                    break;
            }
            if (cc + bl <= sgot && relay_decode_stop(sbuf + cc, bl, &smsg) &&
                smsg.has_type && smsg.type == RELAY_STOP_CONNECT) {
                sok = 1;
                break;
            }
        }
        if (!sok) {
            in->close(in);
            continue;
        }
        uint8_t okf[64];
        size_t okn = relay_encode_stop_status_frame(RELAY_STATUS_OK, okf, sizeof(okf));
        in->write(in, okf, okn);
        fprintf(stderr, "serve: stop CONNECT accepted; echoing\n");
        uint8_t ebuf[8192];
        for (;;) {
            ssize_t r = in->read(in, ebuf, sizeof(ebuf));
            if (r <= 0)
                break;
            ssize_t w = in->write(in, ebuf, (size_t)r);
            if (w != r)
                break;
        }
        in->close(in);
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* AUTONAT: send a DialRequest, print the verdict                      */
/* ------------------------------------------------------------------ */
static int scan_for_autonat_response(const uint8_t *buf, size_t got, autonat_message_t *resp)
{
    for (size_t off = 0; off + 2 <= got; off++) {
        uint64_t body_len = 0;
        size_t consumed = 0;
        for (size_t i = off; i < got && i - off < 10; i++) {
            uint8_t b = buf[i];
            body_len |= (uint64_t)(b & 0x7F) << (7 * (i - off));
            consumed = i - off + 1;
            if (!(b & 0x80))
                break;
        }
        if (body_len == 0 || body_len > 1024 || consumed + body_len > got - off)
            continue;
        autonat_message_t candidate;
        if (autonat_decode_message(buf + off + consumed, (size_t)body_len, &candidate) &&
            candidate.has_type && candidate.is_dial_response == 1 && candidate.has_status) {
            *resp = candidate;
            return 1;
        }
    }
    return 0;
}

static int do_autonat(struct FSRepo *fs_repo, const char *target, const char *dial_back_addr)
{
    ipfs_v2_stream_bridge_t *bridge = NULL;
    if (ipfs_swarm_connect_v2_bridge(target, "/libp2p/autonat/1.0.0",
                                     &fs_repo->config->identity->private_key, &bridge) != 0 || !bridge) {
        fprintf(stderr, "autonat dial failed\n");
        return 1;
    }

    /* Our peer id from the repo identity key. */
    autonat_peer_info_t peer;
    memset(&peer, 0, sizeof(peer));
    struct RsaPrivateKey *rsa = &fs_repo->config->identity->private_key;
    if (rsa && rsa->public_key_der && rsa->public_key_length > 0) {
        struct PublicKey pubkey;
        memset(&pubkey, 0, sizeof(pubkey));
        pubkey.type = KEYTYPE_RSA;
        pubkey.data = (unsigned char *)rsa->public_key_der;
        pubkey.data_size = rsa->public_key_length;
        char *peer_id = NULL;
        if (libp2p_crypto_public_key_to_peer_id(&pubkey, &peer_id)) {
            size_t pid_len = strlen(peer_id);
            if (pid_len > sizeof(peer.id)) pid_len = sizeof(peer.id);
            memcpy(peer.id, peer_id, pid_len);
            peer.id_len = pid_len;
            free(peer_id);
        }
    }
    size_t alen = strlen(dial_back_addr);
    if (alen > AUTONAT_MAX_ADDR_LEN) alen = AUTONAT_MAX_ADDR_LEN;
    memcpy(peer.addrs[0], dial_back_addr, alen);
    peer.addr_lens[0] = alen;
    peer.addr_count = 1;

    uint8_t req[512];
    size_t req_len = autonat_encode_dial_frame(&peer, req, sizeof(req));
    if (req_len == 0 || ipfs_v2_stream_write(bridge, req, req_len) != (ssize_t)req_len) {
        fprintf(stderr, "autonat request write failed\n");
        ipfs_v2_stream_free(bridge);
        return 1;
    }

    uint8_t rbuf[2048];
    size_t got = 0;
    autonat_message_t resp;
    int ok = 0;
    while (got < sizeof(rbuf)) {
        ssize_t n = ipfs_v2_stream_read(bridge, rbuf + got, sizeof(rbuf) - got);
        if (n <= 0)
            break;
        got += (size_t)n;
        if (scan_for_autonat_response(rbuf, got, &resp)) {
            ok = 1;
            break;
        }
    }
    ipfs_v2_stream_free(bridge);
    if (!ok) {
        fprintf(stderr, "no DialResponse in %zu bytes\n", got);
        return 1;
    }
    fprintf(stderr, "autonat: status=%d", (int)resp.status);
    if (resp.has_addr)
        fprintf(stderr, " addr=%.*s", (int)resp.addr_len, resp.addr);
    if (resp.has_status_text)
        fprintf(stderr, " (%s)", resp.status_text);
    fprintf(stderr, "\n");
    return resp.status == AUTONAT_STATUS_OK ? 0 : 1;
}

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);

    const char *repo_path = argc > 1 ? argv[1] : "/tmp/c_ipfs_test_repo";
    const char *target = argc > 2 ? argv[2] : "/ip4/127.0.0.1/tcp/4001";
    const char *mode = argc > 3 ? argv[3] : "reserve";

    struct FSRepo *fs_repo = open_repo(repo_path);
    if (fs_repo == NULL)
        return 1;

    int rc;
    if (strcmp(mode, "connect") == 0 && argc > 4) {
        rc = do_connect(fs_repo, target, argv[4]);
    } else if (strcmp(mode, "serve") == 0) {
        rc = do_serve(fs_repo, target);
    } else if (strcmp(mode, "autonat") == 0 && argc > 4) {
        rc = do_autonat(fs_repo, target, argv[4]);
    } else {
        rc = do_reserve(fs_repo, target);
    }

    ipfs_repo_fsrepo_free(fs_repo);
    return rc;
}
