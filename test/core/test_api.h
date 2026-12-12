#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <stdio.h>
#include <string.h>

#include "../test_helper.h"
#include "libp2p/utils/logger.h"
#include "ipfs/cmd/cli.h"
#include "ipfs/cmd/ipfs/id.h"
#include "ipfs/core/api.h"
#include "ipfs/core/client_api.h"
#include "ipfs/core/daemon.h"
#include "ipfs/core/http_request.h"
#include "ipfs/importer/exporter.h"
#include "ipfs/importer/importer.h"
#include "ipfs/merkledag/merkledag.h"
#include "ipfs/merkledag/node.h"
#include "ipfs/namesys/name.h"
#include "ipfs/pin/pin.h"

int test_core_api_startup_shutdown() {
	char* repo_path = "./tmp/ipfs_1";
	char* peer_id = NULL;
	int retVal = 0;
	pthread_t daemon_thread = 0;
	struct IpfsNode* client_node = NULL;

	//libp2p_logger_add_class("api");

	if (!drop_and_build_repository_without_bootstrap(repo_path, 4001, &peer_id))
		goto exit;

	// this should start the api
	pthread_create(&daemon_thread, NULL, test_daemon_start, repo_path);
	sleep(3);

	// make a client to the api
	if (!ipfs_node_offline_new(repo_path, &client_node)) {
		goto exit;
	}

	// test to see if it is working
	if (client_node->mode != MODE_API_AVAILABLE) {
		libp2p_logger_error("test_api", "API Not available.\n");
		goto exit;
	}

	retVal = 1;
// cleanup
exit:
	ipfs_daemon_stop();
	pthread_join(daemon_thread, NULL);
	if (peer_id != NULL)
		free(peer_id);

	return retVal;
}

/***
 * api_stop() must close the listening socket. On macOS shutdown() alone
 * leaves it in LISTEN, so later API probes block on the full backlog.
 */
int test_core_api_stop_closes_listener() {
	char* repo_path = "./tmp/ipfs_api_stop";
	char* peer_id = NULL;
	struct IpfsNode* node = NULL;
	int retVal = 0;

	if (!drop_and_build_repository_without_bootstrap(repo_path, 4001, &peer_id))
		goto exit;
	if (!ipfs_node_offline_new(repo_path, &node))
		goto exit;

	// non-default port so a running local daemon on 5001 cannot interfere
	char api_addr[64];
	snprintf(api_addr, sizeof(api_addr), "/ip4/127.0.0.1/tcp/%d", 40000 + (int)(getpid() % 20000));
	free(node->repo->config->addresses->api);
	node->repo->config->addresses->api = strdup(api_addr);
	if (!api_start(node, 10, 5)) {
		fprintf(stderr, "api_start failed\n");
		goto exit;
	}
	int listen_fd = node->api_context->socket;
	fprintf(stderr, "API listening on fd %d port %d\n", listen_fd, node->api_context->port);

	api_stop(node);

	errno = 0;
	if (fcntl(listen_fd, F_GETFD) != -1 || errno != EBADF) {
		fprintf(stderr, "api_stop left listening fd %d open\n", listen_fd);
		goto exit;
	}

	retVal = 1;
exit:
	if (node != NULL)
		ipfs_node_free(node);
	if (peer_id != NULL)
		free(peer_id);
	return retVal;
}

/***
 * Attempt to get a file over the "network" using the api
 */
int test_core_api_object_cat() {
	int retVal = 0;
	pthread_t daemon_thread1;
	pthread_t daemon_thread2;
	int thread_started1 = 0;
	int thread_started2 = 0;
	char* ipfs_path1 = "./tmp/ipfs_1";
	char* config_file1 = "config.test1.wo_journal";
	char* ipfs_path2 = "./tmp/ipfs_2";
	char* config_file2 = "config.test2.wo_journal";
	struct FSRepo* fs_repo = NULL;
	char hash[256] = "";
	char* args[] = {"ipfs", "--config", ipfs_path2, "cat", hash};
	struct CliArguments* arguments = NULL;

	// logging
	libp2p_logger_add_class("test_api");
	libp2p_logger_add_class("journal");
	libp2p_logger_add_class("daemon");
	libp2p_logger_add_class("online");
	libp2p_logger_add_class("peer");
	libp2p_logger_add_class("null");
	libp2p_logger_add_class("replication");
	libp2p_logger_add_class("fs_repo");
	libp2p_logger_add_class("lmdb_journalstore");
	libp2p_logger_add_class("lmdb_datastore");
	libp2p_logger_add_class("secio");
	libp2p_logger_add_class("socket");
	libp2p_logger_add_class("protocol");
	libp2p_logger_add_class("dht_protocol");
	libp2p_logger_add_class("resolver");
	libp2p_logger_add_class("unixfs");
	libp2p_logger_add_class("bitswap_engine");
	libp2p_logger_add_class("bitswap_network");
	libp2p_logger_add_class("exporter");

	// build 2 repos
	if (!drop_build_open_repo(ipfs_path1, &fs_repo, config_file1)) {
		ipfs_repo_fsrepo_free(fs_repo);
		libp2p_logger_error("test_api", "Unable to drop and build repository at %s\n", ipfs_path1);
		goto exit;
	}
	libp2p_logger_debug("test_api", "Changed the server id to %s.\n", fs_repo->config->identity->peer->id);
	ipfs_repo_fsrepo_free(fs_repo);
	if (!drop_build_open_repo(ipfs_path2, &fs_repo, config_file2)) {
		ipfs_repo_fsrepo_free(fs_repo);
		libp2p_logger_error("test_api", "Unable to drop and build repository at %s\n", ipfs_path2);
		goto exit;
	}
	libp2p_logger_debug("test_api", "Changed the server id to %s.\n", fs_repo->config->identity->peer->id);
	ipfs_repo_fsrepo_free(fs_repo);

	// add a file to the first repo
	uint8_t* bytes = (unsigned char*)"hello, world!\n";
	char* filename = "./tmp/test1.txt";
	create_file(filename, bytes, strlen((char*)bytes));
	struct HashtableNode* node;
	size_t bytes_written;
	struct IpfsNode* local_node = NULL;
	ipfs_node_offline_new(ipfs_path1, &local_node);
	ipfs_import_file(NULL, filename, &node, local_node, &bytes_written, 0);
	memset(hash, 0, 256);
	ipfs_cid_hash_to_base58(node->hash, node->hash_size, (unsigned char*)hash, 256);
	libp2p_logger_debug("test_api", "Inserted file with hash %s.\n", hash);
	ipfs_node_free(local_node);
	ipfs_hashtable_node_free(node);

	libp2p_logger_debug("test_api", "*** Firing up daemons ***\n");
	pthread_create(&daemon_thread1, NULL, test_daemon_start, (void*)ipfs_path1);
	thread_started1 = 1;
	sleep(3);
	pthread_create(&daemon_thread2, NULL, test_daemon_start, (void*)ipfs_path2);
	thread_started2 = 1;

	sleep(3);

	// use a client to ask for the file on server 1
	arguments = cli_arguments_new(5, args);
	if (ipfs_exporter_object_cat(arguments, stdout) == 0) {
		libp2p_logger_error("test_api", "ipfs_exporter_object_cat returned false.\n");
		goto exit;
	}

	retVal = 1;
exit:
	ipfs_daemon_stop();
	if (thread_started1)
		pthread_join(daemon_thread1, NULL);
	if (thread_started2)
		pthread_join(daemon_thread2, NULL);
	cli_arguments_free(arguments);
	return retVal;
}

