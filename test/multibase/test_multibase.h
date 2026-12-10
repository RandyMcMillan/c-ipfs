#pragma once

#include <stdio.h>
#include <string.h>

#include "ipfs/multibase/multibase.h"

int test_multibase_roundtrip_and_bounds(void) {
	static const unsigned char payload[] = { 0x00, 0x12, 0x20, 0xAB, 0xCD, 0x00, 0xFF };
	const char bases[] = { MULTIBASE_BASE58_BTC, MULTIBASE_BASE32, MULTIBASE_BASE16 };

	for (size_t b = 0; b < sizeof(bases); b++) {
		char enc[128];
		size_t enc_len = sizeof(enc);
		if (!multibase_encode(bases[b], payload, sizeof(payload), (unsigned char*)enc, sizeof(enc), &enc_len))
			return 0;
		if (enc[0] != bases[b] || enc_len < 2)
			return 0;

		unsigned char dec[64];
		size_t dec_len = sizeof(dec);
		if (!multibase_decode((const unsigned char*)enc, enc_len - 1, dec, sizeof(dec), &dec_len))
			return 0;
		if (dec_len != sizeof(payload) || memcmp(dec, payload, sizeof(payload)) != 0) {
			fprintf(stderr, "multibase roundtrip mismatch for base '%c'\n", bases[b]);
			return 0;
		}

		if (multibase_encode_size(bases[b], payload, sizeof(payload)) <= 0)
			return 0;
		if (multibase_decode_size(bases[b], (const unsigned char*)enc, enc_len - 1) <= 0)
			return 0;
	}

	/* High-bit prefix must be rejected cleanly */
	const unsigned char bad_prefix[] = { 0xFF, 'a', 'b' };
	unsigned char out[16];
	size_t out_len = sizeof(out);
	if (multibase_decode(bad_prefix, sizeof(bad_prefix), out, sizeof(out), &out_len) != 0)
		return 0;

	/* Huge lengths must not narrow to a negative int */
	if (multibase_encode_size(MULTIBASE_BASE16, NULL, (size_t)1 << 40) != 0)
		return 0;
	if (multibase_decode_size(MULTIBASE_BASE32, NULL, (size_t)1 << 40) != 0)
		return 0;

	/* NULL argument guards */
	out_len = sizeof(out);
	if (multibase_encode(MULTIBASE_BASE58_BTC, NULL, 4, out, sizeof(out), &out_len) != 0)
		return 0;
	if (multibase_decode(NULL, 0, out, sizeof(out), &out_len) != 0)
		return 0;

	return 1;
}
