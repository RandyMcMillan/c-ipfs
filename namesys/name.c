/**
 * Handles the command line options for "ipfs name"
 */
#include <stdlib.h>
#include "libp2p/utils/logger.h"
#include "libp2p/utils/vector.h"
#include "ipfs/core/ipfs_node.h"
#include "ipfs/cmd/cli.h"
#include "ipfs/core/http_request.h"

/***
 * Publish IPNS name
 */
int ipfs_name_publish(struct IpfsNode* local_node, char* name, char **response, size_t *response_size) {
	// call api.
	struct HttpRequest* request = ipfs_core_http_request_new();
	if (request == NULL)
		return 0;
	request->command = "name";
	request->sub_command = "publish";
	libp2p_utils_vector_add(request->arguments, name);
	int retVal = ipfs_core_http_request_post(local_node, request, response, response_size, "", 0);
	ipfs_core_http_request_free(request);
	return retVal;
}

/***
 * Resolve IPNS name
 */
int ipfs_name_resolve(struct IpfsNode* local_node, char* name, char **response, size_t *response_size) {
	// ask api
	const char prefix[] = "/ipns/";
	char *ipns = NULL;
	struct HttpRequest* request = ipfs_core_http_request_new();
	if (request == NULL)
		return 0;
	request->command = "name";
	request->sub_command = "resolve";
	if (memcmp(name, prefix, sizeof(prefix)-1)!=0) {
		ipns = malloc(sizeof(prefix) + strlen(name));
		if (ipns) {
			strcpy(ipns, prefix);
			strcat(ipns, name);
			name = ipns;
		}
	}
	libp2p_utils_vector_add(request->arguments, name);
	int retVal = ipfs_core_http_request_post(local_node, request, response, response_size, "", 0);
	if (ipns) {
		free(ipns);
	}
	ipfs_core_http_request_free(request);
	return retVal;
}

/**
 * We received a cli command "ipfs name". Do the right thing.
 * @param argc number of arguments on the command line
 * @param argv actual command line arguments
 * @returns true(1) on success, false(0) otherwise
 */

#include "ipfs/namesys/publisher.h"
#include "ipfs/namesys/verify.h"
#include "ipfs/pubsub/ipns_pubsub.h"
#include "libp2p/crypto/sha256.h"
#include "libp2p/crypto/encoding/base58.h"

/* ipfs name publish --pubsub <peer-multiaddr> <path>
 * Builds the signed IPNS record (stored locally, so sequences advance) and
 * publishes it to /ipns/<base32(name)> on the given peer's gossipsub. */
static int ipfs_name_publish_pubsub(struct IpfsNode* node, const char* peer, char* path) {
	unsigned char* pb = NULL;
	size_t pb_len = 0;
	if (!ipfs_namesys_build_signed_record(node, path, &pb, &pb_len)) {
		fprintf(stderr, "name publish --pubsub: record build failed\n");
		return 0;
	}
	char topic[192];
	if (!ipfs_pubsub_ipns_topic_from_name(node->identity->peer->id, topic, sizeof(topic))) {
		free(pb);
		fprintf(stderr, "name publish --pubsub: topic derivation failed\n");
		return 0;
	}
	int ok = ipfs_pubsub_pub_data(node, peer, topic, pb, pb_len);
	free(pb);
	if (ok)
		printf("Published %s to %s via %s\n", path, topic, peer);
	return ok;
}

struct ipns_pubsub_resolve_ctx {
	const unsigned char* name_digest; /* sha256 of the signer's key proto */
	size_t name_digest_len;
	char value[512];
	int found;
};

/* verified gossipsub payload -> IPNS record -> name binding -> value */
static int ipns_pubsub_resolve_cb(const uint8_t* data, size_t data_len, void* ctx) {
	struct ipns_pubsub_resolve_ctx* rc = (struct ipns_pubsub_resolve_ctx*)ctx;
	struct IpnsVerifyEntry e;
	if (!ipfs_namesys_verify_entry_parse(data, data_len, &e))
		return 0;
	/* kubo omits the embedded pubkey for identity-multihash names (ed25519):
	 * the name bytes after the 0x00 prefix ARE the libp2p pubkey protobuf */
	if (e.pubkey_raw_len == 0 && rc->name_digest_len > 2 && rc->name_digest[0] == 0x00)
		ipfs_namesys_verify_entry_set_pubkey(&e, rc->name_digest + 2, rc->name_digest_len - 2);
	if (!ipfs_namesys_verify_entry_signature(&e))
		return 0;
	/* name binding: the topic name must be the multihash of the signer's
	 * serialized public key (identity when small, sha2-256 otherwise) */
	unsigned char mh[64];
	size_t mh_len = 0;
	if (e.pubkey_raw_len <= 42) {
		mh[0] = 0x00;
		mh[1] = (unsigned char)e.pubkey_raw_len;
		memcpy(mh + 2, e.pubkey_raw, e.pubkey_raw_len);
		mh_len = e.pubkey_raw_len + 2;
	} else {
		mh[0] = 0x12;
		mh[1] = 0x20;
		libp2p_crypto_hashing_sha256(e.pubkey_raw, e.pubkey_raw_len, mh + 2);
		mh_len = 34;
	}
	if (mh_len != rc->name_digest_len || memcmp(mh, rc->name_digest, mh_len) != 0)
		return 0; /* record for a different name */
	size_t vlen = e.value_len < sizeof(rc->value) - 1 ? e.value_len : sizeof(rc->value) - 1;
	memcpy(rc->value, e.value, vlen);
	rc->value[vlen] = '\0';
	rc->found = 1;
	return 1; /* first valid record wins */
}

