#include <ctype.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "ipfs/multibase/multibase.h"
#include "libp2p/crypto/encoding/base32.h"
#include "libp2p/crypto/encoding/base58.h"
#include "libp2p/crypto/encoding/base16.h"

static int multibase_encode_base32(const unsigned char* incoming, size_t incoming_length, unsigned char* results, size_t results_max_length, size_t* results_length) {
	size_t encoded_length = libp2p_crypto_encoding_base32_encode_size(incoming_length);
	unsigned char* encoded = (unsigned char*) malloc(encoded_length);
	if (encoded == NULL)
		return 0;

	if (!libp2p_crypto_encoding_base32_encode(incoming, incoming_length, encoded, &encoded_length)) {
		free(encoded);
		return 0;
	}

	while (encoded_length > 0 && encoded[encoded_length - 1] == '=') {
		encoded_length--;
	}

	if (encoded_length + 1 >= results_max_length) {
		free(encoded);
		return 0;
	}

	for (size_t i = 0; i < encoded_length; i++) {
		results[i] = (unsigned char) tolower((unsigned char)encoded[i]);
	}
	results[encoded_length] = '\0';
	*results_length = encoded_length + 1;
	free(encoded);
	return 1;
}

static int multibase_decode_base32(const unsigned char* incoming, size_t incoming_length, unsigned char* results, size_t results_max_length, size_t* results_length) {
	if (incoming_length < 1)
		return 0;

	size_t payload_length = incoming_length - 1;
	if (payload_length > SIZE_MAX - 8)
		return 0;
	size_t padded_length = ((payload_length + 7) / 8) * 8;
	unsigned char* encoded = (unsigned char*) malloc(padded_length + 1);
	if (encoded == NULL)
		return 0;

	for (size_t i = 0; i < payload_length; i++) {
		encoded[i] = (unsigned char) toupper((unsigned char)incoming[i + 1]);
	}
	for (size_t i = payload_length; i < padded_length; i++) {
		encoded[i] = '=';
	}
	encoded[padded_length] = '\0';

	size_t decoded_length = results_max_length;
	int retVal = libp2p_crypto_encoding_base32_decode(encoded, padded_length, results, &decoded_length);
	free(encoded);
	if (!retVal)
		return 0;

	*results_length = decoded_length;
	return 1;
}

/**
 * Encode data in multibase format.
 * @param base the format to use (i.e. MULTIBASE_BASE58_BTC)
 * @param incoming the data to encode
 * @param incoming_length the length of the data to encode
 * @param results where to put the results
 * @param results_max_length the size of the results buffer
 * @param results_length the size of the results after being encoded
 * @returns true(1) on success
 */
int multibase_encode(const char base, const unsigned char* incoming, size_t incoming_length, unsigned char* results, size_t results_max_length, size_t* results_length) {
	if (results == NULL || results_length == NULL || (incoming == NULL && incoming_length > 0) || results_max_length == 0)
		return 0;
	*results_length = results_max_length;
	int retVal = 0;

	switch (base) {
		case (MULTIBASE_BASE58_BTC):
			retVal = libp2p_crypto_encoding_base58_encode(incoming, incoming_length, &results, results_length);
			break;
		case (MULTIBASE_BASE32):
			retVal = multibase_encode_base32(incoming, incoming_length, results, results_max_length, results_length);
			break;
		case(MULTIBASE_BASE16):
			retVal = libp2p_crypto_encoding_base16_encode(incoming, incoming_length, results, results_length);
			/* base16_encode reports strlen (no NUL); base58/base32 include the
			 * NUL in *results_length, which multibase_decode relies on. */
			if (retVal)
				(*results_length)++;
			break;
		default: // unsupported format
			return 0;
	}
	// check to see if there was a problem
	if (retVal == 0)
		return 0;

	// we have the hash, now add the code to the first byte (if there is room)

	if (*results_length >= results_max_length) { // It could be equal, but should never be greater. But just in case.
		return 0; // buffer isn't big enough
	}

	memmove(&results[1], results, *results_length);
	results[0] = base;
	*results_length += 1;

	return 1;
}

/***
 * Calculates the size of the buffer neccessary to encode the incoming byte array
 * @param base the encoding to use
 * @param incoming the incoming array of bytes
 * @param incoming_length the length of the array in bytes
 * @returns the appropriate size of the buffer
 */
int multibase_encode_size(const char base, const unsigned char* incoming, size_t incoming_length) {
	(void)incoming;
	size_t sz;
	switch (base) {
	case (MULTIBASE_BASE58_BTC):
			sz = libp2p_crypto_encoding_base58_encode_size(incoming_length) + 1;
			break;
	case (MULTIBASE_BASE32):
			sz = libp2p_crypto_encoding_base32_encode_size(incoming_length) + 1;
			break;
	case (MULTIBASE_BASE16):
			sz = libp2p_crypto_encoding_base16_encode_size(incoming_length);
			break;
	default:
			return 0;
	}
	return sz > INT_MAX ? 0 : (int)sz;
}

/**
 * Decode data that was encoded in multibase format
 * @param incoming the data to decode
 * @param incoming_length the length of the data to decode
 * @param results where to put the results
 * @param results_max_length the size of the results buffer
 * @param results_length the size of the results after being encoded
 * @returns true(1) on success
 */
int multibase_decode(const unsigned char* incoming, size_t incoming_length, unsigned char* results, size_t results_max_length, size_t* results_length) {
	if (incoming == NULL || incoming_length == 0 || results == NULL || results_length == NULL)
		return 0;

	*results_length = results_max_length;
	int retVal = 0;

	const unsigned char base = incoming[0];
	if (base & 0x80)
		return 0;

	switch (base) {
		case (MULTIBASE_BASE58_BTC):
			retVal = libp2p_crypto_encoding_base58_decode(&incoming[1], incoming_length - 1, &results, results_length);
			break;
		case (MULTIBASE_BASE32):
			retVal = multibase_decode_base32(incoming, incoming_length, results, results_max_length, results_length);
			break;
		case(MULTIBASE_BASE16):
			retVal = libp2p_crypto_encoding_base16_decode(&incoming[1], incoming_length - 1, results, results_length);
			break;
		default: // unsupported format
			return 0;
	}
	// check to see if there was a problem
	if (retVal == 0)
		return 0;

	return 1;
}

/***
 * Calculates the size of the buffer neccessary to decode the incoming byte array
 * @param base the encoding to use
 * @param incoming the incoming array of bytes
 * @param incoming_length the length of the array in bytes
 * @returns the appropriate size of the buffer
 */
int multibase_decode_size(const char base, const unsigned char* incoming, size_t incoming_length) {
	(void)incoming;
	size_t payload_length = incoming_length > 0 ? incoming_length - 1 : 0;
	size_t sz;
	switch (base) {
	case (MULTIBASE_BASE58_BTC):
			sz = libp2p_crypto_encoding_base58_decode_size(payload_length) + 1;
			break;
	case (MULTIBASE_BASE32):
			sz = libp2p_crypto_encoding_base32_decode_size(payload_length);
			break;
	case (MULTIBASE_BASE16):
			sz = libp2p_crypto_encoding_base16_decode_size(payload_length);
			break;
	default:
			return 0;
	}
	return sz > INT_MAX ? 0 : (int)sz;
}
