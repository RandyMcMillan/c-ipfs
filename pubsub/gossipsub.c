#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#define GOSSIPSUB_ID_v1_1 "/meshsub/1.1.0"
#define IPNS_PUBSUB_TOPIC_PREFIX "/ipns/"

#define WIRE_TYPE_VARINT 0
#define WIRE_TYPE_LENGTH_DELIMITED 2

typedef enum {
    GOSSIP_GRAFT = 0,
    GOSSIP_PRUNE = 1,
    GOSSIP_IHAVE = 2,
    GOSSIP_IWANT = 3
} gossip_control_type_t;

typedef struct {
    char topic_id[128];
} gossip_graft_t;

typedef struct {
    char topic_id[128];
    uint64_t backoff_seconds;
} gossip_prune_t;

static size_t encode_varint(uint64_t val, uint8_t *buf) {
    size_t i = 0;
    while (val >= 0x80) {
        buf[i++] = (uint8_t)((val & 0x7F) | 0x80);
        val >>= 7;
    }
    buf[i++] = (uint8_t)(val & 0x7F);
    return i;
}

static size_t decode_varint(const uint8_t *buf, size_t max_len, uint64_t *val) {
    *val = 0;
    size_t i = 0;
    uint32_t shift = 0;
    while (i < max_len) {
        uint8_t byte = buf[i++];
        *val |= (uint64_t)(byte & 0x7F) << shift;
        if ((byte & 0x80) == 0) return i;
        shift += 7;
        if (shift >= 64) return 0;
    }
    return 0;
}

static size_t encode_tag(uint32_t field_num, uint8_t wire_type, uint8_t *buf) {
    uint32_t key = (field_num << 3) | (wire_type & 0x07);
    return encode_varint(key, buf);
}

int gossipsub_encode_graft(const gossip_graft_t *graft, uint8_t *out_buf, size_t max_len) {
    size_t offset = 0;
    size_t topic_len = strlen(graft->topic_id);

    uint8_t inner_buf[256];
    size_t inner_off = 0;
    inner_off += encode_tag(1, WIRE_TYPE_LENGTH_DELIMITED, inner_buf + inner_off);
    inner_off += encode_varint(topic_len, inner_buf + inner_off);
    memcpy(inner_buf + inner_off, graft->topic_id, topic_len);
    inner_off += topic_len;

    uint8_t ctrl_buf[300];
    size_t ctrl_off = 0;
    ctrl_off += encode_tag(3, WIRE_TYPE_LENGTH_DELIMITED, ctrl_buf + ctrl_off);
    ctrl_off += encode_varint(inner_off, ctrl_buf + ctrl_off);
    memcpy(ctrl_buf + ctrl_off, inner_buf, inner_off);
    ctrl_off += inner_off;

    if (max_len < ctrl_off + 10) return -1;
    offset += encode_tag(3, WIRE_TYPE_LENGTH_DELIMITED, out_buf + offset);
    offset += encode_varint(ctrl_off, out_buf + offset);
    memcpy(out_buf + offset, ctrl_buf, ctrl_off);
    offset += ctrl_off;

    return (int)offset;
}

int gossipsub_encode_prune(const gossip_prune_t *prune, uint8_t *out_buf, size_t max_len) {
    size_t topic_len = strlen(prune->topic_id);

    uint8_t inner_buf[256];
    size_t inner_off = 0;
    inner_off += encode_tag(1, WIRE_TYPE_LENGTH_DELIMITED, inner_buf + inner_off);
    inner_off += encode_varint(topic_len, inner_buf + inner_off);
    memcpy(inner_buf + inner_off, prune->topic_id, topic_len);
    inner_off += topic_len;

    if (prune->backoff_seconds > 0) {
        inner_off += encode_tag(3, WIRE_TYPE_VARINT, inner_buf + inner_off);
        inner_off += encode_varint(prune->backoff_seconds, inner_buf + inner_off);
    }

    uint8_t ctrl_buf[300];
    size_t ctrl_off = 0;
    ctrl_off += encode_tag(4, WIRE_TYPE_LENGTH_DELIMITED, ctrl_buf + ctrl_off);
    ctrl_off += encode_varint(inner_off, ctrl_buf + ctrl_off);
    memcpy(ctrl_buf + ctrl_off, inner_buf, inner_off);
    ctrl_off += inner_off;

    size_t offset = 0;
    if (max_len < ctrl_off + 10) return -1;
    offset += encode_tag(3, WIRE_TYPE_LENGTH_DELIMITED, out_buf + offset);
    offset += encode_varint(ctrl_off, out_buf + offset);
    memcpy(out_buf + offset, ctrl_buf, ctrl_off);
    offset += ctrl_off;

    return (int)offset;
}

