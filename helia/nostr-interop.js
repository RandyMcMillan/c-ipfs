#!/usr/bin/env node
/**
 * NIP-01 sign/verify CLI backed by nostr-tools — the JS half of the
 * c-ipfs <-> JS nostr interop test (test/scripts/test_nostr_interop.sh,
 * C half: test/nostr/test_nostr_interop_probe.c via c-libnostr).
 *
 * Usage:
 *   node nostr-interop.js sign <privkey_hex> <kind> <created_at> <content>
 *       prints the signed event as single-line JSON
 *   node nostr-interop.js verify            (event JSON on stdin)
 *       exit 0 if id + signature verify, 1 otherwise
 *   node nostr-interop.js pubkey <privkey_hex>
 *       prints the x-only public key hex
 */
import { finalizeEvent, verifyEvent, getPublicKey } from 'nostr-tools/pure'
import { hexToBytes } from 'nostr-tools/utils'

const [mode, ...args] = process.argv.slice(2)

function fail (msg) {
  console.error('nostr-interop: ' + msg)
  process.exit(1)
}

if (mode === 'sign' && args.length === 4) {
  const [privHex, kind, createdAt, content] = args
  const event = finalizeEvent({
    kind: Number(kind),
    created_at: Number(createdAt),
    tags: [],
    content
  }, hexToBytes(privHex))
  console.log(JSON.stringify(event))
} else if (mode === 'verify' && args.length === 0) {
  let input = ''
  process.stdin.on('data', (d) => { input += d })
  process.stdin.on('end', () => {
    let event
    try {
      event = JSON.parse(input)
    } catch {
      fail('stdin is not valid JSON')
    }
    if (!verifyEvent(event)) fail('event rejected (bad id or signature)')
  })
} else if (mode === 'pubkey' && args.length === 1) {
  console.log(getPublicKey(hexToBytes(args[0])))
} else {
  fail('usage: sign <privkey_hex> <kind> <created_at> <content> | verify | pubkey <privkey_hex>')
}
