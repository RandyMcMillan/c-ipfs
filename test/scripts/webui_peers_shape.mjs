// Validate a swarm/peers verbose JSON document through the SAME JS stack the
// official ipfs-webui's rpc-client uses (@multiformats/multiaddr +
// @libp2p/peer-id) — the exact map that emptied the peers page during #45:
//   addr: multiaddr(t.Addr)          — throws on a malformed/empty-string addr
//   peer: peerIdFromString(t.Peer)   — throws on a bad id
//   yo(t.Latency)                    — webui regexes latency; "" throws there
// Usage: PEERS_JSON=<file> node --input-type=module -e "$(cat webui_peers_shape.mjs)"
// — run with cwd=helia so the bare imports resolve against helia/node_modules
// (ESM resolves from the script/eval base, NOT the .mjs location). Exits 1
// with the offending peer on any throw.
import { multiaddr } from '@multiformats/multiaddr'
import { peerIdFromString } from '@libp2p/peer-id'
import fs from 'fs'

const d = JSON.parse(fs.readFileSync(process.env.PEERS_JSON ?? 0, 'utf8'))
let bad = 0
for (const t of d.Peers ?? []) {
  try {
    multiaddr(t.Addr)
    peerIdFromString(t.Peer)
    if (t.Latency === '') throw new Error('Latency must be "n/a", never "" (webui yo() regex)')
    if (t.Identify && !Array.isArray(t.Identify.Addresses))
      throw new Error('Identify.Addresses must be an array (kubo nests identify data)')
  } catch (e) {
    console.error('SHAPE FAIL', JSON.stringify(t).slice(0, 120), '->', e.message)
    bad++
  }
}
const n = (d.Peers ?? []).length
if (bad) { console.error(`${bad}/${n} peers failed the webui shape`); process.exit(1) }
console.log(`peers shape OK through the helia/libp2p-js stack (${n} peers)`)
