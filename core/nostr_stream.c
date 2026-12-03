/**
 * /nostr/1.0.0 libp2p stream protocol (#37a): NIP-01 JSON arrays as
 * length-prefixed messages over a libp2p stream — relay-less nostr between
 * c-ipfs nodes. The daemon side of the hybrid: same engine as the
 * websocket relay (nostr/nip01.c), different transport.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ipfs/core/nostr_stream.h"
#include "ipfs/core/nostr_relay.h" /* ipfs_node_nostr_store */
#include "ipfs/core/ipfs_node.h"
#include "ipfs/nostr/store.h"
#include "ipfs/nostr/nip01.h"
#include "libp2p/net/protocol.h"
#include "libp2p/net/stream.h"
#include "libp2p/utils/logger.h"

#define NOSTR_STREAM_ID "/nostr/1.0.0"

static int nostr_stream_can_handle(const struct StreamMessage* msg) {
	if (msg == NULL || msg->data == NULL)
		return 0;
	return strstr((char*)msg->data, NOSTR_STREAM_ID) != NULL;
}

static int nostr_stream_shutdown(void* context) {
	(void)context;
	return 1;
}

struct stream_send_ctx {
	struct Stream* stream;
};

static int stream_send_adapter(const char* msg, size_t len, void* vctx) {
	struct stream_send_ctx* sc = (struct stream_send_ctx*)vctx;
	struct StreamMessage m;
	m.data = (uint8_t*)msg;
	m.data_size = len;
	m.error_number = 0;
	return sc->stream->write(sc->stream->stream_context, &m) ? 1 : 0;
}

int nostr_stream_handle_message(const struct StreamMessage* msg, struct Stream* stream, void* protocol_context) {
	if (stream == NULL)
		return -1;
	struct IpfsNode* node = (struct IpfsNode*)protocol_context;
	struct NostrStore* store = ipfs_node_nostr_store(node);
	if (store == NULL) {
		libp2p_logger_error("nostr-stream", "no event store; dropping stream\n");
		return -1;
	}
	struct stream_send_ctx sc = { stream };

	const struct StreamMessage* cur = msg;
	struct StreamMessage* owned = NULL;
	int first = 1;
	for (;;) {
		if (cur != NULL && cur->data != NULL && cur->data_size > 0 && !(first && cur->data[0] == '/')) {
			ipfs_nostr_nip01_handle(store, (const char*)cur->data, cur->data_size,
			                        stream_send_adapter, &sc);
		}
		first = 0;
		if (owned != NULL) {
			libp2p_stream_message_free(owned);
			owned = NULL;
		}
		cur = NULL;
		if (!stream->read(stream->stream_context, &owned, 5) || owned == NULL)
			break;
		cur = owned;
	}
	if (owned != NULL)
		libp2p_stream_message_free(owned);
	return 1;
}

struct Libp2pProtocolHandler* ipfs_nostr_stream_build_protocol_handler(struct IpfsNode* node) {
	struct Libp2pProtocolHandler* handler =
	    (struct Libp2pProtocolHandler*)malloc(sizeof(struct Libp2pProtocolHandler));
	if (handler != NULL) {
		handler->context = node;
		handler->CanHandle = nostr_stream_can_handle;
		handler->HandleMessage = nostr_stream_handle_message;
		handler->Shutdown = nostr_stream_shutdown;
	}
	return handler;
}
