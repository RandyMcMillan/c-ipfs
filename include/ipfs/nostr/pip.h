#pragma once

/**
 * PIP (Perfect IP / NIP-PIP) event builders.
 * Kinds 39076-39082 for verified data transfer over Nostr.
 */

#include "ipfs/nostr/event.h"

/* PIP manifest descriptor */
struct NostrPipManifest {
    char root[128];      /* CID or root identifier */
    char sha256[65];     /* lowercase hex SHA-256 of payload */
    uint64_t size;
    int packets;
    int depth;
    int mtu;
    char encoding[32];   /* e.g. "tar.gz", "json" */
    char path[512];      /* repo path / name */
};

/* Create a PIP transfer manifest event (kind 39078) */
int ipfs_nostr_pip_manifest_create(void *ctx, struct NostrKey *key,
                               struct NostrPipManifest *m,
                               struct NostrEvent *ev);

/* Create a PIP blob attestation event (kind 39080) */
int ipfs_nostr_pip_attest_create(void *ctx, struct NostrKey *key,
                             const char *root_id,
                             const char *sha256_hex,
                             const char *manifest_id,
                             struct NostrEvent *ev);

/* Create a PIP quorum seal event (kind 39081) */
int ipfs_nostr_pip_seal_create(void *ctx, struct NostrKey *key,
                           const char *root_id,
                           const char *sha256_hex,
                           const char **attest_ids, int num_attests,
                           struct NostrEvent *ev);

/* Create a PIP ACK/NAK event (kind 39076) */
int ipfs_nostr_pip_ack_create(void *ctx, struct NostrKey *key,
                          const char *root_id,
                          const char *manifest_id,
                          const int *received, int num_received,
                          const int *missing, int num_missing,
                          int is_nak,
                          struct NostrEvent *ev);

/* Create a PIP transfer request event (kind 39077) */
int ipfs_nostr_pip_request_create(void *ctx, struct NostrKey *key,
                              const char *root_id,
                              const char *request_id,
                              struct NostrEvent *ev);

/* Result of a quorum verification against a seal event. */
struct NostrPipQuorumResult {
    int valid;            /* 1 = seal sig ok AND quorum satisfied AND membership ok */
    int attest_count;     /* attestation events supplied that matched the seal */
    int distinct;         /* distinct attester pubkeys (deduped) */
    int quorum;           /* quorum in force (0 => "at least one") */
    int satisfied;        /* distinct >= effective quorum */
    char seal_pubkey[65]; /* 64-hex sealer + NUL */
    char reason[128];     /* "ok" / "seal sig invalid" / "no matching attestations" /
                             "below quorum" / "attester not in membership" */
};

/* Verify a PIP seal (kind 39081 JSON) against caller-supplied attestation
 * events (a JSON ARRAY of kind-39080 event objects). Every attestation is
 * signature-verified and must name the seal's root_id + sha256. If
 * num_members > 0 every distinct attester must be in member_pubkeys
 * (64-hex each). Returns 1 on a completed check (see out->valid), 0 on a
 * malformed seal / parse failure. */
int ipfs_nostr_pip_seal_verify(void *ctx, const char *seal_json,
                               const char *attest_events_json,
                               const char **member_pubkeys, int num_members,
                               int quorum, struct NostrPipQuorumResult *out);

/* Create a PIP membership "join" event (kind 39082): lists the member set
 * for root_id, with a pubkey tag per member. */
int ipfs_nostr_pip_join_create(void *ctx, struct NostrKey *key,
                               const char *root_id,
                               const char **member_pubkeys, int num,
                               struct NostrEvent *ev);
