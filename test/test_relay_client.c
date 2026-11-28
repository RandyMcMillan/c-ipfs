/* Relay v2 hop client: dial a relay's hop protocol, send RESERVE, and verify
 * the STATUS OK response carries p2p-circuit reservation addresses.
 *
 * Usage: test_relay_client <repo-path> <relay-multiaddr-with-p2p-id>
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>

#include "ipfs/transport/swarm_dialer_v2_bridge.h"
#include "ipfs/repo/fsrepo/fs_repo.h"
#include "libp2p/relay/relay.h"

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);

    const char *repo_path = "/tmp/c_ipfs_test_repo";
    if (argc > 1)
        repo_path = argv[1];

    struct FSRepo *fs_repo = NULL;
    if (!ipfs_repo_fsrepo_new(repo_path, NULL, &fs_repo)) {
        fprintf(stderr, "Failed to create FSRepo object\n");
        return 1;
    }
    if (!ipfs_repo_fsrepo_open(fs_repo)) {
        fprintf(stderr, "Failed to open repo at %s\n", repo_path);
        ipfs_repo_fsrepo_free(fs_repo);
        return 1;
    }

    const char *target = "/ip4/127.0.0.1/tcp/4001";
    if (argc > 2)
        target = argv[2];

    fprintf(stderr, "Dialing relay hop at %s ...\n", target);

    ipfs_v2_stream_bridge_t *bridge = NULL;
    int rc = ipfs_swarm_connect_v2_bridge(target,
                                          "/libp2p/circuit/relay/0.2.0/hop",
                                          &fs_repo->config->identity->private_key,
                                          &bridge);
    if (rc != 0 || bridge == NULL) {
        fprintf(stderr, "relay hop dial failed: rc=%d\n", rc);
        ipfs_repo_fsrepo_free(fs_repo);
        return 1;
    }
    fprintf(stderr, "hop protocol negotiated; sending RESERVE\n");

    uint8_t req[64];
    size_t req_len = relay_encode_hop_reserve(req, sizeof(req));
    if (req_len == 0) {
        fprintf(stderr, "failed to encode RESERVE\n");
        ipfs_v2_stream_free(bridge);
        ipfs_repo_fsrepo_free(fs_repo);
        return 1;
    }
    if (ipfs_v2_stream_write(bridge, req, req_len) != (ssize_t)req_len) {
        fprintf(stderr, "short write on RESERVE\n");
        ipfs_v2_stream_free(bridge);
        ipfs_repo_fsrepo_free(fs_repo);
        return 1;
    }

    /* The bridge serves its buffered outbound Identify response BEFORE the
     * hop stream's bytes (ipfs_v2_stream_read drains identify_buf first), so
     * the RESERVE status frame is not at offset 0.  Accumulate reads and
     * scan every offset for a parseable varint-framed HopMessage. */
    uint8_t rbuf[4096];
    size_t got = 0;
    int ok = 0;
    struct relay_hop_message resp;
    while (got < sizeof(rbuf)) {
        ssize_t n = ipfs_v2_stream_read(bridge, rbuf + got, sizeof(rbuf) - got);
        if (n <= 0)
            break;
        got += (size_t)n;
        for (size_t off = 0; off + 2 <= got && !ok; off++) {
            uint64_t body_len = 0;
            size_t consumed = 0;
            for (size_t i = off; i < got && i - off < 10; i++) {
                uint8_t b = rbuf[i];
                body_len |= (uint64_t)(b & 0x7F) << (7 * (i - off));
                consumed = i - off + 1;
                if (!(b & 0x80))
                    break;
            }
            if (body_len == 0 || body_len > 512 || consumed + body_len > got - off)
                continue;
            /* Only a STATUS response counts — random bytes inside the
             * identify payload can varint+decode into plausible garbage. */
            struct relay_hop_message candidate;
            if (relay_decode_hop(rbuf + off + consumed, (size_t)body_len, &candidate) &&
                candidate.has_type && candidate.type == RELAY_HOP_STATUS && candidate.has_status) {
                resp = candidate;
                ok = 1;
            }
        }
        if (ok)
            break;
    }
    if (!ok) {
        fprintf(stderr, "no parseable RESERVE response in %zu bytes\n", got);
        ipfs_v2_stream_free(bridge);
        ipfs_repo_fsrepo_free(fs_repo);
        return 1;
    }
    fprintf(stderr, "hop response: type=%d status=%d addrs=%zu expire=%llu\n",
            resp.has_type ? (int)resp.type : -1,
            resp.has_status ? (int)resp.status : -1,
            resp.has_reservation ? resp.reservation.addr_count : 0,
            resp.has_reservation ? (unsigned long long)resp.reservation.expire : 0ULL);

    ok = resp.has_type && resp.type == RELAY_HOP_STATUS &&
         resp.has_status && resp.status == RELAY_STATUS_OK &&
         resp.has_reservation && resp.reservation.addr_count > 0 &&
         resp.reservation.expire > 0;
    if (ok) {
        int found_circuit = 0;
        for (size_t i = 0; i < resp.reservation.addr_count; i++) {
            char addr[RELAY_MAX_ADDR_LEN + 1];
            size_t n = resp.reservation.addr_lens[i] < RELAY_MAX_ADDR_LEN
                           ? resp.reservation.addr_lens[i] : RELAY_MAX_ADDR_LEN;
            memcpy(addr, resp.reservation.addrs[i], n);
            addr[n] = 0;
            fprintf(stderr, "  relay addr: %s\n", addr);
            if (strstr(addr, "/p2p-circuit"))
                found_circuit = 1;
        }
        ok = found_circuit;
    }

    ipfs_v2_stream_free(bridge);
    ipfs_repo_fsrepo_free(fs_repo);
    if (!ok) {
        fprintf(stderr, "RESERVE response did not meet expectations\n");
        return 1;
    }
    fprintf(stderr, "RESERVE OK with circuit addrs\n");
    return 0;
}
