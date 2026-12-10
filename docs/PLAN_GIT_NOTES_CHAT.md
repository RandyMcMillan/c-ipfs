# PLAN_GIT_NOTES_CHAT — commit comments over git notes + nostr

Status: plan (2026-12-09). Nothing implemented yet. Sibling of
docs/PLAN_HYBRID_CHAT.md (room chat); this one is per-commit commenting
anchored to git objects.

## Prior art (gnostr local repo — the reference implementation)

The chain `gnostr_asyncgit -> gnostr-p2p -> gnostr-chat` already builds
this exact system; c-ipfs adopts the same model rather than inventing:

- `gnostr/asyncgit` sync layer: `default_notes_ref(repo_path)`,
  `add_note`, `show_note`, `mine_note`, `stage_add_file`, `commit`,
  `append_public_attestation_log`, `CommitMineOptions`, `RepoPath`
  (asyncgit/src/sync/*). Notes carry PoW via NIP-13
  (`get_leading_zero_bits`, `create_attestation_with_pow`,
  `nip13::NIP13Event`).
- `gnostr/p2p/src/message.rs`: "Shared Nostr and git-note message types
  for the middle layer" — re-exports the asyncgit types;
  `generate_git_note_event`, `Nip34Kind`; `notes_ref` links each note
  to the previous attestation id so the log stays chronological.
- `gnostr/chat`: ratatui TUI (`run_chat_tui`, `ChatTui` in src/tui.rs)
  whose `Msg`/`MsgKind` (src/msg.rs) re-exports the p2p message types —
  chat messages are git-note-backed end to end.
- `scripts/git-inspect-notes.sh`: notes-ref inspection tooling.
- `ngit/` (ryogrid's nostr-git): issue/PR/comment UX over the same
  event kinds — the design reference for threading and maintainer model
  (ngit/docs/architecture/maintainer-model.md).

### External scan: degit (cqfn/degit) and Entire (Thomas Dohmke, 2026-12)

- **degit (`/Users/Shared/github/degit`, audited 2026-12-10):** an early
  Ruby prototype — `lib/degit/deploy.rb` is a stub (`"To be continued..."`).
  Nothing to port. Its README is only a requirements checklist (PRs, issues
  + milestones, stars/followers, GitHub-like web UI, public-only repos,
  volunteer "board of deputies" moderation). c-ipfs already ships working
  `git-remote-ipfs` + NIP-34 (30617/1621) + Blossom, well past degit.
  Adopt only: milestones as a `d`-tag namespace on kind-1621 issues, and
  maintainer/moderator allowlists from the repo's 30617 maintainer set
  instead of a global "board of deputies".
- **Entire (ZDNet, "GitHub's former CEO launches a distributed Git network
  built for the agentic coding age"):** two ideas worth adopting on our
  existing primitives:
  1. *Regional read mirrors for agent swarms* (their benchmark: 570k
     shallow-clones/hr, 586 pushes/s): we already have multi-region droplet
     fleets (`scripts/do-fleet.sh`), Blossom blob serving (`BUD-01/02/04`),
     IPFS/IPNS mirrors, and `ipfswatch --topic` gossipsub sync. Package a
     one-step `ipfs git mirror <github-url> --regions ...` workflow on
     `do-fleet.sh` + `git-remote-ipfs` rather than building new infra.
  2. *Agent session provenance alongside code* ("semantic memory layer",
     agent Blame/Review — who edited a line and *why*): extend our git-notes
     model with an optional **agent attestation** note/ref
     (`refs/notes/cipfs-agent`) + NIP-34 comment tags:
     `["agent", "<tool>"], ["model", "<id>"], ["session", "<id>"],
     ["prompt-sha256", "<hex>"], ["why", "<summary>"]`.
     Because notes live in git refs and Nostr events, `git log --notes`
     and `ipfs nostr git comments <sha>` surface agent Blame/Review with
     zero centralized backend. PoW / sig verification reuses our existing
     Schnorr verification (`nostr/store.c`).

## Model (adopted unchanged from the gnostr chain)

- Local store: a per-repo git notes ref (`refs/notes/<...>` from
  `default_notes_ref` convention — c-ipfs uses
  `refs/notes/cipfs-comments`). Notes keyed by annotated object id
  (commit sha). Plain git — every existing tool (git log --notes,
  scripts/git-inspect-notes.sh) reads it with zero c-ipfs installed.
- Wire: NIP-34-family events. c-ipfs already emits kind 30617
  (NOSTR_KIND_GIT_REPO, nostr/git.c). Comments: kind 1621 markdown
  with `e`/`p` threading (ngit model), `d` = commit sha for
  addressability, `t` = repo id (30617 d-tag). No PoW in v0 — mining
  is gnostr's anti-spam choice; c-ipfs comments are sig-verified only
  (PLAN_HYBRID_CHAT's trust boundary).
- Sync direction: two-way, daemon-less CLI v0:
  - `ipfs nostr git comment <commit> <body>` — write note locally
    (`git notes --ref=refs/notes/cipfs-comments add -f`) and publish
    the 1621 event to the repo's relay set.
  - `ipfs nostr git notes-sync [--repo <id>]` — publish every local
    note not yet attested; fetch relay comments and write them into
    the notes ref (shelling `git notes` — same pattern as the
    git-remote helpers, no libgit2 dependency).
  - `ipfs nostr git comments <commit>` — merged view, local + relay.

## c-ipfs build order

1. `nostr/git.c` += comment event (kind 1621) builder + parse, with
   the repo-id/d-tag/commit threading from the 30617 announce we
   already emit. FFI: `ipfs_ffi_nostr_git_comment`,
   `ipfs_ffi_nostr_git_comments_fetch`.
2. CLI surface under `ipfs nostr git` (cmd/ipfs/nostr.c verbs),
   shelling `git notes` for ref IO.
3. Tests: round-trip (comment -> event -> notes write -> read back),
   interop with gnostr (gnostr-chat reads a c-ipfs comment and vice
   versa — both sides speak NIP-34), MM via droplet relay.
4. TUI: commit comments render as a room in the Chat tab
   (PLAN_HYBRID_CHAT) — room id `commit/<sha>`; composer posts via the
   same FFI. The gnostr-chat TUI (src/tui.rs) is the layout reference.
5. Optional later: NIP-13 PoW mining parity with gnostr
   (`mine_note`) if comment spam becomes real.
6. Agent provenance + regional mirrors (Entire-inspired, on our stack):
   optional `--agent/--model/--session/--why` flags on
   `ipfs nostr git comment` writing `refs/notes/cipfs-agent` + NIP-34 tags
   (agent Blame/Review in `comments <sha>`), and a `scripts/git-mirror.sh`
   recipe combining `do-fleet.sh` + Blossom + `git-remote-ipfs` for
   multi-region agent read mirrors.

## Relationship to hybrid chat (PLAN_HYBRID_CHAT)

Room chat and commit comments share the envelope/signature machinery
and the Chat tab, but stay separate namespaces: rooms are ephemeral
namespaces bridged over gossipsub+nostr; comments are anchored to git
objects and survive re-clones via the notes ref. A commit-comment room
is just a filtered view (room id = `commit/<sha>`), not a new wire
format.

## Non-goals (v0)

- Editing/deleting comments (kind 5 deletion requests only).
- PoW mining (see sequencing).
- Comments on blobs/trees (commits only).
