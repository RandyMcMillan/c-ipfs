#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <stdio.h>
#include <pthread.h>
#include <poll.h>
#include <sys/socket.h>
#include <curl/curl.h>
#include "libp2p/utils/debug.h"
#include "libp2p/crypto/encoding/base64.h"
#include "libp2p/os/memstream.h"
#include "libp2p/utils/vector.h"
#include "libp2p/utils/logger.h"
#include "ipfs/blocks/block.h"
#include "ipfs/core/relay.h"
#include "ipfs/bitcoin/btc_relay.h"
#include "libp2p/net/ws.h"
#include "ipfs/core/v2_listen.h"
#include "ipfs/core/daemon.h"
#include "ipfs/transport/swarm_dialer_v2_bridge.h"
#include "ipfs/blocks/blockstore.h"
#include "ipfs/cid/cid.h"
#include "ipfs/core/http_request.h"
#include "ipfs/repo/config/identity.h"
#include "ipfs/importer/exporter.h"
#include "ipfs/importer/importer.h"
#include "ipfs/namesys/resolver.h"
#include "ipfs/namesys/publisher.h"
#include "ipfs/merkledag/merkledag.h"
#include "ipfs/merkledag/node.h"
#include "ipfs/dnslink/dnslink.h"
#include "libp2p/conn/multistream.h"
#include "libp2p/conn/yamux.h"
#include "mh/multihash.h"
#include "mh/hashes.h"
#include <sys/time.h>
#ifndef __APPLE__
#include <sys/random.h> /* getrandom(2) — musl has no arc4random_buf */
#endif
#include <errno.h>
#include <time.h>
#include "ipfs/pin/pin.h"
#include "ipfs/thirdparty/ipfsaddr/ipfs_addr.h"
#include "ipfs/routing/routing.h"
#include "ipfs/core/v2_listen.h"
#include "ipfs/transport/swarm_dialer_v2_bridge.h"
#include "ipfs/pubsub/pubsub.h"
#include "ipfs/core/topic_assoc.h"

extern void libp2p_v2_logger_info(const char* subsystem, const char* format, ...);

#ifndef C_IPFS_VERSION
#define C_IPFS_VERSION "0.0.0-dev"
#endif

/**
 * Handles HttpRequest and HttpParam
 */

/***
 * Build a new HttpRequest
 * @returns the newly allocated HttpRequest struct
 */
struct HttpRequest* ipfs_core_http_request_new() {
	struct HttpRequest* result = (struct HttpRequest*)malloc(sizeof(struct HttpRequest));
	if (result != NULL) {
		result->command = NULL;
		result->sub_command = NULL;
		result->params = libp2p_utils_vector_new(1);
		result->arguments = libp2p_utils_vector_new(1);
		result->data = NULL;
		result->data_size = 0;
		result->filename = NULL;
	}
	return result;
}

/***
 * Clean up resources of a HttpRequest struct
 * @param request the struct to destroy
 */
void ipfs_core_http_request_free(struct HttpRequest* request) {
	if (request != NULL) {
		//if (request->command != NULL)
		//	free(request->command);
		//if (request->sub_command != NULL)
		//	free(request->sub_command);
		if (request->params != NULL) {
			for (int i = 0; i < request->params->total; i++) {
				struct HttpParam* curr_param = (struct HttpParam*)libp2p_utils_vector_get(request->params, i);
				ipfs_core_http_param_free(curr_param);
			}
			libp2p_utils_vector_free(request->params);
		}
		if (request->arguments != NULL) {
			//for(int i = 0; i < request->arguments->total; i++) {
			//	free((char*)libp2p_utils_vector_get(request->arguments, i));
			//}
			libp2p_utils_vector_free(request->arguments);
		}
		if (request->data != NULL)
			free(request->data);
		if (request->filename != NULL)
			free(request->filename);
		free(request);
	}
}

struct HttpResponse* ipfs_core_http_response_new() {
	struct HttpResponse* response = (struct HttpResponse*)malloc(sizeof(struct HttpResponse));
	if (response != NULL) {
		response->content_type = NULL;
		response->bytes = NULL;
		response->bytes_size = 0;
	}
	return response;
}

void ipfs_core_http_response_free(struct HttpResponse* response) {
	if (response != NULL) {
		// NOTE: content_type should not be dynamically allocated
		if (response->bytes != NULL)
			free(response->bytes);
		free(response);
	}
}

/***
 * Build a new HttpParam
 * @returns a newly allocated HttpParam struct
 */
struct HttpParam* ipfs_core_http_param_new() {
	struct HttpParam* param = (struct HttpParam*)malloc(sizeof(struct HttpParam));
	if (param != NULL) {
		param->name = NULL;
		param->value = NULL;
	}
	return param;
}

/***
 * Clean up resources allocated by a HttpParam struct
 * @param param the struct to destroy
 */
void ipfs_core_http_param_free(struct HttpParam* param) {
	if (param != NULL) {
		if (param->name != NULL)
			free(param->name);
		if (param->value != NULL)
			free(param->value);
		free(param);
	}
}

/***
 * Handle processing of the "name" command
 * @param local_node the context
 * @param request the incoming request
 * @param response the response
 * @returns true(1) on success, false(0) otherwise
 */
int ipfs_core_http_process_name(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	int retVal = 0;
	char* path = NULL;
	char* result = NULL;
	if (request->arguments == NULL || request->arguments->total == 0) {
		libp2p_logger_error("http_request", "process_name: empty arguments\n");
		return 0;
	}
	path = (char*)libp2p_utils_vector_get(request->arguments, 0);
	if (strcmp(request->sub_command, "resolve") == 0) {
		retVal = ipfs_namesys_resolver_resolve(local_node, path, 1, &result);
		if (retVal) {
			*response = ipfs_core_http_response_new();
			struct HttpResponse* res = *response;
			res->content_type = "application/json";
			size_t res_len = strlen(result) + 30;
			res->bytes = (uint8_t*)malloc(res_len);
			if (res->bytes == NULL) {
				free(result);
				return 0;
			}
			snprintf((char*)res->bytes, res_len, "{ \"Path\": \"%s\" }", result);
			res->bytes_size = strlen((char*)res->bytes);
		}
		free(result);
	} else if (strcmp(request->sub_command, "publish") == 0) {
		retVal = ipfs_namesys_publisher_publish(local_node, path);
		if (retVal) {
			*response = ipfs_core_http_response_new();
			struct HttpResponse* res = *response;
			res->content_type = "application/json";
			size_t res_len = strlen(local_node->identity->peer->id) + strlen(path) + 40;
			res->bytes = (uint8_t*)malloc(res_len);
			if (res->bytes == NULL)
				return 0;
			snprintf((char*)res->bytes, res_len, "{ \"Name\": \"%s\"\n \"Value\": \"%s\" }", local_node->identity->peer->id, path);
			res->bytes_size = strlen((char*)res->bytes);
		}
	}
	return retVal;
}

/***
 * Handle processing of the "object" command
 * @param local_node the context
 * @param request the incoming request
 * @param response the response
 * @returns true(1) on success, false(0) otherwise
 */
static int ipfs_core_http_process_object_stat(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	if (!request->arguments || request->arguments->total < 1)
		return 0;
	char* hash = (char*)libp2p_utils_vector_get(request->arguments, 0);
	struct Cid* cid = NULL;
	if (!ipfs_cid_decode_hash_from_base58((unsigned char*)hash, strlen(hash), &cid)) {
		return 0;
	}
	struct HashtableNode* node = NULL;
	int retVal = ipfs_merkledag_get(cid->hash, cid->hash_length, &node, local_node->repo);
	ipfs_cid_free(cid);
	if (!retVal || !node) {
		return 0;
	}
	*response = ipfs_core_http_response_new();
	if (!*response) {
		ipfs_hashtable_node_free(node);
		return 0;
	}
	struct HttpResponse* res = *response;
	res->content_type = "application/json";
	size_t link_count = 0;
	for (struct NodeLink* l = node->head_link; l; l = l->next)
		link_count++;
	int bytes_needed = 64 + (int)strlen(hash);
	res->bytes = (uint8_t*)malloc((size_t)bytes_needed);
	if (!res->bytes) {
		ipfs_hashtable_node_free(node);
		ipfs_core_http_response_free(res);
		*response = NULL;
		return 0;
	}
	snprintf((char*)res->bytes, (size_t)bytes_needed, "{\"Hash\":\"%s\",\"NumLinks\":%zu,\"BlockSize\":%zu}", hash, link_count, node->data_size);
	res->bytes_size = strlen((char*)res->bytes);
	ipfs_hashtable_node_free(node);
	return 1;
}

static int ipfs_core_http_process_object_data(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	if (!request->arguments || request->arguments->total < 1)
		return 0;
	char* hash = (char*)libp2p_utils_vector_get(request->arguments, 0);
	struct Cid* cid = NULL;
	if (!ipfs_cid_decode_hash_from_base58((unsigned char*)hash, strlen(hash), &cid)) {
		return 0;
	}
	struct Block* block = NULL;
	int retVal = ipfs_blockstore_get(local_node->blockstore->blockstoreContext, cid, &block);
	ipfs_cid_free(cid);
	if (!retVal || !block)
		return 0;
	*response = ipfs_core_http_response_new();
	if (!*response) {
		ipfs_block_free(block);
		return 0;
	}
	struct HttpResponse* res = *response;
	res->content_type = "application/octet-stream";
	res->bytes = (uint8_t*)malloc(block->data_length);
	if (!res->bytes) {
		ipfs_block_free(block);
		ipfs_core_http_response_free(res);
		*response = NULL;
		return 0;
	}
	memcpy(res->bytes, block->data, block->data_length);
	res->bytes_size = block->data_length;
	ipfs_block_free(block);
	return 1;
}

static int ipfs_core_http_process_object_links(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	if (!request->arguments || request->arguments->total < 1)
		return 0;
	char* hash = (char*)libp2p_utils_vector_get(request->arguments, 0);
	struct Cid* cid = NULL;
	if (!ipfs_cid_decode_hash_from_base58((unsigned char*)hash, strlen(hash), &cid)) {
		return 0;
	}
	struct HashtableNode* node = NULL;
	int retVal = ipfs_merkledag_get(cid->hash, cid->hash_length, &node, local_node->repo);
	ipfs_cid_free(cid);
	if (!retVal || !node)
		return 0;
	*response = ipfs_core_http_response_new();
	if (!*response) {
		ipfs_hashtable_node_free(node);
		return 0;
	}
	struct HttpResponse* res = *response;
	res->content_type = "application/json";
	FILE* out = open_memstream((char**)&res->bytes, &res->bytes_size);
	fprintf(out, "{\"Links\":[");
	int first = 1;
	for (struct NodeLink* l = node->head_link; l; l = l->next) {
		char link_hash[256] = {0};
		if (l->hash && ipfs_cid_hash_to_base58(l->hash, l->hash_size, (unsigned char*)link_hash, 256)) {
			if (!first)
				fprintf(out, ",");
			fprintf(out, "{\"Name\":\"%s\",\"Hash\":\"%s\",\"Size\":%zu}", l->name ? l->name : "", link_hash, l->t_size);
			first = 0;
		}
	}
	fprintf(out, "]}");
	fclose(out);
	ipfs_hashtable_node_free(node);
	return 1;
}

static int ipfs_core_http_process_object_new(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	(void)request;
	struct HashtableNode* node = NULL;
	if (!ipfs_hashtable_node_new(&node))
		return 0;
	size_t written = 0;
	if (!ipfs_merkledag_add(node, local_node->repo, &written)) {
		ipfs_hashtable_node_free(node);
		return 0;
	}
	char hash_str[256] = {0};
	if (!ipfs_cid_hash_to_base58(node->hash, node->hash_size, (unsigned char*)hash_str, 256)) {
		ipfs_hashtable_node_free(node);
		return 0;
	}
	*response = ipfs_core_http_response_new();
	if (!*response) {
		ipfs_hashtable_node_free(node);
		return 0;
	}
	struct HttpResponse* res = *response;
	res->content_type = "application/json";
	int bytes_needed = 32 + (int)strlen(hash_str);
	res->bytes = (uint8_t*)malloc((size_t)bytes_needed);
	if (!res->bytes) {
		ipfs_hashtable_node_free(node);
		ipfs_core_http_response_free(res);
		*response = NULL;
		return 0;
	}
	snprintf((char*)res->bytes, (size_t)bytes_needed, "{\"Hash\":\"%s\"}", hash_str);
	res->bytes_size = strlen((char*)res->bytes);
	ipfs_hashtable_node_free(node);
	return 1;
}

int ipfs_core_http_process_object(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	int retVal = 0;
	if (strcmp(request->sub_command, "get") == 0) {
		// do an object_get
		if (request->arguments->total == 1) {
			char* hash = (char*)libp2p_utils_vector_get(request->arguments, 0);
			struct Cid* cid = NULL;
			if (!ipfs_cid_decode_hash_from_base58((unsigned char*)hash, strlen(hash), &cid)) {
				ipfs_cid_free(cid);
				cid = NULL;
				return 0;
			}
			*response = ipfs_core_http_response_new();
			struct HttpResponse* res = *response;
			res->content_type = "application/json";
			FILE* response_file = open_memstream((char**)&res->bytes, &res->bytes_size);
			const unsigned char* dg = NULL;
			size_t dg_len = 0;
			if (!ipfs_cid_digest(cid, &dg, &dg_len)) {
				ipfs_cid_free(cid);
				return 0;
			}
			if (cid->codec != CID_DAG_PROTOBUF) {
				/* Non-UnixFS codecs (dag-cbor, raw, ...): cat emits the raw
				 * block bytes (kubo semantics). Running them through the
				 * UnixFS decoder "succeeds" spuriously and yields an empty
				 * body. */
				struct HashtableNode* raw_node = NULL;
				if (ipfs_exporter_get_node_with_cid(local_node, cid, &raw_node)) {
					if (raw_node->data_size > 0)
						fwrite(raw_node->data, 1, raw_node->data_size, response_file);
					ipfs_hashtable_node_free(raw_node);
					retVal = 1;
				}
			} else {
				retVal = ipfs_exporter_object_cat_to_file(local_node, (unsigned char*)dg, (int)dg_len, response_file);
			}
			ipfs_cid_free(cid);
			fclose(response_file);
		}
	}
	return retVal;
}

struct dht_provide_work {
	struct IpfsNode* node;
	struct Cid** cids;
	size_t count;
};

static void* dht_provide_worker(void* arg) {
	struct dht_provide_work* w = (struct dht_provide_work*)arg;
	if (w != NULL) {
		for (size_t i = 0; i < w->count; i++) {
			if (w->cids[i] != NULL) {
				w->node->routing->Provide(w->node->routing, w->cids[i]->hash, w->cids[i]->hash_length);
				ipfs_cid_free(w->cids[i]);
			}
		}
		free(w->cids);
		free(w);
	}
	return NULL;
}

