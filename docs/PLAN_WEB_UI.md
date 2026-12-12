# PLAN_WEB_UI — GitHub-like Web UI for c-ipfs (forge + node admin)

Status: proposed 2026-12-12.
Directive (designer): "make plan for web ui - github like gitworkshop
git.iris.to ipfs webui fork as basis then change for github like ui?"
Standing constraint: **protocol stability first (Gate 0 in
`docs/PLAN_GIT_FORGES.md` §11 is a hard blocker before UI feature phases).**

## 1. Recommendation up front

**Do NOT fork `ipfs-webui` as the forge base.** Forking `ipfs-webui` and
turning it into a GitHub-like forge means throwing away most of its React /
Redux / redux-bundler screen tree (MFS Files, Pinning, Peers, Settings) and
rebuilding Git history, blame, pull requests, releases, and Nostr identity
inside an unfamiliar state architecture.

**Build on our own `ipfs-gh-pages` as the forge UI base, backed by `c-ipfs`
(`cipfs-forge.wasm` in the browser + the `cipfs` Rust crate in `wry`
desktop), and port `ipfs-webui`'s node/DAG admin panels as a drawer/tab.**

Why `ipfs-gh-pages` is the strongest base (verified in
`/Users/Shared/github/ipfs-gh-pages/docs/STATUS.md` and `AGENTS.md`):

- **It already looks like GitHub:** Primer dark theme (`@primer/css`), repo
  header (Public badge, Watch/Star/Fork), orange-underline tab nav, and all
  **11 GitHub-vocabulary tabs** (`Code`, `Issues`, `Pulls`, `Actions`,
  `Projects`, `Wiki`, `Security`, `Insights`, `Settings`, `Peer`, `Publish`)
  in BOTH the web app and the Ratzilla TUI (`src/theme.rs`, `src/ui.rs`).
- **It already clones real Git in the browser:** `js/git-objects.js`
  (loose + pack + ofs/ref delta reader), `js/git-upload-pack.js`
  (in-process smart-HTTP server; real `git clone` is fsck-clean),
  `js/git-smart.js` (`isomorphic-git` + LightningFS incremental clone/pull).
- **It already has signed collaboration:** P7-signed dag-json issues,
  multi-parent OR-Set index merge (`js/index-merge.js`), line comments
  (`js/line-comments.js`), and release-root blame comments (`js/blame.js`).
- **It already bridges Git ↔ IPFS:** `.githooks/pre-push` + `post-merge`
  map `refs/notes/<owner>/<repo>/index` ↔ IPNS index tip; release chains,
  tag chips, `ipfs://` / `ipns://` protocol handlers, CID link popovers,
  Pinata PSA pinning, and a signed/notarized `wry` desktop bundle.
