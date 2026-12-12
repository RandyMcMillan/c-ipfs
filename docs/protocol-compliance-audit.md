# Protocol status (code, not docs)

Read 2026-12-03 from the implementations. Docs, `PROTOCOL_GAPS.md`, and the compatibility JSON were not used.

Live listener is `ipfs_v2_listen_handler` (`core/null.c` → `core/v2_listen.c`). The legacy swarm handler vector in `core/ipfs_node.c` is still built, but it is not the daemon listen path.

## Wire-correct

| Protocol | Evidence |
|---|---|
| Noise | `/noise`, handshake name `Noise_XX_25519_ChaChaPoly_SHA256`, static-key prefix `noise-libp2p-static-key:` (`c-libp2p/v2/src/conn/noise.c`, `noise_callbacks.c`) |
| Yamux | `/yamux/1.0.0`, version 0, types DATA/WINDOW_UPDATE/PING/GO_AWAY, flags SYN/ACK/FIN/RST, 256KiB window (`c-libp2p/v2/src/conn/yamux.c`). v2 listen rejects any other muxer (`core/v2_listen.c`) |
| Identify | fields 1 publicKey, 2 listenAddrs, 3 protocols, 4 observedAddr, 5 protocolVersion, 6 agentVersion, 8 signedPeerRecord. `protocolVersion` is `ipfs/0.1.0`. Signed record domain `libp2p-peer-record`, payload type `0x03 0x01` (`c-libp2p/v2/src/identify/identify_v2.c`) |
| Ping | `/ipfs/ping/1.0.0`, raw mode in `core/v2_dispatch.c` (not varint-framed) |
| Kad message types | `PUT_VALUE=0 GET_VALUE=1 ADD_PROVIDER=2 GET_PROVIDERS=3 FIND_NODE=4 PING=5` (`c-libp2p/include/libp2p/record/message.h`). Handler switches on all six (`c-libp2p/routing/dht_protocol.c`) |
| Relay v2 | hop types 0/1/2, stop types 0/1, status 100 / 200–204 / 400 / 401 (`c-libp2p/include/libp2p/relay/relay.h`, `core/relay.c`) |
| DCUtR | `/libp2p/dcutr`, CONNECT=100, SYNC=300 (`c-libp2p/include/libp2p/relay/dcutr.h`) |
| AutoNAT | `/libp2p/autonat/1.0.0`, status 0 / 100 / 101 / 200 / 300 (`c-libp2p/include/libp2p/autonat/autonat.h`, `core/autonat.c`) |
| Gossipsub 1.1 | `/meshsub/1.1.0`. RPC.control=3, graft=3, prune=4, ihave=5, iwant=6 (`pubsub/gossipsub.c`). Verify accepts RSA and Ed25519 |
| UnixFS Data | fields 1 type, 2 data, 3 filesize, 4 blocksizes, 5 hashType, 6 fanout, 7 mode, 8 mtime (`unixfs/unixfs.c`) |

## Not compliant

### IPNS record layout

`namesys/pb.c` encodes:

- field 7 = `entry->data`
- field 8 = `entry->pubkey`

The IPNS entry proto is `pubKey=7`, `signatureV2=8`, `data=9`. This encoder writes no field 9 and no `signatureV2`.

`namesys/publisher.c` signs `ipns-signature:` plus `ipns_entry_data_for_sig()`, which is the v1 concatenation (`value || validity || validityType`), and stores that string as `entry->data`. A peer that reads field 8 as `signatureV2` will not accept these records.

### Bitswap 1.2.0 behavior

Advertised and negotiated id is only `/ipfs/bitswap/1.2.0`. The codec has `wantType`, `sendDontHave`, `blockPresences`, and `pendingBytes` (`include/ipfs/exchange/bitswap/message.h`).

The serve path does not branch on `want_type`. `DONT_HAVE` is not emitted. HAVE is announced after a local block arrives (`exchange/bitswap/bitswap.c`). Incoming wants are queued as block wants (`exchange/bitswap/network.c`). Outgoing want entries default to `WANT_TYPE_BLOCK`.

No `/ipfs/bitswap/1.0.0` or `/ipfs/bitswap/1.1.0`.

### Kad provider signatures

`ADD_PROVIDER` stores the provider. The receive path is marked `//TODO: verify peer signature` and does not check it (`c-libp2p/routing/dht_protocol.c`).

### DCUtR handshake

Types match. The exchange does not. The responder reads CONNECT, sends CONNECT, reads SYNC, and does not send SYNC. The initiator sends SYNC and does not wait for a responder SYNC (`core/dcutr.c`). The spec exchange is mutual SYNC.

## Advertised vs served

Live identify list (`c-libp2p/v2/src/identify/identify_v2_ipfs.c`), agent `c-ipfs/0.1.0`:

- `/ipfs/id/1.0.0`
- `/ipfs/id/push/1.0.0`
- `/ipfs/ping/1.0.0`
- `/ipfs/kad/1.0.0`
- `/ipfs/bitswap/1.2.0`
- `/meshsub/1.1.0`
- `/libp2p/circuit/relay/0.2.0/hop`
- `/libp2p/circuit/relay/0.2.0/stop`
- `/libp2p/autonat/1.0.0`
- `/libp2p/dcutr`

Those are registered and `v2_listen` dispatches them (`core/ipfs_node.c`, `core/v2_listen.c`, `core/v2_dispatch.c`). Identify itself is special-cased in `v2_listen`, not looked up in the handler vector.

Registered but not on the live identify list:

- `/nostr/1.0.0`
- `/ipfs/journalio/1.0.0` (`journal/journal.c`)

The legacy identify handler in `core/ipfs_node.c` advertises a different set (includes nostr, omits meshsub/relay/autonat/dcutr) and agent `c-ipfs/1.0` (`c-libp2p/include/libp2p/identify/identify.h`). That is not the daemon listen path.

## Absent

- ~~No `/tls/1.0.0` on TCP~~ (resolved 2026-12-12: `/tls/1.0.0` is negotiated first on TCP/WS with `/noise` fallback on `na`; see `c-libp2p/v2/src/conn/tls_stream.c`, `core/v2_listen.c`, `transport/swarm_dialer_v2_bridge.c`).
- No `/meshsub/1.2.0` and no IDONTWANT.
- No `/ipfs/lan/kad/1.0.0`.
- Identity generation is RSA-only (`repo/config/identity.c`). Noise verify accepts Ed25519 peers (`c-libp2p/v2/src/conn/noise_callbacks.c`). This node never presents an Ed25519 identity.
- secio and mplex are still on the legacy handler vector. The v2 listener negotiates noise + yamux only.