/* ipfs name resolve --pubsub <peer-multiaddr> <name> [seconds] */
static int ipfs_name_resolve_pubsub(struct IpfsNode* node, const char* peer, const char* name, int seconds) {
	char topic[192];
	if (!ipfs_pubsub_ipns_topic_from_name(name, topic, sizeof(topic))) {
		fprintf(stderr, "name resolve --pubsub: bad name %s\n", name);
		return 0;
	}
	/* the expected signer: multihash bytes of the name */
	const char* b58 = name;
	if (strncmp(name, "/ipns/", 6) == 0)
		b58 = name + 6;
	unsigned char name_bytes[96];
	unsigned char* p = name_bytes;
	size_t name_len = libp2p_crypto_encoding_base58_decode_size(strlen(b58));
	if (name_len == 0 || name_len > sizeof(name_bytes) ||
	    !libp2p_crypto_encoding_base58_decode((unsigned char*)b58, strlen(b58), &p, &name_len)) {
		fprintf(stderr, "name resolve --pubsub: cannot decode name\n");
		return 0;
	}
	struct ipns_pubsub_resolve_ctx rc;
	memset(&rc, 0, sizeof(rc));
	rc.name_digest = name_bytes;
	rc.name_digest_len = name_len;
	if (!ipfs_pubsub_listen(node, peer, topic, seconds, ipns_pubsub_resolve_cb, &rc))
		; /* timeout or transport error both mean "not found" below */
	if (!rc.found) {
		fprintf(stderr, "name resolve --pubsub: no valid record for %s within %ds\n", name, seconds);
		return 0;
	}
	printf("{\"Path\":\"%s\"}\n", rc.value);
	return 1;
}

int ipfs_name(struct CliArguments* args) {
	int retVal = 0;
	struct IpfsNode* client_node = NULL;

	if (args->argc < (args->verb_index + 2)) {
		libp2p_logger_error("name", "Not enough command line arguments. Should be \"name resolve\" or \"name publish\".\n");
		goto exit;
	}

	char* which = args->argv[args->verb_index+1];
	char* path = args->argv[args->verb_index+2];

	/* --pubsub <peer-multiaddr> forms talk gossipsub directly (kubo's flag
	 * uses the daemon's mesh; ours names the transport peer explicitly) */
	if (args->argc > args->verb_index + 3 && strcmp(path, "--pubsub") == 0) {
		char* ps_peer = args->argv[args->verb_index+3];
		if (!ipfs_node_offline_new(args->config_dir, &client_node)) {
			libp2p_logger_error("name", "Unable to create offline node.\n");
			goto exit;
		}
		if (strcmp(which, "publish") == 0 && args->argc > args->verb_index + 4) {
			retVal = ipfs_name_publish_pubsub(client_node, ps_peer, args->argv[args->verb_index+4]);
		} else if (strcmp(which, "resolve") == 0) {
			int secs = args->argc > args->verb_index + 5 ? atoi(args->argv[args->verb_index+5]) : 20;
			retVal = ipfs_name_resolve_pubsub(client_node, ps_peer, args->argv[args->verb_index+4], secs);
		} else {
			fprintf(stderr, "usage: ipfs name publish --pubsub <peer> <path> | ipfs name resolve --pubsub <peer> <name> [secs]\n");
		}
		goto exit;
	}

	// make sure API is running
	if (!ipfs_node_offline_new(args->config_dir, &client_node)) {
		libp2p_logger_error("name", "Unable to create offline node.\n");
		goto exit;
	}
	if (client_node->mode != MODE_API_AVAILABLE) {
		libp2p_logger_error("name", "API must be running.\n");
		goto exit;
	}

	char *response = NULL;
	size_t response_size;
	// determine what we're doing
	if (strcmp(which, "publish") == 0) {
		retVal = ipfs_name_publish(client_node, path, &response, &response_size);
	} else if (strcmp(which, "resolve") == 0) {
		retVal = ipfs_name_resolve(client_node, path, &response, &response_size);
	} else {
		libp2p_logger_error("name", "Nothing found on command line. Should be \"name resolve\" or \"name publish\".\n");
		goto exit;
	}
	if (response != NULL && response_size > 0) {
		fwrite(response, 1, response_size, stdout);
		free(response);
	}

	exit:
	// shut everything down
	ipfs_node_free(client_node);

	return retVal;
}
