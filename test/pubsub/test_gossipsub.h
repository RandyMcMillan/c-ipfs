#ifndef TEST_GOSSIPSUB_H
#define TEST_GOSSIPSUB_H

#include <string.h>
#include <stdlib.h>
#include <stdint.h>

/* Prototypes from pubsub/gossipsub.c */
struct gossip_graft;
struct gossip_prune;
int gossipsub_encode_graft(const void *graft, uint8_t *out_buf, size_t max_len);
int gossipsub_encode_prune(const void *prune, uint8_t *out_buf, size_t max_len);
int gossipsub_parse_control(const uint8_t *buf, size_t len, void *out_graft, void *out_prune);

int test_gossipsub_graft_roundtrip(void) {
    typedef struct { char topic_id[128]; } graft_t;
    graft_t send = { .topic_id = "/ipns/test_topic" };
    uint8_t buf[512];
    int len = gossipsub_encode_graft(&send, buf, sizeof(buf));
    if (len <= 0) return 0;

    /* Spec golden vector: RPC.control=field3 -> ControlMessage.graft=field3
     * -> ControlGraft.topicID=field1. Verifies the wire bytes, not just
     * self-consistency. */
    const uint8_t prefix[] = { 0x1a, 0x00, 0x1a, 0x00, 0x0a };
    if (len < 5 || buf[0] != prefix[0] || buf[2] != 0x1a || buf[4] != 0x0a)
        return 0;

    graft_t recv = {0};
    int type = gossipsub_parse_control(buf, (size_t)len, &recv, NULL);
    return type == 1 && strcmp(recv.topic_id, send.topic_id) == 0;
}

int test_gossipsub_prune_roundtrip(void) {
    typedef struct { char topic_id[128]; uint64_t backoff_seconds; } prune_t;
    prune_t send = { .topic_id = "/ipns/test_topic", .backoff_seconds = 60 };
    uint8_t buf[512];
    int len = gossipsub_encode_prune(&send, buf, sizeof(buf));
    if (len <= 0) return 0;

    /* ControlMessage.prune=field4 -> ControlPrune.topicID=field1. */
    if (len < 5 || buf[0] != 0x1a || buf[2] != 0x22 || buf[4] != 0x0a)
        return 0;

    prune_t recv = {0};
    int type = gossipsub_parse_control(buf, (size_t)len, NULL, &recv);
    return type == 2 && strcmp(recv.topic_id, send.topic_id) == 0 && recv.backoff_seconds == 60;
}

/* ---- #17a: strict signature verification ---------------------------- */

#include "../test_helper.h"
#include "ipfs/core/ipfs_node.h"
#include "ipfs/repo/fsrepo/fs_repo.h"
#include "libp2p/crypto/key.h"
#include "libp2p/crypto/encoding/base58.h"

int gossipsub_encode_signable(const uint8_t *from, size_t from_len, const uint8_t *data, size_t data_len,
                              const uint8_t seqno[8], const char *topic, uint8_t *out, size_t cap);
int gossipsub_encode_message(const uint8_t *from, size_t from_len, const uint8_t *data, size_t data_len,
                             const uint8_t seqno[8], const char *topic,
                             const uint8_t *sig, size_t sig_len,
                             const uint8_t *key, size_t key_len, uint8_t *out, size_t cap);
int gossipsub_encode_rpc_publish(const uint8_t *msg, size_t msg_len, uint8_t *out, size_t cap);
int gossipsub_verify_message_bytes(const uint8_t *m, size_t mlen);
int gossipsub_parse_rpc_first_message(const uint8_t *buf, size_t len, const uint8_t **msg, size_t *msg_len);
int libp2p_crypto_rsa_sign(struct RsaPrivateKey* private_key, const char* message, size_t message_length,
                           unsigned char** result, size_t* result_size);