int ipfs_core_http_process_dht_provide(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	int failedCount = 0;
	/* Validate CIDs synchronously (pure CPU, preserves "partial failure"),
	 * then run the network Provide() calls on a detached worker — walking
	 * public DHT peers can take seconds per peer and must not hold the
	 * serial RPC accept loop hostage (same pattern as ipns_dht_put_thread). */
	size_t total = (size_t)request->arguments->total;
	struct Cid** cids = total > 0 ? (struct Cid**)calloc(total, sizeof(struct Cid*)) : NULL;
	size_t valid = 0;
	for (size_t i = 0; i < total; i++) {
		char* hash = (char*)libp2p_utils_vector_get(request->arguments, i);
		struct Cid* cid = NULL;
		if (cids == NULL || !ipfs_cid_decode_hash_from_base58((unsigned char*)hash, strlen(hash), &cid)) {
			if (cid != NULL)
				ipfs_cid_free(cid);
			failedCount++;
			continue;
		}
		cids[valid++] = cid;
	}
	if (valid > 0 && local_node->routing != NULL) {
		struct dht_provide_work* w = (struct dht_provide_work*)calloc(1, sizeof(*w));
		pthread_t tid;
		if (w != NULL) {
			w->node = local_node;
			w->cids = cids;
			w->count = valid;
		}
		if (w == NULL || pthread_create(&tid, NULL, dht_provide_worker, w) != 0) {
			free(w);
			for (size_t i = 0; i < valid; i++) {
				local_node->routing->Provide(local_node->routing, cids[i]->hash, cids[i]->hash_length);
				ipfs_cid_free(cids[i]);
			}
			free(cids);
		} else {
			pthread_detach(tid);
		}
	} else {
		for (size_t i = 0; i < valid; i++)
			ipfs_cid_free(cids[i]);
		free(cids);
	}
	*response = ipfs_core_http_response_new();
	struct HttpResponse* res = *response;
	res->content_type = "application/json";
	res->bytes = (uint8_t*)malloc(1024);
	if (res->bytes == NULL) {
		res->bytes_size = 0;
	} else {
		const char* peer_id = local_node->identity && local_node->identity->peer && local_node->identity->peer->id ? local_node->identity->peer->id : "";
		if (!failedCount) {
			// complete success
			snprintf((char*)res->bytes, 1024,
			         "{"
			         "\"ID\":\"%s\","
			         "\"Type\":4,"
			         "\"Responses\":[{\"ID\":\"%s\",\"Addrs\":[]}],"
			         "\"Extra\":\"\""
			         "}",
			         peer_id, peer_id);
		} else {
			// at least some failed
			snprintf((char*)res->bytes, 1024,
			         "{"
			         "\"ID\":\"%s\","
			         "\"Type\":4,"
			         "\"Responses\":[{\"ID\":\"%s\",\"Addrs\":[]}],"
			         "\"Extra\":\"partial failure\""
			         "}",
			         peer_id, peer_id);
		}
		res->bytes_size = strlen((char*)res->bytes);
	}
	return failedCount < request->arguments->total;
}

int ipfs_core_http_process_dht_get(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	int failedCount = 0;
	if (request->arguments == NULL || request->arguments->total < 1)
		return 0;

	*response = ipfs_core_http_response_new();
	struct HttpResponse* res = *response;
	res->content_type = "application/octet-stream";

	for (int i = 0; i < request->arguments->total; i++) {
		char* hash = (char*)libp2p_utils_vector_get(request->arguments, i);
		/* NULL-init: on a decode failure cid may be left untouched, and
		 * freeing stack garbage aborted the whole daemon (one bad
		 * /api/v0/dht/get key killed the node — found via the webui CAR
		 * get path falling through to dht/get) */
		struct Cid* cid = NULL;
		if (!ipfs_cid_decode_hash_from_base58((unsigned char*)hash, strlen(hash), &cid)) {
			if (cid != NULL)
				ipfs_cid_free(cid);
			cid = NULL;
			failedCount++;
			continue;
		}
		if (!local_node->routing->GetValue(local_node->routing, cid->hash, cid->hash_length, (void**)&res->bytes, &res->bytes_size)) {
			ipfs_cid_free(cid);
			cid = NULL;
			failedCount++;
			continue;
		}
		ipfs_cid_free(cid);
		break; // dht get returns first successful value
	}
	return failedCount < request->arguments->total;
}

/***
 * process dht commands
 * @param local_node the context
 * @param request the request
 * @param response where to put the results
 * @returns true(1) on success, false(0) otherwise
 */
static const char* http_param_value(struct HttpRequest* request, const char* name);
static int ipfs_core_http_process_dht_findprovs(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response);

int ipfs_core_http_process_dht(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	int retVal = 0;
	const char* sub = request->sub_command;   /* NULL for the bare /api/v0/dht path */
	if (sub != NULL && strcmp(sub, "provide") == 0) {
		// do a dht provide
		retVal = ipfs_core_http_process_dht_provide(local_node, request, response);
	} else if (sub != NULL && strcmp(sub, "get") == 0) {
		// do a dht get
		retVal = ipfs_core_http_process_dht_get(local_node, request, response);
	} else {
		/* Kubo style: /api/v0/dht?arg=<cid>&provide=true|findprovs=true —
		 * the action rides in query params, sub_command is NULL. strcmp on
		 * the NULL sub_command used to segfault the daemon. */
		const char* provide = http_param_value(request, "provide");
		const char* findprovs = http_param_value(request, "findprovs");
		if (provide != NULL && strcmp(provide, "false") != 0) {
			retVal = ipfs_core_http_process_dht_provide(local_node, request, response);
		} else if (findprovs != NULL && strcmp(findprovs, "false") != 0) {
			retVal = ipfs_core_http_process_dht_findprovs(local_node, request, response);
		}
	}
	return retVal;
}


int ipfs_core_http_process_swarm_connect(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** resp) {
	// get the address
	if (request->arguments == NULL || request->arguments->total < 0)
		return 0;
	const char* address = (char*)libp2p_utils_vector_get(request->arguments, 0);
	if (address == NULL)
		return 0;
	// attempt to connect
	struct MultiAddress* ma = multiaddress_new_from_string(address);
	if (ma == NULL) {
		libp2p_logger_error("http_request", "swarm_connect: Unable to convert %s to a MultiAddress.\n", address);
		return 0;
	}
	char* peer_id = multiaddress_get_peer_id(ma);
	if (peer_id != NULL && local_node->peerstore != NULL) {
		/* libp2p_peerstore_get_peer returns the peerstore's INTERNAL peer —
		 * never free it (observed: the peer_free calls that used to live
		 * here left a dangling pointer in the peerstore; the next DHT
		 * closest-peers walk read freed memory and crashed the daemon). */
		struct Libp2pPeer* existing = libp2p_peerstore_get_peer(local_node->peerstore, (const unsigned char*)peer_id, strlen(peer_id));
		if (existing != NULL && existing->sessionContext != NULL) {
			libp2p_logger_debug("http_request", "swarm_connect: Already connected to peer %s.\n", peer_id);
			free(peer_id);
			multiaddress_free(ma);
			*resp = ipfs_core_http_response_new();
			if (*resp == NULL) {
				return 0;
			}
			struct HttpResponse* response = *resp;
			response->content_type = "application/json";
			int json_len = 32 + strlen(address);
			response->bytes = (uint8_t*)malloc(json_len);
			if (response->bytes) {
				snprintf((char*)response->bytes, json_len, "{ \"Strings\": [ \"%s\"] }", address);
				response->bytes_size = strlen((char*)response->bytes);
			}
			return 1;
		}
	}
	if (peer_id != NULL)
		free(peer_id);
	peer_id = NULL;

	{ /* circuit relay dial: /p2p-circuit/ addresses go through the relay's
	   * hop CONNECT, then a full v2 handshake over the relayed stream. */
		if (strstr(address, "/p2p-circuit/") != NULL) {
			if (ipfs_relay_circuit_dial(local_node, address, NULL)) {
				struct Libp2pPeer* circ_peer = libp2p_peer_new_from_multiaddress(ma);
				if (circ_peer != NULL)
					libp2p_peerstore_add_peer(local_node->peerstore, circ_peer);
				*resp = ipfs_core_http_response_new();
				struct HttpResponse* response = *resp;
				if (response != NULL) {
					response->content_type = "application/json";
					int json_len = 64 + strlen(address);
					response->bytes = (uint8_t*)malloc(json_len);
					if (response->bytes) {
						snprintf((char*)response->bytes, json_len, "{ \"Strings\": [ \"connect %s success\"] }", multiaddress_get_peer_id(ma) ? multiaddress_get_peer_id(ma) : address);
						response->bytes_size = strlen((char*)response->bytes);
					}
				}
				multiaddress_free(ma);
				return 1;
			}
			libp2p_logger_error("http_request", "swarm_connect: circuit dial failed for %s.\n", address);
			multiaddress_free(ma);
			return 0;
		}
	}

	{ /* v2 WebSocket dial: /ws addresses go through libp2p_net_ws_dial and
	   * the shared v2 session pipeline. */
		const char* p2p = strstr(address, "/p2p/");
		if (p2p != NULL && strstr(address, "/ws") != NULL && strstr(address, "/wss") == NULL) {
			char wip[64];
			unsigned int wport = 0;
			char* peer_id_str = multiaddress_get_peer_id(ma);
			if (sscanf(address, "/ip4/%63[^/]/tcp/%u/ws", wip, &wport) == 2) {
				struct Libp2pV2Stream* ws = libp2p_net_ws_dial(wip, (uint16_t)wport);
				if (ws != NULL && ipfs_v2_session_over_stream(ws, peer_id_str,
				                                              &local_node->identity->private_key, local_node, NULL, address) == 0) {
					if (peer_id_str != NULL)
						free(peer_id_str);
					struct Libp2pPeer* ws_peer = libp2p_peer_new_from_multiaddress(ma);
					if (ws_peer != NULL)
						libp2p_peerstore_add_peer(local_node->peerstore, ws_peer);
					*resp = ipfs_core_http_response_new();
					struct HttpResponse* response = *resp;
					if (response != NULL) {
						response->content_type = "application/json";
						int json_len = 64 + strlen(address);
						response->bytes = (uint8_t*)malloc(json_len);
						if (response->bytes) {
							snprintf((char*)response->bytes, json_len, "{ \"Strings\": [ \"connect over ws success\"] }");
							response->bytes_size = strlen((char*)response->bytes);
						}
					}
					multiaddress_free(ma);
					return 1;
				}
				libp2p_logger_error("http_request", "swarm_connect: ws dial to %s failed.\n", address);
			}
			if (peer_id_str != NULL)
				free(peer_id_str);
		}
	}

	{ /* v2 first: dial TCP targets through the v2 stack and cache the
	   * session so reused connections are served v2 end to end. */
		const char* p2p = strstr(address, "/p2p/");
		if (p2p != NULL && strstr(address, "/quic-v1") == NULL && strstr(address, "/ws") == NULL) {
			size_t base_len = (size_t)(p2p - address);
			char* base = (char*)malloc(base_len + 1);
			char* peer_id_str = multiaddress_get_peer_id(ma);
			if (base != NULL) {
				memcpy(base, address, base_len);
				base[base_len] = 0;
				if (ipfs_v2_dial_cached(base, peer_id_str, &local_node->identity->private_key,
				                        local_node, NULL) == 0) {
					free(base);
					if (peer_id_str != NULL)
						free(peer_id_str);
					struct Libp2pPeer* v2_peer = libp2p_peer_new_from_multiaddress(ma);
					if (v2_peer != NULL) {
						/* The session is live; mark it so DHT candidate
						 * seeding (which filters on CONNECTED) sees it. */
						v2_peer->connection_type = CONNECTION_TYPE_CONNECTED;
						int added = libp2p_peerstore_add_peer(local_node->peerstore, v2_peer);
						DBG_SCOPE("swarm_connect", "v2 connected: added peer %s (id_size=%zu) to peerstore rc=%d peerstore=%p head=%p\n",
						          v2_peer->id ? v2_peer->id : "(null)", v2_peer->id_size, added,
						          (void*)local_node->peerstore, (void*)local_node->peerstore->head_entry);
					}
					*resp = ipfs_core_http_response_new();
					struct HttpResponse* response = *resp;
					if (response != NULL) {
						response->content_type = "application/json";
						int json_len = 32 + strlen(address);
						response->bytes = (uint8_t*)malloc(json_len);
						if (response->bytes) {
							snprintf((char*)response->bytes, json_len, "{ \"Strings\": [ \"%s\"] }", address);
							response->bytes_size = strlen((char*)response->bytes);
						}
					}
					multiaddress_free(ma);
					return 1;
				}
				free(base);
			}
			if (peer_id_str != NULL)
				free(peer_id_str);
		}
	}

	struct Libp2pPeer* new_peer = libp2p_peer_new_from_multiaddress(ma);
	if (!libp2p_peer_connect(local_node->dialer, new_peer, local_node->peerstore, local_node->repo->config->datastore, 30)) {
		/* Fallback for transports not handled by the legacy dialer. */
		int connected = 0;
#ifdef HAS_LSQUIC
		if (strstr(address, "/quic-v1") != NULL) {
			ipfs_v2_stream_bridge_t* bridge = NULL;
			if (ipfs_swarm_connect_v2_bridge(address, "/ipfs/id/1.0.0",
			                                 &local_node->identity->private_key,
			                                 &bridge) == 0) {
				libp2p_logger_info("http_request", "swarm_connect: Connected via QUIC v2 bridge to %s.\n", address);
				ipfs_v2_stream_free(bridge);
				connected = 1;
			} else {
				libp2p_logger_error("http_request", "swarm_connect: QUIC v2 bridge failed for %s.\n", address);
			}
		}
#endif
		if (!connected) {
			// Try transport registry for WebSocket and remaining transports.
			libp2p_stream_t* fallback_stream = NULL;
			if (transport_registry_dial(&local_node->transport_registry, address, &fallback_stream) == 0 && fallback_stream != NULL) {
				libp2p_logger_info("http_request", "swarm_connect: Connected via transport registry to %s.\n", address);
				fallback_stream->close(fallback_stream);
				connected = 1;
			}
		}
		if (connected) {
			libp2p_peerstore_add_peer(local_node->peerstore, new_peer);
		} else {
			libp2p_logger_error("http_request", "swarm_connect: Unable to connect to peer %s.\n", libp2p_peer_id_to_string(new_peer));
			libp2p_peer_free(new_peer);
			multiaddress_free(ma);
			return 0;
		}
	}
	*resp = ipfs_core_http_response_new();
	struct HttpResponse* response = *resp;
	if (response == NULL) {
		libp2p_logger_error("http_response", "swarm_connect: Unable to allocate memory for the response.\n");
		libp2p_peer_free(new_peer);
		multiaddress_free(ma);
		return 0;
	}
	response->content_type = "application/json";
	char* json = "{ \"Strings\": [ \"%s\"] }";
	response->bytes_size = strlen(json) + strlen(address) + 1;
	response->bytes = (uint8_t*)malloc(response->bytes_size);
	if (response->bytes == NULL) {
		response->bytes_size = 0;
		response->content_type = NULL;
		libp2p_peer_free(new_peer);
		multiaddress_free(ma);
		return 0;
	}
	sprintf((char*)response->bytes, json, address);
	// getting rid of the peer here will close the connection. That's not what we want
	//libp2p_peer_free(new_peer);
	multiaddress_free(ma);
	return 1;
}

