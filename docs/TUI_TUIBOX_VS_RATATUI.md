# tuibox vs ratatui — capability comparison

Grounded in the vendored `thirdparty/tuibox/tuibox.h` (single-header C,
682 lines, Cubified/tuibox fork) and `ratatui 0.29` + `crossterm 0.28`
(the `tui` feature of `rust/cipfs`). See `docs/PLAN_TUI.md` phase 0 for
the flagship decision this table supports.

## Capability table

| Capability | tuibox (C) | ratatui (Rust) |
|---|---|---|
| **Model** | UI → screens → boxes; each box has a render callback + optional click/hover handlers + user data | widget tree over a `Frame`; widgets are values, layout is declarative |
| **Built-in widgets** | none — a box is a raw callback into a char grid | Block, Borders, Paragraph, List (+state), Table, Tabs, Gauge, Sparkline, Chart, Canvas, Scrollbar, Clear, plus community widgets |
| **Text input** | build-your-own (bdfedit demo proves a full editor is possible) | no built-in input widget either; we use a raw Paragraph + cursor (same tradeoff, no extra dep) |
| **Layout** | manual x/y/w/h per box | `Layout` solver: constraints (Length/Percentage/Min/Max/Ratio), flex, margins, direction |
| **Styling** | truecolor RGB via ANSI escapes (per-cell, demo_gradient) | `Style`: named colors + `Color::Rgb`, modifiers (BOLD/REVERSED/DIM...), per-span |
| **Scrolling** | manual (shift the box's content) | `ListState`/`TableState` offset selection, Paragraph scroll, Scrollbar widget |
| **Stateful selection** | manual in user data | first-class (`ListState`, `TableState`) |
| **Mouse** | click + hover events per box; drag shown in demos | via crossterm: clicks, scroll, drag events; hit-testing manual |
| **Keyboard** | full escape-sequence parsing, arbitrary key events | crossterm `KeyEvent` (modifiers, repeats) |
| **Event loop** | built-in: `read()` loop + update + dirty-bit render cache | none built-in (by design); we run a tick loop + pubsub pump thread |
| **Render caching** | dirty-flag skip (also called out in PLAN_TUI phase 4) | whole-frame diff via backend; app-level skip is on us (dirty-flag planned) |
| **Testing** | none (no harness, no snapshotting) | `TestBackend`: render to a text buffer and assert contents — our `tests/tui_render.rs` |
| **Double-width/unicode** | none (byte grid) | proper cell model; unicode-width aware |
| **Backends** | ANSI only (no ncurses) | swappable: crossterm / termion / termwiz (we use crossterm) |
| **Dependencies** | zero — single header, libc only | crates: ratatui 0.29 + crossterm 0.28 (feature-gated) |
| **Where it runs** | inside the C binary (`ipfs tui`) — zero-dep fallback for embedders | `cipfs-tui` binary + the TUI library surface of the crate |
| **Gradient/area charts** | demo-grade (per-cell RGB; PLAN_TUI phase 4 references it) | per-cell `Color::Rgb` — same signature look is achievable |
| **Maturity** | toybox-scale; we fork it, we maintain it | actively maintained ecosystem, docs, examples |

## What this means for c-ipfs

- **ratatui is the flagship** (PLAN_TUI phase 0): widgets, the layout
  solver, and `TestBackend` are exactly what the phase-2/3 asks need —
  the logs filters slice landed with 15 render/behavior tests and no
  terminal.
- **tuibox stays** as the zero-dependency in-binary fallback
  (`ipfs tui`): one vendored header, no crates, ships where the rust
  workspace cannot. It stops growing (bugfixes only).
- **No input-widget dependency was added on either side**: both models
  make a composer a ~50-line build (callback grid vs Paragraph+cursor).
  The phase-2 pubsub composer is written once against ratatui and
  mirrored by hand in C if ever needed.
- **The phase-4 gradient bandwidth chart is possible in both** — per-cell
  RGB is the shared primitive (tuibox demos' signature look;
  `Color::Rgb` in ratatui).