int test_gossipsub_signature_verify() {
    const char* repo_dir = "./tmp/gossipsub_verify_repo";
    struct IpfsNode* node = NULL;
    int retVal = 0;
    unsigned char* sig = NULL;
    uint8_t* from = NULL;
    uint8_t* key_proto = NULL;

    if (!drop_and_build_repository(repo_dir, 4191, NULL, NULL))
        goto exit;
    if (!ipfs_node_offline_new(repo_dir, &node))
        goto exit;

    /* from = our peer id bytes */
    size_t from_cap = libp2p_crypto_encoding_base58_decode_size(strlen((char*)node->identity->peer->id));
    from = (uint8_t*)malloc(from_cap);
    if (from == NULL)
        goto exit;
    size_t from_len = from_cap;
    if (!libp2p_crypto_encoding_base58_decode((unsigned char*)node->identity->peer->id,
                                              strlen((char*)node->identity->peer->id), &from, &from_len))
        goto exit;

    /* pubkey proto (RSA) */
    struct PublicKey pub;
    pub.type = KEYTYPE_RSA;
    pub.data = node->identity->private_key.public_key_der;
    pub.data_size = node->identity->private_key.public_key_length;
    size_t key_cap = libp2p_crypto_public_key_protobuf_encode_size(&pub);
    key_proto = (uint8_t*)malloc(key_cap);
    if (key_proto == NULL)
        goto exit;
    size_t key_len = 0;
    if (!libp2p_crypto_public_key_protobuf_encode(&pub, key_proto, key_cap, &key_len)) {
        free(key_proto);
        goto exit;
    }

    /* sign the canonical signable */
    const char* payload = "sig-verify-payload";
    uint8_t seqno[8] = { 0, 0, 0, 0, 0, 0, 0x12, 0x34 };
    uint8_t signable[1024];
    int sl = gossipsub_encode_signable(from, from_len, (const uint8_t*)payload, strlen(payload),
                                       seqno, "test-topic", signable, sizeof(signable));
    if (sl <= 0)
        goto exit;
    size_t sig_len = 0;
    if (!libp2p_crypto_rsa_sign(&node->identity->private_key, (const char*)signable, (size_t)sl,
                                &sig, &sig_len))
        goto exit;

    /* assemble message + rpc */
    uint8_t msg[4096];
    int ml = gossipsub_encode_message(from, from_len, (const uint8_t*)payload, strlen(payload),
                                      seqno, "test-topic", sig, sig_len, key_proto, key_len,
                                      msg, sizeof(msg));
    if (ml <= 0)
        goto exit;
    uint8_t rpc[8192];
    int rl = gossipsub_encode_rpc_publish(msg, (size_t)ml, rpc, sizeof(rpc));
    if (rl <= 0)
        goto exit;

    /* 1. valid message verifies */
    const uint8_t* mbytes = NULL;
    size_t mlen = 0;
    if (!gossipsub_parse_rpc_first_message(rpc, (size_t)rl, &mbytes, &mlen))
        goto exit;
    if (!gossipsub_verify_message_bytes(mbytes, mlen)) {
        fprintf(stderr, "test_gossipsub_signature_verify: valid message rejected\n");
        goto exit;
    }

    /* 2. tampered payload must fail: rebuild with different data, same sig */
    uint8_t msg2[4096];
    int ml2 = gossipsub_encode_message(from, from_len, (const uint8_t*)"tampered-payload!", strlen("tampered-payload!"),
                                       seqno, "test-topic", sig, sig_len, key_proto, key_len,
                                       msg2, sizeof(msg2));
    if (ml2 <= 0)
        goto exit;
    if (gossipsub_verify_message_bytes(msg2, (size_t)ml2)) {
        fprintf(stderr, "test_gossipsub_signature_verify: tampered payload accepted\n");
        goto exit;
    }

    /* 3. corrupted signature must fail */
    sig[10] ^= 0xff;
    uint8_t msg3[4096];
    int ml3 = gossipsub_encode_message(from, from_len, (const uint8_t*)payload, strlen(payload),
                                       seqno, "test-topic", sig, sig_len, key_proto, key_len,
                                       msg3, sizeof(msg3));
    sig[10] ^= 0xff;
    if (ml3 <= 0)
        goto exit;
    if (gossipsub_verify_message_bytes(msg3, (size_t)ml3)) {
        fprintf(stderr, "test_gossipsub_signature_verify: corrupted signature accepted\n");
        goto exit;
    }

    /* 4. unsigned message must fail (strict policy) */
    uint8_t msg4[4096];
    int ml4 = gossipsub_encode_message(from, from_len, (const uint8_t*)payload, strlen(payload),
                                       seqno, "test-topic", NULL, 0, key_proto, key_len,
                                       msg4, sizeof(msg4));
    if (ml4 <= 0)
        goto exit;
    if (gossipsub_verify_message_bytes(msg4, (size_t)ml4)) {
        fprintf(stderr, "test_gossipsub_signature_verify: unsigned message accepted\n");
        goto exit;
    }

    retVal = 1;
exit:
    free(key_proto);
    free(sig);
    free(from);
    if (node != NULL)
        ipfs_node_free(node);
    return retVal;
}

/* #49 phase 3 slice 2d: invalid-signature strike/ban registry (core/pubsub.c)
 * — per-(node, peer) state; the node keys here are compare-only, never
 * dereferenced. */
struct IpfsNode;
int ipfs_pubsub_sig_banned(struct IpfsNode *node, const char *peer);
int ipfs_pubsub_sig_strike(struct IpfsNode *node, const char *peer);
void ipfs_pubsub_sig_reset(struct IpfsNode *node, const char *peer);

int test_gossipsub_sig_strike_ban(void) {
    struct IpfsNode *na = (struct IpfsNode *)0x10000;
    struct IpfsNode *nb = (struct IpfsNode *)0x20000;
    const char *pa = "sig-ban-peer-A";
    const char *pb = "sig-ban-peer-B";
    const char *pc = "sig-ban-peer-C";

    /* fresh peers are not banned */
    if (ipfs_pubsub_sig_banned(na, pa)) return 0;

    /* 9 strikes inside the window: not banned */
    for (int i = 0; i < 9; i++)
        if (ipfs_pubsub_sig_strike(na, pa)) return 0;
    if (ipfs_pubsub_sig_banned(na, pa)) return 0;

    /* the 10th strike bans */
    if (!ipfs_pubsub_sig_strike(na, pa)) return 0;
    if (!ipfs_pubsub_sig_banned(na, pa)) return 0;

    /* isolation: another peer on the same node, and the SAME peer id on
     * another node, are both unaffected */
    if (ipfs_pubsub_sig_banned(na, pb)) return 0;
    if (ipfs_pubsub_sig_banned(nb, pa)) return 0;

    /* reset clears strikes: C with 5 strikes, reset, 9 more -> not banned */
    for (int i = 0; i < 5; i++)
        ipfs_pubsub_sig_strike(na, pc);
    ipfs_pubsub_sig_reset(na, pc);
    for (int i = 0; i < 9; i++)
        if (ipfs_pubsub_sig_strike(na, pc)) return 0;
    if (ipfs_pubsub_sig_banned(na, pc)) return 0;

    /* an active ban stands despite reset (the ban is not strike state) */
    ipfs_pubsub_sig_reset(na, pa);
    if (!ipfs_pubsub_sig_banned(na, pa)) return 0;

    return 1;
}

#endif
