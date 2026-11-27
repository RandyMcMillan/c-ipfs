/**
 * /ipfs/ping/1.0.0 protocol: responder handler + CLI client.
 *
 * Wire: after multistream-select, the initiator sends 32-byte payloads and
 * the responder echoes each one back, until the stream closes. Messages are
 * msgio varint-length-delimited (applied by the multistream write path and
 * by the v2 dispatch adapter on the serve side).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/time.h>

#include "libp2p/conn/dialer.h"
#include "libp2p/utils/debug.h"
#include "libp2p/net/protocol.h"
#include "libp2p/net/stream.h"
#include "libp2p/os/utils.h"
#include "libp2p/utils/vector.h"
#include "ipfs/core/daemon.h"
#include "ipfs/core/ipfs_node.h"
#include "ipfs/importer/resolver.h"
#include "ipfs/repo/init.h"
#include "multiaddr/multiaddr.h"

#define IPFS_PING_PROTOCOL_ID "/ipfs/ping/1.0.0\n"
#define IPFS_PING_PAYLOAD_SIZE 32
#define IPFS_PING_DEFAULT_COUNT 10

int ipfs_ping_can_handle(const struct StreamMessage* msg) {
	if (msg == NULL || msg->data == NULL || msg->data_size == 0)
		return 0;
	size_t id_len = strlen(IPFS_PING_PROTOCOL_ID);
	return msg->data_size >= id_len &&
	       strncmp((char*)msg->data, IPFS_PING_PROTOCOL_ID, id_len) == 0;
}

int ipfs_ping_shutdown_handler(void* context) {
	(void)context;
	return 1;
}

/***
 * Responder: echo every data payload back until the stream closes. The first
 * message is the multistream proposal (pre-queued by the v2 dispatcher) and
 * is not echoed.
 */
int ipfs_ping_handle_message(const struct StreamMessage* msg, struct Stream* stream, void* protocol_context) {
	(void)protocol_context;
	if (stream == NULL)
		return -1;
	DBG_SCOPE("ping", "handle_message: entered, first msg %zu bytes\n",
	          msg ? msg->data_size : 0);

	const struct StreamMessage* current = msg;
	int is_proposal = 1;
	struct StreamMessage* owned = NULL;

	for (;;) {
		if (!is_proposal && current != NULL && current->data != NULL && current->data_size > 0) {
			DBG_SCOPE("ping", "handle_message: echoing %zu bytes\n", current->data_size);
			struct StreamMessage echo;
			echo.data = current->data;
			echo.data_size = current->data_size;
			echo.error_number = 0;
			if (!stream->write(stream->stream_context, &echo)) {
				DBG_SCOPE("ping", "handle_message: echo write failed\n");
				break;
			}
		}
		is_proposal = 0;
		if (owned != NULL) {
			libp2p_stream_message_free(owned);
			owned = NULL;
		}
		current = NULL;
		if (!stream->read(stream->stream_context, &owned, 5) || owned == NULL) {
			DBG_SCOPE("ping", "handle_message: read ended\n");
			break;
		}
		DBG_SCOPE("ping", "handle_message: read %zu bytes\n", owned->data_size);
		current = owned;
	}
	if (owned != NULL)
		libp2p_stream_message_free(owned);
	DBG_SCOPE("ping", "handle_message: done\n");
	return 1;
}

struct Libp2pProtocolHandler* ipfs_ping_build_protocol_handler(void) {
	struct Libp2pProtocolHandler* handler = libp2p_protocol_handler_new();
	if (handler != NULL) {
		handler->context = NULL;
		handler->CanHandle = ipfs_ping_can_handle;
		handler->HandleMessage = ipfs_ping_handle_message;
		handler->Shutdown = ipfs_ping_shutdown_handler;
	}
	return handler;
}

