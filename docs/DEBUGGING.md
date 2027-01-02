# Debugging playbook (hard-won, 2026-12-04)

Operational recipes that cracked the day's heisenbugs. Read this before
hunting crashes — each technique here was the one that finally worked
after the obvious tools failed.

## AddressSanitizer build (the crash-finder that works when lldb doesn't)

lldb and MallocScribble/GuardEdges MASK layout-dependent heap races
(timing + allocation patterns change). ASan catches them at the write.
The full-tree ASan build has two traps:

1. `make all CC='gcc -fsanitize=address -fno-omit-frame-pointer'` fails at
   the c-libp2p DYLIB link (`_asan.module_ctor` undefined — the plain `gcc
   -dynamiclib` rule lacks the flag) and at `ar` if you override
   LINKER_FLAGS (it carries the sibling archives).
   Passing `CC=...` on the command line does NOT rebuild up-to-date
   objects — `make` sees them as fresh and silently links plain objects
   into your "ASan" binary. Verify with `nm core/*.o | grep -c asan`
   (expect hundreds), not with exit codes or the binary's size. To
   instrument a warm tree: `find <module dirs> -name '*.o' -delete` first,
   then build with `CC=...`.
2. Working recipe:
   ```bash
   ASC='gcc -fsanitize=address -fno-omit-frame-pointer'
   make -C c-libp2p compile CC="$ASC"          # objects
   cd c-libp2p && ar rcs libp2p.a <objects>    # object list: `make -C c-libp2p -n compile` or grab the ar line from a build log
   gcc -dynamiclib -fsanitize=address -Wl,-install_name,@rpath/libp2p.dylib -o libp2p.dylib <objects>
   cd .. && make -C main ipfs CC="$ASC"        # skip the root Makefile (its c-libp2p step relinks without the flag)
   ```
3. Run daemons with `ASAN_OPTIONS=log_path=/tmp/asan-report:detect_leaks=0:abort_on_error=1`
   — reports land in /tmp/asan-report.<pid> (no stderr needed).
4. AFTERWARDS restore the normal build: `make -C c-libp2p clean` AND
   `rm -rf libwebsockets/build-c-ipfs` (both keep ASan-tainted objects
   otherwise; the lws taint only shows at the final main link).
5. ASan SLOWS everything — pure timing races may stop reproducing
   (observed: the kad parallel-lookup crash vanished under ASan). A clean
   ASan run does not prove absence; it proves memory-safety of what ran.

## UBSan (the layout-dependent-UB finder)