int ipfs_core_http_process_swarm_peers(struct IpfsNode* local_node, struct HttpResponse** resp) {
	*resp = ipfs_core_http_response_new();
	struct HttpResponse* response = *resp;
	if (response == NULL)
		return 0;
	response->content_type = "application/json";

	/* Live v2 sessions (inbound listener + dialed cache) are the
	 * authoritative connection list; the peerstore's connection_type flag
	 * only tracks legacy sessions reliably (#42b). Merge: peerstore-
	 * CONNECTED entries (with their addrs) plus any v2 session peer id not
	 * already emitted. */
	char v2_ids[64][128];
	int n_v2 = 0;
	n_v2 += ipfs_v2_listen_sessions_snapshot(local_node, v2_ids + n_v2, 64 - n_v2);
	n_v2 += ipfs_v2_dial_sessions_snapshot(local_node, v2_ids + n_v2, 64 - n_v2);

	// Count connected peers and calculate buffer size
	size_t buf_size = 32 + (size_t)n_v2 * 512; // {"Peers":[]} + v2 entries (id + addr twice + JSON)
	struct Libp2pLinkedList* curr = local_node->peerstore->head_entry;
	while (curr) {
		struct PeerEntry* entry = (struct PeerEntry*)curr->item;
		if (entry && entry->peer && entry->peer->connection_type == CONNECTION_TYPE_CONNECTED) {
			// Rough estimate: {"Addr":"...","Peer":"...","Latency":"n/a","Muxer":"","Direction":0},
			struct Libp2pLinkedList* addr_curr = entry->peer->addr_head;
			while (addr_curr) {
				struct MultiAddress* ma = (struct MultiAddress*)addr_curr->item;
				if (ma && ma->string)
					buf_size += strlen(ma->string) * 2 + strlen(entry->peer->id) * 2 + 320;
				addr_curr = addr_curr->next;
			}
		}
		curr = curr->next;
	}

	response->bytes = (uint8_t*)malloc(buf_size);
	if (response->bytes == NULL) {
		response->bytes_size = 0;
		return 0;
	}

	char* ptr = (char*)response->bytes;
	ptr += sprintf(ptr, "{\"Peers\":[");
	int first_peer = 1;
	/* ids emitted from the peerstore pass, so the v2 pass can dedupe */
	char emitted[64][128];
	int n_emitted = 0;
	curr = local_node->peerstore->head_entry;
	while (curr) {
		struct PeerEntry* entry = (struct PeerEntry*)curr->item;
		if (entry && entry->peer && entry->peer->connection_type == CONNECTION_TYPE_CONNECTED) {
			struct Libp2pLinkedList* addr_curr = entry->peer->addr_head;
			while (addr_curr) {
				struct MultiAddress* ma = (struct MultiAddress*)addr_curr->item;
				if (ma && ma->string) {
					if (!first_peer)
						ptr += sprintf(ptr, ",");
					first_peer = 0;
					/* kubo verbose shape (verified against kubo 0.43 by the
					 * binary-swap gate): identify data is NESTED — there is no
					 * top-level Address; the webui reads Identify.Addresses */
					ptr += sprintf(ptr, "{\"Addr\":\"%s\",\"Peer\":\"%s\",\"Latency\":\"n/a\",\"Muxer\":\"\",\"Direction\":0,\"Identify\":{\"ID\":\"%s\",\"Addresses\":[\"%s\"]}}",
					               ma->string, entry->peer->id, entry->peer->id, ma->string);
					if (n_emitted < 64 && entry->peer->id != NULL) {
						snprintf(emitted[n_emitted], 128, "%s", entry->peer->id);
						n_emitted++;
					}
				}
				addr_curr = addr_curr->next;
			}
		}
		curr = curr->next;
	}
	/* v2 sessions not already listed. Addr comes from the peerstore when it
	 * knows one (bootstrap peers keep their config addrs there even when
	 * only a v2 session exists). get_peer returns the peerstore's INTERNAL
	 * peer: read-only, never free. */
	for (int i = 0; i < n_v2; i++) {
		int dup = 0;
		for (int j = 0; j < n_emitted; j++)
			if (strcmp(emitted[j], v2_ids[i]) == 0) {
				dup = 1;
				break;
			}
		if (dup)
			continue;
		const char* v2_addr = "";
		if (local_node->peerstore != NULL) {
			struct Libp2pPeer* ps = libp2p_peerstore_get_peer(local_node->peerstore,
			                                                  (const unsigned char*)v2_ids[i], strlen(v2_ids[i]));
			if (ps != NULL && ps->addr_head != NULL) {
				struct MultiAddress* ma = (struct MultiAddress*)ps->addr_head->item;
				if (ma != NULL && ma->string != NULL)
					v2_addr = ma->string;
			}
		}
		if (!first_peer)
			ptr += sprintf(ptr, ",");
		first_peer = 0;
		if (v2_addr[0] != 0)
			ptr += sprintf(ptr, "{\"Addr\":\"%s\",\"Peer\":\"%s\",\"Latency\":\"n/a\",\"Muxer\":\"\",\"Direction\":0,\"Identify\":{\"ID\":\"%s\",\"Addresses\":[\"%s\"]}}",
			               v2_addr, v2_ids[i], v2_ids[i], v2_addr);
		else
			ptr += sprintf(ptr, "{\"Addr\":\"\",\"Peer\":\"%s\",\"Latency\":\"n/a\",\"Muxer\":\"\",\"Direction\":0,\"Identify\":{\"ID\":\"%s\",\"Addresses\":[]}}",
			               v2_ids[i], v2_ids[i]);
	}
	ptr += sprintf(ptr, "]}");
	response->bytes_size = strlen((char*)response->bytes);
	return 1;
}

static int ipfs_core_http_process_bootstrap_list(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	(void)request;
	*response = ipfs_core_http_response_new();
	if (!*response)
		return 0;
	struct HttpResponse* res = *response;
	res->content_type = "application/json";
	FILE* out = open_memstream((char**)&res->bytes, &res->bytes_size);
	fprintf(out, "{\"Peers\":[");
	if (local_node->repo && local_node->repo->config && local_node->repo->config->bootstrap_peers) {
		struct Libp2pVector* peers = local_node->repo->config->bootstrap_peers;
		for (int i = 0; i < peers->total; i++) {
			struct IPFSAddr* addr = (struct IPFSAddr*)libp2p_utils_vector_get(peers, i);
			if (i > 0)
				fprintf(out, ",");
			fprintf(out, "\"%s\"", (addr && addr->entire_string) ? addr->entire_string : "");
		}
	}
	fprintf(out, "]}");
	fclose(out);
	return 1;
}

static int ipfs_core_http_process_swarm_addrs(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	(void)request;
	*response = ipfs_core_http_response_new();
	if (!*response)
		return 0;
	struct HttpResponse* res = *response;
	res->content_type = "application/json";
	const char* addr = (local_node && local_node->repo && local_node->repo->config && local_node->repo->config->addresses && local_node->repo->config->addresses->swarm_head && local_node->repo->config->addresses->swarm_head->item) ? (const char*)local_node->repo->config->addresses->swarm_head->item : "";
	int bytes_needed = 64 + (int)strlen(addr);
	res->bytes = (uint8_t*)malloc((size_t)bytes_needed);
	if (!res->bytes) {
		ipfs_core_http_response_free(res);
		*response = NULL;
		return 0;
	}
	snprintf((char*)res->bytes, (size_t)bytes_needed, "{\"Addrs\":[\"%s\"]}", addr);
	res->bytes_size = strlen((char*)res->bytes);
	return 1;
}

int ipfs_core_http_process_swarm(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	int retVal = 0;
	if (strcmp(request->sub_command, "connect") == 0) {
		// connect to a peer
		retVal = ipfs_core_http_process_swarm_connect(local_node, request, response);
	} else if (strcmp(request->sub_command, "peers") == 0) {
		retVal = ipfs_core_http_process_swarm_peers(local_node, response);
	} else if (strcmp(request->sub_command, "join") == 0) {
		/* #51: topic association — rendezvous on the topic via the DHT */
		if (request->arguments != NULL && request->arguments->total >= 1) {
			const char* topic = (char*)libp2p_utils_vector_get(request->arguments, 0);
			if (topic != NULL && ipfs_topic_assoc_join(local_node, topic)) {
				*response = ipfs_core_http_response_new();
				if (*response != NULL) {
					(*response)->content_type = "application/json";
					size_t n = strlen(topic) + 64;
					(*response)->bytes = (uint8_t*)malloc(n);
					if ((*response)->bytes != NULL) {
						snprintf((char*)(*response)->bytes, n, "{ \"Strings\": [ \"joined %s\"] }", topic);
						(*response)->bytes_size = strlen((char*)(*response)->bytes);
					}
					retVal = 1;
				}
			}
		}
	}
	return retVal;
}

static int ipfs_core_http_process_id(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	(void)request;
	*response = ipfs_core_http_response_new();
	if (!*response)
		return 0;
	struct HttpResponse* res = *response;
	res->content_type = "application/json";

	// Base64-encode the public key. RSA keeps the historical raw-DER form;
	// ed25519 (kubo-compatible) base64s the protobuf-encoded PublicKey.
	struct PublicKey id_pk;
	const unsigned char* pk_bytes = NULL;
	size_t pk_bytes_len = 0;
	unsigned char pk_pb[64];
	size_t pk_pb_len = 0;
	if (local_node->identity->private_key.key_type == KEYTYPE_ED25519) {
		if (repo_config_identity_public_key(local_node->identity, &id_pk)) {
			size_t cap = libp2p_crypto_public_key_protobuf_encode_size(&id_pk);
			if (cap <= sizeof(pk_pb) &&
			    libp2p_crypto_public_key_protobuf_encode(&id_pk, pk_pb, sizeof(pk_pb), &pk_pb_len)) {
				pk_bytes = pk_pb;
				pk_bytes_len = pk_pb_len;
			}
		}
	} else {
		pk_bytes = (const unsigned char*)local_node->identity->private_key.rsa.public_key_der;
		pk_bytes_len = local_node->identity->private_key.rsa.public_key_length;
	}
	size_t pk_b64_max = libp2p_crypto_encoding_base64_encode_size(pk_bytes_len);
	char* pk_b64 = malloc(pk_b64_max + 1);
	if (!pk_b64) {
		ipfs_core_http_response_free(res);
		*response = NULL;
		return 0;
	}
	size_t pk_b64_len = 0;
	libp2p_crypto_encoding_base64_encode(
	        pk_bytes,
	        pk_bytes_len,
	        (unsigned char*)pk_b64, pk_b64_max, &pk_b64_len);
	pk_b64[pk_b64_len] = '\0';

	// Build addresses array from swarm_head linked list
	char addr_buf[1024] = "";
	struct Libp2pLinkedList* curr = local_node->repo->config->addresses->swarm_head;
	int first = 1;
	while (curr) {
		if (!first)
			strncat(addr_buf, ",", sizeof(addr_buf) - strlen(addr_buf) - 1);
		strncat(addr_buf, "\"", sizeof(addr_buf) - strlen(addr_buf) - 1);
		strncat(addr_buf, (char*)curr->item, sizeof(addr_buf) - strlen(addr_buf) - 1);
		strncat(addr_buf, "\"", sizeof(addr_buf) - strlen(addr_buf) - 1);
		first = 0;
		curr = curr->next;
	}

	int bytes_needed = 256 + strlen(local_node->identity->peer->id) + pk_b64_len + strlen(addr_buf);
	res->bytes = (uint8_t*)malloc(bytes_needed);
	if (!res->bytes) {
		free(pk_b64);
		ipfs_core_http_response_free(res);
		*response = NULL;
		return 0;
	}
	snprintf((char*)res->bytes, bytes_needed,
	         "{"
	         "\"ID\":\"%s\","
	         "\"PublicKey\":\"%s\","
	         "\"Addresses\":[%s],"
	         "\"AgentVersion\":\"c-ipfs/%s\","
	         "\"ProtocolVersion\":\"ipfs/0.1.0\""
	         "}",
	         local_node->identity->peer->id,
	         pk_b64,
	         addr_buf,
	         C_IPFS_VERSION);
	res->bytes_size = strlen((char*)res->bytes);
	free(pk_b64);
	return 1;
}

static int ipfs_core_http_process_version_deps(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	(void)local_node;
	(void)request;
	*response = ipfs_core_http_response_new();
	if (!*response)
		return 0;
	struct HttpResponse* res = *response;
	res->content_type = "application/json";
	const char* msg = "[]";
	res->bytes = (uint8_t*)malloc(strlen(msg) + 1);
	if (!res->bytes) {
		ipfs_core_http_response_free(res);
		*response = NULL;
		return 0;
	}
	strcpy((char*)res->bytes, msg);
	res->bytes_size = strlen(msg);
	return 1;
}

static int ipfs_core_http_process_version(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	(void)local_node;
	(void)request;
	*response = ipfs_core_http_response_new();
	if (!*response)
		return 0;
	struct HttpResponse* res = *response;
	res->content_type = "application/json";
	/* kubo's System is <arch>/<goos>; report the real target, not a
	 * hardcoded string (the droplet answered "amd64/darwin" on linux) */
#if defined(__APPLE__)
	const char* sys_os = "darwin";
#elif defined(__linux__)
	const char* sys_os = "linux";
#else
	const char* sys_os = "unknown";
#endif
#if defined(__aarch64__) || defined(__arm64__)
	const char* sys_arch = "arm64";
#elif defined(__x86_64__)
	const char* sys_arch = "amd64";
#else
	const char* sys_arch = "unknown";
#endif
	char system_str[32];
	snprintf(system_str, sizeof(system_str), "%s/%s", sys_arch, sys_os);
	const char* format = "{\"Version\":\"%s\",\"Commit\":\"\",\"Repo\":\"18\",\"System\":\"%s\",\"Golang\":\"\"}";
	int bytes_needed = snprintf(NULL, 0, format, C_IPFS_VERSION, system_str);
	if (bytes_needed < 0) {
		ipfs_core_http_response_free(res);
		*response = NULL;
		return 0;
	}
	res->bytes = (uint8_t*)malloc((size_t)bytes_needed + 1);
	if (!res->bytes) {
		ipfs_core_http_response_free(res);
		*response = NULL;
		return 0;
	}
	snprintf((char*)res->bytes, (size_t)bytes_needed + 1, format, C_IPFS_VERSION, system_str);
	res->bytes_size = (size_t)bytes_needed;
	return 1;
}

static int ipfs_core_http_process_block_stat(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	if (!request->arguments || request->arguments->total < 1)
		return 0;
	char* hash = (char*)libp2p_utils_vector_get(request->arguments, 0);
	struct Cid* cid = NULL;
	if (!ipfs_cid_decode_hash_from_base58((unsigned char*)hash, strlen(hash), &cid)) {
		return 0;
	}
	struct Block* block = NULL;
	int retVal = ipfs_blockstore_get(local_node->blockstore->blockstoreContext, cid, &block);
	ipfs_cid_free(cid);
	if (!retVal || !block) {
		return 0;
	}
	*response = ipfs_core_http_response_new();
	if (!*response) {
		ipfs_block_free(block);
		return 0;
	}
	struct HttpResponse* res = *response;
	res->content_type = "application/json";
	char hash_str[256] = {0};
	if (!ipfs_cid_hash_to_base58(block->cid->hash, block->cid->hash_length, (unsigned char*)hash_str, 256)) {
		ipfs_block_free(block);
		ipfs_core_http_response_free(res);
		*response = NULL;
		return 0;
	}
	int bytes_needed = 64 + strlen(hash_str);
	res->bytes = (uint8_t*)malloc(bytes_needed);
	if (!res->bytes) {
		ipfs_block_free(block);
		ipfs_core_http_response_free(res);
		*response = NULL;
		return 0;
	}
	snprintf((char*)res->bytes, bytes_needed, "{\"Key\":\"%s\",\"Size\":%zu}", hash_str, block->data_length);
	res->bytes_size = strlen((char*)res->bytes);
	ipfs_block_free(block);
	return 1;
}