/***
 * Attempt to get a binary file over the api
 */
int test_core_api_object_cat_binary() {
	int retVal = 0;
	pthread_t daemon_thread1;
	int thread_started1 = 0;
	char* ipfs_path1 = "./tmp/ipfs_1";
	char* config_file1 = "config.test1.wo_journal";
	struct FSRepo* fs_repo = NULL;
	char hash[256] = "";
	char* args[] = {"ipfs", "--config", ipfs_path1, "cat", hash};
	struct CliArguments* arguments = NULL;

	// logging
	libp2p_logger_add_class("test_api");
	libp2p_logger_add_class("journal");
	libp2p_logger_add_class("daemon");
	libp2p_logger_add_class("online");
	libp2p_logger_add_class("peer");
	libp2p_logger_add_class("null");
	libp2p_logger_add_class("replication");
	libp2p_logger_add_class("fs_repo");
	libp2p_logger_add_class("lmdb_journalstore");
	libp2p_logger_add_class("lmdb_datastore");
	libp2p_logger_add_class("secio");
	libp2p_logger_add_class("socket");
	libp2p_logger_add_class("protocol");
	libp2p_logger_add_class("dht_protocol");
	libp2p_logger_add_class("resolver");
	libp2p_logger_add_class("unixfs");
	libp2p_logger_add_class("bitswap_engine");
	libp2p_logger_add_class("bitswap_network");
	libp2p_logger_add_class("exporter");
	libp2p_logger_add_class("api");

	// build repo
	if (!drop_build_open_repo(ipfs_path1, &fs_repo, config_file1)) {
		ipfs_repo_fsrepo_free(fs_repo);
		libp2p_logger_error("test_api", "Unable to drop and build repository at %s\n", ipfs_path1);
		goto exit;
	}
	libp2p_logger_debug("test_api", "Changed the server id to %s.\n", fs_repo->config->identity->peer->id);
	ipfs_repo_fsrepo_free(fs_repo);

	// add a file to the repo
	uint8_t bytes[256];
	for (int i = 0; i < 256; i++)
		bytes[i] = i;
	char* filename = "test1.txt";
	create_file(filename, bytes, 256);
	struct HashtableNode* node;
	size_t bytes_written;
	struct IpfsNode* local_node = NULL;
	ipfs_node_offline_new(ipfs_path1, &local_node);
	ipfs_import_file(NULL, filename, &node, local_node, &bytes_written, 0);
	memset(hash, 0, 256);
	ipfs_cid_hash_to_base58(node->hash, node->hash_size, (unsigned char*)hash, 256);
	libp2p_logger_debug("test_api", "Inserted file with hash %s.\n", hash);
	ipfs_node_free(local_node);
	ipfs_hashtable_node_free(node);

	libp2p_logger_debug("test_api", "*** Firing up daemons ***\n");
	pthread_create(&daemon_thread1, NULL, test_daemon_start, (void*)ipfs_path1);
	thread_started1 = 1;
	sleep(3);

	// use a client to ask for the file
	arguments = cli_arguments_new(5, args);
	if (ipfs_exporter_object_cat(arguments, stdout) == 0) {
		libp2p_logger_error("test_api", "ipfs_exporter_object_cat returned false.\n");
		goto exit;
	}

	retVal = 1;
exit:
	ipfs_daemon_stop();
	if (thread_started1)
		pthread_join(daemon_thread1, NULL);
	cli_arguments_free(arguments);
	return retVal;
}

/***
 * Attempt to get a large (>256K) binary file over the api
 */
int test_core_api_object_cat_large_binary() {
	int retVal = 0;
	pthread_t daemon_thread1;
	int thread_started1 = 0;
	char* ipfs_path1 = "./tmp/ipfs_1";
	char* config_file1 = "config.test1.wo_journal";
	struct FSRepo* fs_repo = NULL;
	char hash[256] = "";
	char* args[] = {"ipfs", "--config", ipfs_path1, "cat", hash};
	struct CliArguments* arguments = NULL;

	// logging
	libp2p_logger_add_class("test_api");
	libp2p_logger_add_class("journal");
	libp2p_logger_add_class("daemon");
	libp2p_logger_add_class("online");
	libp2p_logger_add_class("peer");
	libp2p_logger_add_class("null");
	libp2p_logger_add_class("replication");
	libp2p_logger_add_class("fs_repo");
	libp2p_logger_add_class("lmdb_journalstore");
	libp2p_logger_add_class("lmdb_datastore");
	libp2p_logger_add_class("secio");
	libp2p_logger_add_class("socket");
	libp2p_logger_add_class("protocol");
	libp2p_logger_add_class("dht_protocol");
	libp2p_logger_add_class("resolver");
	libp2p_logger_add_class("unixfs");
	libp2p_logger_add_class("bitswap_engine");
	libp2p_logger_add_class("bitswap_network");
	libp2p_logger_add_class("exporter");
	libp2p_logger_add_class("api");

	// build repo
	if (!drop_build_open_repo(ipfs_path1, &fs_repo, config_file1)) {
		ipfs_repo_fsrepo_free(fs_repo);
		libp2p_logger_error("test_api", "Unable to drop and build repository at %s\n", ipfs_path1);
		goto exit;
	}
	libp2p_logger_debug("test_api", "Changed the server id to %s.\n", fs_repo->config->identity->peer->id);
	ipfs_repo_fsrepo_free(fs_repo);

	// add a file to the repo
	uint8_t bytes[300000];
	for (int i = 0; i < 300000; i++)
		bytes[i] = i % 255;
	char* filename = "test1.txt";
	create_file(filename, bytes, 300000);
	struct HashtableNode* node;
	size_t bytes_written;
	struct IpfsNode* local_node = NULL;
	ipfs_node_offline_new(ipfs_path1, &local_node);
	ipfs_import_file(NULL, filename, &node, local_node, &bytes_written, 0);
	memset(hash, 0, 256);
	ipfs_cid_hash_to_base58(node->hash, node->hash_size, (unsigned char*)hash, 256);
	libp2p_logger_debug("test_api", "Inserted file with hash %s.\n", hash);
	ipfs_node_free(local_node);
	ipfs_hashtable_node_free(node);

	libp2p_logger_debug("test_api", "*** Firing up daemons ***\n");
	pthread_create(&daemon_thread1, NULL, test_daemon_start, (void*)ipfs_path1);
	thread_started1 = 1;
	sleep(3);

	// use a client to ask for the file
	arguments = cli_arguments_new(5, args);
	char* filename2 = "test2.txt";
	unlink(filename2);
	FILE* fd = fopen(filename2, "w");
	if (ipfs_exporter_object_cat(arguments, fd) == 0) {
		libp2p_logger_error("test_api", "ipfs_exporter_object_cat returned false.\n");
		fclose(fd);
		goto exit;
	}
	fclose(fd);

	retVal = 1;
exit:
	ipfs_daemon_stop();
	if (thread_started1)
		pthread_join(daemon_thread1, NULL);
	cli_arguments_free(arguments);
	return retVal;
}


