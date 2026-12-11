import assert from 'node:assert/strict';
import { existsSync } from 'node:fs';
import { readFile } from 'node:fs/promises';
import http from 'node:http';
import { createRequire } from 'node:module';
import path from 'node:path';
import { fileURLToPath, pathToFileURL } from 'node:url';

const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '../..');
const WASM_DIR = path.join(ROOT, 'docs/wasm');
const VERSION = (await readFile(path.join(ROOT, 'VERSION'), 'utf8')).trim();

async function importHelia(pkg, sub = '.') {
  const pkgDir = path.join(ROOT, 'helia/node_modules', pkg);
  const meta = JSON.parse(await readFile(path.join(pkgDir, 'package.json'), 'utf8'));
  const exp = typeof meta.exports === 'string' ? meta.exports : meta.exports?.[sub];
  const rel = typeof exp === 'string' ? exp : exp?.import ?? exp?.default ?? meta.module ?? meta.main ?? 'index.js';
  return import(pathToFileURL(path.join(pkgDir, rel)).href);
}
const [{ unixfs }, { CarWriter }, { CID }, { default: puppeteer }] = await Promise.all([
  importHelia('@helia/unixfs'),
  importHelia('@ipld/car'),
  importHelia('multiformats', './cid'),
  importHelia('puppeteer-core'),
]);

const argv = process.argv.slice(2);
const opt = (name) => {
  const i = argv.indexOf(name);
  return i >= 0 ? argv[i + 1] : null;
};
let liveUrl = opt('--url');
const manifestUrl = opt('--from-pages-manifest');
const gateway = opt('--gateway');
const expectVersion = opt('--expect-version') || VERSION;
if (manifestUrl) {
  const res = await fetch(manifestUrl);
  assert.ok(res.ok, `fetch ${manifestUrl}: HTTP ${res.status}`);
  const manifest = await res.json();
  assert.ok(typeof manifest.root === 'string' && manifest.root.length > 0, 'manifest.root missing');
  const gw = (gateway || 'http://209.38.92.146:8080').replace(/\/+$/, '');
  liveUrl = `${gw}/ipfs/${manifest.root}/docs/wasm/`;
  console.log(`Resolved Pages manifest root ${manifest.root} via ${gw}`);
}

const MIME = {
  '.html': 'text/html; charset=utf-8',
  '.mjs': 'text/javascript; charset=utf-8',
  '.js': 'text/javascript; charset=utf-8',
  '.wasm': 'application/wasm',
  '.json': 'application/json; charset=utf-8',
};

let server = null;
let baseUrl = liveUrl;
if (!baseUrl) {
  server = http.createServer(async (req, res) => {
    try {
      const rel = decodeURIComponent(new URL(req.url, 'http://127.0.0.1').pathname);
      const file = path.join(WASM_DIR, rel === '/' ? 'index.html' : rel);
      if (!file.startsWith(WASM_DIR)) {
        res.writeHead(403).end();
        return;
      }
      const body = await readFile(file);
      res.writeHead(200, { 'content-type': MIME[path.extname(file)] || 'application/octet-stream' });
      res.end(body);
    } catch {
      res.writeHead(404).end('not found');
    }
  });
  await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
  baseUrl = `http://127.0.0.1:${server.address().port}/`;
}
if (!baseUrl.endsWith('/')) baseUrl += '/';
console.log(`Testing WASM playground at ${baseUrl}`);

const CHROME_CANDIDATES = [
  process.env.CHROME_BIN,
  '/Applications/Google Chrome.app/Contents/MacOS/Google Chrome',
  '/Applications/Chromium.app/Contents/MacOS/Chromium',
  '/usr/bin/google-chrome',
  '/usr/bin/google-chrome-stable',
  '/usr/bin/chromium',
  '/usr/bin/chromium-browser',
].filter(Boolean);
const executablePath = CHROME_CANDIDATES.find((p) => existsSync(p));
assert.ok(executablePath, `no Chrome/Chromium found (set CHROME_BIN); tried: ${CHROME_CANDIDATES.join(', ')}`);

const browser = await puppeteer.launch({
  executablePath,
  headless: true,
  args: ['--no-sandbox', '--disable-dev-shm-usage'],
});

