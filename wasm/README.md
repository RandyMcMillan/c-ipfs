## c-ipfs/c-libp2p wasm

Plan: docs/PLAN_LONGTAIL.md #7 (three phases: codec kit → WASI node →
browser node).

### helia interop
Phase A gate: `helia/wasm-codec-test.mjs` cross-checks the wasm codec kit
(cid/multihash/dag-pb/dag-cbor/unixfs/CAR) against `@multiformats/cid`,
`@ipld/dag-cbor`, and `@helia/unixfs` over shared fixtures. Status: not
started (slots after the CAR module, #28).

### kubo interop
Phase B gate: `test/scripts/test_wasm_kubo.sh` — the WASI build
(wasmtime, wasi:sockets) runs `swarm connect` + `cat` against a local
kubo. Status: not started.
