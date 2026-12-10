# PLAN_TUI — the c-ipfs TUI, honestly assessed (2026-12-08)

The TUI needs a lot of work. This plan says what "a lot" means, in order.

## Current state (the problem)

Two divergent implementations:

| | C TUI (`cmd/ipfs/tui.c`, ~1000 lines) | rust TUI (`rust/cipfs/src/bin/cipfs_tui.rs`, ~290 lines) |
|---|---|---|
| toolkit | vendored tuibox (immediate-mode) | ratatui 0.29 + crossterm |
| ships in | main `ipfs` binary | `cipfs-tui` bin (feature `tui`) |
| tabs | dashboard / peers / pubsub / node | node / swarm / pubsub / logs |
| widgets | plain boxes | bordered blocks (done) |
| interaction | peer select (j/k), tab switch | tab switch, quit |
| data | in-process (daemon API + FFI) | cipfs crate FFI |
| tests | none | none |

Both are READ-ONLY dashboards. Neither can act on the node.

## Design decision (phase 0)

**The ratatui TUI is the flagship.** Rationale: the ecosystem has the widgets
the asks reference (borders ✓, tabs, sparklines, gauges, scrollback lists,
input boxes), it is themable, unit-testable (ratatui TestBackend — render
assertions without a terminal), and the rust side already owns the crates
distribution story. The C tuibox TUI stays as the zero-dependency in-binary
fallback for embedders who cannot build the rust workspace; it stops
growing (bugfixes only, noted in its header).

## Phases

1. **Foundation + data plumbing.** Shared `cipfs-tui` client module over
   the `cipfs` crate + daemon HTTP API: typed polled state (peers, topics,
   messages, logs, repo stats, pins) with a single tick loop; pubsub via
   the streaming `/api/v0/pubsub/sub` NDJSON (blank-line keepalive already
   handled); TestBackend snapshot tests for each tab's render.
2. **Interaction (the tig pass).** Keybind help footer (`?` overlay, like
   tig/btop). Peers: drill-in detail pane (addr, latency, agent, streams).
   Pubsub: subscribe input, publish composer, per-topic message list with
   follow/pause. Logs: level filter, source filter, follow. Files/pins tab:
   `add` by path, pin ls/add/rm, cid inspector (block links, unixfs type).
   Watch / ignore controls: `'i'` toggles `.ipfsignore` respect on the
   selected watch root / add composer (persisted as `--no-ignore` parity
   with `cipfs add` and `cipfswatch`), plus an active-watchers sub-view
   listing running `cipfswatch` processes, watched roots, and gossip topics.
   Data widgets: repo/disk usage (kubo `stats repo`-shaped), block + event
   store counts, network I/O counters (wire bytes in/out — the yamux layer
   already keeps global counters; expose via FFI), each on the Node tab.
3. **Relay (nostr) tab + admin + chat.** Relay status block: enabled/port from
   repo config, the NIP-11 document we serve (name, software, supported
   NIPs, max message), stored event count (`ipfs_nostr_store_count`),
   connection count when available. Admin actions behind a confirm
   keystroke: enable/disable relay, change relay port, open the crawl
   catalog (`ipfs nostr crawl --report` data) as a read-only sub-view.
   Chat tab (nostui-style layout, see docs/PLAN_HYBRID_CHAT.md):
   room sidebar, timeline with follow/pause, composer widget (shared
   with the phase-2 pubsub composer), per-relay status footer; the
   gossipsub↔nostr hybrid bridge is the daemon-side dependency.
4. **Polish.** Theming (dark default + a light), sparkline bandwidth +
   repo-size widgets (the phase-2 counters become time series in-app),
   `~/.cipfs-tui.toml` config (refresh rate, relay set, theme). ~~CI
   screenshots~~ **(done, pulled forward):** `cipfs-tui --demo` (interactive
   deterministic fixture) and `cipfs-tui --screenshot docs/screenshots`
   (headless `TestBackend` → Solarized Dark SVG + TXT; PNG via
   `rsvg-convert`). `.github/workflows/tui-screenshots.yml`
   (`workflow_dispatch`, inputs `ref` + `commit`) runs the render tests,
   regenerates `docs/screenshots/tui-{node,swarm,pubsub,logs,help}.{svg,png,txt}`,
   uploads an artifact, and commits back with `[skip ci]`. Local shortcut:
   `make -C rust tui-screenshots`. VHS was evaluated and dropped:
   headless-Chrome alt-screen captures lagged/tore frames and varied with
   host fonts; the `TestBackend` render is deterministic and tests the exact
   `draw()` path. **CLI (done 2026-12-10):** `clap` behind default `cli`
   feature, `cipfs tui` subcommand sharing `cipfs::tui::run(TuiOptions)`
   with the `cipfs-tui` alias, `--tab <1-4|node|swarm|pubsub|logs>`, and
   `IPFS_PATH` fallback. From the tuibox demos
   (github.com/RandyMcMillan/tuibox/demos): a truecolor gradient-filled
   bandwidth area-chart (per-cell `Color::Rgb`, the demos' signature
   look), mouse-drag resizing of the pubsub/logs split column, and a
   dirty-flag so unchanged ticks skip both FFI polls and frame redraws.

## Reference architectures mined for ideas

- **tuibox demos** (github.com/RandyMcMillan/tuibox/demos): truecolor
  gradient area-chart for the bandwidth widget (per-cell `Color::Rgb`),
  mouse-drag resizing of the pubsub/logs split column, dirty-flag redraw
  discipline. `demo_bdfedit` proves the C fallback hosts a full editor.
- **nostui** (../nostui, akiomik's ratatui nostr client — read 2026-12-08):
  the mature shape phase 2/3 should follow. Four adoptions, in order:
  1. Action-based update loop (`application/message.rs`): keys decode to
     an `Action` enum; `update(action)` mutates state — key handling
     unit-tests without a terminal (evolves our `App::on_key`).
  2. Config-as-data: keybindings `HashMap<String, Action>` and styles
     parsed from "cyan bold on black" strings, serde-deserialized from a
     config file — one mechanism covering customizable keys AND theming.
  3. Components + reusable widgets (`status_bar`, `editor`, `tab_bar`,
     `shrink_text`): the status footer and pubsub composer become tested
     library widgets.
  4. Model-per-view state machines (`timeline/{selection,pagination,tab}`):
    peer/message lists get isolated, testable selection/pagination logic.
- **Browser / GH Pages interop:** native `cipfs` stays the desktop/embedded
  TUI backend; the browser track compiles the pure-C crawler/ASMap codec to
  WASM with a JS WebSocket driver (see `docs/PLAN_CRAWL_WASM.md`) and reuses
  the same `docs/screenshots` Solarized theme + relay-directory JSON schema.

## Explicit non-goals (v1 of this plan)

- Mouse support beyond scroll (crossterm makes it cheap later).
- Editing node config / swarm keys (write-surface stays CLI/API).
- Replacing the C TUI in the main binary (it remains the fallback).

## Sequencing note

Phase 1 lands before anything else; phases 2-4 are each independently
shippable behind the same `tui` feature flag. Screenshot CI is cheap and
early-docs-friendly — consider pulling it forward into phase 1. The phase-2
data widgets need a small C-side FFI addition first: expose the yamux wire
byte counters (`g_yamux_bytes_in/out`), repo/blockstore size, and nostr
event-store count through `ipfs_ffi_*` so the rust Client can poll them.
