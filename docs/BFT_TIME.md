# BFT Time Consensus and Clock Discipline in c-ipfs

This document specifies how Byzantine fault-tolerant (BFT) time consensus works,
how it relates to Bitcoin network time, and the system-clock invariants every
c-ipfs module must obey. It records the design reviewed against `gnostr-pool`'s
`src/bft_time.rs`, `src/time_sync.rs`, `docs/BFT_TIME.md`, and
`spec/lean/GnostrBftTime.lean` (2026-12-10).

## 1. Why a pool or swarm needs two clocks

Bitcoin consensus deliberately avoids trusting any node's wall clock:

- **Median Time Past (MTP):** a block's timestamp must exceed the median of the
  previous 11 blocks. Only the median is monotone; individual miner timestamps
  may move backward.
- **Future bound:** a block is accepted only if its timestamp is at most 2 hours
  (`MAX_FUTURE_BLOCK_TIME`) ahead of the validating node's network-adjusted time.
- **Network-adjusted time:** the median of peer `VERSION` timestamps minus the
  local system clock, clamped to ±70 minutes (`DEFAULT_MAX_TIME_ADJUSTMENT`).
  It is local and advisory, never consensus.

Sub-block accounting (share arrival windows, hashrate measurement intervals,
attestation freshness) needs ordering at second/millisecond granularity, where
MTP (~10-minute cadence) is useless. BFT time consensus supplies that shared
reference **without** replacing Bitcoin's chain clock:

| Concern | Clock used |
| --- | --- |
| Share windows, hashrate windows, attestation staleness | BFT logical consensus clock |
| Block validity, `curtime`, MTP, CLTV/CSV, coinbase | Chain node's Bitcoin time only |
| Idle-connection reaping, journal clock-skew guard | Host Unix epoch (`time(NULL)`) |

The **separation invariant** is absolute: neither path consults the other's
clock. If BFT consensus degrades, the consumer must fail closed (stop issuing
attestations / hold payout jobs) rather than fall back to an unverified wall
clock or block timestamps.

## 2. System clock invariant: Unix epoch is already UTC

`time(NULL)` (C) and `SystemTime::now().duration_since(UNIX_EPOCH)` (Rust)
return **seconds elapsed since 1970-01-01T00:00:00Z**. That value has no
timezone. Two machines in Sydney (UTC+10) and Los Angeles (UTC-8) that are
synchronized to NTP return the *same* integer.

- `gmtime()` converts an epoch value to a broken-down **UTC** `struct tm` for
  calendar formatting (`strftime`).
- `mktime()` interprets a broken-down `struct tm` as **host-local time** and
  converts it back to an epoch value using the process `TZ`.
- Therefore `mktime(gmtime(&t))` is **not** an identity: it returns
  `t - utc_offset_seconds`. On a UTC+10 host it returns `t + 36000`; on a UTC-8
  host it returns `t - 28800`.

