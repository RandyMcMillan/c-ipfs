# PLAN_HYBRID_CHAT — nostui-style chat + the ipfs/nostr hybrid protocol

Status: plan (2026-12-09). Nothing here is implemented yet. Sequencing
follows PLAN_TUI.md — the chat work slots into phase 2/3 and reuses the
pubsub composer + relay pieces.

## What already exists (grounding, verified 2026-12-09)

- C nostr stack: nip01/nip04/nip44, giftwrap, nostr_client, and a
  streaming-REQ crawler (nostr/crawl.c) that already dials relays over
  websockets. Custom kinds exist (IPFS_PIN_REQUEST, PIP_REQUEST) — the
  precedent for c-ipfs-namespaced kinds.
- rust crate: keygen, sign, verify, DM send/recv (nip04 + nip44), and
  gossipsub publish/subscribe over an in-process Node — all FFI-bound.
- libp2p gossipsub: wire-routed between nodes (pool gate: 50/50
  delivery, 0 dups), WAN-proven (test_multimachine_comms.sh uses topic
  `cipfs-ops` as the ops bus, droplet leg included).
- TUI: ratatui, tabs Node/Swarm/Pubsub/Logs, `?` help, logs filters.
  No composer input widget yet, no nostr surface.

## The nostui-style TUI slice (PLAN_TUI phase 3 expansion)

