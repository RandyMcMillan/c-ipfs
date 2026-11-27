/**
 * /ipfs/id/push/1.0.0 receiver: peers push their updated Identify info
 * (listen addrs, protocols) on address changes. Inbound streams are
 * dispatched here from the v2 listener; the pushed identify protobuf is
 * consumed with the v2 identify receive path.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "libp2p/net/protocol.h"
#include "libp2p/net/stream.h"
#include "libp2p/utils/debug.h"
#include "ipfs/core/v2_dispatch.h"

/* v2-only names, resolved to the v2 implementations (link order places the
 * v2 objects before -lp2p). */
extern void libp2p_v2_logger_info(const char* subsystem, const char* format, ...);
extern int libp2p_identify_receive(void* stream, void* peer);

#define ID_PUSH_PROTOCOL_ID "/ipfs/id/push/1.0.0\n"

int ipfs_identify_push_can_handle(const struct StreamMessage* msg) {
	if (msg == NULL || msg->data == NULL || msg->data_size == 0)
		return 0;
	size_t id_len = strlen(ID_PUSH_PROTOCOL_ID);
	return msg->data_size >= id_len &&
	       strncmp((char*)msg->data, ID_PUSH_PROTOCOL_ID, id_len) == 0;
}

int ipfs_identify_push_shutdown(void* context) {
	(void)context;
	return 1;
}

int ipfs_identify_push_handle_message(const struct StreamMessage* msg, struct Stream* stream, void* protocol_context) {
	(void)msg;
	(void)protocol_context;
	if (stream == NULL)
		return -1;

	struct Libp2pV2Stream* v2 = ipfs_v2_dispatch_get_v2(stream);
	if (v2 == NULL) {
		DBG_SCOPE("identify_push", "push handler: not a dispatch stream\n");
		return -1;
	}

	/* Opaque storage for the v2 Libp2pPeer the receive path fills in; we do
	 * not dereference it. Sized well beyond the struct. */
	unsigned char v2_peer[256];
	memset(v2_peer, 0, sizeof(v2_peer));

	libp2p_v2_logger_info("identify-push", "receiving pushed identify\n");
	if (!libp2p_identify_receive(v2, (void*)v2_peer)) {
		libp2p_v2_logger_info("identify-push", "failed to receive pushed identify\n");
		return -1;
	}
	libp2p_v2_logger_info("identify-push", "pushed identify received\n");
	return 1;
}

struct Libp2pProtocolHandler* ipfs_identify_push_build_protocol_handler(void) {
	struct Libp2pProtocolHandler* handler = libp2p_protocol_handler_new();
	if (handler != NULL) {
		handler->context = NULL;
		handler->CanHandle = ipfs_identify_push_can_handle;
		handler->HandleMessage = ipfs_identify_push_handle_message;
		handler->Shutdown = ipfs_identify_push_shutdown;
	}
	return handler;
}