**Rule:** never round-trip `mktime(gmtime(...))` to obtain "UTC". Use
`time(NULL)` directly. In `c-libp2p` (`e4b7bff`, first released in `v0.5.0`),
`os_utils_gmtime()` previously did exactly that round-trip (and raced
`gmtime`'s static `struct tm` across threads). On non-UTC hosts this caused
`core/null.c`'s `os_utils_gmtime() - last_comm_epoch > 180` idle check to
underflow (dropping live connections immediately) and `journal`'s ±300-second
clock-skew check to reject peers in other timezones.

## 3. Marzullo BFT time consensus

### 3.1 Samples and fault budget

Each peer `i` contributes an interval estimate:

`e_i = (d_i, a_i)`

where:

- `d_i` is the estimated offset `(peer_time - local_system_unix)` in seconds,
  extrapolated to the present using monotonic elapsed time since receipt:
  `d_i = (ts_i + age_i) - system_unix()`.
- `a_i >= 0` is the accuracy bound (base uncertainty plus sample age / network
  delay), so the honest peer's true offset lies in `[d_i - a_i, d_i + a_i]`.

To tolerate up to `f` Byzantine (arbitrary/lying) peers, a round requires at
least `n >= 2f + 1` fresh estimates. If fewer are available, the round is a
no-op (the clock coasts on its previous state and eventually turns `Unreliable`).

### 3.2 Consensus window (correct Marzullo bounds)

For each sample form the lower and upper bounds:

- `lower_i = d_i - a_i`
- `upper_i = d_i + a_i`

Sort `lowers` ascending and `uppers` ascending. At least `n - f` samples are
honest, so at most `f` intervals can lie entirely below the truth and at most
`f` can lie entirely above it. The tightest bounds guaranteed to bracket the
truth are:

- `m_min = lowers[n - 1 - f]` — the `(f+1)`-th **largest** lower bound
- `m_max = uppers[f]` — the `(f+1)`-th **smallest** upper bound

If `m_min <= m_max`, the window is non-empty and contains every value covered
by at least `n - f` intervals (including the true offset when at least `n - f`
honest intervals bracket it). The target offset is the midpoint:

`offset = (m_min + m_max) / 2`

If `m_min > m_max`, the window has collapsed: the node marks the clock
`Unreliable("Byzantine Error")` and gossips a partition alert.

> **Documentation bug found in `gnostr-pool`:** `gnostr-pool/docs/BFT_TIME.md`
> §3.2 writes `m_min = sorted(d_over)[f]` and `m_max = sorted(d_under)[n - 1 - f]`.
> Those formulas swap the upper and lower bounds and produce an empty window
> even for perfectly agreeing peers whenever `a_i > 0` (always for `n = 2f + 1`).
> `gnostr-pool/src/bft_time.rs:16-24,178-179` already notes this and implements
> the correct `lowers[n - 1 - f]` / `uppers[f]` rule above.

### 3.3 Logical clock, clamped slew, and strict monotonicity

The logical clock advances from a `(base_unix, base_instant)` anchor using
monotonic elapsed time (`Instant` / `CLOCK_MONOTONIC`), never raw wall time:

`current = base_unix + elapsed_monotonic * slew_rate`

- After each successful sync, `base_unix` is set to the current logical time and
  `slew_rate` is set to `1.0 + clamp(offset / T_conv, -0.005, +0.005)` (with
  `T_conv = 30s` and `MAX_SLEW_DEVIATION = 0.5%`). The clock **slews** toward
  the consensus offset; it never steps backward.
- Every emission is ratcheted: if `current <= last_emitted`, emit
  `last_emitted + 1µs`. This guarantees strictly increasing local timestamps
  even across backward wall-clock steps or hostile sync inputs. The 1µs ratchet
  is a floor, not a driver: at 1 call/second the ±0.5% slew corrects up to 5ms/s,
  roughly 5000× faster than the ratchet.
- If no sync succeeds for `STALE_AFTER` (300s), the clock turns `Unreliable`.

### 3.4 Checkpointing caveat

`gnostr-pool/src/bft_time.rs` persists `(adjustment_ns, slew_rate)` where
`adjustment_ns = (logical_now - system_unix()) * 1e9`. On restart it restores
`base_unix = system_unix() + adjustment_ns` without recording the wall-clock
time of the checkpoint. If the host's system clock was corrected (NTP step,
manual fix, or VM snapshot restore) while the process was down, restoring an
unanchored offset resurrects stale error and the monotonic ratchet preserves
it. Any C port must store the wall-clock anchor `(wall_unix_at_ckpt,
logical_at_ckpt)` and re-derive the offset against current `time(NULL)` (or
reset to `Init` when the host clock moved unexpectedly).

### 3.5 Timezone skew looks like a Byzantine attack

Because `d_i = (ts_i + age_i) - system_unix()` compares raw epoch values, a host
whose clock function injects its local UTC offset (for example a Sydney UTC+10
node running the old `mktime(gmtime())` bug) advertises a `+36000s` offset with
a sub-second accuracy bound `a_i`. Its interval does not overlap honest peers'
intervals, so `m_min > m_max` and the mesh reports `Byzantine Partition`.
Operational rule: **check host timezone/clock bugs before blaming Byzantine
peers when a window collapses across geographic regions.**

## 4. Operational verification

Host UTC sanity (epoch must match across machines regardless of `TZ`):

```bash
TZ=America/Los_Angeles date +%s; TZ=Australia/Sydney date +%s
```

c-ipfs regression gates covering clock and wire behavior:

```bash
make -C c-libp2p act-build ACT_QUIET=true
```

```bash
(cd c-libp2p/test && ./testit_libp2p test_os_utils_gmtime_utc)
```

```bash
(cd test && ./test_ipfs test_util_time_rfc3339_strict test_journal_handle_message_framing)
```

Multi-machine / multi-region gates (LAN Macs + Sydney droplet):

```bash
make test-all
```

```bash
bash test/scripts/test_multimachine_comms.sh
```

```bash
bash test/scripts/test_git_remote_ipfs_mm.sh
```

```bash
bash test/scripts/test_ipfswatch_topic_mm.sh
```

## References

1. Marzullo, K. "Maintaining the Time in a Distributed System: An Example of a
   Loosely-Coupled Distributed Service." PhD thesis, Stanford University, 1984.
2. Attiya, H., Herzberg, A., and Rajsbaum, S. "Optimal Clock Synchronization
   Under Different Delay Assumptions." PODC 1993.
3. Castro, M. and Liskov, B. "Practical Byzantine Fault Tolerance." OSDI 1999.
4. Bitcoin Core: `GetMedianTimePast`, `MAX_FUTURE_BLOCK_TIME`,
   `DEFAULT_MAX_TIME_ADJUSTMENT`.
5. `gnostr-pool`: `src/bft_time.rs`, `src/time_sync.rs`, `docs/BFT_TIME.md`,
   `spec/lean/GnostrBftTime.lean`.