ASan-clean + plain-build-crashing = usually uninitialized/overflow UB that
ASan tolerates. `-fsanitize=undefined -fno-sanitize-recover=all` on the
same compile line names it (caught the #52 harness's own int-overflow).
NOTE: a plain-build crash that flips with ASLR run-to-run = UB whose
victim depends on layout; identical crash address across runs = a
deterministic bad computation, not random corruption.

## lldb that actually captures backtraces

- Launching under lldb changes timing enough to mask races. ATTACH
  instead: start the daemon normally, then
  `lldb -b -p <pid> -o continue -k 'thread backtrace all' -k detach -k quit`
  (`-k` = run on stop; `-o` commands after a stopping `continue` do NOT
  run — that trap cost an hour).
- Batch `bt` sometimes prints only frame #0 — rerun, or read the full log;
  the faulting thread's frames are under its `stop reason = EXC_*` line.
- macOS wrote NO .ips crash reports for our daemon segfaults (ReportCrash
  gaps) — do not rely on DiagnosticReports; attach lldb or use ASan.

## Daemon log lag (the false-negative factory)

Daemon stdout redirected to a file is libc-full-buffered: recent
`libp2p_v2_logger_info` lines can sit in the buffer for minutes. A missing
log line proves NOTHING. Use functional probes (API responses, message
delivery) for assertions; treat logs as eventually-consistent. Killing the
daemon loses the buffer entirely. (gnostr-pool's notes record the same
trap: pipe-through-grep lost their remote evidence.)

## Build gotchas

- Same-minute mtime: edit + make within the same minute can say "Nothing
  to be done" — `touch` the file.
- `make -C main` default target is the secp archive, not ipfs — use
  `make -C main ipfs`.
- Port collisions poison multi-daemon tests silently (api_kubo_rpc's bind
  failure is SILENT — returns -1, no log). Gates derive ports from $$;
  check `lsof -nP -iTCP:<port> -sTCP:LISTEN` when a daemon "ignores"
  requests. A stale `act` container once held *:5011 via docker
  port-forward and impersonated the daemon (docker ps is part of the
  foreign-daemon checklist).
- `curl` reads ~/.curlrc — the M1's disguises curl as IE9 (Mozilla UA) and
  kubo's CSRF guard 403s it. All gates export CURL_HOME=/nonexistent AND
  wrap `curl() { command curl --disable "$@"; }`.
- `pkill -f <pattern>` matches the INVOKING shell's own cmdline when the
  pattern appears in the ssh/remote command string — the shell kills
  itself and ssh exits 255 mid-script (bit twice on the droplet). Use a
  bracket pattern (`pkill -f "[x]cad_do"`) or kill by pid. Related:
  `pkill -f /tmp/some_path` never matches a daemon started with
  `IPFS_PATH=/tmp/some_path ipfs daemon` — the path is in the ENVIRONMENT,
  not the cmdline; pgrep/pkill -f see `./main/ipfs daemon` only. Verify
  with `ss -tlnp` / `pgrep -fa ipfs` before assuming a kill landed.
- Long-running remote daemons over ssh: `(VAR=... nohup cmd >log 2>&1
  </dev/null &)` in a subshell, or the ssh session hangs on the channel
  (the daemon inherits fds otherwise).
- macOS lets TWO daemons LISTEN on the same 127.0.0.1 port (no bind
  error at all — SO_REUSEADDR semantics); curls then land on either
  nondeterministically. Worse, both write the same daemon.log if
  restarted with `>`, so log lines from two processes interleave and a
  "the daemon adopted X but the API shows 0" ghost hunt begins. After
  any daemon restart: `lsof -nP -iTCP:<port> -sTCP:LISTEN` must show
  exactly ONE pid, and kill stale ones BY PID (see the pkill-env trap
  above). Observed 2026-12-04 with the xcad_mb pair (99923 + 9358).

## Wire-level truth

When encoders/decoders disagree, stop guessing layers: hex-dump the bytes
at the suspected boundary (a temporary fprintf in the codec), and decode
suspect strings by hand (python base58/base64 one-liners). The #51
wire-id corruption chain (right-aligned base58 decode + NUL-inclusive
id_size) was invisible at every API level and obvious in one hex dump.

## Interop / protocol debugging (the #11/#14 playbook, 2026-12-06)

How the IPNS-over-DHT six-bug chain and the observedAddr regression were
cracked. Use this order — each step exists because guessing instead cost
hours.

### 1. The peer's source is the spec; your comments are rumors

Our kad codec carried a confident comment ("go kad pb: key = 8") that was
wrong for YEARS — every field number was off (go: key=2 record=3
closerPeers=8 providerPeers=9). One read of the actual proto settled it:

```bash
# dependency source on disk (kubo/boxo/go-libp2p module cache):
find ~/go/pkg/mod/github.com/libp2p -maxdepth 1 -name "go-libp2p-kad-dht*"
cat ~/go/pkg/mod/github.com/ipfs/boxo@<ver>/ipns/pb/record.proto
# or fetch the exact tag:
curl -s https://raw.githubusercontent.com/libp2p/go-libp2p-kad-dht/v0.42.2/pb/dht.proto
```

Read the CONSUMER of your bytes, not the producer: kubo's PUT validator
(`ipns.NameFromRoutingKey` → `peer.IDFromBytes`) defined the routing-key
contract (BINARY multihash) — boxo's own comment says it verbatim ("we
append raw multihash bytes (no multibase)"). Grep the dependency tree for
the error STRING you receive; it lands you on the exact check.

### 2. The peer's debug log names each failing layer — peel the onion

Run kubo with subsystem debug and fix errors ONE AT A TIME; each fix
reveals the next layer. The #11 chain fell exactly this way:

```bash
GOLOG_LOG_LEVEL="*=error,dht=debug,ipns=debug" ipfs daemon
```

- GOTCHA: the `*=` prefix is load-bearing. `GOLOG_LOG_LEVEL="error,dht=debug"`
  silently no-ops and you conclude "kubo logs nothing" (we did, for two
  probe rounds).
- Kubo's messages were the spec: "handlePutValue but no key was provided"
  (message-level key missing), "validating record: name is invalid"
  (routing key not binary), "key not found: \"TTL\"" (signed CBOR missing
  TTL), `parsing time "...Z00:00": extra text: "00:00"` (malformed
  RFC3339). Each names the next fix verbatim.
- Our side symmetrically: `DEBUG_online=true DEBUG_dht_serve=true ...`
  (DBG_SCOPE scopes, see AGENTS.md), plus TEMPORARY hexdumps at the codec
  boundary when you need wire truth (see "Wire-level truth" above).
- Logs containing binary keys are binary files: `grep -a`.

### Verbose logging on the CLI (env vars, no rebuild)

`DBG_SCOPE` checks `DEBUG_<SCOPE>` (`true` / `1` / `yes`) and falls back to
`DEBUG` (`1` / `true` / `all`). All debug lines go to **stderr**, so stdout
JSON (e.g. `nostr req` / `nostr note`) stays pipeable.

Crawler / seeder / NIP-11 fetch detail:

```bash
DEBUG_crawl=true ./main/ipfs nostr crawl --offline --seeder ws://209.38.92.146:7777 --workers 8
```

All debug scopes at once (noisy — includes Noise/yamux frame chatter):

```bash
DEBUG=1 ./main/ipfs nostr crawl --offline --seeder ws://209.38.92.146:7777 --workers 8
```

Useful scopes here: `crawl`, `ws-dial`, `nostr-relay`, `identify`, `pubsub`.
GOTCHA: in the legacy header (`c-libp2p/include/libp2p/utils/debug.h`)
`DEBUG_PRINTF` fires for ANY non-empty `DEBUG` — even `DEBUG=0` or
`DEBUG=false`. Unset `DEBUG` (`env -u DEBUG ...`) to silence it; the v2
`DBG_SCOPE` macro treats `0`/`false` as off.

### 3. Clean-room probes — and their traps

Two daemons, fixed ports, both logs captured, minimal repro in /tmp.
Traps that each burned a probe round:

- **`pkill -f "$ROOT"` matches NOTHING** — `IPFS_PATH=/tmp/x ipfs daemon`
  keeps the env var OUT of the command line. Track PIDs (`PID=$!`) and
  kill by PID. Leaked daemons held the API port; three rounds of results
  were against a STALE daemon (the log's "bind: address already in use"
  was the tell). Verify the peer id in the log matches the run's id.
- **mDNS poisons everything**: the dev box's own daemon mesh-joins test
  fleets; provider selection then wanders to LAN peers and failure points
  MOVE between runs (Test 3 → Test 2 → Test 1). Set
  `Discovery.MDNS.Enabled=false` in every test config. A failing gate that
  fails at a DIFFERENT step each run is environmental until proven otherwise.
- **kubo auto-mode DHT on loopback is a CLIENT and serves NOTHING** — it
  answers multistream `na` to /ipfs/kad/1.0.0 (private-only nodes register
  /ipfs/lan/kad/1.0.0). Pin `Routing.Type=dhtserver` for DHT gates.
- **`kill -9` is not a black hole** — the kernel sends FIN and the reader
  reaps the session without your timeout logic ever running. `kill -STOP`
  freezes the peer: kernel ACKs TCP, no protocol replies — the true
  NAT-drop simulation.
- A 3-byte `na` reply on a multistream negotiation means "protocol not
  served here" — retry another protocol id on the SAME stream (that's what
  multistream-select is for).

