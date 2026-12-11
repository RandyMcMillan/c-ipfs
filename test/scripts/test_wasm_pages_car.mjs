import assert from 'node:assert/strict';
import { mkdir, readFile, writeFile } from 'node:fs/promises';
import path from 'node:path';
import { fileURLToPath, pathToFileURL } from 'node:url';

const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '../..');
const WORK = process.env.WASM_PAGES_WORK || '/tmp/cipfs-wasm-pages';
const REPO = path.join(WORK, 'repo');
const CAR_OUT = path.join(WORK, 'docs-wasm.car');

async function importHelia(pkg, sub = '.') {
  const pkgDir = path.join(ROOT, 'helia/node_modules', pkg);
  const meta = JSON.parse(await readFile(path.join(pkgDir, 'package.json'), 'utf8'));
  const exp = typeof meta.exports === 'string' ? meta.exports : meta.exports?.[sub];
  const rel = typeof exp === 'string' ? exp : exp?.import ?? exp?.default ?? meta.module ?? meta.main ?? 'index.js';
  return import(pathToFileURL(path.join(pkgDir, rel)).href);
}
const [{ unixfs }, { CarReader, CarWriter }, { CID }] = await Promise.all([
  importHelia('@helia/unixfs'),
  importHelia('@ipld/car'),
  importHelia('multiformats', './cid'),
]);

const manifestUrl = process.env.PAGES_MANIFEST_URL || 'https://randymcmillan.github.io/c-ipfs/repo-manifest.json';
const manifest = await (await fetch(manifestUrl)).json();
const rootCid = CID.parse(manifest.root);
console.log(`Pages manifest root: ${rootCid}`);

await mkdir(WORK, { recursive: true });
let carBytes;
if (process.env.PAGES_CAR_FILE) {
  carBytes = await readFile(process.env.PAGES_CAR_FILE);
} else {
  const carUrl = new URL('repo.car', manifestUrl).href;
  const res = await fetch(carUrl);
  assert.ok(res.ok, `fetch ${carUrl}: HTTP ${res.status}`);
  carBytes = Buffer.from(await res.arrayBuffer());
}
console.log(`Loaded repo.car (${carBytes.byteLength} bytes)`);
const reader = await CarReader.fromBytes(carBytes);

const visited = new Map();
const blockstore = {
  get: async function* (cid) {
    const blk = await reader.get(cid);
    visited.set(blk.cid.toString(), blk.bytes);
    yield blk.bytes;
  },
};
const fs = unixfs({ blockstore });

let docsCid = null;
for await (const e of fs.ls(rootCid)) {
  if (e.name === 'docs') docsCid = e.cid;
}
assert.ok(docsCid, 'docs/ not found under Pages root');

let wasmCid = null;
for await (const e of fs.ls(docsCid)) {
  if (e.name === 'wasm') wasmCid = e.cid;
}
assert.ok(wasmCid, 'docs/wasm/ not found under Pages root');

let pagesVersion = '';
for await (const e of fs.ls(rootCid)) {
  if (e.name === 'VERSION') {
    let v = '';
    for await (const chunk of fs.cat(e.cid)) v += Buffer.from(chunk).toString('utf8');
    pagesVersion = v.trim();
  }
}
assert.ok(pagesVersion.length > 0, 'VERSION not found under Pages root');
await writeFile(path.join(WORK, 'pages-version.txt'), `${pagesVersion}\n`);

const names = [];
for await (const e of fs.ls(wasmCid)) {
  names.push(e.name);
  const st = await fs.stat(e.cid);
  if (st.type === 'file') {
    let n = 0;
    for await (const chunk of fs.cat(e.cid)) n += chunk.byteLength;
    assert.ok(n > 0, `empty file ${e.name}`);
  }
}
assert.ok(names.includes('index.html') && names.includes('cipfs-codec.wasm'), `unexpected docs/wasm entries: ${names}`);

const { writer, out } = CarWriter.create([rootCid]);
const chunks = [];
const pump = (async () => {
  for await (const c of out) chunks.push(c);
})();
for (const [cidStr, bytes] of visited) {
  await writer.put({ cid: CID.parse(cidStr), bytes });
}
await writer.close();
await pump;
const subset = Buffer.concat(chunks);
await writeFile(CAR_OUT, subset);
console.log(`Extracted ${visited.size} blocks (${subset.byteLength} B) for docs/wasm -> ${CAR_OUT}`);