int gossipsub_parse_control(const uint8_t *buf, size_t len, gossip_graft_t *out_graft, gossip_prune_t *out_prune) {
    size_t offset = 0;

    while (offset < len) {
        uint64_t key;
        size_t vlen = decode_varint(buf + offset, len - offset, &key);
        if (!vlen) break;
        offset += vlen;

        uint32_t field_num = (uint32_t)(key >> 3);
        uint8_t wire_type = (uint8_t)(key & 0x07);

        if (wire_type == WIRE_TYPE_LENGTH_DELIMITED) {
            uint64_t field_len;
            vlen = decode_varint(buf + offset, len - offset, &field_len);
            offset += vlen;

            if (field_num == 3) {
                size_t ctrl_end = offset + field_len;
                while (offset < ctrl_end) {
                    decode_varint(buf + offset, ctrl_end - offset, &key);
                    uint32_t ctrl_field = (uint32_t)(key >> 3);
                    offset += decode_varint(buf + offset, ctrl_end - offset, &key);

                    uint64_t msg_len;
                    offset += decode_varint(buf + offset, ctrl_end - offset, &msg_len);

                    if (ctrl_field == 3 && out_graft) {
                        size_t graft_end = offset + msg_len;
                        while (offset < graft_end) {
                            uint64_t gkey;
                            offset += decode_varint(buf + offset, graft_end - offset, &gkey);
                            uint64_t str_len;
                            offset += decode_varint(buf + offset, graft_end - offset, &str_len);
                            if ((gkey >> 3) == 1) {
                                size_t copy_len = str_len < sizeof(out_graft->topic_id) - 1 ? str_len : sizeof(out_graft->topic_id) - 1;
                                memcpy(out_graft->topic_id, buf + offset, copy_len);
                                out_graft->topic_id[copy_len] = '\0';
                            }
                            offset += str_len;
                        }
                        return 1;
                    } else if (ctrl_field == 4 && out_prune) {
                        size_t prune_end = offset + msg_len;
                        while (offset < prune_end) {
                            uint64_t pkey;
                            offset += decode_varint(buf + offset, prune_end - offset, &pkey);
                            uint32_t pfield = (uint32_t)(pkey >> 3);
                            uint8_t ptype = (uint8_t)(pkey & 0x07);

                            if (ptype == WIRE_TYPE_LENGTH_DELIMITED) {
                                uint64_t str_len;
                                offset += decode_varint(buf + offset, prune_end - offset, &str_len);
                                if (pfield == 1) {
                                    size_t copy_len = str_len < sizeof(out_prune->topic_id) - 1 ? str_len : sizeof(out_prune->topic_id) - 1;
                                    memcpy(out_prune->topic_id, buf + offset, copy_len);
                                    out_prune->topic_id[copy_len] = '\0';
                                }
                                offset += str_len;
                            } else if (ptype == WIRE_TYPE_VARINT) {
                                if (pfield == 3) {
                                    offset += decode_varint(buf + offset, prune_end - offset, &out_prune->backoff_seconds);
                                }
                            }
                        }
                        return 2;
                    } else {
                        offset += msg_len;
                    }
                }
            } else {
                offset += field_len;
            }
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* RPC layer: pubsub.RPC { subscriptions=1, publish=2, control=3 }     */
/* SubOpts { subscribe=1, topicid=2 }                                  */
/* Message { from=1, data=2, seqno=3, topic=4, signature=5, key=6 }    */
/* ------------------------------------------------------------------ */

int gossipsub_encode_signable(const uint8_t *from, size_t from_len,
                              const uint8_t *data, size_t data_len,
                              const uint8_t seqno[8],
                              const char *topic,
                              uint8_t *out, size_t cap) {
    /* go-libp2p-pubsub signs "libp2p-pubsub:" + marshaled(from,data,seqno,
     * topic) (sign.go SignPrefix + withSignPrefix) — the prefix is part of
     * the signed bytes, so it leads the buffer here. */
    static const char sign_prefix[] = "libp2p-pubsub:";
    size_t off = 0;
    size_t tlen = strlen(topic);
    if (cap < sizeof(sign_prefix) - 1 + from_len + data_len + tlen + 64) return -1;
    memcpy(out + off, sign_prefix, sizeof(sign_prefix) - 1);
    off += sizeof(sign_prefix) - 1;
    off += encode_tag(1, WIRE_TYPE_LENGTH_DELIMITED, out + off);
    off += encode_varint(from_len, out + off);
    memcpy(out + off, from, from_len); off += from_len;
    off += encode_tag(2, WIRE_TYPE_LENGTH_DELIMITED, out + off);
    off += encode_varint(data_len, out + off);
    memcpy(out + off, data, data_len); off += data_len;
    /* seqno is BYTES in the modern go-libp2p-pubsub proto (rpc.pb.go:
     * Seqno []byte `protobuf:"bytes,3"`), so length-delimited 8 bytes. */
    off += encode_tag(3, WIRE_TYPE_LENGTH_DELIMITED, out + off);
    off += encode_varint(8, out + off);
    memcpy(out + off, seqno, 8); off += 8;
    off += encode_tag(4, WIRE_TYPE_LENGTH_DELIMITED, out + off);
    off += encode_varint(tlen, out + off);
    memcpy(out + off, topic, tlen); off += tlen;
    return (int)off;
}

int gossipsub_encode_message(const uint8_t *from, size_t from_len,
                             const uint8_t *data, size_t data_len,
                             const uint8_t seqno[8],
                             const char *topic,
                             const uint8_t *sig, size_t sig_len,
                             const uint8_t *key, size_t key_len,
                             uint8_t *out, size_t cap) {
    size_t off = 0;
    size_t tlen = strlen(topic);
    if (cap < from_len + data_len + tlen + sig_len + key_len + 96) return -1;
    off += encode_tag(1, WIRE_TYPE_LENGTH_DELIMITED, out + off);
    off += encode_varint(from_len, out + off);
    memcpy(out + off, from, from_len); off += from_len;
    off += encode_tag(2, WIRE_TYPE_LENGTH_DELIMITED, out + off);
    off += encode_varint(data_len, out + off);
    memcpy(out + off, data, data_len); off += data_len;
    /* seqno is BYTES — see gossipsub_encode_signable. */
    off += encode_tag(3, WIRE_TYPE_LENGTH_DELIMITED, out + off);
    off += encode_varint(8, out + off);
    memcpy(out + off, seqno, 8); off += 8;
    off += encode_tag(4, WIRE_TYPE_LENGTH_DELIMITED, out + off);
    off += encode_varint(tlen, out + off);
    memcpy(out + off, topic, tlen); off += tlen;
    off += encode_tag(5, WIRE_TYPE_LENGTH_DELIMITED, out + off);
    off += encode_varint(sig_len, out + off);
    memcpy(out + off, sig, sig_len); off += sig_len;
    off += encode_tag(6, WIRE_TYPE_LENGTH_DELIMITED, out + off);
    off += encode_varint(key_len, out + off);
    memcpy(out + off, key, key_len); off += key_len;
    return (int)off;
}

int gossipsub_encode_rpc_publish(const uint8_t *msg, size_t msg_len,
                                 uint8_t *out, size_t cap) {
    size_t off = 0;
    if (cap < msg_len + 16) return -1;
    off += encode_tag(2, WIRE_TYPE_LENGTH_DELIMITED, out + off);
    off += encode_varint(msg_len, out + off);
    memcpy(out + off, msg, msg_len); off += msg_len;
    return (int)off;
}

int gossipsub_encode_rpc_subscribe(const char *topic, uint8_t *out, size_t cap) {
    size_t off = 0;
    size_t tlen = strlen(topic);
    uint8_t sub[300];
    size_t so = 0;
    if (cap < tlen + 32 || tlen > 250) return -1;
    /* RPC_SubOpts in modern go-libp2p-pubsub: subscribe = 1 (bool varint),
     * topicid = 2 (string). (The pre-2020 Subscription proto had these
     * swapped; encoding that layout lands both fields in kubo's
     * unknownFields and the subscription is silently ignored.) */
    so += encode_tag(1, WIRE_TYPE_VARINT, sub + so);
    so += encode_varint(1, sub + so); /* subscribe = true */
    so += encode_tag(2, WIRE_TYPE_LENGTH_DELIMITED, sub + so);
    so += encode_varint(tlen, sub + so);
    memcpy(sub + so, topic, tlen); so += tlen;
    off += encode_tag(1, WIRE_TYPE_LENGTH_DELIMITED, out + off);
    off += encode_varint(so, out + off);
    memcpy(out + off, sub, so); off += so;
    return (int)off;
}

/* unsubscribe = SubOpts{subscribe:false, topicid} — proto3 omits the false
 * bool, so only the topicid field goes on the wire (#49 slice 2c). */
int gossipsub_encode_rpc_unsubscribe(const char *topic, uint8_t *out, size_t cap) {
    size_t off = 0;
    size_t tlen = strlen(topic);
    uint8_t sub[300];
    size_t so = 0;
    if (cap < tlen + 32 || tlen > 250) return -1;
    so += encode_tag(2, WIRE_TYPE_LENGTH_DELIMITED, sub + so);
    so += encode_varint(tlen, sub + so);
    memcpy(sub + so, topic, tlen); so += tlen;
    off += encode_tag(1, WIRE_TYPE_LENGTH_DELIMITED, out + off);
    off += encode_varint(so, out + off);
    memcpy(out + off, sub, so); off += so;
    return (int)off;
}

/* Parse an RPC. For every publish entry, fills topic/data/from (pointers
 * into buf) and returns 1; a subscriptions-only RPC returns 2; anything
 * else returns 0. Signature verification is the caller's job (kubo signs;
 * we accept). */
int gossipsub_parse_rpc(const uint8_t *buf, size_t len,
                        const uint8_t **topic, size_t *topic_len,
                        const uint8_t **data, size_t *data_len,
                        const uint8_t **from, size_t *from_len) {
    size_t off = 0;
    int saw_sub = 0;
    while (off < len) {
        uint64_t key;
        size_t n = decode_varint(buf + off, len - off, &key);
        if (!n) break;
        off += n;
        uint32_t field = (uint32_t)(key >> 3);
        uint8_t wt = (uint8_t)(key & 0x07);
        if (wt != WIRE_TYPE_LENGTH_DELIMITED) {
            uint64_t dummy;
            off += decode_varint(buf + off, len - off, &dummy);
            continue;
        }
        uint64_t flen;
        n = decode_varint(buf + off, len - off, &flen);
        if (!n || off + n + flen > len) break;
        off += n;
        if (field == 1) {
            saw_sub = 1;
            /* SubOpts { subscribe=1 bool, topicid=2 string } — surface the
             * first subscribed topic so handlers can track memberships */
            if (topic != NULL && *topic == NULL) {
                size_t soff = off, send2 = off + (size_t)flen;
                while (soff < send2) {
                    uint64_t sk;
                    size_t sn = decode_varint(buf + soff, send2 - soff, &sk);
                    if (!sn) break;
                    soff += sn;
                    uint32_t sf = (uint32_t)(sk >> 3);
                    uint8_t swt = (uint8_t)(sk & 0x07);
                    if (swt == WIRE_TYPE_LENGTH_DELIMITED) {
                        uint64_t sflen;
                        sn = decode_varint(buf + soff, send2 - soff, &sflen);
                        if (!sn || soff + sn + sflen > send2) break;
                        soff += sn;
                        if (sf == 2 && *topic == NULL) {
                            *topic = buf + soff;
                            if (topic_len != NULL) *topic_len = (size_t)sflen;
                        }
                        soff += sflen;
                    } else {
                        uint64_t dummy;
                        soff += decode_varint(buf + soff, send2 - soff, &dummy);
                    }
                }
            }
            off += flen;
            continue;
        }
        if (field == 2) {
            /* Message */
            size_t moff = off, mend = off + (size_t)flen;
            while (moff < mend) {
                uint64_t mk;
                n = decode_varint(buf + moff, mend - moff, &mk);
                if (!n) break;
                moff += n;
                uint32_t mf = (uint32_t)(mk >> 3);
                uint8_t mwt = (uint8_t)(mk & 0x07);
                if (mwt != WIRE_TYPE_LENGTH_DELIMITED) {
                    uint64_t dummy;
                    moff += decode_varint(buf + moff, mend - moff, &dummy);
                    continue;
                }
                uint64_t mlen;
                n = decode_varint(buf + moff, mend - moff, &mlen);
                if (!n || moff + n + mlen > mend) break;
                moff += n;
                if (mf == 1 && from) { *from = buf + moff; *from_len = (size_t)mlen; }
                else if (mf == 2 && data) { *data = buf + moff; *data_len = (size_t)mlen; }
                else if (mf == 4 && topic) { *topic = buf + moff; *topic_len = (size_t)mlen; }
                moff += mlen;
            }
            return 1;
        }
        off += flen;
    }
    return saw_sub ? 2 : 0;
}

/* ------------------------------------------------------------------ */
/* Strict signature verification (#17). Kubo runs WithStrictSignature  */
/* Policy: every publish must carry a valid signature over             */
/* "libp2p-pubsub:" + Message{from,data,seqno,topic}, made by the key  */
/* that hashes to `from`.                                              */
/* ------------------------------------------------------------------ */

#include "libp2p/crypto/key.h"
#include "libp2p/crypto/rsa.h"
#include "libp2p/crypto/sha256.h"
#include "libp2p/crypto/verify.h"

struct gossipsub_msg_fields {
    const uint8_t *from;  size_t from_len;
    const uint8_t *data;  size_t data_len;
    const uint8_t *seqno; size_t seqno_len;
    const uint8_t *topic; size_t topic_len;
    const uint8_t *sig;   size_t sig_len;
    const uint8_t *key;   size_t key_len;
};

static int gossipsub_parse_message_fields(const uint8_t *m, size_t mlen, struct gossipsub_msg_fields *f) {
    size_t off = 0;
    memset(f, 0, sizeof(*f));
    while (off < mlen) {
        uint64_t k;
        size_t n = decode_varint(m + off, mlen - off, &k);
        if (!n) return 0;
        off += n;
        uint32_t field = (uint32_t)(k >> 3);
        uint8_t wt = (uint8_t)(k & 0x07);
        if (wt != WIRE_TYPE_LENGTH_DELIMITED) {
            uint64_t dummy;
            size_t dn = decode_varint(m + off, mlen - off, &dummy);
            if (!dn) return 0;
            off += dn;
            continue;
        }
        uint64_t flen;
        n = decode_varint(m + off, mlen - off, &flen);
        if (!n || off + n + flen > mlen) return 0;
        off += n;
        const uint8_t *v = m + off;
        switch (field) {
            case 1: f->from = v;  f->from_len = (size_t)flen; break;
            case 2: f->data = v;  f->data_len = (size_t)flen; break;
            case 3: f->seqno = v; f->seqno_len = (size_t)flen; break;
            case 4: f->topic = v; f->topic_len = (size_t)flen; break;
            case 5: f->sig = v;   f->sig_len = (size_t)flen; break;
            case 6: f->key = v;   f->key_len = (size_t)flen; break;
        }
        off += flen;
    }
    return 1;
}

/* peer id bytes for a serialized PublicKey proto: identity multihash when
 * small, sha2-256 otherwise (go peer.IDFromPublicKey). */
static size_t gossipsub_peer_id_from_key(const uint8_t *key_proto, size_t key_len,
                                         uint8_t *out, size_t cap) {
    if (key_len <= 42) {
        if (cap < key_len + 2 || key_len > 127) return 0;
        out[0] = 0x00;
        out[1] = (uint8_t)key_len;
        memcpy(out + 2, key_proto, key_len);
        return key_len + 2;
    }
    if (cap < 34) return 0;
    out[0] = 0x12;
    out[1] = 0x20;
    libp2p_crypto_hashing_sha256(key_proto, key_len, out + 2);
    return 34;
}

int gossipsub_verify_message_bytes(const uint8_t *m, size_t mlen) {
    struct gossipsub_msg_fields f;
    if (!gossipsub_parse_message_fields(m, mlen, &f))
        return 0;
    if (f.from == NULL || f.from_len == 0 || f.sig == NULL || f.sig_len == 0)
        return 0; /* strict policy: signed messages only */

    /* resolve the verifying key: explicit `key` field, else an
     * identity-multihash peer id carries the (ed25519) pubkey itself */
    const uint8_t *key_proto = f.key;
    size_t key_proto_len = f.key_len;
    uint8_t embedded[64];
    if (key_proto == NULL) {
        if (f.from_len >= 2 && f.from[0] == 0x00 && f.from[1] == f.from_len - 2 &&
            f.from_len - 2 <= sizeof(embedded)) {
            memcpy(embedded, f.from + 2, f.from_len - 2);
            key_proto = embedded;
            key_proto_len = f.from_len - 2;
        } else {
            return 0; /* no key and none derivable */
        }
    } else {
        /* key substitution guard: key must hash to `from` */
        uint8_t expect[64];
        size_t el = gossipsub_peer_id_from_key(f.key, f.key_len, expect, sizeof(expect));
        if (el == 0 || el != f.from_len || memcmp(expect, f.from, el) != 0)
            return 0;
    }

    struct PublicKey *pub = NULL;
    if (!libp2p_crypto_public_key_protobuf_decode((unsigned char*)key_proto,
                                                  key_proto_len, &pub) || pub == NULL)
        return 0;

    /* the signed bytes */
    uint8_t seqno8[8] = {0};
    if (f.seqno != NULL) {
        if (f.seqno_len != 8) { libp2p_crypto_public_key_free(pub); return 0; }
        memcpy(seqno8, f.seqno, 8);
    }
    char topic_str[512];
    if (f.topic_len >= sizeof(topic_str)) { libp2p_crypto_public_key_free(pub); return 0; }
    memcpy(topic_str, f.topic ? f.topic : (const uint8_t*)"", f.topic_len);
    topic_str[f.topic_len] = '\0';

    size_t cap = 14 + f.from_len + f.data_len + f.topic_len + 64;
    uint8_t *signable = (uint8_t *)malloc(cap);
    if (signable == NULL) { libp2p_crypto_public_key_free(pub); return 0; }
    int sl = gossipsub_encode_signable(f.from, f.from_len,
                                       f.data ? f.data : (const uint8_t*)"", f.data_len,
                                       seqno8, topic_str, signable, cap);
    int ok = 0;
    if (sl > 0) {
        switch (pub->type) {
            case KEYTYPE_RSA: {
                struct RsaPublicKey rk;
                rk.der = pub->data;
                rk.der_length = pub->data_size;
                ok = libp2p_crypto_rsa_verify(&rk, (const unsigned char*)signable,
                                              (size_t)sl, f.sig);
                break;
            }
            case KEYTYPE_ED25519:
                ok = libp2p_crypto_verify_ed25519(pub->data, pub->data_size,
                                                  signable, (size_t)sl, f.sig, f.sig_len);
                break;
            case KEYTYPE_SECP256K1:
                ok = libp2p_crypto_verify_secp256k1(pub->data, pub->data_size,
                                                    signable, (size_t)sl, f.sig, f.sig_len);
                break;
            case KEYTYPE_ECDSA:
                ok = libp2p_crypto_verify_ecdsa_p256(pub->data, pub->data_size,
                                                     signable, (size_t)sl, f.sig, f.sig_len);
                break;
            default:
                ok = 0;
        }
    }
    free(signable);
    libp2p_crypto_public_key_free(pub);
    return ok;
}

/* extract the first publish Message's raw bytes from an RPC */
int gossipsub_parse_rpc_first_message(const uint8_t *buf, size_t len,
                                      const uint8_t **msg, size_t *msg_len) {
    size_t off = 0;
    while (off < len) {
        uint64_t key;
        size_t n = decode_varint(buf + off, len - off, &key);
        if (!n) break;
        off += n;
        uint32_t field = (uint32_t)(key >> 3);
        uint8_t wt = (uint8_t)(key & 0x07);
        if (wt != WIRE_TYPE_LENGTH_DELIMITED) {
            uint64_t dummy;
            off += decode_varint(buf + off, len - off, &dummy);
            continue;
        }
        uint64_t flen;
        n = decode_varint(buf + off, len - off, &flen);
        if (!n || off + n + flen > len) break;
        off += n;
        if (field == 2) {
            *msg = buf + off;
            *msg_len = (size_t)flen;
            return 1;
        }
        off += flen;
    }
    return 0;
}

/* extract the first SubOpts entry's topic and subscribe bool (field 1 of
 * the RPC's subscriptions; subscribe absent = false per proto3). Returns 1
 * when a subscription entry was found. (#49 slice 2c) */
int gossipsub_parse_rpc_subopts(const uint8_t *buf, size_t len,
                                const uint8_t **topic, size_t *topic_len, int *subscribe) {
    size_t off = 0;
    *subscribe = 0;
    while (off < len) {
        uint64_t key;
        size_t n = decode_varint(buf + off, len - off, &key);
        if (!n) break;
        off += n;
        uint32_t field = (uint32_t)(key >> 3);
        uint8_t wt = (uint8_t)(key & 0x07);
        if (wt != WIRE_TYPE_LENGTH_DELIMITED) {
            uint64_t dummy;
            size_t dn = decode_varint(buf + off, len - off, &dummy);
            if (!dn) break;
            off += dn;
            continue;
        }
        uint64_t flen;
        n = decode_varint(buf + off, len - off, &flen);
        if (!n || off + n + flen > len) break;
        off += n;
        if (field == 1) { /* SubOpts */
            const uint8_t *sub = buf + off;
            size_t sub_len = (size_t)flen, so = 0;
            while (so < sub_len) {
                uint64_t skey;
                size_t sn = decode_varint(sub + so, sub_len - so, &skey);
                if (!sn) break;
                so += sn;
                uint32_t sfield = (uint32_t)(skey >> 3);
                uint8_t swt = (uint8_t)(skey & 0x07);
                if (swt == WIRE_TYPE_VARINT) {
                    uint64_t v;
                    size_t vn = decode_varint(sub + so, sub_len - so, &v);
                    if (!vn) break;
                    so += vn;
                    if (sfield == 1)
                        *subscribe = v ? 1 : 0;
                } else if (swt == WIRE_TYPE_LENGTH_DELIMITED) {
                    uint64_t vlen;
                    size_t vn = decode_varint(sub + so, sub_len - so, &vlen);
                    if (!vn || so + vn + vlen > sub_len) break;
                    so += vn;
                    if (sfield == 2) {
                        *topic = sub + so;
                        *topic_len = (size_t)vlen;
                    }
                    so += (size_t)vlen;
                } else {
                    break;
                }
            }
            return *topic != NULL && *topic_len > 0;
        }
        off += flen;
    }
    return 0;
}

/* extract the seqno (field 3, exactly 8 bytes) from a Message's bytes —
 * the seen-cache key half (#49 phase 3 slice 2) */
int gossipsub_parse_message_seqno(const uint8_t *m, size_t mlen, uint8_t seqno_out[8]) {
    size_t off = 0;
    while (off < mlen) {
        uint64_t key;
        size_t n = decode_varint(m + off, mlen - off, &key);
        if (!n) break;
        off += n;
        uint32_t field = (uint32_t)(key >> 3);
        uint8_t wt = (uint8_t)(key & 0x07);
        if (wt != WIRE_TYPE_LENGTH_DELIMITED) {
            uint64_t dummy;
            size_t dn = decode_varint(m + off, mlen - off, &dummy);
            if (!dn) break;
            off += dn;
            continue;
        }
        uint64_t flen;
        n = decode_varint(m + off, mlen - off, &flen);
        if (!n || off + n + flen > mlen) break;
        off += n;
        if (field == 3) {
            if (flen != 8)
                return 0;
            memcpy(seqno_out, m + off, 8);
            return 1;
        }
        off += flen;
    }
    return 0;
}

/* ---- IHAVE/IWANT (gossip pull, #17b-lite) ------------------------------
 * RPC.control = field 3; ControlMessage{ graft=3, prune=4, ihave=5, iwant=6 }
 * ControlIHave{ topicID=1, messageIDs=2 repeated }
 * ControlIWant{ messageIDs=1 repeated }                                  */

/* extract the first IHAVE's topic and message ids (pointers into buf) */
int gossipsub_parse_ihave(const uint8_t *buf, size_t len,
                          const uint8_t **topic, size_t *topic_len,
                          const uint8_t **ids, size_t *id_lens, size_t max_ids,
                          size_t *id_count) {
    size_t off = 0;
    *id_count = 0;
    while (off < len) {
        uint64_t key;
        size_t n = decode_varint(buf + off, len - off, &key);
        if (!n) break;
        off += n;
        uint32_t field = (uint32_t)(key >> 3);
        uint8_t wt = (uint8_t)(key & 0x07);
        if (wt != WIRE_TYPE_LENGTH_DELIMITED) {
            uint64_t dummy;
            off += decode_varint(buf + off, len - off, &dummy);
            continue;
        }
        uint64_t flen;
        n = decode_varint(buf + off, len - off, &flen);
        if (!n || off + n + flen > len) break;
        off += n;
        if (field != 3) { /* not control */
            off += flen;
            continue;
        }
        /* ControlMessage */
        size_t coff = off, cend = off + (size_t)flen;
        while (coff < cend) {
            uint64_t ck;
            n = decode_varint(buf + coff, cend - coff, &ck);
            if (!n) return 0;
            coff += n;
            uint32_t cf = (uint32_t)(ck >> 3);
            uint8_t cwt = (uint8_t)(ck & 0x07);
            if (cwt != WIRE_TYPE_LENGTH_DELIMITED) {
                uint64_t dummy;
                coff += decode_varint(buf + coff, cend - coff, &dummy);
                continue;
            }
            uint64_t cflen;
            n = decode_varint(buf + coff, cend - coff, &cflen);
            if (!n || coff + n + cflen > cend) return 0;
            coff += n;
            if (cf != 5) { /* not ihave */
                coff += cflen;
                continue;
            }
            /* ControlIHave */
            size_t ioff = coff, iend = coff + (size_t)cflen;
            while (ioff < iend) {
                uint64_t ik;
                n = decode_varint(buf + ioff, iend - ioff, &ik);
                if (!n) return 0;
                ioff += n;
                uint32_t inf = (uint32_t)(ik >> 3);
                uint8_t iwt = (uint8_t)(ik & 0x07);
                if (iwt != WIRE_TYPE_LENGTH_DELIMITED) {
                    uint64_t dummy;
                    ioff += decode_varint(buf + ioff, iend - ioff, &dummy);
                    continue;
                }
                uint64_t iflen;
                n = decode_varint(buf + ioff, iend - ioff, &iflen);
                if (!n || ioff + n + iflen > iend) return 0;
                ioff += n;
                if (inf == 1 && topic != NULL) {
                    *topic = buf + ioff;
                    *topic_len = (size_t)iflen;
                } else if (inf == 2 && *id_count < max_ids) {
                    ids[*id_count] = buf + ioff;
                    id_lens[*id_count] = (size_t)iflen;
                    (*id_count)++;
                }
                ioff += iflen;
            }
            return *id_count > 0 ? 1 : 0;
        }
        off += flen;
    }
    return 0;
}

/* RPC{ control = ControlMessage{ ihave... iwant = field 6 } } */
int gossipsub_encode_rpc_iwant(const uint8_t **ids, const size_t *id_lens, size_t id_count,
                               uint8_t *out, size_t cap) {
    uint8_t inner[2048];
    size_t off = 0;
    for (size_t i = 0; i < id_count; i++) {
        if (off + id_lens[i] + 12 > sizeof(inner)) return -1;
        off += encode_tag(1, WIRE_TYPE_LENGTH_DELIMITED, inner + off);
        off += encode_varint(id_lens[i], inner + off);
        memcpy(inner + off, ids[i], id_lens[i]);
        off += id_lens[i];
    }
    /* ControlMessage.iwant = field 6 */
    uint8_t ctl[2200];
    size_t c = 0;
    c += encode_tag(6, WIRE_TYPE_LENGTH_DELIMITED, ctl + c);
    c += encode_varint(off, ctl + c);
    memcpy(ctl + c, inner, off);
    c += off;
    /* RPC.control = field 3 */
    size_t w = 0;
    if (cap < c + 12) return -1;
    w += encode_tag(3, WIRE_TYPE_LENGTH_DELIMITED, out + w);
    w += encode_varint(c, out + w);
    memcpy(out + w, ctl, c);
    w += c;
    return (int)w;
}
