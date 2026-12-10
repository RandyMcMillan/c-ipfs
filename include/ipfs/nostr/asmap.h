#pragma once

#include <stddef.h>
#include <stdint.h>

/**
 * Clean-room C ASMap engine (docs/PLAN_NOSTR_CRAWLER.md).
 *
 * Maps IPv4/IPv6 prefixes to 32-bit ASNs in a 128-bit binary trie (IPv4 is
 * mapped into ::ffff:0:0/96, matching Bitcoin Core's asmap convention), and
 * encodes/decodes the Bitcoin Core bit-packed binary asmap format
 * (RETURN / JUMP / MATCH / DEFAULT instructions, LSB-first bitstream).
 *
 * Zero external dependencies. Reference implementations (Bitcoin Core
 * contrib/asmap/asmap.py, bitcoin-asmap-quorum's asmap-codec) are used only
 * as differential test oracles.
 */

struct IpfsAsmap;

struct IpfsAsmap* ipfs_asmap_new(void);
void ipfs_asmap_free(struct IpfsAsmap* m);

/** Insert/overwrite a CIDR ("10.0.0.0/8", "2001:db8::/32", or bare IP =
 * host prefix). Longer prefixes always win regardless of call order.
 * asn == 0 marks the prefix unassigned (Bitcoin ASMap.update semantics).
 * Returns 1 on success. */
int ipfs_asmap_insert_cidr(struct IpfsAsmap* m, const char* cidr, uint32_t asn);

/** Remove an explicit CIDR override so the prefix reverts to its nearest
 * explicit ancestor (or unassigned). Returns 1 if a mapping was removed. */
int ipfs_asmap_remove_cidr(struct IpfsAsmap* m, const char* cidr);

/** Load "<cidr>,<asn>" or "<cidr> <asn>" lines ('#' comments, blanks ok).
 * Returns number of entries applied, or -1 if the file cannot be read. */
int ipfs_asmap_load_csv(struct IpfsAsmap* m, const char* path);

/** Longest-prefix-match lookup for an IP string ("1.2.3.4" or IPv6).
 * Returns the ASN, or 0 when unassigned / invalid. */
uint32_t ipfs_asmap_lookup(const struct IpfsAsmap* m, const char* ip_str);

/** Encode to the Bitcoin Core binary asmap format (LSB-first bitstream).
 * Returns malloc'd buffer (caller frees) and sets *out_len, or NULL on
 * error/empty map. */
uint8_t* ipfs_asmap_encode_raw(const struct IpfsAsmap* m, size_t* out_len);

/** Decode a Bitcoin Core binary asmap. Returns NULL on malformed input. */
struct IpfsAsmap* ipfs_asmap_decode_raw(const uint8_t* data, size_t len);