int ipfs_ping(int argc, char **argv)
{
	int retVal = 0;
	struct IpfsNode* node = NULL;
	struct Libp2pPeer* peer_to_ping = NULL;
	char* repo_path = NULL;
	char* id = NULL;
	struct timeval time1, time2;
	long time_us;

	if (argc < 3) {
		fprintf(stderr, "Usage: ipfs ping <peer-id> | <ip> <port> | <multiaddr>\n");
		goto exit;
	}

	if (!ipfs_repo_get_directory(argc, argv, &repo_path)) {
		fprintf(stderr, "Unable to open repo: %s\n", repo_path != NULL ? repo_path : "(default)");
		goto exit;
	}

	if (!ipfs_node_online_new(repo_path, &node)) {
		fprintf(stderr, "Unable to start online node.\n");
		goto exit;
	}

	if (argv[2][0] == '/') {
		/* full multiaddr form, e.g. /ip4/127.0.0.1/tcp/4001/p2p/<peerid> */
		struct MultiAddress* ma = multiaddress_new_from_string(argv[2]);
		if (ma == NULL) {
			fprintf(stderr, "Invalid multiaddr: %s\n", argv[2]);
			goto exit;
		}
		char* pid = multiaddress_get_peer_id(ma);
		if (pid == NULL) {
			fprintf(stderr, "Multiaddr is missing a /p2p/ peer id: %s\n", argv[2]);
			multiaddress_free(ma);
			goto exit;
		}
		peer_to_ping = libp2p_peer_new();
		if (peer_to_ping == NULL) {
			free(pid);
			multiaddress_free(ma);
			goto exit;
		}
		peer_to_ping->id = pid;
		peer_to_ping->id_size = strlen(pid);
		peer_to_ping->addr_head = libp2p_utils_linked_list_new();
		peer_to_ping->addr_head->item = ma;
		libp2p_peerstore_add_peer(node->peerstore, peer_to_ping);
	} else if (argc >= 4) {
		/* ip + port form */
		char* str = malloc(strlen(argv[2]) + strlen(argv[3]) + 100);
		if (str == NULL)
			goto exit;
		sprintf(str, "/ip4/%s/tcp/%s", argv[2], argv[3]);
		peer_to_ping = libp2p_peer_new();
		if (peer_to_ping == NULL) {
			free(str);
			goto exit;
		}
		peer_to_ping->addr_head = libp2p_utils_linked_list_new();
		peer_to_ping->addr_head->item = multiaddress_new_from_string(str);
		peer_to_ping->id = str;
		peer_to_ping->id_size = strlen(str);
	} else {
		/* bare peer id: resolve through the usual paths */
		fprintf(stderr, "Looking up peer %s\n", argv[2]);
		peer_to_ping = ipfs_resolver_find_peer(argv[2], node);
		if (peer_to_ping == NULL) {
			fprintf(stderr, "Unable to resolve peer %s\n", argv[2]);
			goto exit;
		}
	}

	if (peer_to_ping->id != NULL) {
		id = malloc(peer_to_ping->id_size + 1);
		if (id != NULL) {
			memcpy(id, peer_to_ping->id, peer_to_ping->id_size);
			id[peer_to_ping->id_size] = 0;
		}
	}

	if (!libp2p_peer_connect(node->dialer, peer_to_ping, node->peerstore,
	                         node->repo->config->datastore, 15)) {
		fprintf(stderr, "Unable to connect to %s\n", id != NULL ? id : "peer");
		goto exit;
	}

	/* go-libp2p ping exchanges RAW 32-byte payloads (no msgio framing), so
	 * negotiate the protocol but take the unframed yamux channel. */
	struct Stream* ping_stream = libp2p_conn_dialer_get_raw_stream(node->dialer, peer_to_ping,
	                                                               IPFS_PING_PROTOCOL_ID, 10);
	if (ping_stream == NULL) {
		fprintf(stderr, "Unable to open %s stream\n", IPFS_PING_PROTOCOL_ID);
		goto exit;
	}

	fprintf(stderr, "PING %s\n", id != NULL ? id : "(unknown)");

	for (int count = 0; count < IPFS_PING_DEFAULT_COUNT; count++) {
		unsigned char payload[IPFS_PING_PAYLOAD_SIZE];
		/* Payload only needs to vary per ping (echo integrity check), not
		 * to be cryptographically random. */
		static unsigned long ping_seed = 0;
		if (ping_seed == 0)
			ping_seed = (unsigned long)(time1.tv_usec + time(NULL) + getpid());
		for (size_t i = 0; i < sizeof(payload); i++) {
			ping_seed = ping_seed * 1103515245UL + 12345UL;
			payload[i] = (unsigned char)(ping_seed >> 16);
		}
		struct StreamMessage outgoing;
		outgoing.data = payload;
		outgoing.data_size = sizeof(payload);
		outgoing.error_number = 0;

		gettimeofday(&time1, NULL);
		if (!ping_stream->write(ping_stream->stream_context, &outgoing)) {
			fprintf(stderr, "ping write failed\n");
			break;
		}
		struct StreamMessage* incoming = NULL;
		if (!ping_stream->read(ping_stream->stream_context, &incoming, 10) || incoming == NULL) {
			fprintf(stderr, "ping read failed\n");
			break;
		}
		gettimeofday(&time2, NULL);
		if (incoming->data_size != sizeof(payload) ||
		    memcmp(incoming->data, payload, sizeof(payload)) != 0) {
			fprintf(stderr, "ping echo mismatch\n");
			libp2p_stream_message_free(incoming);
			break;
		}
		libp2p_stream_message_free(incoming);

		time_us = (time2.tv_sec - time1.tv_sec) * 1000000L + (time2.tv_usec - time1.tv_usec);
		fprintf(stderr, "Pong received: time=%ld.%03ld ms\n", time_us / 1000, time_us % 1000);
		if (time_us < 1000000)
			sleep(1);
		retVal = 1;
	}

	ping_stream->close(ping_stream);

	exit:
	if (id != NULL)
		free(id);
	if (node != NULL)
		ipfs_node_free(node);
	return retVal;
}
