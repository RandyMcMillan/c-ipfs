/* #49 phase 1 gate probe: exercises the ipfs_ffi_* pubsub surface the way
 * gnostr-pool's src/lib.rs binds it — no CLI, no HTTP. Linked against the
 * same objects as main/ipfs. Exits 0 on success. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>

extern const char* ipfs_ffi_version(void);
extern const char* ipfs_ffi_last_error(void);
extern void ipfs_ffi_free_string(char* s);
extern void ipfs_ffi_free_buffer(uint8_t* buf);
extern int64_t ipfs_ffi_init_repo(const char* repo_path);
extern int64_t ipfs_ffi_init_repo_networked(const char* repo_path);
extern uint64_t ipfs_ffi_node_start(const char* repo_path, uint8_t online);
extern int64_t ipfs_ffi_node_stop(uint64_t handle);
extern char* ipfs_ffi_node_peer_id(uint64_t handle);
extern char* ipfs_ffi_node_listening_addrs(uint64_t handle);
extern char* ipfs_ffi_node_api_addrs(uint64_t handle);
extern int64_t ipfs_ffi_node_connect(uint64_t handle, const char* addr);
extern int64_t ipfs_ffi_pubsub_publish(uint64_t handle, const char* topic, const uint8_t* data, size_t length);
extern uint64_t ipfs_ffi_pubsub_subscribe(uint64_t handle, const char* topic);
extern int64_t ipfs_ffi_pubsub_next(uint64_t sub_handle, int64_t timeout_ms, uint8_t** out, size_t* out_len, char** from_out);
extern int64_t ipfs_ffi_pubsub_unsubscribe(uint64_t sub_handle);
extern char* ipfs_ffi_pubsub_peers(uint64_t handle, const char* topic);
extern char* ipfs_ffi_pubsub_ls(uint64_t handle);

static int fail(const char* msg) {
    fprintf(stderr, "PROBE FAIL: %s (%s)\n", msg, ipfs_ffi_last_error());
    return 1;
}

int main(int argc, char** argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s <repo-a> <repo-b>\n", argv[0]);
        return 1;
    }
    printf("ffi version: %s\n", ipfs_ffi_version());

    /* distinct ports per node via the new with_config override (dogfooding
     * the phase-1 surface) */
    extern int64_t ipfs_ffi_init_repo_with_config(const char* repo_path, const char* config_json);
    if (ipfs_ffi_init_repo_with_config(argv[1],
        "{\"Addresses\":{\"API\":\"/ip4/127.0.0.1/tcp/5685\",\"Swarm\":[\"/ip4/127.0.0.1/tcp/4685\"]},\"Bootstrap\":[]}") != 0)
        return fail("init A");
    if (ipfs_ffi_init_repo_with_config(argv[2],
        "{\"Addresses\":{\"API\":\"/ip4/127.0.0.1/tcp/5686\",\"Swarm\":[\"/ip4/127.0.0.1/tcp/4686\"]},\"Bootstrap\":[]}") != 0)
        return fail("init B");

    uint64_t ha = ipfs_ffi_node_start(argv[1], 1);
    if (ha == 0) return fail("start A");
    uint64_t hb = ipfs_ffi_node_start(argv[2], 1);
    if (hb == 0) return fail("start B");

    char* id_b = ipfs_ffi_node_peer_id(hb);
    char* addrs_b = ipfs_ffi_node_listening_addrs(hb);
    char* api_b = ipfs_ffi_node_api_addrs(hb);
    if (!id_b || !addrs_b) return fail("B identity/addrs");
    printf("B: %s api=%s\n", id_b, api_b ? api_b : "(none)");

    /* connect A -> B using B's first swarm addr + /p2p/<id> */
    const char* a1 = strstr(addrs_b, "/ip4/127.0.0.1/tcp/");
    if (a1 == NULL) return fail("no dialable addr for B");
    char addr[512];
    size_t alen = 0;
    while (a1[alen] && a1[alen] != '"' && alen < sizeof(addr) - 64) { addr[alen] = a1[alen]; alen++; }
    addr[alen] = 0;
    snprintf(addr + alen, sizeof(addr) - alen, "/p2p/%s", id_b);
    if (ipfs_ffi_node_connect(ha, addr) != 0) return fail("connect A->B");
    printf("connected A -> B\n");

    /* subscribe on A, publish on A (kubo delivers local publishes to local
     * subscribers), receive via next */
    uint64_t sub = ipfs_ffi_pubsub_subscribe(ha, "pool-test");
    if (sub == 0) return fail("subscribe");

    const char* payload = "{\"share\":\"deadbeef\",\"nonce\":42}";
    if (ipfs_ffi_pubsub_publish(ha, "pool-test", (const uint8_t*)payload, strlen(payload)) != 0)
        return fail("publish");

    uint8_t* out = NULL;
    size_t out_len = 0;
    char* from = NULL;
    int64_t rc = ipfs_ffi_pubsub_next(sub, 5000, &out, &out_len, &from);
    if (rc != 1) return fail("next (no message within 5s)");
    if (out_len != strlen(payload) || memcmp(out, payload, out_len) != 0)
        return fail("payload mismatch");
    printf("received %zu bytes from %s\n", out_len, from ? from : "?");
    ipfs_ffi_free_buffer(out);
    if (from) ipfs_ffi_free_string(from);

    /* peers/ls shapes (kubo's {"Strings":[...]}) */
    char* ls = ipfs_ffi_pubsub_ls(ha);
    if (!ls || !strstr(ls, "\"Strings\"") || !strstr(ls, "pool-test")) return fail("ls shape");
    printf("ls: %s\n", ls);
    ipfs_ffi_free_string(ls);
    char* peers = ipfs_ffi_pubsub_peers(ha, "pool-test");
    if (!peers || !strstr(peers, "\"Strings\"")) return fail("peers shape");
    printf("peers: %s\n", peers);
    ipfs_ffi_free_string(peers);

    /* #49 phase 3: cross-node mesh delivery — B publishes, A receives. A's
     * FFI subscribe announced itself to B over the meshsub outbound stream,
     * so B's hub forwards to A (and does not echo A's own publishes back:
     * the sender is excluded from forwarding). */
    sleep(2); /* let the announce stream settle */
    const char* mesh_payload = "{\"share\":\"mesh\",\"nonce\":7}";
    int got = 0;
    for (int attempt = 0; attempt < 4 && !got; attempt++) {
        if (ipfs_ffi_pubsub_publish(hb, "pool-test", (const uint8_t*)mesh_payload, strlen(mesh_payload)) != 0)
            return fail("cross-node publish");
        out = NULL; out_len = 0; from = NULL;
        rc = ipfs_ffi_pubsub_next(sub, 3000, &out, &out_len, &from);
        if (rc == 1) {
            if (out_len == strlen(mesh_payload) && memcmp(out, mesh_payload, out_len) == 0)
                got = 1;
            ipfs_ffi_free_buffer(out);
            if (from) ipfs_ffi_free_string(from);
            out = NULL;
            from = NULL;
        }
    }
    if (!got) return fail("cross-node delivery (B pub -> A next)");
    printf("cross-node delivery OK (B published, A received via mesh)\n");

    /* unsubscribe stops delivery */
    if (ipfs_ffi_pubsub_unsubscribe(sub) != 0) return fail("unsubscribe");
    if (ipfs_ffi_pubsub_publish(ha, "pool-test", (const uint8_t*)"x", 1) != 0)
        return fail("publish after unsubscribe");
    rc = ipfs_ffi_pubsub_next(sub, 200, &out, &out_len, NULL);
    if (rc == 1) return fail("delivery after unsubscribe");
    if (rc != 0) return fail("post-unsubscribe next must answer 0 (kubo timeout semantics), not -1");

    ipfs_ffi_free_string(id_b);
    ipfs_ffi_free_string(addrs_b);
    if (api_b) ipfs_ffi_free_string(api_b);
    ipfs_ffi_node_stop(hb);
    ipfs_ffi_node_stop(ha);
    printf("FFI PUBSUB PROBE PASS\n");
    return 0;
}
