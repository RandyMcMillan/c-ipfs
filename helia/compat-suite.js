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

/* Every network await gets a deadline: a stream that opens but never
 * answers must fail the check, not hang the suite (observed: an unbounded
 * ping parked the whole suite for >10 minutes). */
function withTimeout (promise, ms, label) {
  return Promise.race([
    promise,
    new Promise((_, reject) => setTimeout(() => reject(new Error(label + ' timed out after ' + ms + 'ms')), ms))
  ])
}

setTimeout(() => {
  console.log('FAIL: suite global watchdog (180s) fired')
  process.exit(1)
}, 180000).unref()

const node = await createLibp2p({
  transports: [tcp()],
  connectionEncrypters: [noise()],
  streamMuxers: [yamux()],
  peerDiscovery: [],
  services: { identify: identify(), ping: ping({ maxOutboundStreams: 16 }) }
})

try {
  const conn = await withTimeout(node.dial(multiaddr(target)), 15000, 'dial')
  check('connect (noise+yamux handshake)', conn != null)

  // 1. identify — the push is async; wait for the full protocol set to appear
  const want = ['/ipfs/id/1.0.0', '/ipfs/ping/1.0.0', '/ipfs/kad/1.0.0', '/ipfs/bitswap/1.2.0']
  let peer = await node.peerStore.get(conn.remotePeer)
  for (let i = 0; i < 20 && want.some(p => !(peer.protocols ?? []).includes(p)); i++) {
    await new Promise(r => setTimeout(r, 250))
    peer = await node.peerStore.get(conn.remotePeer)
  }
  const protos = peer.protocols ?? []
  const missing = want.filter(p => !protos.includes(p))
  check('identify protocols', missing.length === 0, missing.length ? 'missing: ' + missing.join(',') : `${protos.length} protocols`)
  // @libp2p/peer-store v12 strips Peer.publicKey for non-RSA peers (the key
  // is embedded in peer.id.publicKey); RSA peers still carry Peer.publicKey.
  check('identify public key', (peer.id?.publicKey ?? peer.publicKey) != null)

  // 2. ping x3
  let pongs = 0
  for (let i = 0; i < 3; i++) {
    try {
      await withTimeout(node.services.ping.ping(conn.remotePeer), 8000, 'ping')
      pongs++
    } catch (e) {
      console.log('  ping', i, 'failed:', e.message)
      break
    }
  }
  check('ping x3', pongs === 3, `${pongs}/3 pongs`)

  // 3. FIN storm: sequential streams, each close is FIN-on-WINDOW_UPDATE
  let storm = 0
  for (let i = 0; i < 25; i++) {
    try {
      await withTimeout(node.services.ping.ping(conn.remotePeer), 8000, 'storm ping')
      storm++
    } catch (e) {
      console.log('  storm stopped at', i, '-', e.message)
      break
    }
  }
  check('fin-storm (25 sequential streams)', storm === 25, `${storm}/25`)

  // 4. concurrent multiplexing — the ping spec caps outbound ping streams at
  // 1 per peer, so the node above registers ping with maxOutboundStreams: 16
  // to allow this deliberate muxer stress: 10 raw streams, each sending a
  // ping payload and verifying its own echo, all in flight at once.
  const rawPing = async () => {
    const stream = await conn.newStream('/ipfs/ping/1.0.0')
    const payload = crypto.getRandomValues(new Uint8Array(32))
    const chunks = []
    let got = 0
    const done = new Promise((resolve, reject) => {
      stream.addEventListener('message', (evt) => {
        chunks.push(evt.data)
        got += evt.data.byteLength
        if (got >= 32) resolve()
      })
      stream.addEventListener('close', () => { if (got < 32) reject(new Error('stream closed early')) })
      stream.addEventListener('reset', () => reject(new Error('stream reset')))
    })
    stream.send(payload)
    await stream.close()
    await done
    const echo = new Uint8Array(32)
    let off = 0
    for (const c of chunks) { echo.set(c.subarray(0, Math.min(c.byteLength, 32 - off)), off); off += c.byteLength }
    if (off < 32 || !echo.every((b, i) => b === payload[i])) throw new Error('echo mismatch')
  }
  try {
    const results = await withTimeout(Promise.allSettled(
      Array.from({ length: 10 }, () => rawPing())
    ), 20000, 'mux')
    const ok = results.filter(r => r.status === 'fulfilled').length
    check('mux (10 concurrent streams)', ok === 10, `${ok}/10` + (ok < 10 ? ' — ' + results.find(r => r.status === 'rejected')?.reason?.message : ''))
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