int test_core_api_name_resolve() {
	int retVal = 0;
	pthread_t daemon_thread1;
	pthread_t daemon_thread2;
	int thread_started1 = 0;
	int thread_started2 = 0;
	char* ipfs_path1 = "./tmp/ipfs_1";
	char* config_file1 = "config.test1.wo_journal";
	char* ipfs_path2 = "./tmp/ipfs_2";
	char* config_file2 = "config.test2.wo_journal";
	struct FSRepo* fs_repo = NULL;
	char hash[256] = "";
	char peer_id1[256] = "";
	char* publish_args[] = {"ipfs", "--config", ipfs_path1, "name", "publish", hash};
	char* resolve_args[] = {"ipfs", "--config", ipfs_path2, "name", "resolve", peer_id1};
	struct CliArguments* args = NULL;

	//libp2p_logger_add_class("api");

	// build 2 repos... repo 1
	if (!drop_build_open_repo(ipfs_path1, &fs_repo, config_file1)) {
		ipfs_repo_fsrepo_free(fs_repo);
		libp2p_logger_error("test_api", "Unable to drop and build repository at %s\n", ipfs_path1);
		goto exit;
	}
	sprintf(peer_id1, "/ipns/%s", fs_repo->config->identity->peer->id);
	ipfs_repo_fsrepo_free(fs_repo);
	// build 2 repos... repo 2
	if (!drop_build_open_repo(ipfs_path2, &fs_repo, config_file2)) {
		ipfs_repo_fsrepo_free(fs_repo);
		libp2p_logger_error("test_api", "Unable to drop and build repository at %s\n", ipfs_path2);
		goto exit;
	}
	libp2p_logger_debug("test_api", "Changed the server id to %s.\n", fs_repo->config->identity->peer->id);
	ipfs_repo_fsrepo_free(fs_repo);

	// add a file to the first repo
	uint8_t* bytes = (unsigned char*)"hello, world!\n";
	char* filename = "test1.txt";
	create_file(filename, bytes, strlen((char*)bytes));
	struct HashtableNode* node;
	size_t bytes_written;
	struct IpfsNode* local_node = NULL;
	ipfs_node_offline_new(ipfs_path1, &local_node);
	ipfs_import_file(NULL, filename, &node, local_node, &bytes_written, 0);
	memset(hash, 0, 256);
	ipfs_cid_hash_to_base58(node->hash, node->hash_size, (unsigned char*)hash, 256);
	ipfs_node_free(local_node);
	ipfs_hashtable_node_free(node);

	libp2p_logger_debug("test_api", "*** Firing up daemons ***\n");
	pthread_create(&daemon_thread1, NULL, test_daemon_start, (void*)ipfs_path1);
	thread_started1 = 1;
	sleep(5);
	pthread_create(&daemon_thread2, NULL, test_daemon_start, (void*)ipfs_path2);
	thread_started2 = 1;
	sleep(10);

	// publish name on server 1
	args = cli_arguments_new(6, publish_args);
	ipfs_name(args);
	cli_arguments_free(args);
	args = NULL;

	sleep(3);

	// use a client of server2 to to ask for the "name resolve" on server 1
	args = cli_arguments_new(6, resolve_args);
	if (ipfs_name(args) == 0) {
		goto exit;
	}

	sleep(5);

	retVal = 1;
exit:
	cli_arguments_free(args);
	ipfs_daemon_stop();
	if (thread_started1)
		pthread_join(daemon_thread1, NULL);
	if (thread_started2)
		pthread_join(daemon_thread2, NULL);
	return retVal;
}

/**
 * Like test_core_api_name_resolve, but split into 2 pieces
 */
int test_core_api_name_resolve_1() {
	int retVal = 0;
	pthread_t daemon_thread1;
	int thread_started1 = 0;
	char* ipfs_path1 = "./tmp/ipfs_1";
	char* config_file1 = "config.test1.wo_journal";
	struct FSRepo* fs_repo = NULL;
	char hash[256] = "";
	char peer_id1[256] = "";
	struct CliArguments* args = NULL;

	libp2p_logger_add_class("api");
	libp2p_logger_add_class("test_api");
	libp2p_logger_add_class("protocol");

	// repo 1
	if (!drop_build_open_repo(ipfs_path1, &fs_repo, config_file1)) {
		ipfs_repo_fsrepo_free(fs_repo);
		libp2p_logger_error("test_api", "Unable to drop and build repository at %s\n", ipfs_path1);
		goto exit;
	}
	sprintf(peer_id1, "/ipns/%s", fs_repo->config->identity->peer->id);
	ipfs_repo_fsrepo_free(fs_repo);

	// add a file to the first repo
	uint8_t* bytes = (unsigned char*)"hello, world!\n";
	char* filename = "test1.txt";
	create_file(filename, bytes, strlen((char*)bytes));
	struct HashtableNode* node;
	size_t bytes_written;
	struct IpfsNode* local_node = NULL;
	ipfs_node_offline_new(ipfs_path1, &local_node);
	ipfs_import_file(NULL, filename, &node, local_node, &bytes_written, 0);
	memset(hash, 0, 256);
	ipfs_cid_hash_to_base58(node->hash, node->hash_size, (unsigned char*)hash, 256);
	libp2p_logger_debug("test_api", "The hash is %s.\n", hash);
	ipfs_node_free(local_node);
	ipfs_hashtable_node_free(node);

	libp2p_logger_debug("test_api", "*** Firing up daemon ***\n");
	pthread_create(&daemon_thread1, NULL, test_daemon_start, (void*)ipfs_path1);
	thread_started1 = 1;


	sleep(45);

	retVal = 1;
exit:
	cli_arguments_free(args);
	ipfs_daemon_stop();
	if (thread_started1)
		pthread_join(daemon_thread1, NULL);
	return retVal;
}

