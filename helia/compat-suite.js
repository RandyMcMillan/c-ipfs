#!/usr/bin/env node
/**
 * Explicit c-libp2p <-> libp2p-js compat suite.
 *
 * A minimal JS libp2p node (from the harness's pinned @libp2p/* packages)
 * dials a running c-ipfs daemon and asserts subsystem-level behavior:
 *
 *   1. identify   — the daemon's identify must carry the expected protocol
 *                   list and a public key (c-libp2p identify_v2)
 *   2. ping       — 3 sequential pings through the JS ping service
 *                   (c-libp2p ping handler + yamux data path)
 *   3. fin-storm  — 25 sequential ping streams: every JS stream close is a
 *                   FIN on a WINDOW_UPDATE frame; pre-fix, c-libp2p dropped
 *                   those and the connection died on the 2nd stream
 *                   (TooManyOutboundProtocolStreamsError). Regression gate
 *                   for the c-libp2p yamux FIN/RST handling.
 *   4. mux        — 10 concurrent ping streams (yamux multiplexing both ways)
 *   5. survival   — the connection must still be alive at the end
 *
 * Usage: node compat-suite.js /ip4/127.0.0.1/tcp/<port>/p2p/<peer-id>
 * Exit 0 = all pass. Prints one PASS/FAIL line per check.
 */
import { createLibp2p } from 'libp2p'
import { tcp } from '@libp2p/tcp'
import { noise } from '@libp2p/noise'
import { yamux } from '@libp2p/yamux'
import { identify } from '@libp2p/identify'
import { ping } from '@libp2p/ping'
import { multiaddr } from '@multiformats/multiaddr'

const target = process.argv[2]
if (!target) {
  console.error('usage: node compat-suite.js <multiaddr>')
  process.exit(1)
}

let failures = 0
function check (name, ok, detail = '') {
  console.log(`${ok ? 'PASS' : 'FAIL'}: ${name}${detail ? ' — ' + detail : ''}`)
  if (!ok) failures++
}

const node = await createLibp2p({
  transports: [tcp()],
  connectionEncrypters: [noise()],
  streamMuxers: [yamux()],
  peerDiscovery: [],
  services: { identify: identify(), ping: ping({ interval: 0 }) } // no auto-ping: we drive it
})

try {
  const conn = await node.dial(multiaddr(target))
  check('connect (noise+yamux handshake)', conn != null)

  // 1. identify
  const peer = await node.peerStore.get(conn.remotePeer)
  const protos = peer.protocols ?? []
  const want = ['/ipfs/id/1.0.0', '/ipfs/ping/1.0.0', '/ipfs/kad/1.0.0', '/ipfs/bitswap/1.2.0']
  const missing = want.filter(p => !protos.includes(p))
  check('identify protocols', missing.length === 0, missing.length ? 'missing: ' + missing.join(',') : `${protos.length} protocols`)
  check('identify public key', peer.publicKey != null)

  // 2. ping x3
  let pongs = 0
  for (let i = 0; i < 3; i++) {
    try {
      await node.services.ping.ping(conn.remotePeer)
      pongs++
    } catch (e) {
      break
    }
  }
  check('ping x3', pongs === 3, `${pongs}/3 pongs`)

  // 3. FIN storm: sequential streams, each close is FIN-on-WINDOW_UPDATE
  let storm = 0
  for (let i = 0; i < 25; i++) {
    try {
      await node.services.ping.ping(conn.remotePeer)
      storm++
    } catch (e) {
      console.log('  storm stopped at', i, '-', e.message)
      break
    }
  }
  check('fin-storm (25 sequential streams)', storm === 25, `${storm}/25`)

  // 4. concurrent multiplexing
  try {
    const results = await Promise.allSettled(
      Array.from({ length: 10 }, () => node.services.ping.ping(conn.remotePeer))
    )
    const ok = results.filter(r => r.status === 'fulfilled').length
    check('mux (10 concurrent streams)', ok === 10, `${ok}/10`)
  } catch (e) {
    check('mux (10 concurrent streams)', false, e.message)
  }

  // 5. survival
  check('connection survived', conn.status === 'open', conn.status)
} catch (e) {
  check('suite completed', false, e.message)
} finally {
  await node.stop()
}

process.exit(failures === 0 ? 0 : 1)
