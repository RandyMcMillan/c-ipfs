#include <dirent.h>
#include <stdio.h>
#include <string.h>

#include "ipfs/flatfs/flatfs.h"

int test_flatfs_get_directory() {
	char* datastore_directory = "./tmp/";
	char* proposed_filename = "/ABC123XYZ";
	size_t results_len = 256;
	char results[results_len];

	// buffer too small
	int retVal = ipfs_flatfs_get_directory(datastore_directory, proposed_filename, results, 21);
	if (retVal != 0)
		return 0;

	// buffer just right
	retVal = ipfs_flatfs_get_directory(datastore_directory, proposed_filename, results, 23);
	if (retVal == 0)
		return 0;
	if (strcmp(results, "./tmp/ABC123XYZ_______") != 0)
		return 0;

	// name too long
	proposed_filename = "12345678901234567";
	retVal = ipfs_flatfs_get_directory(datastore_directory, proposed_filename, results, 23);
	if (retVal == 0)
		return 0;
	if (strcmp(results, "./tmp/1234567890123456") != 0)
		return 0;

	return 1;
}

int test_flatfs_get_filename() {
	char* proposed_filename = "/ABC123XYZ";
	size_t results_len = 256;
	char results[results_len];

	// buffer too small
	int retVal = ipfs_flatfs_get_filename(proposed_filename, results, 14);
	if (retVal != 0)
		return 0;

	// buffer just right
	retVal = ipfs_flatfs_get_filename(proposed_filename, results, 15);
	if (retVal == 0)
		return 0;
	if (strcmp(results, "ABC123XYZ.data") != 0)
		return 0;

	return 1;

}

int test_flatfs_get_full_filename() {
	char* datastore_directory = "./tmp/";
	char* proposed_filename = "/ABC123XYZ";
	size_t results_len = 256;
	char results[results_len];

	// buffer too small
	int retVal = ipfs_flatfs_get_full_filename(datastore_directory, proposed_filename, results, 21);
	if (retVal != 0)
		return 0;

	// buffer just right
	retVal = ipfs_flatfs_get_full_filename(datastore_directory, proposed_filename, results, 50);
	if (retVal == 0)
		return 0;
	if (strcmp(results, "./tmp/ABC123XYZ_______/ABC123XYZ.data") != 0)
		return 0;

	// name too long
	proposed_filename = "12345678901234567";
	retVal = ipfs_flatfs_get_full_filename(datastore_directory, proposed_filename, results, 50);
	if (retVal == 0)
		return 0;
	if (strcmp(results, "./tmp/1234567890123456/12345678901234567.data") != 0)
		return 0;

	return 1;
}

int test_flatfs_put_and_verify(void) {
	const char* root = "./tmp/flatfs_put_test";
	const char* key = "QmFlatFsPutKey0123456789";
	char full[512];
	unsigned char payload[4096];
	for (size_t i = 0; i < sizeof(payload); i++)
		payload[i] = (unsigned char)(i * 31 + 7);

	const size_t sizes[] = { 0, 1, 4096 };
	for (size_t t = 0; t < sizeof(sizes) / sizeof(sizes[0]); t++) {
		size_t n = sizes[t];
		if (!ipfs_flatfs_put(root, key, n > 0 ? payload : NULL, n)) {
			fprintf(stderr, "flatfs_put failed for size %zu\n", n);
			return 0;
		}
		if (!ipfs_flatfs_get_full_filename(root, key, full, sizeof(full)))
			return 0;
		FILE* f = fopen(full, "rb");
		if (f == NULL)
			return 0;
		unsigned char readback[4096];
		size_t got = fread(readback, 1, sizeof(readback), f);
		int extra = fgetc(f);
		fclose(f);
		if (got != n || extra != EOF)
			return 0;
		if (n > 0 && memcmp(readback, payload, n) != 0)
			return 0;
	}

	/* leave no .tmp files behind */
	char dir[512];
	if (!ipfs_flatfs_get_directory(root, key, dir, sizeof(dir)))
		return 0;
	DIR* d = opendir(dir);
	if (d == NULL)
		return 0;
	struct dirent* ent;
	int ok = 1;
	while ((ent = readdir(d)) != NULL) {
		const char* dot = strrchr(ent->d_name, '.');
		if (dot != NULL && strcmp(dot, ".tmp") == 0)
			ok = 0;
	}
	closedir(d);
	return ok;
}