/***
 * This should already be running before you run test_core_api_name_resolve_2
 */
int test_core_api_name_resolve_2() {
	int retVal = 0;
	pthread_t daemon_thread2;
	int thread_started2 = 0;
	char* ipfs_path2 = "./tmp/ipfs_2";
	char* config_file2 = "config.test2.wo_journal";
	struct FSRepo* fs_repo = NULL;
	char peer_id1[256] = "/ipns/QmZVoAZGFfinB7MQQiDzB84kWaDPQ95GLuXdemJFM2r9b4";
	char* resolve_args[] = {"ipfs", "--config", ipfs_path2, "name", "resolve", peer_id1};
	struct CliArguments* args = NULL;

	libp2p_logger_add_class("test_api");
	libp2p_logger_add_class("api");
	libp2p_logger_add_class("bitswap_engine");
	libp2p_logger_add_class("dht_protocol");

	// build 2 repos... repo 2
	if (!drop_build_open_repo(ipfs_path2, &fs_repo, config_file2)) {
		ipfs_repo_fsrepo_free(fs_repo);
		libp2p_logger_error("test_api", "Unable to drop and build repository at %s\n", ipfs_path2);
		goto exit;
	}
	libp2p_logger_debug("test_api", "Changed the server id to %s.\n", fs_repo->config->identity->peer->id);
	ipfs_repo_fsrepo_free(fs_repo);

	libp2p_logger_debug("test_api", "*** Firing up daemon ***\n");
	pthread_create(&daemon_thread2, NULL, test_daemon_start, (void*)ipfs_path2);
	thread_started2 = 1;

	libp2p_logger_debug("test_api", "Waiting 45 secs...\n");
	sleep(45);
	libp2p_logger_debug("test_api", "Wait is over\n");

	// use a client of server2 to to ask for the "name resolve" on server 1
	args = cli_arguments_new(6, resolve_args);
	if (ipfs_name(args) == 0) {
		goto exit;
	}

	retVal = 1;
exit:
	cli_arguments_free(args);
	ipfs_daemon_stop();
	if (thread_started2)
		pthread_join(daemon_thread2, NULL);
	return retVal;
}

// publish a name to server 1
int test_core_api_name_resolve_3() {
	char* hash = "QmcbMZW8hcd46AfUsJUxQYTanHYDpeUq3pBuX5nihPEKD9";
	char* publish_args[] = {"ipfs", "--config", "./tmp/ipfs_1", "name", "publish", hash};
	struct CliArguments* args = NULL;

	libp2p_logger_add_class("api");
	libp2p_logger_add_class("test_api");
	libp2p_logger_add_class("http_request");

	// publish name on server 1
	args = cli_arguments_new(6, publish_args);
	int retVal = ipfs_name(args);
	cli_arguments_free(args);
	args = NULL;
	return retVal;
}

/**
 * Regression: name/resolve sized its JSON buffer from the input path + peer id,
 * then sprintf'd the RESOLVED path — a short /ipns/<id> resolving to a long
 * /ipfs/<cid>/<subpath> overflowed the heap buffer.
 */
int test_core_http_name_resolve_long_path(void) {
	const char* ipfs_path = "./tmp/test_http_name_resolve_long";
	char* peer_id = NULL;
	if (!drop_and_build_repository_without_bootstrap(ipfs_path, 0, &peer_id))
		return 0;
	free(peer_id);
	struct IpfsNode* local_node = NULL;
	if (!ipfs_node_offline_new(ipfs_path, &local_node))
		return 0;

	char long_target[512];
	snprintf(long_target, sizeof(long_target),
	         "/ipfs/QmcbMZW8hcd46AfUsJUxQYTanHYDpeUq3pBuX5nihPEKD9/");
	for (size_t i = strlen(long_target); i < sizeof(long_target) - 1; i++)
		long_target[i] = 'a' + (i % 26);
	long_target[sizeof(long_target) - 1] = '\0';

	int ok = 0;
	struct HttpRequest* pub_req = ipfs_core_http_request_new();
	struct HttpResponse* pub_resp = NULL;
	struct HttpRequest* res_req = ipfs_core_http_request_new();
	struct HttpResponse* res_resp = NULL;
	if (!pub_req || !res_req)
		goto exit;
	pub_req->command = "name";
	pub_req->sub_command = "publish";
	libp2p_utils_vector_add(pub_req->arguments, long_target);
	if (!ipfs_core_http_process_name(local_node, pub_req, &pub_resp))
		goto exit;

	char name_arg[160];
	snprintf(name_arg, sizeof(name_arg), "/ipns/%s", local_node->identity->peer->id);
	res_req->command = "name";
	res_req->sub_command = "resolve";
	libp2p_utils_vector_add(res_req->arguments, name_arg);
	if (!ipfs_core_http_process_name(local_node, res_req, &res_resp) || !res_resp)
		goto exit;

	char expected[600];
	snprintf(expected, sizeof(expected), "{ \"Path\": \"%s\" }", long_target);
	ok = res_resp->bytes_size == strlen(expected) &&
	     strcmp((char*)res_resp->bytes, expected) == 0;

exit:
	if (pub_resp)
		ipfs_core_http_response_free(pub_resp);
	if (res_resp)
		ipfs_core_http_response_free(res_resp);
	if (pub_req)
		ipfs_core_http_request_free(pub_req);
	if (res_req)
		ipfs_core_http_request_free(res_req);
	ipfs_node_free(local_node);
	return ok;
}

int test_core_api_id() {
	int retVal = 0;
	struct IpfsNode* local_node = NULL;
	char* repo_path = "./tmp/ipfs_api_id";
	char* peer_id = NULL;

	if (!drop_and_build_repository(repo_path, 4001, NULL, &peer_id))
		goto exit;
	if (!ipfs_node_offline_new(repo_path, &local_node))
		goto exit;

	struct HttpRequest* req = ipfs_core_http_request_new();
	if (!req)
		goto exit;
	req->command = strdup("id");

	struct HttpResponse* resp = NULL;
	if (!ipfs_core_http_request_process(local_node, req, &resp) || !resp) {
		ipfs_core_http_request_free(req);
		goto exit;
	}

	if (strstr((char*)resp->bytes, "\"ID\":\"") != NULL &&
	    strstr((char*)resp->bytes, local_node->identity->peer->id) != NULL &&
	    strstr((char*)resp->bytes, "\"PublicKey\":\"") != NULL &&
	    strstr((char*)resp->bytes, "\"Addresses\":[") != NULL &&
	    strstr((char*)resp->bytes, "\"AgentVersion\":\"c-ipfs/") != NULL &&
	    strstr((char*)resp->bytes, "\"ProtocolVersion\":\"ipfs/0.1.0\"") != NULL) {
		retVal = 1;
	}

	ipfs_core_http_response_free(resp);
	ipfs_core_http_request_free(req);
exit:
	ipfs_node_free(local_node);
	if (peer_id)
		free(peer_id);
	return retVal;
}