try {
  const page = await browser.newPage();
  const pageErrors = [];
  page.on('pageerror', (err) => pageErrors.push(String(err)));
  page.on('console', (msg) => {
    if (msg.type() === 'error') pageErrors.push(msg.text());
  });

  await page.goto(baseUrl, { waitUntil: 'domcontentloaded', timeout: 15000 });
  await page.waitForFunction(
    (v) => document.getElementById('ver')?.textContent === `v${v}`,
    { timeout: 15000 },
    expectVersion,
  );
  console.log(`ok - browser instantiated cipfs-codec.wasm (v${expectVersion})`);

  await page.click('#encode');
  await page.waitForFunction(
    () => document.getElementById('encOut')?.textContent.includes('bafyreihlygrpzugfdllxqjqmih2lcf7eqrgmzbedsmy56i5dpngfq7ll5e'),
    { timeout: 5000 },
  );
  const encText = await page.$eval('#encOut', (el) => el.textContent);
  assert.ok(encText.includes('a2647a6574618301020365616c7068616a63626f722d636865636b'), 'canonical CBOR hex');
  console.log('ok - browser DAG-JSON -> canonical DAG-CBOR -> CIDv1');

  await page.click('#lookupBtn');
  await page.waitForFunction(
    () => document.getElementById('asmapOut')?.textContent.includes('ASN: 64502'),
    { timeout: 5000 },
  );
  const asmapText = await page.$eval('#asmapOut', (el) => el.textContent);
  assert.ok(
    asmapText.includes('8b2e6d0fec0fb03fc0fe00fb03ec0fb03fc0fe00fb03ec0fb0fffffeff0db81fea793fef0ff8bc5ff60792f7eb7e81fd2be4fdba07f607dc1f76ff0e79ff02'),
    'Bitcoin asmap.py nested golden vector',
  );
  console.log('ok - browser ASMap longest-prefix lookup + asmap.raw golden vector');

  await page.click('#fractalRun');
  await page.waitForFunction(
    () => document.getElementById('fractalOut')?.textContent.includes('OK: recovered'),
    { timeout: 5000 },
  );
  const fractalText = await page.$eval('#fractalOut', (el) => el.textContent);
  assert.ok(fractalText.includes('DROP'), 'fractal dropped a leaf');
  assert.ok(fractalText.includes('FLIP'), 'fractal flipped a parity byte');
  assert.ok(/OK: recovered \d+\/\d+ bytes exactly/.test(fractalText), 'fractal repaired exact byte count');
  console.log('ok - browser Fractal XOR-parity mangle + repair');

  const payload = 'hello from headless Chromium -> cipfs-codec.wasm CAR drop!\n';
  const store = new Map();
  const fs = unixfs({
    blockstore: {
      get: async (cid) => {
        const v = store.get(cid.toString());
        if (!v) throw new Error(`missing ${cid}`);
        return v;
      },
      put: async (cid, bytes) => {
        store.set(cid.toString(), bytes);
        return cid;
      },
      has: async (cid) => store.has(cid.toString()),
      delete: async () => {},
    },
  });
  const fileCid = await fs.addBytes(new TextEncoder().encode(payload));
  const { writer, out } = CarWriter.create([fileCid]);
  const chunks = [];
  const pump = (async () => {
    for await (const c of out) chunks.push(c);
  })();
  for (const [k, v] of store) await writer.put({ cid: CID.parse(k), bytes: v });
  await writer.close();
  await pump;
  const car = Buffer.concat(chunks);

  await page.evaluate(
    async (carB64, name) => {
      const bytes = Uint8Array.from(atob(carB64), (c) => c.charCodeAt(0));
      const file = new File([bytes], name, { type: 'application/vnd.ipld.car' });
      const dt = new DataTransfer();
      dt.items.add(file);
      document.getElementById('drop').dispatchEvent(new DragEvent('drop', { bubbles: true, cancelable: true, dataTransfer: dt }));
    },
    car.toString('base64'),
    'browser-test.car',
  );
  await page.waitForFunction(
    (cid) => document.getElementById('carOut')?.textContent.includes(cid) && !document.getElementById('catBtn').disabled,
    { timeout: 5000 },
    fileCid.toString(),
  );
  await page.click('#catBtn');
  await page.waitForFunction(
    (expected) => document.getElementById('carOut')?.textContent.includes(expected),
    { timeout: 5000 },
    payload.trim(),
  );
  console.log(`ok - browser CAR v1 drop + import + cat (${car.byteLength} B CAR, root ${fileCid})`);

  assert.deepEqual(pageErrors, [], `browser console/page errors: ${pageErrors.join('; ')}`);
  console.log('ok - zero browser console/page errors');
  console.log('ALL WASM GITHUB PAGES BROWSER INTEROP TESTS PASSED');
} finally {
  const proc = browser.process();
  await Promise.race([
    browser.close(),
    new Promise((resolve) => setTimeout(resolve, 3000)),
  ]);
  if (proc && proc.exitCode === null) proc.kill('SIGKILL');
  if (server) server.close();
}