static int ipfs_core_http_process_block_get(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	if (!request->arguments || request->arguments->total < 1)
		return 0;
	char* hash = (char*)libp2p_utils_vector_get(request->arguments, 0);
	struct Cid* cid = NULL;
	if (!ipfs_cid_decode_hash_from_base58((unsigned char*)hash, strlen(hash), &cid)) {
		return 0;
	}
	struct Block* block = NULL;
	int retVal = ipfs_blockstore_get(local_node->blockstore->blockstoreContext, cid, &block);
	ipfs_cid_free(cid);
	if (!retVal || !block) {
		return 0;
	}
	*response = ipfs_core_http_response_new();
	if (!*response) {
		ipfs_block_free(block);
		return 0;
	}
	struct HttpResponse* res = *response;
	res->content_type = "application/vnd.ipld.raw";
	res->bytes = (uint8_t*)malloc(block->data_length);
	if (!res->bytes) {
		ipfs_core_http_response_free(res);
		*response = NULL;
		ipfs_block_free(block);
		return 0;
	}
	memcpy(res->bytes, block->data, block->data_length);
	res->bytes_size = block->data_length;
	ipfs_block_free(block);
	return 1;
}

static int ipfs_core_http_process_block_put(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	if (!request->data || request->data_size == 0)
		return 0;

	struct Block* block = ipfs_block_new_raw(request->data, request->data_size);
	if (!block)
		return 0;

	size_t written = 0;
	if (!ipfs_blockstore_put(local_node->blockstore->blockstoreContext, block, &written)) {
		ipfs_block_free(block);
		return 0;
	}

	char hash_str[256] = {0};
	if (!ipfs_cid_hash_to_base58(block->cid->hash, block->cid->hash_length, (unsigned char*)hash_str, 256)) {
		ipfs_block_free(block);
		return 0;
	}
	ipfs_block_free(block);

	*response = ipfs_core_http_response_new();
	if (!*response)
		return 0;
	struct HttpResponse* res = *response;
	res->content_type = "application/json";
	int bytes_needed = 64 + strlen(hash_str);
	res->bytes = (uint8_t*)malloc(bytes_needed);
	if (!res->bytes) {
		ipfs_core_http_response_free(res);
		*response = NULL;
		return 0;
	}
	snprintf((char*)res->bytes, bytes_needed, "{\"Key\":\"%s\",\"Size\":%zu}", hash_str, request->data_size);
	res->bytes_size = strlen((char*)res->bytes);
	return 1;
}

static int ipfs_core_http_process_cat(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	if (!request->arguments || request->arguments->total < 1)
		return 0;
	char* hash = (char*)libp2p_utils_vector_get(request->arguments, 0);
	/* CID/path arguments traverse link names (#40) */
	if (strchr(hash, '/') != NULL) {
		*response = ipfs_core_http_response_new();
		if (!*response)
			return 0;
		struct HttpResponse* pres = *response;
		pres->content_type = "application/octet-stream";
		FILE* pfile = open_memstream((char**)&pres->bytes, &pres->bytes_size);
		int pok = ipfs_exporter_cat_path(local_node, hash, pfile);
		fclose(pfile);
		if (!pok) {
			ipfs_core_http_response_free(pres);
			*response = NULL;
			return 0;
		}
		return 1;
	}
	struct Cid* cid = NULL;
	if (!ipfs_cid_decode_hash_from_base58((unsigned char*)hash, strlen(hash), &cid)) {
		return 0;
	}
	*response = ipfs_core_http_response_new();
	if (!*response) {
		ipfs_cid_free(cid);
		return 0;
	}
	struct HttpResponse* res = *response;
	res->content_type = "application/octet-stream";
	FILE* response_file = open_memstream((char**)&res->bytes, &res->bytes_size);
	int retVal = 0;
	if (cid->codec != CID_DAG_PROTOBUF) {
		/* non-dag-pb content (dag-cbor, raw, …): emit the raw block bytes —
		 * the unixfs walk would false-positive protobuf-decode them into
		 * garbage/empty output (kubo-relay Test 4 dag-cbor cat). Local
		 * blockstore first; on a miss fall through to the fetching path —
		 * get_node wraps fetched non-dag-pb bytes raw (the CI failure was
		 * emitting 404 for blocks that were fetchable but not yet local). */
		struct BlockstoreContext bsc;
		bsc.fs_repo = local_node->repo;
		struct Block* raw = NULL;
		if (ipfs_blockstore_get(&bsc, cid, &raw) && raw != NULL) {
			if (raw->data_length > 0)
				fwrite(raw->data, 1, raw->data_length, response_file);
			ipfs_block_free(raw);
			retVal = 1;
		} else if (local_node->exchange != NULL && local_node->exchange->GetBlock != NULL) {
			/* not local: fetch directly and emit raw. get_node is NOT used
			 * here — its dag-pb protobuf decode false-positives on dag-cbor
			 * bytes and yields an empty node (the cold-cat CI failure). The
			 * decoded v1 cid encodes a correct want (full binary CID). */
			struct Block* fb = NULL;
			if (local_node->exchange->GetBlock(local_node->exchange, cid, &fb) && fb != NULL) {
				if (fb->data_length > 0)
					fwrite(fb->data, 1, fb->data_length, response_file);
				ipfs_block_free(fb);
				retVal = 1;
			}
		}
	} else {
		retVal = ipfs_exporter_object_cat_to_file(local_node, cid->hash, cid->hash_length, response_file);
	}
	ipfs_cid_free(cid);
	fclose(response_file);
	if (!retVal) {
		ipfs_core_http_response_free(res);
		*response = NULL;
		return 0;
	}
	return 1;
}

static int ipfs_core_http_process_dht_put(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	if (!request->arguments || request->arguments->total < 2)
		return 0;
	char* key = (char*)libp2p_utils_vector_get(request->arguments, 0);
	char* value = (char*)libp2p_utils_vector_get(request->arguments, 1);
	int retVal = local_node->routing->PutValue(local_node->routing, (const unsigned char*)key, strlen(key), value, strlen(value));
	*response = ipfs_core_http_response_new();
	if (!*response)
		return 0;
	struct HttpResponse* res = *response;
	res->content_type = "application/json";
	const char* msg = "{\"Value\":{}}";
	res->bytes = (uint8_t*)malloc(strlen(msg) + 1);
	if (!res->bytes) {
		ipfs_core_http_response_free(res);
		*response = NULL;
		return 0;
	}
	strcpy((char*)res->bytes, msg);
	res->bytes_size = strlen(msg);
	return retVal;
}

static int ipfs_core_http_process_dht_findpeer(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	if (!request->arguments || request->arguments->total < 1)
		return 0;
	char* peer_id = (char*)libp2p_utils_vector_get(request->arguments, 0);
	struct Libp2pPeer* peer = NULL;
	int retVal = local_node->routing->FindPeer(local_node->routing, (const unsigned char*)peer_id, strlen(peer_id), &peer);
	*response = ipfs_core_http_response_new();
	if (!*response)
		return 0;
	struct HttpResponse* res = *response;
	res->content_type = "application/json";
	if (!retVal || !peer) {
		const char* msg = "{\"ID\":\"\"}";
		res->bytes = (uint8_t*)malloc(strlen(msg) + 1);
		if (res->bytes) {
			strcpy((char*)res->bytes, msg);
			res->bytes_size = strlen(msg);
		}
		return retVal ? 1 : 0;
	}
	int bytes_needed = 64 + (int)strlen(peer_id);
	res->bytes = (uint8_t*)malloc((size_t)bytes_needed);
	if (!res->bytes) {
		ipfs_core_http_response_free(res);
		*response = NULL;
		return 0;
	}
	snprintf((char*)res->bytes, (size_t)bytes_needed, "{\"ID\":\"%s\"}", peer->id ? peer->id : peer_id);
	res->bytes_size = strlen((char*)res->bytes);
	return 1;
}

static int ipfs_core_http_process_dht_findprovs(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	if (!request->arguments || request->arguments->total < 1)
		return 0;
	char* hash = (char*)libp2p_utils_vector_get(request->arguments, 0);
	struct Cid* cid = NULL;
	if (!ipfs_cid_decode_hash_from_base58((unsigned char*)hash, strlen(hash), &cid)) {
		return 0;
	}
	struct Libp2pVector* peers = NULL;
	int retVal = local_node->routing->FindProviders(local_node->routing, cid->hash, cid->hash_length, &peers);
	ipfs_cid_free(cid);
	*response = ipfs_core_http_response_new();
	if (!*response)
		return 0;
	struct HttpResponse* res = *response;
	res->content_type = "application/json";
	FILE* out = open_memstream((char**)&res->bytes, &res->bytes_size);
	fprintf(out, "{\"Extra\":\"\",\"ID\":\"\",\"Responses\":[");
	if (retVal && peers) {
		for (int i = 0; i < peers->total; i++) {
			struct Libp2pPeer* peer = (struct Libp2pPeer*)libp2p_utils_vector_get(peers, i);
			if (i > 0)
				fprintf(out, ",");
			fprintf(out, "{\"ID\":\"%s\",\"Addrs\":[", peer->id ? peer->id : "");
			int first = 1;
			for (struct Libp2pLinkedList* a = peer->addr_head; a != NULL; a = a->next) {
				struct MultiAddress* ma = (struct MultiAddress*)a->item;
				if (ma == NULL || ma->string == NULL)
					continue;
				fprintf(out, "%s\"%s\"", first ? "" : ",", ma->string);
				first = 0;
			}
			fprintf(out, "]}");
		}
	}
	fprintf(out, "],\"Type\":4}");
	fclose(out);
	if (peers)
		libp2p_utils_vector_free(peers);
	return 1;
}

/* kubo parity: pin/add and pin/rm accept bare CIDs (v0 base58 or v1
 * multibase) as well as /ipfs/<cid> and /ipns/<cid> path forms. */
static int pin_decode_cid_arg(const char* hash, struct Cid** cid) {
	if (hash == NULL)
		return 0;
	const char* start = hash;
	if (strncmp(start, "/ipfs/", 6) == 0)
		start += 6;
	else if (strncmp(start, "/ipns/", 6) == 0)
		start += 6;
	const char* slash = strchr(start, '/');
	size_t len = slash ? (size_t)(slash - start) : strlen(start);
	return ipfs_cid_decode_hash_from_base58((const unsigned char*)start, len, cid);
}

static int ipfs_core_http_process_pin_rm(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	if (!request->arguments || request->arguments->total < 1)
		return 0;
	char* hash = (char*)libp2p_utils_vector_get(request->arguments, 0);
	struct Cid* cid = NULL;
	if (!pin_decode_cid_arg(hash, &cid)) {
		return 0;
	}
	int retVal = ipfs_pin_rm(local_node->repo, cid->hash, cid->hash_length);
	ipfs_cid_free(cid);
	if (!retVal)
		return 0;
	*response = ipfs_core_http_response_new();
	if (!*response)
		return 0;
	struct HttpResponse* res = *response;
	res->content_type = "application/json";
	int bytes_needed = 32 + (int)strlen(hash);
	res->bytes = (uint8_t*)malloc((size_t)bytes_needed);
	if (!res->bytes) {
		ipfs_core_http_response_free(res);
		*response = NULL;
		return 0;
	}
	snprintf((char*)res->bytes, (size_t)bytes_needed, "{\"Pins\":[\"%s\"]}", hash);
	res->bytes_size = strlen((char*)res->bytes);
	return 1;
}

static int ipfs_core_http_process_pin_add(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	if (!request->arguments || request->arguments->total < 1)
		return 0;
	char* hash = (char*)libp2p_utils_vector_get(request->arguments, 0);
	struct Cid* cid = NULL;
	if (!pin_decode_cid_arg(hash, &cid)) {
		return 0;
	}
	PinMode mode = Recursive;
	// Check for "recursive" param
	if (request->params) {
		for (int i = 0; i < request->params->total; i++) {
			struct HttpParam* param = (struct HttpParam*)libp2p_utils_vector_get(request->params, i);
			if (param && param->name && strcmp(param->name, "recursive") == 0) {
				if (param->value && strcmp(param->value, "false") == 0)
					mode = Direct;
			}
		}
	}
	int retVal = ipfs_pin_add(local_node->repo, cid->hash, cid->hash_length, mode);
	ipfs_cid_free(cid);
	if (!retVal)
		return 0;
	*response = ipfs_core_http_response_new();
	if (!*response)
		return 0;
	struct HttpResponse* res = *response;
	res->content_type = "application/json";
	int bytes_needed = 32 + strlen(hash);
	res->bytes = (uint8_t*)malloc(bytes_needed);
	if (!res->bytes) {
		ipfs_core_http_response_free(res);
		*response = NULL;
		return 0;
	}
	snprintf((char*)res->bytes, bytes_needed, "{\"Pins\":[\"%s\"]}", hash);
	res->bytes_size = strlen((char*)res->bytes);
	return 1;
}

static int ipfs_core_http_process_pin_ls(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	(void)request;
	struct PinEntry* entries = ipfs_pin_load(local_node->repo);
	*response = ipfs_core_http_response_new();
	if (!*response)
		return 0;
	struct HttpResponse* res = *response;
	res->content_type = "application/json";
	FILE* out = open_memstream((char**)&res->bytes, &res->bytes_size);
	fprintf(out, "{");
	struct PinEntry* curr = entries;
	int first = 1;
	while (curr) {
		char hash_str[256] = {0};
		if (ipfs_cid_hash_to_base58(curr->hash, curr->hash_size, (unsigned char*)hash_str, 256)) {
			if (!first)
				fprintf(out, ",");
			fprintf(out, "\"%s\":{\"Type\":\"%s\"}", hash_str,
			        curr->mode == Recursive ? "recursive" : (curr->mode == Direct ? "direct" : "indirect"));
			first = 0;
		}
		curr = curr->next;
	}
	fprintf(out, "}");
	fclose(out);
	if (entries)
		ipfs_pin_entry_free(entries);
	return 1;
}


/* ---- pubsub API routes (#27/#17/#49): pub into the hub, ls/peers snapshots,
 * and the long-lived NDJSON sub stream (kubo shape, #49 phase 2) ---------- */

int ipfs_pubsub_hub_publish(struct IpfsNode* node, const char* topic, const uint8_t* data, size_t data_len);
int ipfs_pubsub_hub_topics_json(struct IpfsNode* node, char* out, size_t cap);
int ipfs_pubsub_hub_peers_json(struct IpfsNode* node, char* out, size_t cap);

/* kubo's HTTP pubsub layer carries topics multibase-encoded ('u' + unpadded
 * base64url); sub envelopes use the same encoding for data/seqno. Ours is a
 * lenient superset: args that don't decode are used verbatim (the legacy
 * plain-topic form). Decoded topics are C strings — embedded NULs truncate
 * (kubo allows arbitrary bytes; documented deviation). */