int test_core_api_version() {
	int retVal = 0;
	struct IpfsNode* local_node = NULL;
	char* repo_path = "./tmp/ipfs_api_version";
	char* peer_id = NULL;

	if (!drop_and_build_repository(repo_path, 4001, NULL, &peer_id))
		goto exit;
	if (!ipfs_node_offline_new(repo_path, &local_node))
		goto exit;

	struct HttpRequest* req = ipfs_core_http_request_new();
	if (!req)
		goto exit;
	req->command = strdup("version");

	struct HttpResponse* resp = NULL;
	if (!ipfs_core_http_request_process(local_node, req, &resp) || !resp) {
		ipfs_core_http_request_free(req);
		goto exit;
	}

	if (strstr((char*)resp->bytes, "Version") != NULL) {
		retVal = 1;
	}

	ipfs_core_http_response_free(resp);
	ipfs_core_http_request_free(req);
exit:
	ipfs_node_free(local_node);
	if (peer_id)
		free(peer_id);
	return retVal;
}

int test_core_api_block_get() {
	int retVal = 0;
	struct IpfsNode* local_node = NULL;
	char* repo_path = "./tmp/ipfs_api_block";
	char* peer_id = NULL;
	struct Block* block = NULL;
	struct Cid* cid = NULL;

	if (!drop_and_build_repository(repo_path, 4001, NULL, &peer_id))
		goto exit;
	if (!ipfs_node_offline_new(repo_path, &local_node))
		goto exit;

	// Create and store a raw block
	const char* data = "hello block";
	block = ipfs_block_new_raw((const unsigned char*)data, strlen(data));
	if (!block)
		goto exit;

	size_t written = 0;
	if (!ipfs_blockstore_put(local_node->blockstore->blockstoreContext, block, &written))
		goto exit;

	// Get the CID as base58 string
	char hash_str[256] = {0};
	if (!ipfs_cid_hash_to_base58(block->cid->hash, block->cid->hash_length, (unsigned char*)hash_str, 256))
		goto exit;

	// Build HTTP request for block/get
	struct HttpRequest* req = ipfs_core_http_request_new();
	if (!req)
		goto exit;
	req->command = strdup("block");
	req->sub_command = strdup("get");
	libp2p_utils_vector_add(req->arguments, strdup(hash_str));

	struct HttpResponse* resp = NULL;
	if (!ipfs_core_http_request_process(local_node, req, &resp) || !resp) {
		ipfs_core_http_request_free(req);
		goto exit;
	}

	if (resp->bytes_size == strlen(data) && memcmp(resp->bytes, data, strlen(data)) == 0) {
		retVal = 1;
	}

	ipfs_core_http_response_free(resp);
	ipfs_core_http_request_free(req);
exit:
	if (block)
		ipfs_block_free(block);
	ipfs_node_free(local_node);
	if (peer_id)
		free(peer_id);
	return retVal;
}

int test_core_api_cat() {
	int retVal = 0;
	struct IpfsNode* local_node = NULL;
	char* repo_path = "./tmp/ipfs_api_cat";
	char* peer_id = NULL;
	struct HashtableNode* node = NULL;
	char hash_str[256] = {0};

	if (!drop_and_build_repository(repo_path, 4001, NULL, &peer_id))
		goto exit;
	if (!ipfs_node_offline_new(repo_path, &local_node))
		goto exit;

	// Import a small file
	const char* content = "hello, cat world!\n";
	char* filename = "./tmp/test_api_cat.txt";
	create_file(filename, (unsigned char*)content, strlen(content));

	size_t bytes_written = 0;
	if (!ipfs_import_file(NULL, filename, &node, local_node, &bytes_written, 0))
		goto exit;

	if (!ipfs_cid_hash_to_base58(node->hash, node->hash_size, (unsigned char*)hash_str, 256))
		goto exit;

	// Build HTTP request for cat
	struct HttpRequest* req = ipfs_core_http_request_new();
	if (!req)
		goto exit;
	req->command = strdup("cat");
	libp2p_utils_vector_add(req->arguments, strdup(hash_str));

	struct HttpResponse* resp = NULL;
	if (!ipfs_core_http_request_process(local_node, req, &resp) || !resp) {
		ipfs_core_http_request_free(req);
		goto exit;
	}

	if (resp->bytes_size == strlen(content) && memcmp(resp->bytes, content, strlen(content)) == 0) {
		retVal = 1;
	}

	ipfs_core_http_response_free(resp);
	ipfs_core_http_request_free(req);
exit:
	if (node)
		ipfs_hashtable_node_free(node);
	ipfs_node_free(local_node);
	if (peer_id)
		free(peer_id);
	return retVal;
}

int test_core_api_block_put() {
	int retVal = 0;
	struct IpfsNode* local_node = NULL;
	char* repo_path = "./tmp/ipfs_api_block_put";
	char* peer_id = NULL;

	if (!drop_and_build_repository(repo_path, 4001, NULL, &peer_id))
		goto exit;
	if (!ipfs_node_offline_new(repo_path, &local_node))
		goto exit;

	const char* block_data = "hello block put";

	// Build HTTP request for block/put
	struct HttpRequest* req = ipfs_core_http_request_new();
	if (!req)
		goto exit;
	req->command = strdup("block");
	req->sub_command = strdup("put");
	req->data = (uint8_t*)malloc(strlen(block_data));
	if (!req->data) {
		ipfs_core_http_request_free(req);
		goto exit;
	}
	memcpy(req->data, block_data, strlen(block_data));
	req->data_size = strlen(block_data);

	struct HttpResponse* resp = NULL;
	if (!ipfs_core_http_request_process(local_node, req, &resp) || !resp) {
		ipfs_core_http_request_free(req);
		goto exit;
	}

	if (strstr((char*)resp->bytes, "Key") != NULL && strstr((char*)resp->bytes, "Size") != NULL) {
		retVal = 1;
	}

	ipfs_core_http_response_free(resp);
	ipfs_core_http_request_free(req);
exit:
	ipfs_node_free(local_node);
	if (peer_id)
		free(peer_id);
	return retVal;
}

struct read_all_writer_args {
	int fd;
	const char* payload;
	int ok;
};

static void* read_all_writer_thread(void* arg) {
	struct read_all_writer_args* wa = (struct read_all_writer_args*)arg;
	usleep(10000);
	wa->ok = write(wa->fd, wa->payload + 100, 30000) == 30000 &&
	         write(wa->fd, wa->payload + 30100, 35436) == 35436;
	return NULL;
}