nostui (akio mikami's ratatui nostr client, ../nostui) contributes the
layout, not code: column-per-timeline, status footer showing per-relay
connection state, composer pinned to the bottom.

- New `Tab::Chat`, layout `[
  sidebar | timeline | ]` + composer row:
  - sidebar: rooms (hybrid rooms, `#tags`, DMs) with unread counts;
  - timeline: chat messages, newest at bottom, follow/pause (`f`), j/k
    scrollback;
  - composer: single-line input (ratatui Paragraph + cursor, no new
    deps; the pubsub composer from phase 2 becomes this same widget);
    Enter sends, Esc blurs.
- Status bar: gossipsub peers-on-topic + relay connection dots
  (connected / connecting / error), like nostui's relay footer.
- Data path: `Client` trait gains `chat_poll() -> Vec<ChatMsg>` and
  `chat_send(room, body)`; CipfsClient drains the daemon's chatlog ring
  (the bridge below appends both legs into one per-node ring).

### Adopted from nostui (re-verified in ../nostui source, 2026-12-10)

1. **Central event store + per-room sorted ID lists** (`model/timeline.rs`):
   `notes: HashMap<EventId, TextNote>` stores each event once; each tab
   holds sorted `(created_at, EventId)` references (`SortableEventId`).
   For hybrid chat: key messages by nostr `eid` (or `(npub, ts, body)`
   hash for pubsub-only), so cross-leg bridge dedup AND out-of-order relay
   backfill fall out of one structure.
2. **Selection as `Option<usize>` (`None` = live tail)** (`timeline/selection.rs`):
   `j`/`k` selects a message (pausing follow), `g`/`G` (Home/End) jump to
   oldest/newest and `G` resumes live tail. Hitting the oldest edge sets
   `is_loading_more` and issues a relay REQ with `until = oldest_timestamp`
   (`timeline/pagination.rs`).
3. **NIP-10 reply threading** (`domain/nostr/nip10.rs`): `r` on a selected
   message sets `reply_to` (composer title shows `"Replying to <name>"`)
   and tags the nostr leg with `e`/`p` (`find_event_id_from_last_e_tag`).
4. **Draft-preserving composer** (`model/editor.rs`): `Esc` blurs/hides the
   composer WITHOUT discarding the draft (regression-tested there). Avoid
   `tui-textarea` (nostui hit its Ctrl+U undo cursor panic, issue #121):
   our single-line composer is a small hand-rolled cursor+scroll widget
   with zero new deps. Cursor math MUST use display width (`unicode-width`
   / ratatui `Span::width()`), not `.chars().count()`, for CJK/emoji.
5. **Single-line `[label] status` footer** (`model/status_bar.rs`):
   `[mesh: 3 peers | relays: 2/3 ok] sent queued message`, newlines flattened.

### Adopted from gnostr/chat (reviewed ../gnostr/chat source, 2026-12-10)

1. **Explicit `Focus::{Composer, Timeline}` state machine** (`src/tui.rs:229`):
   - Composer focused: `Enter` sends, `Esc`/`Tab` moves to timeline, `/`
     prefix runs commands (`/crawler <nip>` there → `/join <room>`,
     `/msg <npub>`, `/search <q>` (NIP-50), `/relay <url>` for us).
   - Timeline focused: `j`/`k` scroll, `g`/`G`, `PageUp`/`PageDown`,
     `Esc`/`Tab`/`i` returns to composer, `q` quits (in composer `q` types
     `q`). `Ctrl+C` always quits (our `is_ctrl_c` already runs first).
2. **Pending-publish queue on gossipsub "insufficient peers"** (`src/p2p.rs:42-105`):
   right after joining a topic, `gossipsub.publish` fails with
   *insufficient peers* until the mesh forms. gnostr/chat catches that
   error, pushes onto `pending_chat_messages: VecDeque`, and retries every
   1s (`flush_pending_chat_messages`) and on `ConnectionEstablished`.
   **Our bridge MUST do this** or the first message typed in a fresh room
   is silently dropped. Add a loopback test: send immediately on join
   before peering completes, assert delivery once the mesh forms.
3. **Optimistic local echo + system rows** (`src/tui.rs:267`, `src/msg.rs:21`):
   push our own message into the timeline immediately with a `"queued"`
   status, then confirm on publish; render `Join`/`Leave`/`System`/`Error`
   as dimmed system lines rather than chat messages.
4. **Content-addressed attachments** (`src/msg.rs:48`): optional
   `attachments: [{cid, name, mime}]` added via `ipfs add` / Blossom and
   fetched over bitswap/gateway — keeps the 8 KiB chat envelope cap intact
   while letting chat carry files natively.
5. **Terminal restore on exit**: their `TerminalGuard` calls
   `disable_raw_mode`, `LeaveAlternateScreen`, and `show_cursor` — already
   matched by our `tui::runner::TerminalGuard`.

## Hybrid chat protocol v0

Goal: one room namespace over two transports — gossipsub (LAN-live,
relay-independent) and nostr relays (WAN-durable, searchable) — with
each daemon bridging between them so a participant on either transport
sees the whole room.

### Envelope (gossipsub payload, JSON)

```
{"v":1, "room":"<name>", "npub":"<64-hex>", "name":"<display>",
 "body":"<utf8>", "ts":<unix>, "sig":"<schnorr-bip340 hex>"}
```

`sig` is a BIP-340 signature over the canonical form
`cipfs-chat-v1|<room>|<npub>|<ts>|<body>` (pipe-joined, no JSON
ambiguity). Receivers verify against `npub` — the gossipsub transport
`from` id is never trusted for identity. Bodies are capped at 8 KiB.

### Transports

- gossipsub topic: `cipfs-chat-v1/<room>` (join via the daemon; the
  existing rendezvous `swarm/join` pattern applies).
- nostr leg, public rooms: kind 1 note, `t` tag `cipfs-chat-<room>`,
  content = `body`, signed by the node's nostr key. Relays persist and
  backfill; the room is readable from any nostr client.
- nostr leg, private rooms: kind 4 DM (nip04) or kind 1059 gift-wrap
  (nip17) to each member — v1 ships nip04/44 only, gift-wrap is v1.1
  (crypto exists in C, plumbing doesn't).

### Bridge (daemon-side, nostr module)

Each daemon runs the room's bridge: gossipsub message in → verify sig
→ repost to subscribed relays as the nostr event; nostr event in (from
the relay REQ stream) → dedup → publish envelope on the gossipsub
topic. Dedup keys: nostr event id for the relay leg, (npub,ts,body)
hash for the pubsub leg — cross-leg dedup falls out of the nostr id
carried in the envelope when the message originated on a relay
(`"eid":"<32-byte hex>"` optional field).

Trust boundary: a gossipsub message whose sig does NOT verify is
dropped before the bridge and the local ring (anti-spoof; the empty
`from`-trust rule).

Presence: LAN presence = gossipsub mesh peers on the topic (already
visible via pubsub_peers); WAN presence = participants seen on the
relay leg in the last N minutes. No explicit presence protocol in v0.

## FFI + plumbing gaps (in build order)

1. `ipfs_ffi_nostr_subscribe(filter_json) / nostr_next_event()` —
   streaming REQ over the existing nostr_client/crawl websocket code,
   events pushed into a daemon-side chatlog ring. (Biggest C piece.)
2. `ipfs_ffi_chat_join(room) / chat_send(body)` — wraps gossipsub
   join/publish + bridge registration.
3. rust `cipfs` bindings (thin, like the existing nostr fns) →
   `Client::chat_poll/chat_send`.
4. TUI `Tab::Chat` (composer widget first — it is also the phase-2
   pubsub composer).
5. DM sidebar leg (reuse `ipfs nostr dm` FFI through the same widget).

## Tests (protocol correctness first, per repo rule)

1. Loopback: two in-process nodes (rust FFI test) on one room, both
   directions, exactly-once delivery across the bridge (assert no
   dup eids), sig-verified spoof attempt rejected.
2. MM: extend test_multimachine_comms.sh with a hybrid round-trip —
   BPro publishes on gossipsub, M1 (subscribed via droplet relay leg)
   receives via the nostr leg, and reverse; assert both orders of the
   envelope and the bridge dedup under the 8x retry discipline.
3. Interop: the room's nostr leg is plain kind 1 + t-tag — assert a
   reference nostr client (nak) can read and post the room (this is
   the "hybrid" proof: no c-ipfs needed on one side).

## Non-goals (v0)

- Gift-wrapped group DMs (v1.1).
- Message editing/deletion (nostr kind 5 cleanup only).
- Voice/binary payloads — ipfs CIDs in body text is the escape hatch.
