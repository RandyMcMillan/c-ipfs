/**
 * /ipfs/ping/1.0.0 protocol: responder handler + CLI client.
 *
 * Wire: after multistream-select, the initiator sends raw 32-byte payloads
 * (NO msgio varint — go-libp2p ping writes plain stream bytes) and the
 * responder echoes each one back until the stream closes.
 *
 * The CLI dials through the pure v2 stack (tcp -> noise -> multistream muxer
 * negotiation -> yamux client -> stream-level multistream) so no v1 engine
 * machinery (pumps, buffers, legacy dialer) is involved.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/time.h>
#include <arpa/inet.h>

#include "libp2p/conn/dialer.h"
#include "libp2p/net/protocol.h"
#include "libp2p/net/stream.h"
#include "libp2p/os/utils.h"
#include "libp2p/utils/debug.h"
#include "libp2p/utils/vector.h"
#include "ipfs/core/daemon.h"
#include "ipfs/core/ipfs_node.h"
#include "ipfs/core/v2_dispatch.h"
#include "ipfs/importer/resolver.h"
#include "ipfs/repo/fsrepo/fs_repo.h"
#include "ipfs/repo/init.h"
#include "multiaddr/multiaddr.h"

/* v2 client stack. The v2 headers cannot be included wholesale: several
 * redefine v1 structs (MultiAddress, Libp2pPeer) with different bodies, and
 * this file also includes v1 headers via the repo chain. We include the
 * clean v2 stream header by explicit relative path and hand-declare the
 * rest (all v2-only names; v1 uses different entry-point names, and the
 * link line places v2 objects before -lp2p so they resolve to the v2
 * implementations deterministically). */
#include "../c-libp2p/v2/include/libp2p/net/tcp.h"

struct YamuxSession;
extern struct Libp2pV2Stream* libp2p_noise_handshake_raw(struct Libp2pV2Stream* raw_stream, void* private_key,
                                                         struct Libp2pPeer* peer, const void* callbacks);
extern struct YamuxSession* libp2p_yamux_session_new(struct Libp2pV2Stream* stream, int is_server);
extern struct Libp2pV2Stream* libp2p_yamux_stream_open(struct YamuxSession* session);
extern int libp2p_net_multistream_write_protocol(struct Libp2pV2Stream* stream, const char* protocol);
extern int libp2p_net_multistream_read_protocol(struct Libp2pV2Stream* stream, char* buffer, size_t max_len);
extern void libp2p_yamux_session_free(struct YamuxSession* session);
/* RSA identity callbacks for the noise handshake (struct sized generously;
 * only written by libp2p_noise_identity_callbacks_init). */
static unsigned char ping_noise_cbs[128];
#define ping_noise_callbacks_init() \
	(libp2p_noise_identity_callbacks_init((void*)ping_noise_cbs))
extern void libp2p_noise_identity_callbacks_init(void* callbacks);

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
 * message is the multistream proposal (delivered by the v2 dispatcher) and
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
	int empty_reads = 0;
	struct StreamMessage* owned = NULL;
	/* v1 channel reads are pump-driven and return 0 when the buffer is
	 * momentarily empty; v2 dispatch-adapter reads block and return 0 only
	 * on real EOF. Poll through v1 empties, break on v2 EOF. */
	int is_dispatch = (ipfs_v2_dispatch_get_v2(stream) != NULL);

	for (;;) {
		if (is_proposal && current != NULL && current->data != NULL && current->data_size > 0) {
			/* Ack the protocol proposal on the v1 marshal path (the v2
			 * dispatcher already acked and its adapter swallows duplicate
			 * protocol-line writes, so this is safe on both paths). */
			struct StreamMessage ack;
			ack.data = (uint8_t*)IPFS_PING_PROTOCOL_ID;
			ack.data_size = strlen(IPFS_PING_PROTOCOL_ID);
			ack.error_number = 0;
			if (!stream->write(stream->stream_context, &ack)) {
				DBG_SCOPE("ping", "handle_message: proposal ack write failed\n");
				break;
			}
		}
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
			if (is_dispatch || ++empty_reads > 50) {
				DBG_SCOPE("ping", "handle_message: read ended (dispatch=%d, empties=%d)\n",
				          is_dispatch, empty_reads);
				break;
			}
			usleep(100000); /* v1 pump: wait for more data */
			continue;
		}
		empty_reads = 0;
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

/* Client-side multistream-select over an established v2 stream:
 * header + echo, proposal + ack echo. */
static int ping_negotiate(struct Libp2pV2Stream* stream, const char* protocol) {
	char msg[256];
	if (!libp2p_net_multistream_write_protocol(stream, "/multistream/1.0.0\n"))
		return 0;
	if (!libp2p_net_multistream_read_protocol(stream, msg, sizeof(msg)))
		return 0;
	if (strcmp(msg, "/multistream/1.0.0\n") != 0)
		return 0;
	if (!libp2p_net_multistream_write_protocol(stream, protocol))
		return 0;
	if (!libp2p_net_multistream_read_protocol(stream, msg, sizeof(msg)))
		return 0;
	return strcmp(msg, protocol) == 0;
}

static int ping_read_full(struct Libp2pV2Stream* stream, unsigned char* buf, size_t len) {
	size_t total = 0;
	while (total < len) {
		ssize_t n = stream->read(stream, buf + total, len - total);
		if (n <= 0)
			return 0;
		total += (size_t)n;
	}
	return 1;
}