static char* pubsub_b64u_encode(const uint8_t* in, size_t in_len) {
	size_t cap = libp2p_crypto_encoding_base64_encode_size(in_len) + 1;
	unsigned char* tmp = (unsigned char*)malloc(cap);
	if (!tmp)
		return NULL;
	size_t written = 0;
	if (!libp2p_crypto_encoding_base64_encode(in, in_len, tmp, cap, &written)) {
		free(tmp);
		return NULL;
	}
	char* out = (char*)malloc(written + 2);
	if (!out) {
		free(tmp);
		return NULL;
	}
	size_t o = 0;
	out[o++] = 'u';
	for (size_t i = 0; i < written; i++) {
		unsigned char c = tmp[i];
		if (c == '+')
			c = '-';
		else if (c == '/')
			c = '_';
		else if (c == '=')
			break;
		out[o++] = (char)c;
	}
	out[o] = '\0';
	free(tmp);
	return out;
}

static char* pubsub_topic_from_arg(const char* arg) {
	if (arg == NULL)
		return NULL;
	if (arg[0] == 'u' && arg[1] != '\0') {
		size_t raw_len = strlen(arg + 1);
		size_t padded = raw_len + ((4 - (raw_len % 4)) % 4);
		char* b64 = (char*)malloc(padded + 1);
		if (b64) {
			size_t i;
			int valid = 1;
			for (i = 0; i < raw_len; i++) {
				char c = arg[1 + i];
				if (c == '-')
					c = '+';
				else if (c == '_')
					c = '/';
				else if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
				           (c >= '0' && c <= '9')))
					valid = 0;
				b64[i] = c;
			}
			for (; i < padded; i++)
				b64[i] = '=';
			b64[padded] = '\0';
			if (valid) {
				size_t cap = libp2p_crypto_encoding_base64_decode_size(padded) + 1;
				unsigned char* dec = (unsigned char*)malloc(cap);
				size_t dec_len = 0;
				if (dec && libp2p_crypto_encoding_base64_decode((unsigned char*)b64, padded, dec, cap, &dec_len) && dec_len > 0 && memchr(dec, 0, dec_len) == NULL) {
					dec[dec_len] = '\0';
					free(b64);
					return (char*)dec;
				}
				free(dec);
			}
			free(b64);
		}
	}
	return strdup(arg);
}

static int ipfs_core_http_process_pubsub_pub(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	if (!request->arguments || request->arguments->total < 1)
		return 0;
	char* topic = pubsub_topic_from_arg((char*)libp2p_utils_vector_get(request->arguments, 0));
	if (topic == NULL)
		return 0;
	/* kubo shape: message is the uploaded body (multipart part or raw);
	 * legacy shape: second positional arg. */
	const uint8_t* message = NULL;
	size_t message_len = 0;
	if (request->data != NULL && request->data_size > 0) {
		message = request->data;
		message_len = request->data_size;
	} else if (request->arguments->total >= 2) {
		message = (const uint8_t*)libp2p_utils_vector_get(request->arguments, 1);
		message_len = strlen((const char*)message);
	}
	int ok = message != NULL && ipfs_pubsub_hub_publish(local_node, topic, message, message_len) == 0;
	free(topic);
	if (!ok)
		return 0;
	*response = ipfs_core_http_response_new();
	if (!*response)
		return 0;
	(*response)->content_type = "application/json";
	(*response)->bytes = NULL;
	(*response)->bytes_size = 0;
	FILE* out = open_memstream((char**)&(*response)->bytes, &(*response)->bytes_size);
	fprintf(out, "{}");
	fclose(out);
	return 1;
}

static int ipfs_core_http_process_pubsub_ls(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	(void)request;
	*response = ipfs_core_http_response_new();
	if (!*response)
		return 0;
	(*response)->content_type = "application/json";
	(*response)->bytes = NULL;
	(*response)->bytes_size = 0;
	FILE* out = open_memstream((char**)&(*response)->bytes, &(*response)->bytes_size);
	/* kubo 0.43.1's HTTP ls: {"Strings":[...]} with every topic re-encoded
	 * as multibase-u base64url (its urlArgsEncoder; the kubo control run of
	 * test_pubsub_http.sh proved the shape). */
	char topics[64][128];
	size_t n = ipfs_pubsub_topics_collect(local_node, topics, 64);
	fprintf(out, "{\"Strings\":[");
	for (size_t i = 0; i < n; i++) {
		char* enc = pubsub_b64u_encode((const uint8_t*)topics[i], strlen(topics[i]));
		fprintf(out, "%s\"%s\"", i ? "," : "", enc ? enc : topics[i]);
		free(enc);
	}
	fprintf(out, "]}");
	fclose(out);
	return 1;
}

static int ipfs_core_http_process_pubsub_peers(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	(void)request;
	*response = ipfs_core_http_response_new();
	if (!*response)
		return 0;
	(*response)->content_type = "application/json";
	(*response)->bytes = NULL;
	(*response)->bytes_size = 0;
	FILE* out = open_memstream((char**)&(*response)->bytes, &(*response)->bytes_size);
	char buf[8192];
	ipfs_pubsub_hub_peers_json(local_node, buf, sizeof(buf));
	fprintf(out, "%s", buf);
	fclose(out);
	return 1;
}

/* #49 phase 2: /api/v0/pubsub/sub — long-lived chunked NDJSON stream, one
 * kubo envelope per line:
 *   {"from":"<peer id>","data":"u<b64url>","seqno":"u<b64url>","topicIDs":["u<topic>"]}
 * Takes over the client socket; returns 1 when the request was pubsub/sub
 * (stream finished, caller closes the socket), 0 for any other request.
 * api_send_resp_chunks() is NOT usable here: it appends the terminating
 * zero-chunk on every call. Kubo alignment: NO body keepalives on idle —
 * bare "\n" chunks break strict NDJSON deserializers; dead peers are
 * detected via TCP SO_KEEPALIVE instead. Uses MSG_NOSIGNAL so embedders
 * that do not ignore SIGPIPE process-wide are never killed by a disconnect. */

static ssize_t pubsub_send_nosignal(int fd, const void* buf, size_t len) {
#ifdef MSG_NOSIGNAL
	return send(fd, buf, len, MSG_NOSIGNAL);
#else
	return send(fd, buf, len, 0);
#endif
}

static int pubsub_stream_chunk(int fd, const void* buf, size_t len) {
	char head[16];
	int l = snprintf(head, sizeof(head), "%zx\r\n", len);
	if (l <= 0)
		return 0;
	if (pubsub_send_nosignal(fd, head, (size_t)l) != l)
		return 0;
	if (len > 0 && pubsub_send_nosignal(fd, buf, len) != (ssize_t)len)
		return 0;
	return pubsub_send_nosignal(fd, "\r\n", 2) == 2;
}

int ipfs_core_http_pubsub_sub_stream(struct IpfsNode* local_node, struct HttpRequest* request, int fd) {
	if (request == NULL || request->command == NULL || strcmp(request->command, "pubsub") != 0)
		return 0;
	if (request->sub_command == NULL || strcmp(request->sub_command, "sub") != 0)
		return 0;
	if (request->arguments == NULL || request->arguments->total < 1) {
		const char* bad = "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\n\r\n";
		(void)!write(fd, bad, strlen(bad));
		return 1;
	}
	char* topic = pubsub_topic_from_arg((char*)libp2p_utils_vector_get(request->arguments, 0));
	char* topic_mb = topic ? pubsub_b64u_encode((const uint8_t*)topic, strlen(topic)) : NULL;
	uint64_t sid = topic ? ipfs_pubsub_local_subscribe(local_node, topic) : 0;
	if (topic == NULL || topic_mb == NULL || sid == 0) {
		if (sid)
			ipfs_pubsub_local_unsubscribe(sid);
		free(topic);
		free(topic_mb);
		const char* err = "HTTP/1.1 500 Internal Server Error\r\nContent-Length: 0\r\n\r\n";
		(void)!write(fd, err, strlen(err));
		return 1;
	}
	{
		int one = 1;
		(void)setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
	}
	const char* hdr = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nServer: c-ipfs/" C_IPFS_VERSION "\r\nX-Chunked-Output: 1\r\nAccess-Control-Allow-Origin: *\r\nConnection: close\r\nTransfer-Encoding: chunked\r\n\r\n";
	if (write(fd, hdr, strlen(hdr)) != (ssize_t)strlen(hdr)) {
		ipfs_pubsub_local_unsubscribe(sid);
		free(topic);
		free(topic_mb);
		return 1;
	}
	libp2p_v2_logger_info("pubsub", "http sub: streaming topic %s (handle %llu)", topic, (unsigned long long)sid);
	for (;;) {
		uint8_t* data = NULL;
		size_t data_len = 0;
		char* from = NULL;
		uint8_t seqno[8];
		int has_seqno = 0;
		int64_t r = ipfs_pubsub_local_next(sid, 1000, &data, &data_len, &from, seqno, &has_seqno);
		if (r < 0)
			break; /* unsubscribed under us */
		if (r == 0) {
			/* idle: emit nothing (kubo NDJSON contract), but detect a
			 * disconnected client via poll + zero-byte peek so an abandoned
			 * stream does not pin its worker thread and subscription. */
			struct pollfd pfd = {.fd = fd, .events = POLLIN};
			if (poll(&pfd, 1, 0) > 0 && (pfd.revents & (POLLIN | POLLHUP | POLLERR))) {
				char probe;
				ssize_t pn = recv(fd, &probe, 1, MSG_PEEK);
				if (pn == 0 || (pn < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))
					break;
			}
			continue;
		}
		/* the envelope carries the publisher's ORIGINAL seqno; only
		 * seqno-less messages (never produced by kubo signers) get a
		 * synthesized one */
		if (!has_seqno) {
#ifdef __APPLE__
			arc4random_buf(seqno, sizeof(seqno));
#else
			/* musl has no arc4random_buf; getrandom(2) exists on glibc and
			 * musl alike. On hard failure fall back to a time mix — the
			 * seqno is dedup metadata, not key material. */
			size_t rnd_off = 0;
			while (rnd_off < sizeof(seqno)) {
				ssize_t rnd_r = getrandom(seqno + rnd_off, sizeof(seqno) - rnd_off, 0);
				if (rnd_r < 0) {
					if (errno == EINTR)
						continue;
					struct timespec rnd_ts;
					clock_gettime(CLOCK_REALTIME, &rnd_ts);
					for (size_t rnd_i = rnd_off; rnd_i < sizeof(seqno); rnd_i++)
						seqno[rnd_i] = (uint8_t)(rnd_ts.tv_nsec >> ((rnd_i % 8) * 8)) ^ (uint8_t)(rnd_i * 31);
					break;
				}
				rnd_off += (size_t)rnd_r;
			}
#endif
		}
		char* data_mb = pubsub_b64u_encode(data, data_len);
		char* seq_mb = pubsub_b64u_encode(seqno, sizeof(seqno));
		if (data_mb != NULL && seq_mb != NULL) {
			size_t cap = (from ? strlen(from) : 0) + strlen(data_mb) + strlen(seq_mb) + strlen(topic_mb) + 96;
			char* line = (char*)malloc(cap);
			if (line != NULL) {
				int n = snprintf(line, cap, "{\"from\":\"%s\",\"data\":\"%s\",\"seqno\":\"%s\",\"topicIDs\":[\"%s\"]}\n",
				                 from ? from : "", data_mb, seq_mb, topic_mb);
				if (n > 0 && !pubsub_stream_chunk(fd, line, (size_t)n)) {
					free(line);
					free(data_mb);
					free(seq_mb);
					free(data);
					free(from);
					break;
				}
				free(line);
			}
		}
		free(data_mb);
		free(seq_mb);
		free(data);
		free(from);
	}
	ipfs_pubsub_local_unsubscribe(sid);
	free(topic);
	free(topic_mb);
	libp2p_v2_logger_info("pubsub", "http sub: stream closed");
	return 1;
}

/* ---- #27: refs / ping / dns handlers ---------------------------------- */

static const char* http_param_value(struct HttpRequest* request, const char* name) {
	if (request->params == NULL)
		return NULL;
	for (size_t i = 0; i < request->params->total; i++) {
		struct HttpParam* p = (struct HttpParam*)libp2p_utils_vector_get(request->params, i);
		if (p != NULL && p->name != NULL && strcmp(p->name, name) == 0)
			return p->value;
	}
	return NULL;
}

/* render a NodeLink's target CID string (v0 Qm... or v1 bafy...) */
static int refs_link_to_string(const struct NodeLink* link, char** out) {
	struct Cid* cid = NULL;
	if (link->version == 1) {
		/* link->hash is the bare digest; v1 text form needs the full multihash */
		unsigned char mh[64];
		size_t mh_len = 0;
		if (link->hash_size != 32)
			return 0;
		if (mh_new(mh, MH_H_SHA2_256, link->hash, link->hash_size) < 0)
			return 0;
		mh_len = 34;
		cid = ipfs_cid_new(1, mh, mh_len, link->codec);
	} else {
		cid = ipfs_cid_new(0, link->hash, link->hash_size, CID_DAG_PROTOBUF);
	}
	if (cid == NULL)
		return 0;
	char* str = NULL;
	int ok = ipfs_cid_to_string(cid, &str) != NULL && str != NULL;
	ipfs_cid_free(cid);
	if (!ok)
		return 0;
	*out = str;
	return 1;
}

static int refs_walk(struct IpfsNode* node, const unsigned char* hash, size_t hash_size,
                     int recursive, struct CidSet* seen, FILE* out) {
	struct HashtableNode* hnode = NULL;
	if (!ipfs_exporter_get_node(node, hash, hash_size, &hnode) || hnode == NULL)
		return 0;
	struct NodeLink* link = hnode->head_link;
	while (link != NULL) {
		char* cid_str = NULL;
		struct Cid key;
		key.version = 0;
		key.codec = CID_DAG_PROTOBUF;
		key.hash = link->hash;
		key.hash_length = link->hash_size;
		int already = seen != NULL && ipfs_cid_set_has(seen, &key);
		if (!already) {
			if (seen != NULL)
				ipfs_cid_set_add(seen, &key, 0);
			if (refs_link_to_string(link, &cid_str)) {
				fprintf(out, "{\"Ref\":\"%s\"}\n", cid_str);
				free(cid_str);
			}
		}
		if (recursive)
			refs_walk(node, link->hash, link->hash_size, 1, seen, out);
		link = link->next;
	}
	ipfs_hashtable_node_free(hnode);
	return 1;
}

static int ipfs_core_http_process_refs(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	if (!request->arguments || request->arguments->total < 1)
		return 0;
	char* hash = (char*)libp2p_utils_vector_get(request->arguments, 0);
	struct Cid* cid = NULL;
	if (!ipfs_cid_decode_hash_from_base58((unsigned char*)hash, strlen(hash), &cid))
		return 0;
	int recursive = 0;
	const char* r = http_param_value(request, "r");
	if (r == NULL)
		r = http_param_value(request, "recursive");
	if (r != NULL && (strcmp(r, "true") == 0 || strcmp(r, "1") == 0))
		recursive = 1;

	*response = ipfs_core_http_response_new();
	if (!*response) {
		ipfs_cid_free(cid);
		return 0;
	}
	struct HttpResponse* res = *response;
	res->content_type = "application/json";
	FILE* out = open_memstream((char**)&res->bytes, &res->bytes_size);
	struct CidSet* seen = recursive ? ipfs_cid_set_new() : NULL;
	const unsigned char* dg = NULL;
	size_t dg_len = 0;
	int ok = ipfs_cid_digest(cid, &dg, &dg_len) &&
	         refs_walk(local_node, dg, dg_len, recursive, seen, out);
	fclose(out);
	if (seen != NULL)
		ipfs_cid_set_destroy(&seen);
	ipfs_cid_free(cid);
	if (!ok) {
		ipfs_core_http_response_free(*response);
		*response = NULL;
		return 0;
	}
	return 1;
}