/* Regression: read_all must stop at Content-Length on a keep-alive socket
 * (no EOF) instead of parking 5s in socket_read_select4 per POST body. */
int test_api_read_all_content_length(void) {
	extern int read_all(int fd, struct s_request* req, char* already, size_t alread_size);
	int sv[2] = {-1, -1};
	struct s_request req;
	char* payload = NULL;
	char* hdr = NULL;
	int ok = 0;

	payload = malloc(65536);
	hdr = malloc(512);
	if (!payload || !hdr)
		goto exit;
	for (size_t i = 0; i < 65536; i++)
		payload[i] = (char)(i * 31 + 7);

	/* Case 1: 100 bytes buffered with headers + 2 streamed segments on a
	 * socket whose write side stays OPEN. Must finish in < 1s with all
	 * 65,536 bytes (a small AF_UNIX sndbuf would deadlock a pre-write). */
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		goto exit;
	int hn = snprintf(hdr, 512,
	                  "POST /api/v0/block/put HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 65536\r\n\r\n");
	memset(&req, 0, sizeof(req));
	req.header = 0;
	req.body = hn;
	req.size = (size_t)hn + 1;
	req.buf = malloc(req.size);
	if (!req.buf)
		goto exit;
	memcpy(req.buf, hdr, req.size);
	struct read_all_writer_args wa = {sv[0], payload, 0};
	pthread_t wt;
	if (pthread_create(&wt, NULL, read_all_writer_thread, &wa) != 0)
		goto exit;
	struct timespec t0, t1;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	int r1 = read_all(sv[1], &req, payload, 100);
	clock_gettime(CLOCK_MONOTONIC, &t1);
	pthread_join(wt, NULL);
	if (!wa.ok)
		goto exit;
	double elapsed = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
	if (!r1 || req.body_size != 65536 ||
	    memcmp(req.buf + req.body, payload, 65536) != 0 || elapsed >= 1.0) {
		fprintf(stderr, "read_all keep-alive: r=%d body_size=%zu elapsed=%.3fs\n",
		        r1, req.body_size, elapsed);
		goto exit;
	}
	free(req.buf);
	req.buf = NULL;
	close(sv[0]);
	close(sv[1]);
	sv[0] = sv[1] = -1;

	/* Case 2: already-buffered bytes beyond Content-Length are capped. */
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		goto exit;
	hn = snprintf(hdr, 512,
	              "POST /api/v0/block/put HTTP/1.1\r\nContent-Length: 5\r\n\r\n");
	memset(&req, 0, sizeof(req));
	req.header = 0;
	req.body = hn;
	req.size = (size_t)hn + 1;
	req.buf = malloc(req.size);
	if (!req.buf)
		goto exit;
	memcpy(req.buf, hdr, req.size);
	if (!read_all(sv[1], &req, "helloEXTRA", 10) || req.body_size != 5 ||
	    memcmp(req.buf + req.body, "hello", 5) != 0) {
		fprintf(stderr, "read_all overshoot: body_size=%zu\n", req.body_size);
		goto exit;
	}
	free(req.buf);
	req.buf = NULL;
	close(sv[0]);
	close(sv[1]);
	sv[0] = sv[1] = -1;

	/* Case 3: EOF before Content-Length is reached must fail, not truncate. */
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		goto exit;
	hn = snprintf(hdr, 512,
	              "POST /api/v0/block/put HTTP/1.1\r\nContent-Length: 50\r\n\r\n");
	memset(&req, 0, sizeof(req));
	req.header = 0;
	req.body = hn;
	req.size = (size_t)hn + 1;
	req.buf = malloc(req.size);
	if (!req.buf)
		goto exit;
	memcpy(req.buf, hdr, req.size);
	if (write(sv[0], "short", 5) != 5)
		goto exit;
	close(sv[0]);
	sv[0] = -1;
	if (read_all(sv[1], &req, NULL, 0) != 0) {
		fprintf(stderr, "read_all accepted truncated body (%zu < 50)\n", req.body_size);
		goto exit;
	}
	ok = 1;
exit:
	if (sv[0] >= 0)
		close(sv[0]);
	if (sv[1] >= 0)
		close(sv[1]);
	free(req.buf);
	free(hdr);
	free(payload);
	return ok;
}

int test_core_api_dht_findprovs() {
	int retVal = 0;
	struct IpfsNode* local_node = NULL;
	pthread_t daemon_thread = 0;
	int thread_started = 0;
	char* repo_path = "./tmp/ipfs_api_dht_findprovs";
	char* peer_id = NULL;

	if (!drop_and_build_repository(repo_path, 4001, NULL, &peer_id))
		goto exit;
	if (!ipfs_node_offline_new(repo_path, &local_node))
		goto exit;

	ipfs_node_free(local_node);
	local_node = NULL;

	pthread_create(&daemon_thread, NULL, test_daemon_start, repo_path);
	thread_started = 1;
	sleep(3);

	if (!ipfs_node_offline_new(repo_path, &local_node))
		goto exit;

	struct HttpRequest* req = ipfs_core_http_request_new();
	if (!req)
		goto exit;
	req->command = strdup("dht");
	req->sub_command = strdup("findprovs");
	// Use a dummy hash (QmUNLLsPACCz1vLxQVkX7LXxXzr6bTc8dKXpu3Q27bJ2t9 is empty directory)
	libp2p_utils_vector_add(req->arguments, strdup("QmUNLLsPACCz1vLxQVkX7LXxXzr6bTc8dKXpu3Q27bJ2t9"));

	struct HttpResponse* resp = NULL;
	if (!ipfs_core_http_request_process(local_node, req, &resp) || !resp) {
		ipfs_core_http_request_free(req);
		goto exit;
	}

	if (strstr((char*)resp->bytes, "Responses") != NULL) {
		retVal = 1;
	}

	ipfs_core_http_response_free(resp);
	ipfs_core_http_request_free(req);
exit:
	ipfs_node_free(local_node);
	ipfs_daemon_stop();
	if (thread_started)
		pthread_join(daemon_thread, NULL);
	if (peer_id)
		free(peer_id);
	return retVal;
}

