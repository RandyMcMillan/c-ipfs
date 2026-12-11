import assert from 'node:assert/strict';
import { createHash, randomBytes } from 'node:crypto';
import { unixfs } from '@helia/unixfs';
import { CarWriter } from '@ipld/car';
import * as dagCbor from '@ipld/dag-cbor';
import { CID } from 'multiformats/cid';
import { sha256 as mhSha256 } from 'multiformats/hashes/sha2';
import { varint } from 'multiformats';
import { createCipfsCodec } from '../wasm/cipfs-codec.mjs';

const hex = (u8) => Buffer.from(u8).toString('hex');
const utf8 = (s) => new TextEncoder().encode(s);

function memoryBlockstore() {
  const map = new Map();
  return {
    map,
    async get(cid) {
      const v = map.get(cid.toString());
      if (!v) throw Object.assign(new Error(`not found: ${cid}`), { code: 'ERR_NOT_FOUND' });
      return v;
    },
    async put(cid, bytes) {
      map.set(cid.toString(), bytes);
      return cid;
    },
    async has(cid) {
      return map.has(cid.toString());
    },
    async delete(cid) {
      map.delete(cid.toString());
    },
  };
}

async function carBytesFromBlockstore(store, roots) {
  const { writer, out } = CarWriter.create(roots);
  const chunks = [];
  const pump = (async () => {
    for await (const chunk of out) chunks.push(chunk);
  })();
  for (const [cidStr, bytes] of store.map) {
    await writer.put({ cid: CID.parse(cidStr), bytes });
  }
  await writer.close();
  await pump;
  const total = chunks.reduce((n, c) => n + c.byteLength, 0);
  const car = new Uint8Array(total);
  let off = 0;
  for (const c of chunks) {
    car.set(c, off);
    off += c.byteLength;
  }
  return car;
}

const codec = await createCipfsCodec();
console.log(`cipfs-codec.wasm version: ${codec.version()}`);

// 1. Varint differential vs multiformats/varint
for (const n of [0, 1, 127, 128, 255, 300, 16383, 16384, 1048576, 4294967296, Number.MAX_SAFE_INTEGER]) {
  const buf = new Uint8Array(varint.encodingLength(n));
  const js = varint.encodeTo(n, buf, 0);
  const ours = codec.varintEncode(n);
  assert.equal(hex(ours), hex(js), `varintEncode(${n})`);
  const dec = codec.varintDecode(ours);
  assert.equal(dec.value, BigInt(n));
  assert.equal(dec.bytesRead, ours.byteLength);
}
console.log('ok - varint matches multiformats/varint (11 vectors)');

// 2. SHA-256 + multihash vs Node crypto + multiformats/hashes/sha2
for (const payload of [new Uint8Array(0), utf8('abc'), randomBytes(70000)]) {
  const expected = createHash('sha256').update(payload).digest();
  assert.equal(hex(codec.sha256(payload)), hex(expected));
  const mh = await mhSha256.digest(payload);
  assert.equal(hex(codec.multihashSha256(payload)), hex(mh.bytes));
  assert.equal(hex(codec.multihashUnwrap(mh.bytes)), hex(expected));
}
console.log('ok - sha256 / multihash match Node crypto + multiformats (3 payloads, incl. >64KB heap growth)');

// 3. Multibase round-trip (base58btc, base32, base16)
const sample = utf8('c-ipfs wasm codec kit');
for (const base of ['z', 'b', 'f']) {
  const enc = codec.multibaseEncode(base, sample);
  assert.equal(hex(codec.multibaseDecode(enc)), hex(sample));
}
assert.throws(() => codec.multibaseDecode('0invalid'));
console.log('ok - multibase z/b/f round-trips + invalid prefix rejected');

// 4. CIDv0 / CIDv1 parity vs multiformats/cid + Kubo DAG-CBOR fixture
const kuboJson = '{"zeta":[1,2,3],"alpha":"cbor-check"}';
const kuboCbor = codec.dagJsonToCbor(kuboJson);
assert.equal(hex(kuboCbor), 'a2647a6574618301020365616c7068616a63626f722d636865636b');
const kuboHash = await mhSha256.digest(kuboCbor);
const kuboCid = CID.createV1(dagCbor.code, kuboHash);
const built = codec.cidBuild(1, dagCbor.code, kuboHash.digest);
assert.equal(built.toString, kuboCid.toString());
assert.equal(kuboCid.toString(), 'bafyreihlygrpzugfdllxqjqmih2lcf7eqrgmzbedsmy56i5dpngfq7ll5e');
assert.equal(hex(built.bytes), hex(kuboCid.bytes));
assert.equal(hex(codec.cidParse(kuboCid.toString()).bytes), hex(kuboCid.bytes));
assert.equal(hex(codec.cidParse(`/ipfs/${kuboCid}/sub`).bytes), hex(kuboCid.bytes));
assert.equal(hex(codec.cidFromBytes(kuboCid.bytes).digest), hex(kuboHash.digest));
console.log(`ok - CIDv1 dag-cbor parity vs multiformats/cid (${kuboCid})`);