int ipfs_ping(int argc, char **argv)
{
	int retVal = 0;
	struct FSRepo* fs_repo = NULL;
	char* repo_path = NULL;
	struct Libp2pV2Stream *raw = NULL, *noise_stream = NULL, *ping_stream = NULL;
	struct YamuxSession* session = NULL;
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
	if (!ipfs_repo_fsrepo_new(NULL, NULL, &fs_repo))
		goto exit;
	if (!ipfs_repo_fsrepo_open(fs_repo))
		goto exit;

	/* Parse the target address. */
	char ip[INET6_ADDRSTRLEN] = "";
	unsigned int port = 0;
	char peer_id_str[128] = "";

	if (argv[2][0] == '/') {
		const char* p = argv[2];
		if (sscanf(p, "/ip4/%15[^/]/tcp/%u", ip, &port) != 2 &&
		    sscanf(p, "/ip6/%45[^/]/tcp/%u", ip, &port) != 2) {
			fprintf(stderr, "Invalid multiaddr (need /ipX/<ip>/tcp/<port>[/p2p/<id>]): %s\n", argv[2]);
			goto exit;
		}
		const char* p2p = strstr(p, "/p2p/");
		if (p2p != NULL) {
			snprintf(peer_id_str, sizeof(peer_id_str), "%s", p2p + 5);
			char* slash = strchr(peer_id_str, '/');
			if (slash != NULL)
				*slash = 0;
		}
	} else if (argc >= 4) {
		snprintf(ip, sizeof(ip), "%s", argv[2]);
		port = (unsigned int)atoi(argv[3]);
	} else {
		fprintf(stderr, "Peer-id-only ping needs the daemon's connections; use a full multiaddr instead.\n");
		goto exit;
	}
	if (port == 0 || ip[0] == 0) {
		fprintf(stderr, "Invalid target address.\n");
		goto exit;
	}

	struct Libp2pPeer remote_peer;
	memset(&remote_peer, 0, sizeof(remote_peer));
	if (peer_id_str[0] != 0) {
		remote_peer.id = peer_id_str;
		remote_peer.id_size = strlen(peer_id_str);
	}

	/* v2 dial: tcp -> noise (with /noise multistream negotiation) */
	raw = libp2p_net_tcp_dial(ip, (uint16_t)port);
	if (raw == NULL) {
		fprintf(stderr, "Unable to connect to %s:%u\n", ip, port);
		goto exit;
	}

	/* Security negotiation: go-libp2p requires the multistream header before
	 * the /noise proposal on this path (negotiate_protocol in the v2 noise
	 * module skips it, which Kubo answers with silence). */
	if (!ping_negotiate(raw, "/noise\n")) {
		fprintf(stderr, "Security negotiation with %s:%u failed\n", ip, port);
		goto exit;
	}

	ping_noise_callbacks_init();
	noise_stream = libp2p_noise_handshake_raw(raw, &fs_repo->config->identity->private_key,
	                                          &remote_peer, (const void*)ping_noise_cbs);
	if (noise_stream == NULL) {
		fprintf(stderr, "Noise handshake with %s:%u failed\n", ip, port);
		goto exit;
	}

	/* muxer negotiation over the secure channel */
	if (!ping_negotiate(noise_stream, "/yamux/1.0.0\n")) {
		fprintf(stderr, "Muxer negotiation failed\n");
		goto exit;
	}

	session = libp2p_yamux_session_new(noise_stream, 0);
	if (session == NULL) {
		fprintf(stderr, "Unable to create yamux session\n");
		goto exit;
	}

	ping_stream = libp2p_yamux_stream_open(session);
	if (ping_stream == NULL) {
		fprintf(stderr, "Unable to open yamux stream\n");
		goto exit;
	}

	if (!ping_negotiate(ping_stream, IPFS_PING_PROTOCOL_ID)) {
		fprintf(stderr, "Unable to negotiate %s\n", IPFS_PING_PROTOCOL_ID);
		goto exit;
	}

	fprintf(stderr, "PING %s\n", peer_id_str[0] != 0 ? peer_id_str : ip);

	for (int count = 0; count < IPFS_PING_DEFAULT_COUNT; count++) {
		unsigned char payload[IPFS_PING_PAYLOAD_SIZE];
		unsigned char echo[IPFS_PING_PAYLOAD_SIZE];
		static unsigned long ping_seed = 0;
		if (ping_seed == 0)
			ping_seed = (unsigned long)(time1.tv_usec + time(NULL) + getpid());
		for (size_t i = 0; i < sizeof(payload); i++) {
			ping_seed = ping_seed * 1103515245UL + 12345UL;
			payload[i] = (unsigned char)(ping_seed >> 16);
		}

		gettimeofday(&time1, NULL);
		if (ping_stream->write(ping_stream, payload, sizeof(payload)) != (ssize_t)sizeof(payload)) {
			fprintf(stderr, "ping write failed\n");
			break;
		}
		if (!ping_read_full(ping_stream, echo, sizeof(echo))) {
			fprintf(stderr, "ping read failed\n");
			break;
		}
		gettimeofday(&time2, NULL);
		if (memcmp(echo, payload, sizeof(payload)) != 0) {
			fprintf(stderr, "ping echo mismatch\n");
			break;
		}

		time_us = (time2.tv_sec - time1.tv_sec) * 1000000L + (time2.tv_usec - time1.tv_usec);
		fprintf(stderr, "Pong received: time=%ld.%03ld ms\n", time_us / 1000, time_us % 1000);
		if (time_us < 1000000)
			sleep(1);
		retVal = 1;
	}

	exit:
	if (ping_stream != NULL)
		ping_stream->close(ping_stream); /* releases its session reference */
	if (session != NULL)
		libp2p_yamux_session_free(session); /* owner reference: tears down noise+tcp */
	if (fs_repo != NULL)
		ipfs_repo_fsrepo_free(fs_repo);
	return retVal;
}