static int ipfs_core_http_process_ping(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	if (!request->arguments || request->arguments->total < 1)
		return 0;
	const char* target = (char*)libp2p_utils_vector_get(request->arguments, 0);
	int count = 10;
	const char* c = http_param_value(request, "count");
	if (c != NULL && atoi(c) > 0)
		count = atoi(c);

	/* target: /ip4/<ip>/tcp/<port>[/p2p/<id>] or a bare connected peer id */
	char base[160] = {0};
	char peer_id[128] = {0};
	if (target[0] == '/') {
		const char* p2p = strstr(target, "/p2p/");
		size_t base_len = p2p != NULL ? (size_t)(p2p - target) : strlen(target);
		if (base_len >= sizeof(base))
			return 0;
		memcpy(base, target, base_len);
		if (p2p != NULL)
			snprintf(peer_id, sizeof(peer_id), "%s", p2p + 5);
	} else {
		snprintf(peer_id, sizeof(peer_id), "%s", target);
		/* peer-id-only ping needs an address; the daemon's mDNS/identify
		 * paths do not currently index peer->addr, so require a multiaddr */
		return 0;
	}

	*response = ipfs_core_http_response_new();
	if (!*response)
		return 0;
	struct HttpResponse* res = *response;
	res->content_type = "application/json";
	FILE* out = open_memstream((char**)&res->bytes, &res->bytes_size);

	struct YamuxSession* session = NULL;
	if (ipfs_v2_dial_cached(base, peer_id[0] != 0 ? peer_id : NULL,
	                        &local_node->identity->private_key, local_node, &session) != 0 ||
	    session == NULL) {
		fprintf(out, "{\"Success\":false,\"Time\":0,\"Text\":\"connect failed\"}\n");
		fclose(out);
		return 1;
	}
	struct Libp2pV2Stream* s = libp2p_yamux_stream_open(session);
	if (s == NULL) {
		fprintf(out, "{\"Success\":false,\"Time\":0,\"Text\":\"stream open failed\"}\n");
		fclose(out);
		return 1;
	}
	char proto[128];
	if (!libp2p_net_multistream_write_protocol(s, "/multistream/1.0.0\n") ||
	    !libp2p_net_multistream_read_protocol(s, proto, sizeof(proto)) ||
	    !libp2p_net_multistream_write_protocol(s, "/ipfs/ping/1.0.0\n") ||
	    !libp2p_net_multistream_read_protocol(s, proto, sizeof(proto)) ||
	    strcmp(proto, "/ipfs/ping/1.0.0\n") != 0) {
		fprintf(out, "{\"Success\":false,\"Time\":0,\"Text\":\"ping negotiation failed\"}\n");
		fclose(out);
		s->close(s);
		return 1;
	}
	for (int i = 0; i < count; i++) {
		unsigned char payload[32], echo[32];
		for (size_t j = 0; j < sizeof(payload); j++)
			payload[j] = (unsigned char)(rand() & 0xff);
		struct timeval t1, t2;
		gettimeofday(&t1, NULL);
		if (s->write(s, payload, sizeof(payload)) != (ssize_t)sizeof(payload))
			break;
		size_t got = 0;
		while (got < sizeof(echo)) {
			ssize_t r = s->read(s, echo + got, sizeof(echo) - got);
			if (r <= 0)
				break;
			got += (size_t)r;
		}
		gettimeofday(&t2, NULL);
		if (got != sizeof(echo) || memcmp(payload, echo, sizeof(payload)) != 0)
			break;
		long us = (t2.tv_sec - t1.tv_sec) * 1000000L + (t2.tv_usec - t1.tv_usec);
		fprintf(out, "{\"Success\":true,\"Time\":%ld,\"Text\":\"\"}\n", us);
	}
	fclose(out);
	s->close(s);
	return 1;
}

static int ipfs_core_http_process_dns(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	(void)local_node;
	if (!request->arguments || request->arguments->total < 1)
		return 0;
	char* domain = (char*)libp2p_utils_vector_get(request->arguments, 0);
	char* path = NULL;
	int dns_err = ipfs_dnslink_resolve(&path, domain);
	if (dns_err != 0 || path == NULL) {
		libp2p_logger_error("http_request", "dns resolve of %s failed: %d (%s)\n", domain, dns_err,
		                    dns_err > 0 && dns_err < 27 ? Err[dns_err] : "?");
		return 0;
	}
	*response = ipfs_core_http_response_new();
	if (!*response) {
		free(path);
		return 0;
	}
	struct HttpResponse* res = *response;
	res->content_type = "application/json";
	res->bytes = NULL;
	res->bytes_size = 0;
	FILE* out = open_memstream((char**)&res->bytes, &res->bytes_size);
	fprintf(out, "{\"Path\":\"%s\"}\n", path);
	fclose(out);
	free(path);
	return 1;
}

/* The handler only builds the response; the actual stop runs on a detached
 * worker after a short delay so the HTTP response flushes before the
 * listener sockets go down (kubo does the same async dance). Before this,
 * /api/v0/shutdown answered "Shutdown initiated" and did NOTHING — the
 * daemon survived its own shutdown command. */
static void* http_shutdown_worker(void* arg) {
	(void)arg;
	usleep(200 * 1000);
	ipfs_daemon_stop(); /* signals the RPC listener + the null loop; the
	                     * daemon's join then runs the exit path (#6
	                     * goaway-all, api_stop, node free) */
	return NULL;
}

static int ipfs_core_http_process_shutdown(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	(void)local_node;
	(void)request;
	*response = ipfs_core_http_response_new();
	if (!*response)
		return 0;
	struct HttpResponse* res = *response;
	res->content_type = "application/json";
	const char* msg = "{\"Message\":\"Shutdown initiated\"}";
	res->bytes = (uint8_t*)malloc(strlen(msg) + 1);
	if (!res->bytes) {
		ipfs_core_http_response_free(res);
		*response = NULL;
		return 0;
	}
	strcpy((char*)res->bytes, msg);
	res->bytes_size = strlen(msg);
	pthread_t tid;
	if (pthread_create(&tid, NULL, http_shutdown_worker, NULL) == 0)
		pthread_detach(tid);
	return 1;
}

static int ipfs_core_http_process_repo_version(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	(void)local_node;
	(void)request;
	*response = ipfs_core_http_response_new();
	if (!*response)
		return 0;
	struct HttpResponse* res = *response;
	res->content_type = "application/json";
	const char* msg = "{\"Version\":\"18\"}";
	res->bytes = (uint8_t*)malloc(strlen(msg) + 1);
	if (!res->bytes) {
		ipfs_core_http_response_free(res);
		*response = NULL;
		return 0;
	}
	strcpy((char*)res->bytes, msg);
	res->bytes_size = strlen(msg);
	return 1;
}

static int ipfs_core_http_process_repo_gc(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	(void)request;
	size_t reclaimed = 0;
	int retVal = ipfs_gc_collect(local_node->repo, &reclaimed);
	if (!retVal)
		return 0;
	*response = ipfs_core_http_response_new();
	if (!*response)
		return 0;
	struct HttpResponse* res = *response;
	res->content_type = "application/json";
	int bytes_needed = 64;
	res->bytes = (uint8_t*)malloc(bytes_needed);
	if (!res->bytes) {
		ipfs_core_http_response_free(res);
		*response = NULL;
		return 0;
	}
	snprintf((char*)res->bytes, bytes_needed, "{\"Key\":\"\",\"Error\":\"\",\"Size\":%zu}", reclaimed);
	res->bytes_size = strlen((char*)res->bytes);
	return 1;
}

static int ipfs_core_http_process_add(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	if (!request->data || request->data_size == 0)
		return 0;

	char tmpfile[512];
	const char* tmpdir = getenv("TMPDIR");
	if (!tmpdir)
		tmpdir = "/tmp";
	int tmpfile_len = snprintf(tmpfile, sizeof(tmpfile), "%s/ipfs_api_add_XXXXXX", tmpdir);
	if (tmpfile_len < 0 || (size_t)tmpfile_len >= sizeof(tmpfile)) {
		libp2p_logger_error("http_request", "ipfs_core_http_process_add: temp path too long\n");
		return 0;
	}
	int fd = mkstemp(tmpfile);
	if (fd < 0) {
		libp2p_logger_error("http_request", "ipfs_core_http_process_add: mkstemp failed: %s\n", strerror(errno));
		return 0;
	}
	if (write(fd, request->data, request->data_size) != (ssize_t)request->data_size) {
		libp2p_logger_error("http_request", "ipfs_core_http_process_add: write failed: %s\n", strerror(errno));
		close(fd);
		unlink(tmpfile);
		return 0;
	}
	close(fd);

	struct HashtableNode* node = NULL;
	size_t bytes_written = 0;
	int retVal = ipfs_import_file(NULL, tmpfile, &node, local_node, &bytes_written, 0);
	unlink(tmpfile);
	if (!retVal || !node)
		return 0;

	/* kubo parity: add pins by default — without this, added content
	 * (ipfswatch's whole purpose) does not survive a repo gc. Recursive
	 * from the returned root covers the whole imported tree. A pin
	 * failure is logged, not fatal (the add itself succeeded). */
	if (!ipfs_pin_add(local_node->repo, node->hash, node->hash_size, Recursive))
		libp2p_logger_error("http_request", "add: pin failed for the imported root\n");

	char hash_str[256] = {0};
	if (!ipfs_cid_hash_to_base58(node->hash, node->hash_size, (unsigned char*)hash_str, 256)) {
		ipfs_hashtable_node_free(node);
		return 0;
	}
	ipfs_hashtable_node_free(node);

	*response = ipfs_core_http_response_new();
	if (!*response)
		return 0;
	struct HttpResponse* res = *response;
	res->content_type = "application/json";
	/* kubo parity: Name echoes the uploaded part's filename (basename),
	 * empty for raw-body posts. JSON-escaped. */
	char name_esc[512];
	{
		const char* nm = request->filename != NULL ? request->filename : "";
		const char* slash = strrchr(nm, '/');
		if (slash != NULL)
			nm = slash + 1;
		size_t o = 0;
		for (const char* s = nm; *s != '\0' && o + 7 < sizeof(name_esc); s++) {
			unsigned char c = (unsigned char)*s;
			if (c == '"' || c == '\\') {
				name_esc[o++] = '\\';
				name_esc[o++] = (char)c;
			} else if (c < 0x20) {
				o += snprintf(name_esc + o, sizeof(name_esc) - o, "\\u%04x", c);
			} else {
				name_esc[o++] = (char)c;
			}
		}
		name_esc[o] = '\0';
	}
	int bytes_needed = 128 + strlen(hash_str) + (int)strlen(name_esc);
	res->bytes = (uint8_t*)malloc(bytes_needed);
	if (!res->bytes) {
		ipfs_core_http_response_free(res);
		*response = NULL;
		return 0;
	}
	snprintf((char*)res->bytes, bytes_needed, "{\"Name\":\"%s\",\"Hash\":\"%s\",\"Size\":\"%zu\"}", name_esc, hash_str, bytes_written);
	res->bytes_size = strlen((char*)res->bytes);
	return 1;
}

static int ipfs_core_http_process_dag_get(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	if (!request->arguments || request->arguments->total < 1)
		return 0;
	char* hash = (char*)libp2p_utils_vector_get(request->arguments, 0);
	struct Cid* cid = NULL;
	if (!ipfs_cid_decode_hash_from_base58((unsigned char*)hash, strlen(hash), &cid)) {
		return 0;
	}
	struct HashtableNode* node = NULL;
	int retVal = ipfs_merkledag_get(cid->hash, cid->hash_length, &node, local_node->repo);
	ipfs_cid_free(cid);
	if (!retVal || !node)
		return 0;

	*response = ipfs_core_http_response_new();
	if (!*response) {
		ipfs_hashtable_node_free(node);
		return 0;
	}
	struct HttpResponse* res = *response;
	res->content_type = "application/json";
	FILE* out = open_memstream((char**)&res->bytes, &res->bytes_size);

	// Base64-encode data if present
	fprintf(out, "{\"data\":\"");
	if (node->data && node->data_size > 0) {
		size_t b64_max = libp2p_crypto_encoding_base64_encode_size(node->data_size);
		char* b64 = malloc(b64_max + 1);
		if (b64) {
			size_t b64_len = 0;
			libp2p_crypto_encoding_base64_encode(node->data, node->data_size, (unsigned char*)b64, b64_max, &b64_len);
			b64[b64_len] = '\0';
			fprintf(out, "%s", b64);
			free(b64);
		}
	}
	fprintf(out, "\",\"links\":[");
	struct NodeLink* link = node->head_link;
	int first = 1;
	while (link) {
		char link_hash[256] = {0};
		if (ipfs_cid_hash_to_base58(link->hash, link->hash_size, (unsigned char*)link_hash, 256)) {
			if (!first)
				fprintf(out, ",");
			fprintf(out, "{\"Name\":\"%s\",\"Hash\":\"%s\",\"Size\":%zu}",
			        link->name ? link->name : "", link_hash, link->t_size);
			first = 0;
		}
		link = link->next;
	}
	fprintf(out, "]}");
	fclose(out);
	ipfs_hashtable_node_free(node);
	return 1;
}

static int ipfs_core_http_process_dag_put(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	if (!request->data || request->data_size == 0)
		return 0;

	struct HashtableNode* node = NULL;
	if (!ipfs_hashtable_node_protobuf_decode(request->data, request->data_size, &node)) {
		return 0;
	}

	size_t bytes_written = 0;
	if (!ipfs_merkledag_add(node, local_node->repo, &bytes_written)) {
		ipfs_hashtable_node_free(node);
		return 0;
	}

	char hash_str[256] = {0};
	if (!ipfs_cid_hash_to_base58(node->hash, node->hash_size, (unsigned char*)hash_str, 256)) {
		ipfs_hashtable_node_free(node);
		return 0;
	}
	ipfs_hashtable_node_free(node);

	*response = ipfs_core_http_response_new();
	if (!*response)
		return 0;
	struct HttpResponse* res = *response;
	res->content_type = "application/json";
	int bytes_needed = 64 + strlen(hash_str);
	res->bytes = (uint8_t*)malloc(bytes_needed);
	if (!res->bytes) {
		ipfs_core_http_response_free(res);
		*response = NULL;
		return 0;
	}
	snprintf((char*)res->bytes, bytes_needed, "{\"Cid\":{\"\":\"%s\"}}", hash_str);
	res->bytes_size = strlen((char*)res->bytes);
	return 1;
}

static int ipfs_core_http_process_get(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	// get is functionally identical to cat for raw content retrieval
	return ipfs_core_http_process_cat(local_node, request, response);
}