// 5. DAG-CBOR canonical encode/decode vs @ipld/dag-cbor
const cborCases = [
  { zeta: [1, 2, 3], alpha: 'cbor-check' },
  { b: 1, aa: 2, c: 3, '': 0 },
  { nested: { z: true, a: null, arr: [false, -1, 0, 23, 24, 255, 256, 65536, -1.5, 0.1, 3.141592653589793] } },
  { unicode: 'hello 🚀 世界', ctrl: 'a\nb\tc\u0001' },
  { link: kuboCid, list: [kuboCid, 'x'] },
  { bytes: utf8('binary\u0000payload') },
];
for (const obj of cborCases) {
  const jsBytes = dagCbor.encode(obj);
  const toDagJson = (v) => {
    if (v instanceof CID) return { '/': v.toString() };
    if (v instanceof Uint8Array) return { '/': { $bytes: Buffer.from(v).toString('base64') } };
    if (Array.isArray(v)) return v.map(toDagJson);
    if (v && typeof v === 'object') {
      const out = {};
      for (const [k, val] of Object.entries(v)) out[k] = toDagJson(val);
      return out;
    }
    return v;
  };
  const ourBytes = codec.dagJsonToCbor(JSON.stringify(toDagJson(obj)));
  assert.equal(hex(ourBytes), hex(jsBytes), `dag-cbor encode mismatch for ${JSON.stringify(obj)}`);
  assert.deepEqual(codec.cborDecode(jsBytes), toDagJson(obj));
}
assert.throws(() => codec.dagJsonToCbor('{"unterminated":'));
assert.throws(() => codec.dagJsonToCbor('{"x":{"/":"not-a-cid"}}'));
assert.throws(() => codec.cborDecode(new Uint8Array([0xa1, 0x61])));
console.log(`ok - dag-cbor canonical encode/decode matches @ipld/dag-cbor (${cborCases.length} fixtures)`);

// 6. Helia UnixFS + CAR v1 end-to-end: small file, 1.5 MiB chunked file, nested dir
const store = memoryBlockstore();
const fs = unixfs({ blockstore: store });
const smallPayload = utf8('hello from @helia/unixfs -> cipfs-codec.wasm\n');
const smallCid = await fs.addBytes(smallPayload);

const bigPayload = new Uint8Array(randomBytes(1536 * 1024));
const bigCid = await fs.addBytes(bigPayload);

const nestedPayload = utf8('nested file in CAR\n');
let dirCid;
let subDirCid;
let nestedCid;
for await (const entry of fs.addAll([{ path: 'sub/note.txt', content: nestedPayload }])) {
  if (entry.path === 'sub') subDirCid = entry.cid;
  if (entry.path === 'sub/note.txt') nestedCid = entry.cid;
  dirCid = entry.cid;
}
assert.ok(subDirCid, 'addAll yielded the sub directory');

const car = await carBytesFromBlockstore(store, [bigCid, dirCid]);
const wasmStore = codec.openStore();
const imported = wasmStore.importCar(car);
assert.deepEqual(imported.roots, [bigCid.toString(), dirCid.toString()]);
assert.equal(imported.blocks, store.map.size);
assert.equal(hex(wasmStore.cat(bigCid.toString())), hex(bigPayload), '1.5 MiB chunked reassembly');
assert.equal(hex(wasmStore.cat(smallCid.toString())), hex(smallPayload), 'small file cat');

const subLinks = wasmStore.ls(subDirCid.toString());
assert.equal(subLinks.length, 1);
assert.equal(subLinks[0].Name, 'note.txt');
assert.equal(subLinks[0].Hash, nestedCid.toString());
assert.equal(hex(wasmStore.cat(nestedCid.toString())), hex(nestedPayload));
assert.throws(() => wasmStore.cat(dirCid.toString()), 'cat on a directory must fail');

const rootBlock = await store.get(bigCid);
const info = codec.unixfsInspect(rootBlock);
assert.equal(info.typeName, 'file');
assert.equal(info.filesize, bigPayload.byteLength);
assert.ok(info.blockSizes.length > 1, 'chunked file records blockSizes');
wasmStore.free();
console.log(`ok - CAR v1 import + UnixFS cat/ls matches @helia/unixfs (${imported.blocks} blocks, 1.5 MiB file, nested dir)`);