### 4. Bisect regressions with stash + stepwise re-apply, never guess-revert

The observedAddr work broke kubo fetches with moving failure points. The
sequence that isolated it in four runs:

1. `git stash` BOTH repos (c-ipfs + c-libp2p), keep only the test-harness
   fix, rebuild → baseline GREEN (also proves the gate itself is sound).
2. Pop, re-apply HALF (send-side only) → gate. Green.
3. Add the second half (the id/1.0.0 read exchange) → gate. RED — poison
   isolated to a specific mechanism, then reverted for good.

Corollaries: env kill-switches make bisects free (`IPFS_YAMUX_KEEPALIVE=0`
exonerated the keepalive in one run); a c↔c-only test suite CANNOT catch
go-parity bugs (go-yamux treats wrong-parity PINGs as ACKs; our reader
ACKs anything — the keepalive parity bug was invisible until a kubo gate
ran with `IPFS_YAMUX_KEEPALIVE_MS=2000`).

### 5. Promote the probe to a gate the same day

The /tmp probe that finally went green became
`test/scripts/test_kubo_ipns_dht.sh` (assertions + PID cleanup + mDNS off
+ dhtserver) wired into helia-interop.yml in the same commit as the fix.
A bug class that took six layers to peel will regrow without its gate.

### 6. Release verification when local DNS flakes on `api.github.com`

Observed 2026-12-12 during `v0.6.7`: `github.com` (SSH push) and
`crates.io` worked, but `gh run watch` died with `TLS handshake timeout`
because the LAN/VPN resolver timed out on `api.github.com` specifically.
Confirm general egress first, then resolve via DNS-over-HTTPS and pin the
connection with `curl --resolve` instead of editing `/etc/hosts`:

```bash
API_IP=$(curl --disable -sS 'https://dns.google/resolve?name=api.github.com&type=A' | python3 -c 'import sys,json; print([a["data"] for a in json.load(sys.stdin)["Answer"] if a["type"]==1][0])')
```

```bash
curl --disable -sS --resolve "api.github.com:443:$API_IP" \
  -H "Authorization: Bearer $(gh auth token)" \
  "https://api.github.com/repos/RandyMcMillan/c-ipfs/actions/runs?branch=master&per_page=5"
```

Re-resolve on each poll (GitHub rotates `140.82.x.x` addresses), and never
push follow-up commits to `master` while a `CI` run you need green is in
flight — the workflow concurrency group cancels the older run.
