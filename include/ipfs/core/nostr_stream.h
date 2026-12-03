#pragma once

/**
 * /nostr/1.0.0 libp2p stream protocol handler (#37a). Registered in the
 * daemon's protocol vector; speaks NIP-01 JSON over length-prefixed
 * stream messages via the shared engine in nostr/nip01.c.
 */

struct IpfsNode;
struct Libp2pProtocolHandler;

struct Libp2pProtocolHandler* ipfs_nostr_stream_build_protocol_handler(struct IpfsNode* node);