static int ipfs_core_http_process_resolve(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	if (!request->arguments || request->arguments->total < 1)
		return 0;
	char* path = (char*)libp2p_utils_vector_get(request->arguments, 0);
	char* result = NULL;
	if (!ipfs_namesys_resolver_resolve(local_node, path, 1, &result) || !result) {
		return 0;
	}
	*response = ipfs_core_http_response_new();
	if (!*response) {
		if (result)
			free(result);
		return 0;
	}
	struct HttpResponse* res = *response;
	res->content_type = "application/json";
	int bytes_needed = 32 + (int)strlen(result);
	res->bytes = (uint8_t*)malloc((size_t)bytes_needed);
	if (!res->bytes) {
		ipfs_core_http_response_free(res);
		*response = NULL;
		free(result);
		return 0;
	}
	snprintf((char*)res->bytes, (size_t)bytes_needed, "{\"Path\":\"%s\"}", result);
	res->bytes_size = strlen((char*)res->bytes);
	free(result);
	return 1;
}

static int ipfs_core_http_process_config_show(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	(void)request;
	if (!local_node || !local_node->repo || !local_node->repo->path)
		return 0;
	char config_path[4096];
	snprintf(config_path, sizeof(config_path), "%s/config", local_node->repo->path);
	FILE* f = fopen(config_path, "r");
	if (!f)
		return 0;
	fseek(f, 0, SEEK_END);
	long sz = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (sz < 0) {
		fclose(f);
		return 0;
	}
	*response = ipfs_core_http_response_new();
	if (!*response) {
		fclose(f);
		return 0;
	}
	struct HttpResponse* res = *response;
	res->content_type = "application/json";
	res->bytes = (uint8_t*)malloc((size_t)sz + 1);
	if (!res->bytes) {
		ipfs_core_http_response_free(res);
		*response = NULL;
		fclose(f);
		return 0;
	}
	size_t read = fread(res->bytes, 1, (size_t)sz, f);
	res->bytes[read] = 0;
	res->bytes_size = read;
	fclose(f);
	/* Redact private-key material: the RPC listener may be reachable off
	 * host, and base64 is encoding, not encryption (Copilot security audit,
	 * SECURITY-REVIEW.md Finding 1, 2026-12-08). The identity section's
	 * PrivKey value is replaced in-place; everything else passes through
	 * verbatim. Refuses to serve the unredacted config when the value is
	 * too long for the buffer rather than truncating mid-secret. */
	char* pk = strstr((char*)res->bytes, "\"PrivKey\"");
	if (pk != NULL) {
		char* colon = strchr(pk, ':');
		char* q1 = colon ? strchr(colon, '"') : NULL;
		char* q2 = q1 ? strchr(q1 + 1, '"') : NULL;
		if (colon != NULL && q1 != NULL && q2 != NULL) {
			static const char redacted[] = "<redacted>";
			size_t secret_len = (size_t)(q2 - (q1 + 1));
			if (secret_len >= sizeof(redacted) - 1) {
				memmove(q1 + 1 + sizeof(redacted) - 1, q2,
				        strlen(q2) + 1);
				memcpy(q1 + 1, redacted, sizeof(redacted) - 1);
				res->bytes_size = strlen((char*)res->bytes);
			} else {
				/* secret shorter than the marker (unexpected): drop the
				 * whole response rather than leak a partial key */
				ipfs_core_http_response_free(res);
				*response = NULL;
				return 0;
			}
		}
	}
	return 1;
}

static int ipfs_core_http_process_key_list(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	(void)request;
	*response = ipfs_core_http_response_new();
	if (!*response)
		return 0;
	struct HttpResponse* res = *response;
	res->content_type = "application/json";
	char* peer_id = (local_node && local_node->identity && local_node->identity->peer) ? local_node->identity->peer->id : "";
	int bytes_needed = 64 + (int)strlen(peer_id);
	res->bytes = (uint8_t*)malloc((size_t)bytes_needed);
	if (!res->bytes) {
		ipfs_core_http_response_free(res);
		*response = NULL;
		return 0;
	}
	snprintf((char*)res->bytes, (size_t)bytes_needed, "{\"Keys\":[{\"Name\":\"self\",\"Id\":\"%s\"}]}", peer_id);
	res->bytes_size = strlen((char*)res->bytes);
	return 1;
}

static int ipfs_core_http_process_commands(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	(void)local_node;
	(void)request;
	*response = ipfs_core_http_response_new();
	if (!*response)
		return 0;
	struct HttpResponse* res = *response;
	res->content_type = "application/json";
	const char* msg = "[\"add\",\"cat\",\"get\",\"ls\",\"id\",\"version\",\"block\",\"dag\",\"pin\",\"repo\",\"config\",\"bootstrap\",\"swarm\",\"key\",\"name\",\"resolve\",\"object\",\"shutdown\",\"commands\"]";
	res->bytes = (uint8_t*)malloc(strlen(msg) + 1);
	if (!res->bytes) {
		ipfs_core_http_response_free(res);
		*response = NULL;
		return 0;
	}
	strcpy((char*)res->bytes, msg);
	res->bytes_size = strlen(msg);
	return 1;
}

static int ipfs_core_http_process_diag_sys(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	(void)local_node;
	(void)request;
	*response = ipfs_core_http_response_new();
	if (!*response)
		return 0;
	struct HttpResponse* res = *response;
	res->content_type = "application/json";
	const char* msg = "{\"Memory\":{\"Sys\":0},\"NumGoroutine\":1}";
	res->bytes = (uint8_t*)malloc(strlen(msg) + 1);
	if (!res->bytes) {
		ipfs_core_http_response_free(res);
		*response = NULL;
		return 0;
	}
	strcpy((char*)res->bytes, msg);
	res->bytes_size = strlen(msg);
	return 1;
}

static int ipfs_core_http_process_stats_repo(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	(void)request;
	*response = ipfs_core_http_response_new();
	if (!*response)
		return 0;
	struct HttpResponse* res = *response;
	res->content_type = "application/json";
	long long size_bytes = 0, num_objects = 0;
	const char* repo_path = "";
	if (local_node != NULL && local_node->repo != NULL && local_node->repo->path != NULL) {
		repo_path = local_node->repo->path;
		ipfs_repo_fsrepo_stat_path(repo_path, &size_bytes, &num_objects);
	}
	char msg[900];
	snprintf(msg, sizeof(msg),
	         "{\"RepoSize\":%lld,\"StorageMax\":0,\"NumObjects\":%lld,\"RepoPath\":\"%s\",\"Version\":\"fs-repo@18\"}",
	         size_bytes, num_objects, repo_path);
	res->bytes = (uint8_t*)malloc(strlen(msg) + 1);
	if (!res->bytes) {
		ipfs_core_http_response_free(res);
		*response = NULL;
		return 0;
	}
	strcpy((char*)res->bytes, msg);
	res->bytes_size = strlen(msg);
	return 1;
}

/* cadence (c-ipfs extension, #53b): the node's adopted bitcoin cadence —
 * height/tip/source plus weeble/wobble anchored on (now, height). */
static int ipfs_core_http_process_cadence(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	(void)request;
	*response = ipfs_core_http_response_new();
	if (!*response)
		return 0;
	struct HttpResponse* res = *response;
	res->content_type = "application/json";
	char msg[512];
	if (!ipfs_btc_cadence_state_json(local_node, msg, sizeof(msg))) {
		ipfs_core_http_response_free(res);
		*response = NULL;
		return 0;
	}
	res->bytes = (uint8_t*)malloc(strlen(msg) + 1);
	if (!res->bytes) {
		ipfs_core_http_response_free(res);
		*response = NULL;
		return 0;
	}
	strcpy((char*)res->bytes, msg);
	res->bytes_size = strlen(msg);
	return 1;
}

static int ipfs_core_http_process_stats_bw(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	(void)local_node;
	(void)request;
	*response = ipfs_core_http_response_new();
	if (!*response)
		return 0;
	struct HttpResponse* res = *response;
	res->content_type = "application/json";
	/* totals from the v2 yamux payload counters; rates are deltas between
	 * successive calls (kubo shape). Static state is fine: one API server. */
	static unsigned long long last_in = 0, last_out = 0;
	static time_t last_ts = 0;
	unsigned long long total_in = 0, total_out = 0;
	libp2p_yamux_bw_totals(&total_in, &total_out);
	time_t now = time(NULL);
	double elapsed = (last_ts != 0 && now > last_ts) ? (double)(now - last_ts) : 0.0;
	double rate_in = elapsed > 0 ? (double)(total_in - last_in) / elapsed : 0.0;
	double rate_out = elapsed > 0 ? (double)(total_out - last_out) / elapsed : 0.0;
	last_in = total_in;
	last_out = total_out;
	last_ts = now;
	char msg[160];
	snprintf(msg, sizeof(msg), "{\"TotalIn\":%llu,\"TotalOut\":%llu,\"RateIn\":%.0f,\"RateOut\":%.0f}",
	         total_in, total_out, rate_in, rate_out);
	res->bytes = (uint8_t*)malloc(strlen(msg) + 1);
	if (!res->bytes) {
		ipfs_core_http_response_free(res);
		*response = NULL;
		return 0;
	}
	strcpy((char*)res->bytes, msg);
	res->bytes_size = strlen(msg);
	return 1;
}

static int ipfs_core_http_process_stats_dht(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	(void)local_node;
	(void)request;
	*response = ipfs_core_http_response_new();
	if (!*response)
		return 0;
	struct HttpResponse* res = *response;
	res->content_type = "application/json";
	const char* msg = "{\"Buckets\":[],\"TableSize\":0}";
	res->bytes = (uint8_t*)malloc(strlen(msg) + 1);
	if (!res->bytes) {
		ipfs_core_http_response_free(res);
		*response = NULL;
		return 0;
	}
	strcpy((char*)res->bytes, msg);
	res->bytes_size = strlen(msg);
	return 1;
}

static int ipfs_core_http_process_stats_bitswap(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	(void)local_node;
	(void)request;
	*response = ipfs_core_http_response_new();
	if (!*response)
		return 0;
	struct HttpResponse* res = *response;
	res->content_type = "application/json";
	const char* msg = "{\"BlocksReceived\":0,\"BlocksSent\":0,\"DataReceived\":0,\"DataSent\":0,\"DupBlksReceived\":0,\"DupDataReceived\":0,\"MessagesReceived\":0,\"MessagesSent\":0,\"Peers\":[]}";
	res->bytes = (uint8_t*)malloc(strlen(msg) + 1);
	if (!res->bytes) {
		ipfs_core_http_response_free(res);
		*response = NULL;
		return 0;
	}
	strcpy((char*)res->bytes, msg);
	res->bytes_size = strlen(msg);
	return 1;
}

static int ipfs_core_http_process_ls(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	if (!request->arguments || request->arguments->total < 1)
		return 0;
	char* hash = (char*)libp2p_utils_vector_get(request->arguments, 0);
	/* CID/path arguments traverse link names (#40); the walker also serves
	 * plain CIDs, so use it whenever it can */
	{
		*response = ipfs_core_http_response_new();
		if (!*response)
			return 0;
		struct HttpResponse* pres = *response;
		pres->content_type = "application/json";
		FILE* pfile = open_memstream((char**)&pres->bytes, &pres->bytes_size);
		int pok = ipfs_exporter_ls_path(local_node, hash, pfile);
		fclose(pfile);
		if (pok)
			return 1;
		ipfs_core_http_response_free(pres);
		*response = NULL;
	}
	struct Cid* cid = NULL;
	if (!ipfs_cid_decode_hash_from_base58((unsigned char*)hash, strlen(hash), &cid)) {
		return 0;
	}
	struct HashtableNode* node = NULL;
	int retVal = ipfs_merkledag_get(cid->hash, cid->hash_length, &node, local_node->repo);
	if (!retVal || !node) {
		ipfs_cid_free(cid);
		return 0;
	}

	*response = ipfs_core_http_response_new();
	if (!*response) {
		ipfs_hashtable_node_free(node);
		ipfs_cid_free(cid);
		return 0;
	}
	struct HttpResponse* res = *response;
	res->content_type = "application/json";
	FILE* out = open_memstream((char**)&res->bytes, &res->bytes_size);
	fprintf(out, "{\"Objects\":[{\"Hash\":\"%s\",\"Links\":[", hash);
	struct NodeLink* link = node->head_link;
	int first = 1;
	while (link) {
		char link_hash[256] = {0};
		if (ipfs_cid_hash_to_base58(link->hash, link->hash_size, (unsigned char*)link_hash, 256)) {
			if (!first)
				fprintf(out, ",");
			int type = 2; // default to file
			if (link->name && strlen(link->name) > 0 && link->name[strlen(link->name) - 1] == '/') {
				type = 1; // directory
			}
			fprintf(out, "{\"Name\":\"%s\",\"Hash\":\"%s\",\"Size\":%zu,\"Type\":%d}",
			        link->name ? link->name : "", link_hash, link->t_size, type);
			first = 0;
		}
		link = link->next;
	}
	fprintf(out, "]}]}");
	fclose(out);
	ipfs_hashtable_node_free(node);
	ipfs_cid_free(cid);
	return 1;
}

/***
 * Process the parameters passed in from an http request
 * @param local_node the context
 * @param request the request
 * @param response the response
 * @returns true(1) on success, false(0) otherwise.
 */