// 7. Bitcoin Core asmap.py golden vectors (test/nostr/test_asmap.h)
const asmapVectors = [
  {
    name: 'single',
    entries: [['10.0.0.0/8', 64500]],
    hex: 'fb03ec0fb03fc0fe00fb03ec0fb03fc0fe00fb03ec0fb0fffffefffb43c9fb19',
  },
  {
    name: 'nested',
    entries: [
      ['10.0.0.0/8', 64500],
      ['10.1.0.0/16', 64501],
      ['10.1.2.0/24', 64502],
      ['192.168.0.0/16', 64502],
      ['2001:db8::/32', 64510],
    ],
    hex: '8b2e6d0fec0fb03fc0fe00fb03ec0fb03fc0fe00fb03ec0fb0fffffeff0db81fea793fef0ff8bc5ff60792f7eb7e81fd2be4fdba07f607dc1f76ff0e79ff02',
  },
  {
    name: 'split',
    entries: [
      ['0.0.0.0/1', 13335],
      ['128.0.0.0/1', 24940],
    ],
    hex: 'fb03ec0fb03fc0fe00fb03ec0fb03fc0fe00fb03ec0fb0fffffeff67419b0cad01',
  },
];
for (const vec of asmapVectors) {
  const m = codec.asmapNew();
  for (const [cidr, asn] of vec.entries) m.insertCidr(cidr, asn);
  const raw = m.encodeRaw();
  assert.equal(hex(raw), vec.hex, `asmap ${vec.name}`);
  const dec = codec.asmapDecodeRaw(raw);
  for (const [cidr, asn] of vec.entries) {
    assert.equal(dec.lookup(cidr.split('/')[0]), asn);
  }
  dec.free();
  m.free();
}
assert.throws(() => codec.asmapDecodeRaw(new Uint8Array([0x02, 0x00])));
console.log('ok - Bitcoin asmap.raw golden vectors (3/3) + malformed stream rejected');

// Fractal XOR-parity WASM gate: packetize in WASM, cross-check every slice
// digest + CIDv1(raw) against Node/multiformats, then mangle slices and
// repair in a fresh WASM manifest parsed from JSON.
for (const [size, leafSize] of [[0, 64], [129, 64], [200003, 4096]]) {
  const input = new Uint8Array(size);
  for (let i = 0; i < size; i++) input[i] = (i * 31 + (i >>> 7)) & 0xff;
  const f = codec.fractalPacketize(input, leafSize);
  const manifest = f.manifest();
  assert.equal(manifest.alg, 'xor2');
  assert.equal(manifest.total_length, size);
  let leafCount = 0;
  for (const s of manifest.slices) {
    const bytes = f.getSlice(s.id);
    if (s.parity === '') {
      leafCount++;
      assert.ok(bytes, `leaf ${s.id} stored in WASM`);
      assert.equal(bytes.byteLength, s.stored_length);
    }
    if (bytes) {
      assert.equal(hex(codec.sha256(bytes)), s.sha256, `WASM slice sha256 ${s.id}`);
      assert.equal(hex(createHash('sha256').update(bytes).digest()), s.sha256, `Node slice sha256 ${s.id}`);
      const cid = CID.create(1, 0x55, await mhSha256.digest(bytes));
      assert.equal(hex(cid.multihash.digest), s.sha256, `CIDv1 raw digest ${s.id}`);
    }
  }
  assert.deepEqual(f.repair(), input, 'unmangled WASM repair');

  const g = codec.fractalFromJson(manifest);
  let dropped = 0;
  let flipped = 0;
  for (const s of manifest.slices) {
    if (s.left !== '') continue; // internal node: assembled from children
    let bytes = f.getSlice(s.id);
    if (s.kind === 0) {
      if (dropped % 2 === 0) {
        dropped++;
        continue; // leave absent in g
      }
    } else if (flipped === 0 && bytes && bytes.byteLength > 0) {
      bytes = bytes.slice();
      bytes[0] ^= 0x80;
      flipped++;
    }
    g.setSlice(s.id, bytes);
  }
  if (leafCount > 1) {
    assert.ok(dropped > 0 && flipped === 1);
    assert.deepEqual(g.repair(), input, `mangled WASM repair size=${size}`);
  }
  assert.throws(() => codec.fractalFromJson('{"version":99,"alg":"xor2"}'));
  g.free();
  f.free();
}
console.log('ok - Fractal WASM packetize/verify/mangled-repair + CIDv1 raw digests (3/3)');

console.log('ALL WASM CODEC HELIA DIFFERENTIAL TESTS PASSED');
