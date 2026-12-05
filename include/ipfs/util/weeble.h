#pragma once
/* The weeble/wobble freshness anchor (#53), a verbatim mirror of
 * gnostr-pool's weeble.rs (itself crediting asyncgit's weeble/wobble):
 * two pure functions of (logical time, height) that anyone can recompute
 * from public state.
 *
 *   weeble = floor(ts / height) — average seconds per unit: a slowly
 *       drifting cadence fingerprint that differs by orders of magnitude
 *       across chains, so an anchor stamped with it cannot collide across
 *       meshes or chain states.
 *   wobble = floor(ts % height) — cycles every second and wraps at each
 *       new height: a freshness token. A replayed claim's wobble no longer
 *       matches the current window, giving replay resistance without any
 *       new secret material.
 *
 * height is the claimant's own chain view (for us: the bitcoin cadence
 * height, #53 option E). 0 (chain unknown / pre-genesis) yields the 0
 * sentinel for both, matching the reference. */
double ipfs_weeble(double logical_ts, unsigned long long height);
double ipfs_wobble(double logical_ts, unsigned long long height);