int test_core_api_pin_add() {
	int retVal = 0;
	struct IpfsNode* local_node = NULL;
	char* repo_path = "./tmp/ipfs_api_pin_add";
	char* peer_id = NULL;
	struct HashtableNode* node = NULL;
	char hash_str[256] = {0};

	if (!drop_and_build_repository(repo_path, 4001, NULL, &peer_id))
		goto exit;
	if (!ipfs_node_offline_new(repo_path, &local_node))
		goto exit;

	// Import a small file to get a hash to pin
	const char* content = "pin me please\n";
	char* filename = "./tmp/test_api_pin_add.txt";
	create_file(filename, (unsigned char*)content, strlen(content));

	size_t bytes_written = 0;
	if (!ipfs_import_file(NULL, filename, &node, local_node, &bytes_written, 0))
		goto exit;

	if (!ipfs_cid_hash_to_base58(node->hash, node->hash_size, (unsigned char*)hash_str, 256))
		goto exit;

	struct HttpRequest* req = ipfs_core_http_request_new();
	if (!req)
		goto exit;
	req->command = strdup("pin");
	req->sub_command = strdup("add");
	libp2p_utils_vector_add(req->arguments, strdup(hash_str));

	struct HttpResponse* resp = NULL;
	if (!ipfs_core_http_request_process(local_node, req, &resp) || !resp) {
		ipfs_core_http_request_free(req);
		goto exit;
	}

	if (strstr((char*)resp->bytes, "Pins") != NULL && strstr((char*)resp->bytes, hash_str) != NULL) {
		retVal = 1;
	}

	ipfs_core_http_response_free(resp);
	ipfs_core_http_request_free(req);
exit:
	if (node)
		ipfs_hashtable_node_free(node);
	ipfs_node_free(local_node);
	if (peer_id)
		free(peer_id);
	return retVal;
}

int test_core_api_pin_ls() {
	int retVal = 0;
	struct IpfsNode* local_node = NULL;
	char* repo_path = "./tmp/ipfs_api_pin_ls";
	char* peer_id = NULL;
	struct HashtableNode* node = NULL;
	char hash_str[256] = {0};

	if (!drop_and_build_repository(repo_path, 4001, NULL, &peer_id))
		goto exit;
	if (!ipfs_node_offline_new(repo_path, &local_node))
		goto exit;

	// Import and pin a file first
	const char* content = "list my pins\n";
	char* filename = "./tmp/test_api_pin_ls.txt";
	create_file(filename, (unsigned char*)content, strlen(content));

	size_t bytes_written = 0;
	if (!ipfs_import_file(NULL, filename, &node, local_node, &bytes_written, 0))
		goto exit;

	if (!ipfs_cid_hash_to_base58(node->hash, node->hash_size, (unsigned char*)hash_str, 256))
		goto exit;

	if (!ipfs_pin_add(local_node->repo, node->hash, node->hash_size, Recursive))
		goto exit;

	struct HttpRequest* req = ipfs_core_http_request_new();
	if (!req)
		goto exit;
	req->command = strdup("pin");
	req->sub_command = strdup("ls");

	struct HttpResponse* resp = NULL;
	if (!ipfs_core_http_request_process(local_node, req, &resp) || !resp) {
		ipfs_core_http_request_free(req);
		goto exit;
	}

	if (strstr((char*)resp->bytes, hash_str) != NULL) {
		retVal = 1;
	}

	ipfs_core_http_response_free(resp);
	ipfs_core_http_request_free(req);
exit:
	if (node)
		ipfs_hashtable_node_free(node);
	ipfs_node_free(local_node);
	if (peer_id)
		free(peer_id);
	return retVal;
}

int test_core_api_repo_gc() {
	int retVal = 0;
	struct IpfsNode* local_node = NULL;
	char* repo_path = "./tmp/ipfs_api_repo_gc";
	char* peer_id = NULL;

	if (!drop_and_build_repository(repo_path, 4001, NULL, &peer_id))
		goto exit;
	if (!ipfs_node_offline_new(repo_path, &local_node))
		goto exit;

	struct HttpRequest* req = ipfs_core_http_request_new();
	if (!req)
		goto exit;
	req->command = strdup("repo");
	req->sub_command = strdup("gc");

	struct HttpResponse* resp = NULL;
	if (!ipfs_core_http_request_process(local_node, req, &resp) || !resp) {
		ipfs_core_http_request_free(req);
		goto exit;
	}

	if (strstr((char*)resp->bytes, "Size") != NULL) {
		retVal = 1;
	}

	ipfs_core_http_response_free(resp);
	ipfs_core_http_request_free(req);
exit:
	ipfs_node_free(local_node);
	if (peer_id)
		free(peer_id);
	return retVal;
}

int test_core_api_add() {
	int retVal = 0;
	struct IpfsNode* local_node = NULL;
	char* repo_path = "./tmp/ipfs_api_add";
	char* peer_id = NULL;

	if (!drop_and_build_repository(repo_path, 4001, NULL, &peer_id))
		goto exit;
	if (!ipfs_node_offline_new(repo_path, &local_node))
		goto exit;

	const char* content = "hello add world\n";

	struct HttpRequest* req = ipfs_core_http_request_new();
	if (!req)
		goto exit;
	req->command = strdup("add");
	req->data = (uint8_t*)malloc(strlen(content));
	if (!req->data) {
		ipfs_core_http_request_free(req);
		goto exit;
	}
	memcpy(req->data, content, strlen(content));
	req->data_size = strlen(content);

	struct HttpResponse* resp = NULL;
	if (!ipfs_core_http_request_process(local_node, req, &resp) || !resp) {
		ipfs_core_http_request_free(req);
		goto exit;
	}

	if (strstr((char*)resp->bytes, "Hash") != NULL && strstr((char*)resp->bytes, "Size") != NULL) {
		retVal = 1;
	}

	ipfs_core_http_response_free(resp);
	ipfs_core_http_request_free(req);
exit:
	ipfs_node_free(local_node);
	if (peer_id)
		free(peer_id);
	return retVal;
}

int test_core_api_dag_get() {
	int retVal = 0;
	struct IpfsNode* local_node = NULL;
	char* repo_path = "./tmp/ipfs_api_dag_get";
	char* peer_id = NULL;
	struct HashtableNode* node = NULL;
	char hash_str[256] = {0};

	if (!drop_and_build_repository(repo_path, 4001, NULL, &peer_id))
		goto exit;
	if (!ipfs_node_offline_new(repo_path, &local_node))
		goto exit;

	// Create a simple node with data
	const char* data = "dag node data";
	if (!ipfs_hashtable_node_new_from_data((unsigned char*)data, strlen(data), &node))
		goto exit;

	size_t bytes_written = 0;
	if (!ipfs_merkledag_add(node, local_node->repo, &bytes_written))
		goto exit;

	if (!ipfs_cid_hash_to_base58(node->hash, node->hash_size, (unsigned char*)hash_str, 256))
		goto exit;

	struct HttpRequest* req = ipfs_core_http_request_new();
	if (!req)
		goto exit;
	req->command = strdup("dag");
	req->sub_command = strdup("get");
	libp2p_utils_vector_add(req->arguments, strdup(hash_str));

	struct HttpResponse* resp = NULL;
	if (!ipfs_core_http_request_process(local_node, req, &resp) || !resp) {
		ipfs_core_http_request_free(req);
		goto exit;
	}

	if (strstr((char*)resp->bytes, "data") != NULL && strstr((char*)resp->bytes, "links") != NULL) {
		retVal = 1;
	}

	ipfs_core_http_response_free(resp);
	ipfs_core_http_request_free(req);
exit:
	if (node)
		ipfs_hashtable_node_free(node);
	ipfs_node_free(local_node);
	if (peer_id)
		free(peer_id);
	return retVal;
}

