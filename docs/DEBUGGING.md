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
