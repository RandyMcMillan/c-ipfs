#pragma once

/**
 * Blossom server (BUD-01/02/05/06) over the IPFS blockstore (#39).
 *
 * Blobs are sha256-addressed content, so Blossom maps almost 1:1 onto IPFS:
 * small blobs (<= single raw block) are stored as raw blocks — their CIDv1
 * IS the digest, so GET /<sha256> works even for raw blocks added outside
 * Blossom (e.g. by kubo); larger blobs go through the unixfs importer with
 * a digest->CID row in <repo>/nostr/blossom-map.jsonl (the same rows power
 * BUD-05 list and BUD-06 delete).
 *
 * Auth per BUD-01: "Authorization: Nostr <base64(kind-24242 event)>" with
 * t=upload|delete, x=<sha256>, expiration tags; the event is fully
 * validated (id + schnorr) before anything is written.
 */

struct IpfsNode;

#define BLOSSOM_MAX_UPLOAD (64L * 1024L * 1024L)

/**
 * Try to serve a Blossom request on an accepted gateway connection.
 * @param fd socket (response is written here; caller closes)
 * @param method GET / PUT / DELETE
 * @param target request path (query already split off) — used for routing
 * @param full_target original request target INCLUDING the query string —
 *        the auth event's `u` tag is bound against scheme://host+this
 * @param head the raw request head (headers, NUL-terminated)
 * @param body_start offset of the body within head, or -1 if the head has
 *        no body bytes yet (PUT reads Content-Length from head + fd)
 * @param head_len bytes currently buffered in head
 * @param node the local node (blockstore + repo path)
 * @returns 1 when the request was a Blossom route (response sent), 0 to let
 *          the normal gateway path handle it
 */
int ipfs_blossom_try_handle(int fd, const char* method, const char* target,
                            const char* full_target,
                            const char* head, long body_start, size_t head_len,
                            struct IpfsNode* node);
