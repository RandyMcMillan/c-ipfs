/**
 * Some code to help with the datastore / blockstore interface
 * NOTE: the datastore stores things under a multihash key
 */
#include <stdlib.h>
#include "libp2p/utils/logger.h"
#include "libp2p/crypto/encoding/base32.h"
#include "ipfs/datastore/ds_helper.h"
/**
 * Generate a base32 key based on the passed in binary_array (which is normally a multihash)
 * @param binary_array what to base the key on
 * @param array_length the size of the binary array
 * @param results where the key will be put
 * @param max_results_length the size of the results buffer
 * @param results_length the length of the generated key
 * @returns true(1) on success
 */
int ipfs_datastore_helper_ds_key_from_binary(const unsigned char* binary_array, size_t array_length,
                                             unsigned char* results, size_t max_results_length, size_t* results_length) {
	if (binary_array == NULL || results == NULL || results_length == NULL || array_length == 0)
		return 0;
	size_t encoded_length = libp2p_crypto_encoding_base32_encode_size(array_length);
	if (encoded_length > max_results_length) {
		*results_length = encoded_length;
		return 0;
	}

	*results_length = max_results_length;
	int retVal = libp2p_crypto_encoding_base32_encode(binary_array, array_length, results, results_length);
	if (retVal == 0) {
		*results_length = 0;
		return 0;
	}

	return 1;
}

/**
 * Generate a binary array (normally a multihash) based on the passed in datastore key
 * @param ds_key the base32 encoded key
 * @param key_length the length of the base32 "string"
 * @param binary_array where to put the decoded value
 * @param max_binary_array_length the memory size of binary_array
 * @param completed_binary_array_length the length of what was written to the binary_array
 * @returns true(1) on success
 */
int ipfs_datastore_helper_binary_from_ds_key(const unsigned char* ds_key, size_t key_length, unsigned char* binary_array,
                                             size_t max_binary_array_length, size_t* completed_binary_array_length) {
	if (ds_key == NULL || binary_array == NULL || completed_binary_array_length == NULL || key_length == 0)
		return 0;
	/* Exact decoded length for padded or unpadded RFC 4648 base32 (the
	 * generic decode_size helper overestimates padded tails by up to 9
	 * bytes, which rejected a 66-byte sha2-512 multihash in a 66-byte buf) */
	size_t rem = key_length % 8;
	if (rem == 1 || rem == 3 || rem == 6) {
		*completed_binary_array_length = 0;
		return 0;
	}
	size_t decoded_length = (key_length / 8) * 5 +
	                        (rem == 2 ? 1 : rem == 4 ? 2 :
	                                rem == 5         ? 3 :
	                                rem == 7         ? 4 :
	                                                   0);
	if (rem == 0 && key_length >= 8 && ds_key[key_length - 1] == '=') {
		size_t pad = 0;
		while (pad < 6 && ds_key[key_length - 1 - pad] == '=')
			pad++;
		size_t tail_bytes = (pad == 1) ? 4 : (pad == 3) ? 3 :
		                             (pad == 4)         ? 2 :
		                             (pad == 6)         ? 1 :
		                                                  0;
		if (tail_bytes == 0) {
			*completed_binary_array_length = 0;
			return 0;
		}
		decoded_length = decoded_length - 5 + tail_bytes;
	}
	if (decoded_length > max_binary_array_length) {
		*completed_binary_array_length = decoded_length;
		return 0;
	}

	*completed_binary_array_length = max_binary_array_length;
	int retVal = libp2p_crypto_encoding_base32_decode(ds_key, key_length, binary_array, completed_binary_array_length);
	if (retVal == 0) {
		*completed_binary_array_length = 0;
		return 0;
	}
	return 1;
}

/***
 * Add a record in the datastore based on a block
 * @param block the block
 * @param datastore the Datastore
 * @reutrns true(1) on success, false(0) otherwise
 */
int ipfs_datastore_helper_add_block_to_datastore(struct Block* block, struct Datastore* datastore) {
	if (block == NULL || block->cid == NULL || block->cid->hash == NULL || block->cid->hash_length == 0 || datastore == NULL)
		return 0;
	struct DatastoreRecord* rec = libp2p_datastore_record_new();
	if (rec == NULL)
		return 0;
	rec->key_size = block->cid->hash_length;
	rec->key = (uint8_t*)malloc(rec->key_size);
	if (rec->key == NULL) {
		libp2p_datastore_record_free(rec);
		return 0;
	}
	memcpy(rec->key, block->cid->hash, rec->key_size);
	rec->timestamp = 0;
	// convert the key to base32, and store it in the DatabaseRecord->value section
	size_t fs_key_length = libp2p_crypto_encoding_base32_encode_size(block->cid->hash_length);
	uint8_t* fs_key = malloc(fs_key_length);
	if (fs_key == NULL) {
		libp2p_datastore_record_free(rec);
		return 0;
	}
	if (!ipfs_datastore_helper_ds_key_from_binary(block->cid->hash, block->cid->hash_length, fs_key, fs_key_length, &fs_key_length)) {
		free(fs_key);
		libp2p_datastore_record_free(rec);
		return 0;
	}
	rec->value_size = fs_key_length;
	rec->value = malloc(rec->value_size);
	if (rec->value == NULL) {
		free(fs_key);
		libp2p_datastore_record_free(rec);
		return 0;
	}
	memcpy(rec->value, fs_key, rec->value_size);
	free(fs_key);
	int retVal = datastore->datastore_put(rec, datastore);
	libp2p_datastore_record_free(rec);
	return retVal;
}
