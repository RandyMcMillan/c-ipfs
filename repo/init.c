#include <dirent.h>
#include <sys/stat.h>
#include <stdio.h>
#include <string.h>

#include "libp2p/os/utils.h"
#include "ipfs/repo/config/config.h"
#include "ipfs/repo/fsrepo/fs_repo.h"

/**
 * The basic functions for initializing an IPFS repo
 */

static char config_dir_path[512];

/**
 * Get the correct repo home directory. This first looks at the
 * command line, then the IPFS_PATH environment variable,
 * then the user's home directory. This should come back with a
 * directory that contains a config file.
 * @param argc number of command line parameters
 * @param argv command line parameters
 * @returns the repo home directory
 */
char* ipfs_repo_get_home_directory(int argc, char** argv) {
	char *result = NULL;
	// first check the command line
	for(int i = 0; i < argc; i++) {
		if (strcmp(argv[i], "-c") == 0 || strcmp(argv[i], "--config") == 0) {
			if (i + 1 < argc) {
				result = argv[i+1];
				break;
			}
		}
	}
	if (result == NULL) { // we didn't pass it on the command line
		// check IPFS_PATH
		result = os_utils_getenv("IPFS_PATH");
	}
	if (result == NULL) { // not on command line nor environment var.
		// Default to ~/.c-ipfs: ~/.ipfs usually belongs to a kubo/IPFS
		// Desktop install (leveldb/flatfs) that c-ipfs cannot open, and
		// silently pointing there produced "Unable to open repository"
		// (or worse) on clean machines. Keep ~/.ipfs only when it is
		// provably a c-ipfs repo (config present, no kubo mount marker),
		// so existing c-ipfs homes keep working.
		result = os_utils_get_homedir();
		snprintf(config_dir_path, sizeof(config_dir_path), "%s/.ipfs", result);
		int use_legacy = 0;
		char probe[600];
		snprintf(probe, sizeof(probe), "%s/config", config_dir_path);
		FILE* f = fopen(probe, "rb");
		if (f != NULL) {
			char buf[4096];
			size_t n = fread(buf, 1, sizeof(buf) - 1, f);
			fclose(f);
			buf[n] = '\0';
			if (n > 0 && strstr(buf, "\"mount\"") == NULL && strstr(buf, "levelds") == NULL)
				use_legacy = 1;
		}
		if (!use_legacy)
			snprintf(config_dir_path, sizeof(config_dir_path), "%s/.c-ipfs", result);
		result = config_dir_path;
	}
	return result;
}

/**
 * Get the correct repo directory. Looks in all the appropriate places
 * for the ipfs directory.
 * @param argc number of command line arguments
 * @param argv command line arguments
 * @param repo_dir the results. This will point to the [IPFS_PATH]/.ipfs directory
 * @returns true(1) if the directory is there, false(0) if it is not.
 */
int ipfs_repo_get_directory(int argc, char** argv, char** repo_dir) {
	*repo_dir = ipfs_repo_get_home_directory(argc, argv);
	return os_utils_directory_exists(*repo_dir);
}

/**
 * Make an IPFS directory at the passed in path
 * @param path the path
 * @param swarm_port the port that the swarm will run on
 * @param bootstrap_peers a Vector of MultiAddress of fellow peers
 * @param peer_id the peer id generated
 * @returns true(1) on success, false(0) on failure
 */
int make_ipfs_repository(const char* path, int swarm_port, struct Libp2pVector* bootstrap_peers, char **peer_id, const char* config_import_file) {
	int retVal = 0;
	char currDirectory[1024];
	struct RepoConfig* repo_config = NULL;
	struct FSRepo* fs_repo = NULL;

	printf("initializing ipfs node at %s\n", path);
	// build a default repo config
	if (!ipfs_repo_config_new(&repo_config))
		goto exit;

	// Handle config file imports if provided
	char* config_str = NULL;
	if (config_import_file != NULL && strlen(config_import_file) > 0) {
		FILE* config_file = fopen(config_import_file, "r");
		if (config_file != NULL) {
			fseek(config_file, 0, SEEK_END);
			long fsize = ftell(config_file);
			fseek(config_file, 0, SEEK_SET);
			config_str = malloc(fsize + 1);
			if (config_str != NULL) {
				size_t read_bytes = fread(config_str, 1, fsize, config_file);
				config_str[read_bytes] = '\0';
			}
			fclose(config_file);
		}
	}

	printf("generating 2048-bit RSA keypair...");
	if (!ipfs_repo_config_init(repo_config, 2048, path, swarm_port, bootstrap_peers)) {
		fprintf(stderr, "Unable to initialize repository at %s\n", path);
		goto exit;
	}

	// Overlay imported config values on top of defaults
	if (config_str != NULL) {
		if (!repo_config_merge_json(repo_config, config_str)) {
			fprintf(stderr, "Warning: failed to merge imported config from %s\n", config_import_file);
		}
		free(config_str);
		config_str = NULL;
	}
	printf("done\n");
	// now the fs_repo
	if (!ipfs_repo_fsrepo_new(path, repo_config, &fs_repo))
		goto exit;
	// this builds a new repo
	if (!ipfs_repo_fsrepo_init(fs_repo))
		goto exit;

	// give some results to the user
	printf("peer identity: %s\n", fs_repo->config->identity->peer->id);
	if (peer_id != NULL) {
		*peer_id = malloc(fs_repo->config->identity->peer->id_size + 1);
		if (*peer_id != NULL)
			strcpy(*peer_id, fs_repo->config->identity->peer->id);
	}

	// make sure the repository exists
	if (!os_utils_filepath_join(path, "config", currDirectory, 1024))
		goto exit;

	if (!os_utils_file_exists(currDirectory))
		goto exit;

	// cleanup
	retVal = 1;
	exit:
	if (fs_repo != NULL)
		ipfs_repo_fsrepo_free(fs_repo);

	return retVal;
}

/**
 * Initialize a repository
 * @param argc number of command line arguments
 * @param argv command line arguments
 * @returns true(1) on succes, false(0) otherwise
 */
int ipfs_repo_init(int argc, char** argv) {
	char* repo_directory = NULL;
	repo_directory = ipfs_repo_get_home_directory(argc, argv);
	if (repo_directory == NULL) {
		fprintf(stderr, "Error: cannot determine repo directory\n");
		return 0;
	}
	// reject only if already initialized and usable, not if directory merely exists
	if (fs_repo_is_initialized(repo_directory)) {
		struct FSRepo* test_repo = NULL;
		int usable = 0;
		if (ipfs_repo_fsrepo_new(repo_directory, NULL, &test_repo) && test_repo != NULL) {
			if (ipfs_repo_fsrepo_open(test_repo))
				usable = 1;
			ipfs_repo_fsrepo_free(test_repo);
		}
		if (usable) {
			fprintf(stderr, "Error: ipfs configuration file already exists below %s\n", repo_directory);
			return 0;
		}
		fprintf(stderr, "Warning: existing repository is corrupt or unusable; reinitializing.\\n");
	}
	// make the directory if it doesn't exist yet
	if (!os_utils_directory_exists(repo_directory) && !os_mkdir(repo_directory)) {
		return 0;
	}
	// look for optional config import file (first non-switch argument after init)
	const char* config_import = NULL;
	int found_init = 0;
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "init") == 0) {
			found_init = 1;
			continue;
		}
		if (found_init && argv[i][0] != '-') {
			config_import = argv[i];
			break;
		}
	}
	// make the repository
	return make_ipfs_repository(repo_directory, 4001, NULL, NULL, config_import);
}