int test_core_api_dag_put() {
	int retVal = 0;
	struct IpfsNode* local_node = NULL;
	char* repo_path = "./tmp/ipfs_api_dag_put";
	char* peer_id = NULL;
	struct HashtableNode* node = NULL;

	if (!drop_and_build_repository(repo_path, 4001, NULL, &peer_id))
		goto exit;
	if (!ipfs_node_offline_new(repo_path, &local_node))
		goto exit;

	// Create a simple node and encode to protobuf
	const char* data = "dag put data";
	if (!ipfs_hashtable_node_new_from_data((unsigned char*)data, strlen(data), &node))
		goto exit;

	size_t protobuf_size = ipfs_hashtable_node_protobuf_encode_size(node);
	unsigned char* protobuf = (unsigned char*)malloc(protobuf_size);
	if (!protobuf)
		goto exit;
	size_t bytes_encoded = 0;
	if (!ipfs_hashtable_node_protobuf_encode(node, protobuf, protobuf_size, &bytes_encoded)) {
		free(protobuf);
		goto exit;
	}
	ipfs_hashtable_node_free(node);
	node = NULL;

	struct HttpRequest* req = ipfs_core_http_request_new();
	if (!req) {
		free(protobuf);
		goto exit;
	}
	req->command = strdup("dag");
	req->sub_command = strdup("put");
	req->data = protobuf;
	req->data_size = bytes_encoded;

	struct HttpResponse* resp = NULL;
	if (!ipfs_core_http_request_process(local_node, req, &resp) || !resp) {
		ipfs_core_http_request_free(req);
		goto exit;
	}

	if (strstr((char*)resp->bytes, "Cid") != NULL) {
		retVal = 1;
	}

	ipfs_core_http_response_free(resp);
	ipfs_core_http_request_free(req);
exit:
	if (node)
		ipfs_hashtable_node_free(node);
	ipfs_node_free(local_node);
	if (peer_id)
		free(peer_id);
	return retVal;
}

int test_core_api_get() {
	int retVal = 0;
	struct IpfsNode* local_node = NULL;
	pthread_t daemon_thread = 0;
	int thread_started = 0;
	char* repo_path = "./tmp/ipfs_api_get";
	char* peer_id = NULL;
	struct HashtableNode* node = NULL;
	char hash_str[256] = {0};

	if (!drop_and_build_repository(repo_path, 4001, NULL, &peer_id))
		goto exit;
	if (!ipfs_node_offline_new(repo_path, &local_node))
		goto exit;

	// Import a small file
	const char* content = "hello, get world!\n";
	char* filename = "./tmp/test_api_get.txt";
	create_file(filename, (unsigned char*)content, strlen(content));

	size_t bytes_written = 0;
	if (!ipfs_import_file(NULL, filename, &node, local_node, &bytes_written, 0))
		goto exit;

	if (!ipfs_cid_hash_to_base58(node->hash, node->hash_size, (unsigned char*)hash_str, 256))
		goto exit;

	ipfs_node_free(local_node);
	local_node = NULL;

	pthread_create(&daemon_thread, NULL, test_daemon_start, repo_path);
	thread_started = 1;
	sleep(3);

	if (!ipfs_node_offline_new(repo_path, &local_node))
		goto exit;

	struct HttpRequest* req = ipfs_core_http_request_new();
	if (!req)
		goto exit;
	req->command = strdup("get");
	libp2p_utils_vector_add(req->arguments, strdup(hash_str));

	struct HttpResponse* resp = NULL;
	if (!ipfs_core_http_request_process(local_node, req, &resp) || !resp) {
		ipfs_core_http_request_free(req);
		goto exit;
	}

	if (resp->bytes_size == strlen(content) && memcmp(resp->bytes, content, strlen(content)) == 0) {
		retVal = 1;
	}

	ipfs_core_http_response_free(resp);
	ipfs_core_http_request_free(req);
exit:
	if (node)
		ipfs_hashtable_node_free(node);
	ipfs_node_free(local_node);
	ipfs_daemon_stop();
	if (thread_started)
		pthread_join(daemon_thread, NULL);
	if (peer_id)
		free(peer_id);
	return retVal;
}

int test_core_api_ls() {
	int retVal = 0;
	struct IpfsNode* local_node = NULL;
	char* repo_path = "./tmp/ipfs_api_ls";
	char* peer_id = NULL;
	struct HashtableNode* node = NULL;
	char hash_str[256] = {0};

	if (!drop_and_build_repository(repo_path, 4001, NULL, &peer_id))
		goto exit;
	if (!ipfs_node_offline_new(repo_path, &local_node))
		goto exit;

	// Create a directory node with a link
	if (!ipfs_hashtable_node_create_directory(&node))
		goto exit;

	// Create a child node and add it
	struct HashtableNode* child = NULL;
	const char* child_data = "child file";
	if (!ipfs_hashtable_node_new_from_data((unsigned char*)child_data, strlen(child_data), &child))
		goto exit;

	size_t child_written = 0;
	if (!ipfs_merkledag_add(child, local_node->repo, &child_written))
		goto exit;

	struct NodeLink* link = NULL;
	if (!ipfs_node_link_create("child.txt", child->hash, child->hash_size, &link))
		goto exit;
	link->t_size = child_written;
	ipfs_hashtable_node_add_link(node, link);

	size_t bytes_written = 0;
	if (!ipfs_merkledag_add(node, local_node->repo, &bytes_written))
		goto exit;

	if (!ipfs_cid_hash_to_base58(node->hash, node->hash_size, (unsigned char*)hash_str, 256))
		goto exit;

	struct HttpRequest* req = ipfs_core_http_request_new();
	if (!req)
		goto exit;
	req->command = strdup("ls");
	libp2p_utils_vector_add(req->arguments, strdup(hash_str));

	struct HttpResponse* resp = NULL;
	if (!ipfs_core_http_request_process(local_node, req, &resp) || !resp) {
		ipfs_core_http_request_free(req);
		goto exit;
	}

	if (strstr((char*)resp->bytes, "Objects") != NULL && strstr((char*)resp->bytes, "child.txt") != NULL) {
		retVal = 1;
	}

	ipfs_core_http_response_free(resp);
	ipfs_core_http_request_free(req);
exit:
	if (child)
		ipfs_hashtable_node_free(child);
	if (node)
		ipfs_hashtable_node_free(node);
	ipfs_node_free(local_node);
	if (peer_id)
		free(peer_id);
	return retVal;
}
