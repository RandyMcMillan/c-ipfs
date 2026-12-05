#pragma once

#include "ipfs/util/weeble.h"

/* Mirrors the gnostr-pool weeble.rs test battery — the C anchor must
 * agree with the Rust one bit-for-bit or cross-impl anchors diverge. */
int test_weeble_zero_height_sentinel() {
	if (ipfs_weeble(1796000000.0, 0) != 0.0)
		return 0;
	if (ipfs_wobble(1796000000.0, 0) != 0.0)
		return 0;
	return 1;
}

int test_weeble_is_floored_seconds_per_block() {
	/* 600_000_000 s over 1_000_000 blocks = 600 s/block exactly */
	if (ipfs_weeble(600000000.0, 1000000) != 600.0)
		return 0;
	/* mainnet-shaped values floor to ~600 */
	if (ipfs_weeble(600123456.7, 1000000) != 600.0)
		return 0;
	return 1;
}

int test_wobble_cycles_and_wraps_with_height() {
	if (ipfs_wobble(1000007.0, 100) != 7.0)
		return 0;
	/* one height later the window wraps: same clock, new height
	 * (1_000_007 = 101 * 9901 + 6) */
	if (ipfs_wobble(1000007.0, 101) != 6.0)
		return 0;
	/* wobble is always inside [0, height) */
	double w = ipfs_wobble(1796418900.0, 4418);
	if (!(w >= 0.0 && w < 4418.0))
		return 0;
	return 1;
}

int test_weeble_anchor_distinguishes_chain_states() {
	/* the same instant anchored on two chains never collides */
	double t = 1796418900.0;
	if (ipfs_weeble(t, 4418) == ipfs_weeble(t, 920000))
		return 0;
	if (ipfs_wobble(t, 4418) == ipfs_wobble(t, 920000))
		return 0;
	return 1;
}