- **Its #2 open gap is literally what `c-ipfs` solves:** *"libp2p git
  transport (`/ipfs-gh-pages/git/1`): for cross-machine clone; blocked on
  having a LISTENING libp2p node (browser can't)."* `c-ipfs` is that
  listening node (native `/tls/1.0.0` + Noise + Yamux + QUIC + WSS + GRASP).

### Candidate bases compared

| Base | Stack | What we would keep | What we would have to build/replace | Verdict |
| --- | --- | --- | --- | --- |
| Fork `ipfs-webui` (`v4.13.0`) | React + Redux + redux-bundler | Node admin screens (Files/MFS, Peers, Settings), `/webui` familiarity | Entire Git forge (repo tree, commits, blame, PRs, issues, releases, Nostr identity) + replace Redux data layer | **Reject as forge base.** Keep serving upstream at `/webui` (`make webui-test`) + port its DAG/Peers/BW panels |
| Fork `gitworkshop.dev` | React + TS + Vite + Tailwind + Nostr | NIP-34 + GRASP repo/issue/PR views | Replace GRASP-only storage with IPFS/CAR/Fractal + `htree://`; desktop shell; second UI stack in our repos | Good protocol reference, not worth a second UI stack |
| **`ipfs-gh-pages` + `cipfs` (chosen)** | Vanilla ESM + Vite + `@primer/css` + `node:test`/CDP + Ratzilla + `wry` | 11 GitHub tabs, Git smart-HTTP clone, signed issues/review/blame, git-notes bridge, desktop bundle | Swap Helia/Kubo backend behind the existing `window.__ipfsState` / `window.__ipfsCmd` contract for `cipfs` (WASM + Rust); add NIP-34 + GRASP + `htree://` + WASM data plane | **Fastest, single stack, zero UI rewrite** |

## 2. Target architecture

### 2.1 Keep the bridge contract, swap the engine

`ipfs-gh-pages` already decouples its UI (web + Ratzilla TUI) from its node
backend through two `window` channels, guarded by lockstep tests
(`tests/bridge-contract.test.mjs`, `tests/ops-contract.test.mjs`):

- `window.__ipfsState` — polled snapshot (repo, peers, issues, workflows,
  publish state).
- `window.__ipfsCmd(id, op, arg)` — async command dispatch.

We keep that contract 100% intact and implement **`js/cipfs-backend.js`**:

- **Desktop (`wry`) & CLI:** call the **`cipfs` Rust crate** (`0.6.5+` on
  crates.io) in-process via Tauri/wry commands (or a loopback
  `ipfs_start_api` on `127.0.0.1` port `0`). No external Kubo daemon, no
  Node sidecar.
- **Browser (GitHub Pages / gateway-served):** load **`cipfs-forge.wasm`**
  (compiled from our C sources in `libipfs.a`, extending `wasm/exports.c`):
  - CIDv1 / multihash / varint / DAG-CBOR / CAR v1 (already in
    `wasm/cipfs-codec.wasm`).
  - UnixFS DAG traversal + file/directory streaming (HTTP Range against
    gateways/Blossom).
  - Git loose/pack/ofs/ref-delta decoding + Fractal XOR repair (port of
    `ipld/fractal.c`).
  - Nostr NIP-01 REQ/EVENT, NIP-77 negentropy, Schnorr (BIP-340) +
    NIP-44/59 verification (port of `nostr/` + `secp256k1`).
  - Outbound libp2p **WSS (`/tls/1.0.0` or `/noise` + Yamux + Bitswap)**
    to a user's `c-ipfs` daemon or public gateway/relay (`syd1`), with
    WebTransport/WebRTC browser-to-browser dialing as a later upgrade.
    Browsers cannot listen on TCP/QUIC, so outbound WSS to a daemon/relay
    is the primary browser transport.

### 2.2 Cross-machine Git transport (`/ipfs-gh-pages/git/1` + GRASP)

Today `js/git-upload-pack.js` speaks Git pkt-line smart-HTTP in the browser.
We lift that exact state machine into a transport-agnostic handler:

1. **libp2p stream protocol `/ipfs-gh-pages/git/1` (and `/git/1`):**
   `core/git_stream.c` on `c-ipfs` serves `upload-pack` / `receive-pack`
   over Yamux streams (NAT-friendly, multiplexed, encrypted by `/tls/1.0.0`
   or `/noise`). Browser → daemon → stranger clone works with zero central
   Git host.
2. **GRASP smart-HTTP (`F2` in `docs/PLAN_GIT_FORGES.md`):** standard
   `git clone https://<relay>/<npub>/<repo>.git` + NIP-98 push auth, with
   post-receive CAR export + Fractal parity + fleet pin + NIP-34 `30618`
   publish.
3. **`git-remote-ipfs` / `git-remote-htree`:** every repo page's clone box
   offers all four URLs (`git clone nostr://…`, `ipfs://…`, `htree://…`,
   `https://…`) with copy-pure commands (each command on its own line).

### 2.3 GitHub tab → c-ipfs protocol mapping

| GitHub tab | Already in `ipfs-gh-pages` | Added for c-ipfs forge |
| --- | --- | --- |
| **Code** | File tree, README (marked + DOMPurify), blob/commit history, blame, clone box | Verified UnixFS/CIDv1 tree via `cipfs-forge.wasm`; Fractal repair badge; `nostr://` / `ipfs://` / `htree://` / GRASP clone URLs |
| **Issues** | Signed dag-json issues + multi-parent OR-Set merge + separate IPNS index key | Dual-publish NIP-34 `1621`–`1624` (issues/comments/status) anchored to IPFS CIDs; readable by `ngit` / gitworkshop |
| **Pulls** | Tab shell | NIP-34 patches/PRs (`1617`–`1619`), review comments, status (`1630`–`1633`), signed git notes (`refs/notes/...`) |
| **Actions** | Workflow map + GitHub API run polling (optional accelerant) | Native c-ipfs CI events (Nostr `t=c-ipfs-ci` / `c-ipfs-bench`), signed MM/MR benchmark attestations + CID artifacts — GitHub API becomes optional fallback |
| **Projects** | Tab shell | Board columns backed by signed dag-json / NIP-34 labels + status events (local-first CRDT) |
| **Wiki** | Tab shell | Markdown pages as a UnixFS/DAG-CBOR sub-DAG with signed revision history |
| **Security** | Tab shell | Release signature / cosign / Developer ID verification status; `#k=` link-visible + NIP-44 private repo key management |
| **Insights** | Node/Kubo rows + bundle build info | Network/ASMap view (crawler relay + swarm ASN diversity), Fractal repair stats, CAR/block DAG inspector (ported from `ipfs-webui`) |
| **Settings** | Remote pin providers (Pinata PSA), identity | Relays, Blossom servers, GRASP maintainers (`30617`), NIP-46 bunker, IPNS keys, outbox policy |
| **Peer** | Connected peers + full multiaddr | Live libp2p sessions (`/tls/1.0.0` vs `/noise`, QUIC/WS), bandwidth chart (`stats/bw`), Nostr outbox queue + relay health |
| **Publish** | Git tags + release chain + CAR build + Pinata | Signed releases with `release.json` + Blossom BUD-02 + IPFS CAR + `htree://` (`git.iris.to`) mirror + browser SHA-256/signature verify |

### 2.4 Relationship to `ipfs-webui` (no fork)

- Keep `core/api.c`'s `/webui` route and `make webui-test`
  (`test/scripts/test_webui_full.sh` against official `ipfs-webui@v4.13.0`)
  green so users who want classic node admin still get it.
- Port only three `ipfs-webui` ideas as framework-free ESM components inside
  our **Insights / Peer / Settings** tabs: **DAG/block inspector**,
  **bandwidth/peers chart**, and **repo/storage stats** (`stats/repo`).
- Add a "Open full node WebUI" link in Settings for power users.

### 2.5 CSS & styling reference (`../ipfs-gh-pages`)

The exact styling sources to carry over (referenced for W1; do not invent a
new palette or CSS framework):

| Concern | Source in `../ipfs-gh-pages` | Convention to preserve in `web/forge/` |
| --- | --- | --- |
| Base design system | `package.json` (`"@primer/css": "^22.3.3"`), imported at `main.js:1` (`import '@primer/css/dist/primer.css';`) | Same `@primer/css` version; no Tailwind/Bootstrap alongside it |
| Token compatibility shim | `index.html:13-45+` (`:root { --color-canvas-default: var(--bgColor-default); ... }`) | Keep the legacy `--color-*` → Primer v21/v22 `--bgColor-*` / `--fgColor-*` / `--borderColor-*` / `--button-*` alias map so adapted components and inline styles render identically |
| Light/dark theming without FOUC | `index.html:2` (`data-color-mode="light" data-light-theme="light" data-dark-theme="dark"`) + `public/theme-init.js` (restores `localStorage.theme` before first paint) | Copy `public/theme-init.js` verbatim as an external `<script src="/theme-init.js">` so CSP `script-src 'self'` holds |
| Chrome & tab styling | `index.html:12-1029` (`<style>` block; active tab `border-bottom: 2px solid var(--color-primer-border-active, #fd8c73)`) | Split into `web/forge/styles/{tokens,layout,components,commands}.css`; keep the Primer orange `#fd8c73` 2px active-tab underline, repo header, badges, and `.ref-table` styles |
| Runnable command idiom | `index.html:508-525` (`/* DESIGN IDIOM — commands */`: `pre:has(> code)`, `pre code`, `code.kubo-chip`) | Every runnable command gets its **own `<pre><code>` line**, renders **yellow/attention** (`var(--fgColor-attention)`), copies with **one click anywhere on the box** (`cursor: pointer`), and prints **full live CIDs/hashes only** (never placeholders or truncated values) |
| Dynamic component styles | `main.js` `style.cssText` calls using `var(--color-*)` tokens (popovers, CID links, issue rows, comment threads) | Replace repeated inline `cssText` strings with named classes in `components.css` using the same tokens |
| TUI palette parity | `src/theme.rs` (Primer dark palette for the Ratzilla TUI) | Keep TUI and web colors aligned when adding forge status colors (TLS/QUIC transport, Fractal repaired, outbox queued) |
| Content Security Policy | `index.html:9` (`default-src 'self'; script-src 'self'; style-src 'self' 'unsafe-inline'; img-src 'self' data: https:; connect-src 'self' https: ws: wss: http://127.0.0.1:...`) | Keep `script-src 'self'` (external scripts only, DOMPurify on Markdown); serve the UI from the daemon's loopback origin where possible so `'self'` covers `/api/v0`, and template only the ephemeral loopback RPC port into `connect-src` when served statically |

## 3. Repository layout

Keep the forge UI **in this repo under `web/forge/`** (new directory) so the
C→WASM exports (`wasm/`), the Git stream handler (`core/git_stream.c`), and
the UI's bridge contract version together in one commit — avoiding the
cross-repo lockstep pain `ipfs-gh-pages` has with `actions-test`.

- `web/forge/` — Vite + vanilla ESM + `@primer/css` (MIT; components adapted
  from `RandyMcMillan/ipfs-gh-pages` with attribution in `NOTICE`).
- `web/forge/styles/` — `tokens.css` (Primer v20→v22 aliases), `layout.css`,
  `components.css`, `commands.css` (the yellow one-click command idiom).
- `web/forge/public/theme-init.js` — pre-paint light/dark theme restore.
- `web/forge/js/backend/` — `contract.js` (state/op schema),
  `cipfs-wasm.js` (browser), `cipfs-rpc.js` (loopback daemon / wry).
- `web/forge/tests/` — `node:test` unit suites + raw-CDP headless Chrome
  suites (same zero-test-framework pattern as `ipfs-gh-pages`).
- `wasm/` — extended with `forge_exports.c` → `cipfs-forge.wasm` (kept
  separate from the small `cipfs-codec.wasm` so the codec playground stays
  ~114 KB).
- `Makefile` targets: `make forge-build`, `make forge-serve` (local preview
  at `http://127.0.0.1:8089/`), `make forge-test`, `make forge-wasm`.

## 4. Phased plan & estimates (Gate 0 protocol stability first)

Estimates are focused engineering days (implementation + unit + CDP/MM
verification). **W1–W6 do not start until Gate 0 (`v0.6.6` + lsquic/RPC/DHT
hardening + MM/MR soak) is green.**

| Phase | Deliverables | Gate | Est. |
| --- | --- | --- | --- |
| **W1. Scaffold + Primer shell + contract freeze** | `web/forge/` Vite app; port the 11 GitHub tabs + Primer dark chrome from `ipfs-gh-pages`; `contract.js` + mock backend; `make forge-serve` / `forge-test` | `node:test` bridge/ops contract green; headless CDP renders all 11 tabs | **0.5–1 d** |
| **W2. `cipfs` native + daemon backend** | `cipfs-rpc.js` over loopback `/api/v0` (ephemeral port) + `cipfs` Rust crate commands for `wry` desktop; replace Pinata-only pinning with `c-ipfs` pin + Blossom upload | Add repo → root CID → cat file byte-exact against local daemon; `wry` desktop bundle runs with no Kubo installed | **1–1.5 d** |
| **W3. Cross-machine Git clone/fetch/push** | `core/git_stream.c` (`/ipfs-gh-pages/git/1` + `/git/1`) wrapping the `git-upload-pack.js` pkt-line state machine + GRASP smart-HTTP (`F2`) + clone-box URLs | Browser on BPro clones from M1 daemon over `/tls/1.0.0` (and CLI `git clone nostr://…` / GRASP URL); push updates CAR + NIP-34 `30618` | **2–3 d** (shared with F2) |
| **W4. `cipfs-forge.wasm` browser data plane** | UnixFS DAG walk + HTTP Range streaming + Git pack/delta decode + Fractal XOR repair + Nostr REQ/Schnorr verify in WASM; offline PWA | Static gh-pages preview browses a repo with gateway/Blossom disabled mid-load (repair from parity); release SHA-256 + signature verified in-browser; CDP green | **2.5–3.5 d** (F5) |
| **W5. NIP-34 collaboration + `git.iris.to` publish UI** | Issues/Pulls/Review tabs dual-write NIP-34 `1617`–`1619`, `1621`–`1624`, `1630`–`1633`; Publish tab emits `release.json` + Blossom + `htree://` mirror; Settings manages `#k=` link-visible + NIP-44 private repos | Issue/PR opened in our UI appears in `ngit`/gitworkshop; Publish pushes a tag visible on `git.iris.to` | **1.5–2 d** (F3/F4) |
| **W6. Node/DAG/BW drawer + polish** | DAG/block inspector, `stats/bw` chart, Nostr outbox + relay/ASMap health panel, keyboard shortcuts (`g c`/`g i`/`g p`, `?` overlay), visual regression screenshots | Full CDP suite + `make webui-test` (upstream `ipfs-webui` at `/webui`) both green | **1–1.5 d** |

### Time-to-completion summary

- **Gate 0 (protocol stability, hard blocker):** **2–3 focused days**.
- **GitHub-like UI on `c-ipfs` with cross-machine Git clone (W1–W3):**
  **+4–5.5 focused days** (**~6.5–8.5 focused days including Gate 0**).
- **Full WASM-verified, NIP-34 + `git.iris.to` interoperable forge UI
  (W1–W6):** **+8.5–12 focused days after Gate 0** (**~11–15 focused days
  including Gate 0**).

## 5. Verification & non-regression gates

1. **Contract lockstep:** any change to `window.__ipfsState` or
   `window.__ipfsCmd` ops must update `contract.js` + both web and Ratzilla
   consumers in the same commit (fails CI otherwise).
2. **Protocol correctness first:** every UI fetch path verifies CID hashes
   and Nostr/IPNS signatures in WASM/Rust — a malicious gateway or relay
   can withhold data (triggering Fractal repair / alternate peers) but never
   forge content.
3. **Cross-machine E2E:** BPro (browser + `wry`) ↔ M1 ↔ Intel ↔ `syd1`
   clone/fetch/push/issues/releases green before tagging a UI release.
4. **Upstream `/webui` compatibility:** `make webui-test` stays green on
   every release.
5. **Security:** strict CSP (`script-src 'self'`, externalized theme init as
   in `ipfs-gh-pages`), DOMPurify on all Markdown/issue HTML, SSRF allowlist
   on network-discovered clone URLs (`protocol.*.allow`), and no
   `${{ secrets.* }}` in `action.yml` metadata.