int ipfs_core_http_request_process(struct IpfsNode* local_node, struct HttpRequest* request, struct HttpResponse** response) {
	if (request == NULL)
		return 0;
	int retVal = 0;

	if (strcmp(request->command, "name") == 0) {
		retVal = ipfs_core_http_process_name(local_node, request, response);
	} else if (strcmp(request->command, "object") == 0 && request->sub_command && strcmp(request->sub_command, "stat") == 0) {
		retVal = ipfs_core_http_process_object_stat(local_node, request, response);
	} else if (strcmp(request->command, "object") == 0 && request->sub_command && strcmp(request->sub_command, "data") == 0) {
		retVal = ipfs_core_http_process_object_data(local_node, request, response);
	} else if (strcmp(request->command, "object") == 0 && request->sub_command && strcmp(request->sub_command, "links") == 0) {
		retVal = ipfs_core_http_process_object_links(local_node, request, response);
	} else if (strcmp(request->command, "object") == 0 && request->sub_command && strcmp(request->sub_command, "new") == 0) {
		retVal = ipfs_core_http_process_object_new(local_node, request, response);
	} else if (strcmp(request->command, "object") == 0) {
		retVal = ipfs_core_http_process_object(local_node, request, response);
	} else if (strcmp(request->command, "routing") == 0 && request->sub_command && strcmp(request->sub_command, "findprovs") == 0) {
		retVal = ipfs_core_http_process_dht_findprovs(local_node, request, response);
	} else if (strcmp(request->command, "routing") == 0 && request->sub_command && strcmp(request->sub_command, "get") == 0) {
		retVal = ipfs_core_http_process_dht_get(local_node, request, response);
	} else if (strcmp(request->command, "routing") == 0 && request->sub_command && strcmp(request->sub_command, "put") == 0) {
		retVal = ipfs_core_http_process_dht_put(local_node, request, response);
	} else if (strcmp(request->command, "routing") == 0 && request->sub_command && strcmp(request->sub_command, "findpeer") == 0) {
		retVal = ipfs_core_http_process_dht_findpeer(local_node, request, response);
	} else if (strcmp(request->command, "dht") == 0 && request->sub_command && strcmp(request->sub_command, "findprovs") == 0) {
		retVal = ipfs_core_http_process_dht_findprovs(local_node, request, response);
	} else if (strcmp(request->command, "dht") == 0 && request->sub_command && strcmp(request->sub_command, "get") == 0) {
		retVal = ipfs_core_http_process_dht_get(local_node, request, response);
	} else if (strcmp(request->command, "dht") == 0 && request->sub_command && strcmp(request->sub_command, "put") == 0) {
		retVal = ipfs_core_http_process_dht_put(local_node, request, response);
	} else if (strcmp(request->command, "dht") == 0 && request->sub_command && strcmp(request->sub_command, "findpeer") == 0) {
		retVal = ipfs_core_http_process_dht_findpeer(local_node, request, response);
	} else if (strcmp(request->command, "dht") == 0) {
		retVal = ipfs_core_http_process_dht(local_node, request, response);
	} else if (strcmp(request->command, "swarm") == 0 && request->sub_command && strcmp(request->sub_command, "addrs") == 0) {
		retVal = ipfs_core_http_process_swarm_addrs(local_node, request, response);
	} else if (strcmp(request->command, "swarm") == 0) {
		retVal = ipfs_core_http_process_swarm(local_node, request, response);
	} else if (strcmp(request->command, "bootstrap") == 0 && request->sub_command && strcmp(request->sub_command, "list") == 0) {
		retVal = ipfs_core_http_process_bootstrap_list(local_node, request, response);
	} else if (strcmp(request->command, "id") == 0) {
		retVal = ipfs_core_http_process_id(local_node, request, response);
	} else if (strcmp(request->command, "version") == 0 && request->sub_command && strcmp(request->sub_command, "deps") == 0) {
		retVal = ipfs_core_http_process_version_deps(local_node, request, response);
	} else if (strcmp(request->command, "version") == 0) {
		retVal = ipfs_core_http_process_version(local_node, request, response);
	} else if (strcmp(request->command, "block") == 0 && request->sub_command && strcmp(request->sub_command, "get") == 0) {
		retVal = ipfs_core_http_process_block_get(local_node, request, response);
	} else if (strcmp(request->command, "block") == 0 && request->sub_command && strcmp(request->sub_command, "put") == 0) {
		retVal = ipfs_core_http_process_block_put(local_node, request, response);
	} else if (strcmp(request->command, "block") == 0 && request->sub_command && strcmp(request->sub_command, "stat") == 0) {
		retVal = ipfs_core_http_process_block_stat(local_node, request, response);
	} else if (strcmp(request->command, "cat") == 0) {
		retVal = ipfs_core_http_process_cat(local_node, request, response);
	} else if (strcmp(request->command, "get") == 0) {
		retVal = ipfs_core_http_process_get(local_node, request, response);
	} else if (strcmp(request->command, "add") == 0) {
		retVal = ipfs_core_http_process_add(local_node, request, response);
	} else if (strcmp(request->command, "dag") == 0 && request->sub_command && strcmp(request->sub_command, "get") == 0) {
		retVal = ipfs_core_http_process_dag_get(local_node, request, response);
	} else if (strcmp(request->command, "dag") == 0 && request->sub_command && strcmp(request->sub_command, "put") == 0) {
		retVal = ipfs_core_http_process_dag_put(local_node, request, response);
	} else if (strcmp(request->command, "ls") == 0) {
		retVal = ipfs_core_http_process_ls(local_node, request, response);
	} else if (strcmp(request->command, "stats") == 0 && request->sub_command && strcmp(request->sub_command, "bitswap") == 0) {
		retVal = ipfs_core_http_process_stats_bitswap(local_node, request, response);
	} else if (strcmp(request->command, "stats") == 0 && request->sub_command && strcmp(request->sub_command, "dht") == 0) {
		retVal = ipfs_core_http_process_stats_dht(local_node, request, response);
	} else if (strcmp(request->command, "stats") == 0 && request->sub_command && strcmp(request->sub_command, "bw") == 0) {
		retVal = ipfs_core_http_process_stats_bw(local_node, request, response);
	} else if (strcmp(request->command, "stats") == 0 && request->sub_command && strcmp(request->sub_command, "repo") == 0) {
		retVal = ipfs_core_http_process_stats_repo(local_node, request, response);
	} else if (strcmp(request->command, "repo") == 0 && request->sub_command && strcmp(request->sub_command, "stat") == 0) {
		/* kubo name for stats/repo — the webui and kubo-rpc-client call this */
		retVal = ipfs_core_http_process_stats_repo(local_node, request, response);
	} else if (strcmp(request->command, "diag") == 0 && request->sub_command && strcmp(request->sub_command, "sys") == 0) {
		retVal = ipfs_core_http_process_diag_sys(local_node, request, response);
	} else if (strcmp(request->command, "cadence") == 0) {
		retVal = ipfs_core_http_process_cadence(local_node, request, response);
	} else if (strcmp(request->command, "commands") == 0) {
		retVal = ipfs_core_http_process_commands(local_node, request, response);
	} else if (strcmp(request->command, "key") == 0 && request->sub_command && strcmp(request->sub_command, "list") == 0) {
		retVal = ipfs_core_http_process_key_list(local_node, request, response);
	} else if (strcmp(request->command, "config") == 0 && request->sub_command && strcmp(request->sub_command, "show") == 0) {
		retVal = ipfs_core_http_process_config_show(local_node, request, response);
	} else if (strcmp(request->command, "resolve") == 0) {
		retVal = ipfs_core_http_process_resolve(local_node, request, response);
	} else if (strcmp(request->command, "pin") == 0 && request->sub_command && strcmp(request->sub_command, "add") == 0) {
		retVal = ipfs_core_http_process_pin_add(local_node, request, response);
	} else if (strcmp(request->command, "pin") == 0 && request->sub_command && strcmp(request->sub_command, "ls") == 0) {
		retVal = ipfs_core_http_process_pin_ls(local_node, request, response);
	} else if (strcmp(request->command, "pin") == 0 && request->sub_command && strcmp(request->sub_command, "rm") == 0) {
		retVal = ipfs_core_http_process_pin_rm(local_node, request, response);
	} else if (strcmp(request->command, "repo") == 0 && request->sub_command && strcmp(request->sub_command, "gc") == 0) {
		retVal = ipfs_core_http_process_repo_gc(local_node, request, response);
	} else if (strcmp(request->command, "repo") == 0 && request->sub_command && strcmp(request->sub_command, "version") == 0) {
		retVal = ipfs_core_http_process_repo_version(local_node, request, response);
	} else if (strcmp(request->command, "pubsub") == 0 && request->sub_command && strcmp(request->sub_command, "pub") == 0) {
		retVal = ipfs_core_http_process_pubsub_pub(local_node, request, response);
	} else if (strcmp(request->command, "pubsub") == 0 && request->sub_command && strcmp(request->sub_command, "ls") == 0) {
		retVal = ipfs_core_http_process_pubsub_ls(local_node, request, response);
	} else if (strcmp(request->command, "pubsub") == 0 && request->sub_command && strcmp(request->sub_command, "peers") == 0) {
		retVal = ipfs_core_http_process_pubsub_peers(local_node, request, response);
	} else if (strcmp(request->command, "refs") == 0) {
		retVal = ipfs_core_http_process_refs(local_node, request, response);
	} else if (strcmp(request->command, "ping") == 0) {
		retVal = ipfs_core_http_process_ping(local_node, request, response);
	} else if (strcmp(request->command, "dns") == 0) {
		retVal = ipfs_core_http_process_dns(local_node, request, response);
	} else if (strcmp(request->command, "shutdown") == 0) {
		retVal = ipfs_core_http_process_shutdown(local_node, request, response);
	}
	return retVal;
}

/**
 * just builds the basics of an http api url
 * @param local_node where to get the ip and port
 * @returns a string in the form of "http://127.0.0.1:5001/api/v0" (or whatever was in the config file for the API)
 */
char* ipfs_core_http_request_build_url_start(struct IpfsNode* local_node) {
	char* host = NULL;
	char port[10] = "";
	struct MultiAddress* ma = multiaddress_new_from_string(local_node->repo->config->addresses->api);
	if (ma == NULL)
		return NULL;
	if (!multiaddress_get_ip_address(ma, &host)) {
		multiaddress_free(ma);
		return 0;
	}
	int portInt = multiaddress_get_ip_port(ma);
	sprintf(port, "%d", portInt);
	int len = 18 + strlen(host) + strlen(port);
	char* retVal = malloc(len);
	if (retVal != NULL) {
		sprintf(retVal, "http://%s:%s/api/v0", host, port);
	}
	free(host);
	multiaddress_free(ma);
	return retVal;
}

/***
 * Adds commands to url
 * @param request the request
 * @param url the starting url, and will hold the results (i.e. http://127.0.0.1:5001/api/v0/<command>/<sub_command>
 * @returns true(1) on success, otherwise false(0)
 */
int ipfs_core_http_request_add_commands(struct HttpRequest* request, char** url) {
	// command
	int addl_length = strlen(request->command) + 2;
	char* string1 = (char*)malloc(strlen(*url) + addl_length);
	if (string1 != NULL) {
		sprintf(string1, "%s/%s", *url, request->command);
		free(*url);
		*url = string1;
		// sub_command
		if (request->sub_command != NULL) {
			addl_length = strlen(request->sub_command) + 2;
			string1 = (char*)malloc(strlen(*url) + addl_length);
			sprintf(string1, "%s/%s", *url, request->sub_command);
			free(*url);
			*url = string1;
		}
	}
	return string1 != NULL;
}

/***
 * Add parameters and arguments to the URL
 * @param request the request
 * @param url the url to continue to build
 */
int ipfs_core_http_request_add_parameters(struct HttpRequest* request, char** url) {
	// params
	if (request->params != NULL) {
		for (int i = 0; i < request->params->total; i++) {
			struct HttpParam* curr_param = (struct HttpParam*)libp2p_utils_vector_get(request->params, i);
			int len = strlen(curr_param->name) + strlen(curr_param->value) + 2;
			char* str = (char*)malloc(strlen(*url) + len);
			if (str == NULL) {
				return 0;
			}
			sprintf(str, "%s/%s=%s", *url, curr_param->name, curr_param->value);
			free(*url);
			*url = str;
		}
	}
	// args
	if (request->arguments != NULL) {
		int isFirst = 1;
		for (int i = 0; i < request->arguments->total; i++) {
			char* arg = (char*)libp2p_utils_vector_get(request->arguments, i);
			int len = strlen(arg) + strlen(*url) + 6;
			char* str = (char*)malloc(len);
			if (str == NULL)
				return 0;
			if (isFirst)
				sprintf(str, "%s?arg=%s", *url, arg);
			else
				sprintf(str, "%s&arg=%s", *url, arg);
			free(*url);
			*url = str;
		}
	}
	return 1;
}

struct curl_string {
	char* ptr;
	size_t len;
};

size_t curl_cb(void* ptr, size_t size, size_t nmemb, struct curl_string* str) {
	size_t new_len = str->len + size * nmemb;
	str->ptr = realloc(str->ptr, new_len + 1);
	if (str->ptr != NULL) {
		memcpy(str->ptr + str->len, ptr, size * nmemb);
		str->ptr[new_len] = '\0';
		str->len = new_len;
	}
	return size * nmemb;
}

/**
 * Do an HTTP Get to the local API
 * @param local_node the context
 * @param request the request
 * @param result the results
 * @param result_size the size of the results
 * @returns true(1) on success, false(0) on error
 */
int ipfs_core_http_request_get(struct IpfsNode* local_node, struct HttpRequest* request, char** result, size_t* result_size) {
	if (request == NULL || request->command == NULL)
		return 0;

	char* url = ipfs_core_http_request_build_url_start(local_node);
	if (url == NULL)
		return 0;

	if (!ipfs_core_http_request_add_commands(request, &url)) {
		free(url);
		return 0;
	}

	if (!ipfs_core_http_request_add_parameters(request, &url)) {
		free(url);
		return 0;
	}

	// do the GET using libcurl
	CURL* curl;
	CURLcode res;
	struct curl_string s;
	s.len = 0;
	s.ptr = malloc(1);
	s.ptr[0] = '\0';

	curl = curl_easy_init();
	if (!curl) {
		return 0;
	}
	curl_easy_setopt(curl, CURLOPT_URL, url);
	curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_cb);
	curl_easy_setopt(curl, CURLOPT_WRITEDATA, &s);
	res = curl_easy_perform(curl);
	curl_easy_cleanup(curl);
	if (res == CURLE_OK) {
		if (strcmp(s.ptr, "404 page not found") != 0) {
			*result = s.ptr;
			*result_size = s.len;
		} else
			res = -1;
	} else {
		libp2p_logger_error("http_request", "Results of [%s] returned failure. Return value: %d.\n", url, res);
		if (s.ptr != NULL)
			free(s.ptr);
	}
	return res == CURLE_OK;
}

/**
 * Do an HTTP Post to the local API
 * @param local_node the context
 * @param request the request
 * @param result the results
 * @param result_size the size of the results
 * @param data the array with post data
 * @param data_size the data length
 * @returns true(1) on success, false(0) on error
 */
int ipfs_core_http_request_post(struct IpfsNode* local_node, struct HttpRequest* request, char** result, size_t* result_size, char* data, size_t data_size) {
	if (request == NULL || request->command == NULL || data == NULL)
		return 0;

	char* url = ipfs_core_http_request_build_url_start(local_node);
	if (url == NULL)
		return 0;

	if (!ipfs_core_http_request_add_commands(request, &url)) {
		free(url);
		return 0;
	}

	if (!ipfs_core_http_request_add_parameters(request, &url)) {
		free(url);
		return 0;
	}

	// do the POST using libcurl
	CURL* curl;
	CURLcode res;
	struct curl_string s;
	s.len = 0;
	s.ptr = malloc(1);
	s.ptr[0] = '\0';

	struct curl_httppost *post = NULL, *last = NULL;
	CURLFORMcode curl_form_ret = curl_formadd(&post, &last,
	                                          CURLFORM_COPYNAME, "filename",
	                                          CURLFORM_PTRCONTENTS, data,
	                                          CURLFORM_CONTENTTYPE, "application/octet-stream",
	                                          CURLFORM_FILENAME, "",
	                                          CURLFORM_CONTENTSLENGTH, data_size,
	                                          CURLFORM_END);


	if (CURL_FORMADD_OK != curl_form_ret) {
		// i'm always getting curl_form_ret == 4 here
		// it means CURL_FORMADD_UNKNOWN_OPTION
		// what i'm doing wrong?
		fprintf(stderr, "curl_form_ret = %d\n", (int)curl_form_ret);
		return 0;
	}

	curl = curl_easy_init();
	if (!curl) {
		return 0;
	}
	curl_easy_setopt(curl, CURLOPT_URL, url);
	curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_cb);
	curl_easy_setopt(curl, CURLOPT_WRITEDATA, &s);
	curl_easy_setopt(curl, CURLOPT_HTTPPOST, post);
	res = curl_easy_perform(curl);
	curl_easy_cleanup(curl);
	if (res == CURLE_OK) {
		if (strcmp(s.ptr, "404 page not found") != 0) {
			*result = s.ptr;
			*result_size = s.len;
		} else
			res = -1;
	} else {
		//libp2p_logger_error("http_request", "Results of [%s] returned failure. Return value: %d.\n", url, res);
		fprintf(stderr, "Results of [%s] returned failure. Return value: %d.\n", url, res);
		if (s.ptr != NULL)
			free(s.ptr);
	}
	return res == CURLE_OK;
}
