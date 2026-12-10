#pragma once

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ipfs/util/time.h"

int test_util_time_rfc3339_strict(void) {
	struct timespec ts;

	/* Canonical 30-char RFC3339Nano */
	if (ipfs_util_time_parse_RFC3339(&ts, "2026-12-10T21:04:09.123456789Z") != 0)
		return 0;
	if (ts.tv_nsec != 123456789L)
		return 0;
	char* formatted = ipfs_util_time_format_RFC3339(&ts);
	if (formatted == NULL)
		return 0;
	int roundtrip_ok = (strcmp(formatted, "2026-12-10T21:04:09.123456789Z") == 0);
	free(formatted);
	if (!roundtrip_ok)
		return 0;

	/* Legacy 35-char "…Z00:00" form still accepted */
	if (ipfs_util_time_parse_RFC3339(&ts, "2026-12-10T21:04:09.000000001Z00:00") != 0)
		return 0;
	if (ts.tv_nsec != 1L)
		return 0;

	/* Leap day valid in 2024, invalid in 2026 */
	if (ipfs_util_time_parse_RFC3339(&ts, "2024-02-29T00:00:00.000000000Z") != 0)
		return 0;
	if (ipfs_util_time_parse_RFC3339(&ts, "2026-02-29T00:00:00.000000000Z") == 0)
		return 0;

	/* Invalid field ranges and non-digit fractions must be rejected */
	const char* bad[] = {
	        "2026-13-01T00:00:00.000000000Z",
	        "2026-12-10T25:00:00.000000000Z",
	        "2026-12-10T00:60:00.000000000Z",
	        "2026-12-10T00:00:60.000000000Z",
	        "2026-12-10T00:00:00.12345678aZ",
	        "2026-12-10T00:00:00.-12345678Z",
	        "2026-12-10T00:00:00.123456789X",
	        "2026-12-10T00:00:00.123456789Z01:00",
	        "2026-12-10T00:00:00Z",
	};
	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		if (ipfs_util_time_parse_RFC3339(&ts, (char*)bad[i]) == 0) {
			fprintf(stderr, "accepted invalid RFC3339 timestamp: %s\n", bad[i]);
			return 0;
		}
	}

	if (ipfs_util_time_parse_RFC3339(NULL, "2026-12-10T21:04:09.123456789Z") == 0)
		return 0;
	return 1;
}
