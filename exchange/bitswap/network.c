/***
 * This implements the BitswapNetwork. Members of this network can fill requests and
 * smartly handle queues of local and remote requests.
 *
 * For a somewhat accurate diagram of how this may work, @see https://github.com/ipfs/js-ipfs-bitswap
 */

#include <pthread.h>

#include "libp2p/utils/logger.h"
#include "libp2p/utils/debug.h"
#include "libp2p/conn/dialer.h"
#include "ipfs/exchange/bitswap/network.h"
#include "ipfs/exchange/bitswap/peer_request_queue.h"
#include "ipfs/cid/cid.h"
#include "ipfs/transport/swarm_dialer_v2_bridge.h"

/* v2 client API (declared by hand: the v1/v2 header trees cannot be mixed
 * in one TU; all names below are v2-only and resolve to the v2 objects via
 * link order). */
#include "../c-libp2p/v2/include/libp2p/net/tcp.h"
extern struct YamuxSession* libp2p_yamux_session_new(struct Libp2pV2Stream* stream, int is_server);
extern struct Libp2pV2Stream* libp2p_yamux_stream_open(struct YamuxSession* session);
extern int libp2p_net_multistream_write_protocol(struct Libp2pV2Stream* stream, const char* protocol);
extern int libp2p_net_multistream_read_protocol(struct Libp2pV2Stream* stream, char* buffer, size_t max_len);
extern void libp2p_v2_logger_info(const char* subsystem, const char* format, ...);
extern void libp2p_v2_logger_error(const char* subsystem, const char* format, ...);
/* v2_listen.h drags in QUIC headers not on this module's include path. */
struct IpfsNode; /* file-scope: keeps the extern's parameter tag global (gcc-14 errors otherwise) */
extern struct YamuxSession* ipfs_v2_listen_session_find(struct IpfsNode* node, const char* peer_id);
extern struct Libp2pV2Stream* libp2p_net_ws_dial_ex(const char* host, uint16_t port, int use_tls);
#include "varint.h"

static int bitswap_v2_negotiate(struct Libp2pV2Stream* stream, int* version) {
	static const struct {
		const char* id;
		int version;
	} candidates[] = {
	        {"/ipfs/bitswap/1.2.0\n", BITSWAP_VERSION_1_2},
	        {"/ipfs/bitswap/1.1.0\n", BITSWAP_VERSION_1_1},
	        {"/ipfs/bitswap/1.0.0\n", BITSWAP_VERSION_1_0},
	};
	char msg[256];
	if (!libp2p_net_multistream_write_protocol(stream, "/multistream/1.0.0\n"))
		return 0;
	if (!libp2p_net_multistream_read_protocol(stream, msg, sizeof(msg)))
		return 0;
	if (strcmp(msg, "/multistream/1.0.0\n") != 0)
		return 0;
	for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
		if (!libp2p_net_multistream_write_protocol(stream, candidates[i].id))
			return 0;
		if (!libp2p_net_multistream_read_protocol(stream, msg, sizeof(msg)))
			return 0;
		if (strcmp(msg, candidates[i].id) == 0) {
			*version = candidates[i].version;
			return 1;
		}
		if (strcmp(msg, "na\n") != 0)
			return 0;
	}
	return 0;
}

/* Open a bitswap stream on an established v2 session and msgio-frame the
 * message onto it. */
static int bitswap_v2_send_on_session(struct YamuxSession* session, const struct BitswapMessage* message) {
	struct Libp2pV2Stream* s = libp2p_yamux_stream_open(session);
	if (s == NULL)
		return 0;
	int ok = 0;
	int version = BITSWAP_VERSION_1_2;
	if (bitswap_v2_negotiate(s, &version)) {
		size_t buf_size = ipfs_bitswap_message_protobuf_encode_size_version(message, version);
		uint8_t* buf = (uint8_t*)malloc(buf_size);
		if (buf != NULL && ipfs_bitswap_message_protobuf_encode_version(message, version, buf, buf_size, &buf_size)) {
			uint8_t prefix[12];
			size_t prefix_len = 0;
			varint_encode((unsigned long long)buf_size, prefix, sizeof(prefix), &prefix_len);
			/* Write-all: the yamux stream caps a single write at 65535 bytes
			 * and Noise caps each record at 65519 — single-call writes used
			 * to truncate large answers mid-frame (2026-12-08 loopback repro:
			 * the 189312-byte cat answer corrupted to 65538 bytes). */
			size_t prefix_off = 0;
			while (prefix_off < prefix_len) {
				ssize_t w = s->write(s, prefix + prefix_off, prefix_len - prefix_off);
				if (w <= 0)
					break;
				prefix_off += (size_t)w;
			}
			size_t body_off = 0;
			while (prefix_off == prefix_len && body_off < buf_size) {
				ssize_t w = s->write(s, buf + body_off, buf_size - body_off);
				if (w <= 0)
					break;
				body_off += (size_t)w;
			}
			ok = (prefix_off == prefix_len && body_off == buf_size);
		}
		free(buf);
	}
	s->close(s);
	return ok;
}

/***
 * send a message to a particular peer
 * @param context the BitswapContext
 * @param peer the peer that is the recipient
 * @param message the message to send
 */
/***
 * Arrival registry: wants frequently arrive from v2 sessions under an
 * ephemeral session id that no peerstore lookup can resolve (2026-12-08
 * multi-machine finding: provider logged "Unable to send Bitswap message
 * ... over any address class" for exactly the id the wantlist came from).
 * The stream the want arrived on is bidirectional and msgio-framed, so
 * the last-resort answer path writes the response THERE.
 */

void ipfs_bitswap_network_register_arrival(struct BitswapContext* context, const char* peer_id, struct Stream* stream, int version) {
	if (context == NULL || peer_id == NULL || peer_id[0] == 0 || stream == NULL)
		return;
	pthread_mutex_lock(&context->arrivals_mutex);
	struct BitswapArrival* slot = NULL;
	for (int i = 0; i < BITSWAP_ARRIVAL_MAX; i++) {
		if (context->arrivals[i].in_use && strcmp(context->arrivals[i].peer_id, peer_id) == 0) {
			slot = &context->arrivals[i]; /* refresh existing entry */
			break;
		}
	}
	if (slot == NULL) {
		for (int i = 0; i < BITSWAP_ARRIVAL_MAX; i++) {
			if (!context->arrivals[i].in_use) {
				slot = &context->arrivals[i];
				break;
			}
		}
	}
	if (slot == NULL)
		slot = &context->arrivals[0]; /* full: overwrite the oldest slot */
	snprintf(slot->peer_id, sizeof(slot->peer_id), "%s", peer_id);
	slot->stream = stream;
	slot->version = version;
	slot->in_use = 1;
	pthread_mutex_unlock(&context->arrivals_mutex);
}

void ipfs_bitswap_network_unregister_arrival_stream(struct BitswapContext* context, struct Stream* stream) {
	if (context == NULL || stream == NULL)
		return;
	pthread_mutex_lock(&context->arrivals_mutex);
	for (int i = 0; i < BITSWAP_ARRIVAL_MAX; i++) {
		if (context->arrivals[i].in_use && context->arrivals[i].stream == stream)
			context->arrivals[i].in_use = 0;
	}
	pthread_mutex_unlock(&context->arrivals_mutex);
}

static int bitswap_write_on_stream(struct Stream* stream, const struct BitswapMessage* message, int version) {
	size_t buf_size = ipfs_bitswap_message_protobuf_encode_size_version(message, version);
	uint8_t* buf = (uint8_t*)malloc(buf_size);
	if (buf == NULL)
		return 0;
	if (!ipfs_bitswap_message_protobuf_encode_version(message, version, buf, buf_size, &buf_size)) {
		free(buf);
		return 0;
	}
	struct StreamMessage outgoing;
	outgoing.data = buf;
	outgoing.data_size = buf_size;
	/* duck-typed write: legacy multistream streams frame their own way,
     * dispatch streams varint-prefix — both honor StreamMessage. */
	int rc = stream->write(stream->stream_context, &outgoing) > 0;
	free(buf);
	return rc;
}

int ipfs_bitswap_network_send_message(const struct BitswapContext* context, struct Libp2pPeer* peer, const struct BitswapMessage* message) {
	libp2p_logger_debug("bitswap_network", "Sending bitswap message to %s.\n", libp2p_peer_id_to_string(peer));

	/* v2 cached-session path: reuse (or dial) the v2 session for this peer,
	 * open a bitswap stream, and msgio-varint-frame the message. */
	if (peer->id != NULL && peer->id_size > 0 && peer->addr_head != NULL && peer->addr_head->item != NULL) {
		/* Try each address class in order until one delivers: TCP, then
		 * WebSocket (/ws//wss//tls/ws — both ride ipfs_v2_dial_cached), then
		 * QUIC (the bridge is a stub in no-lsquic builds, so it goes last).
		 * Provider records from the public DHT often lead with addrs we
		 * cannot dial (p2p-circuit relays, webtransport); committing to the
		 * first parseable addr loses the peer when a later one works. */
		const char* tcp_ma = NULL;
		const char* quic_ma = NULL;
		const char* ws_ma = NULL;
		for (struct Libp2pLinkedList* a = peer->addr_head; a != NULL; a = a->next) {
			struct MultiAddress* ma = (struct MultiAddress*)a->item;
			if (ma == NULL || ma->string == NULL)
				continue;
			/* Relayed addrs are not directly dialable by this path. */
			if (strstr(ma->string, "/p2p-circuit/") != NULL)
				continue;
			if (strstr(ma->string, "/ws") != NULL) {
				if (ws_ma == NULL)
					ws_ma = ma->string;
			} else if (strstr(ma->string, "/quic") != NULL || strstr(ma->string, "/webtransport") != NULL) {
				if (quic_ma == NULL && strstr(ma->string, "/quic") != NULL)
					quic_ma = ma->string;
			} else if (tcp_ma == NULL &&
			           (strncmp(ma->string, "/ip4/", 5) == 0 || strncmp(ma->string, "/ip6/", 5) == 0)) {
				tcp_ma = ma->string;
			}
		}
		char pid[128];
		size_t pid_len = peer->id_size < sizeof(pid) - 1 ? peer->id_size : sizeof(pid) - 1;
		memcpy(pid, peer->id, pid_len);
		pid[pid_len] = 0;

		const char* candidates[4];
		int ncand = 0;
		if (tcp_ma != NULL)
			candidates[ncand++] = tcp_ma;
		if (ws_ma != NULL)
			candidates[ncand++] = ws_ma;
		if (quic_ma != NULL)
			candidates[ncand++] = quic_ma;
		/* Last resort: the head addr whatever its form — dial_cached hits the
		 * session cache by peer id without parsing the address, so peers
		 * whose only addr is e.g. an unmaterialized /dns4/ name still reach
		 * their cached session. */
		if (ncand == 0 && peer->addr_head->item != NULL &&
		    ((struct MultiAddress*)peer->addr_head->item)->string != NULL)
			candidates[ncand++] = ((struct MultiAddress*)peer->addr_head->item)->string;

		static const struct {
			const char* id;
			int version;
		} quic_protocols[] = {
		        {"/ipfs/bitswap/1.2.0", BITSWAP_VERSION_1_2},
		        {"/ipfs/bitswap/1.1.0", BITSWAP_VERSION_1_1},
		        {"/ipfs/bitswap/1.0.0", BITSWAP_VERSION_1_0},
		};
		for (int ci = 0; ci < ncand; ci++) {
			const char* peer_ma = candidates[ci];
			if (strstr(peer_ma, "/quic") != NULL) {
				libp2p_v2_logger_info("bitswap_network", "send: QUIC branch for peer=%s ma=%s\n", pid, peer_ma);
				for (size_t qi = 0; qi < sizeof(quic_protocols) / sizeof(quic_protocols[0]); qi++) {
					ipfs_v2_stream_bridge_t* bridge = NULL;
					/* NOTE: negotiate_protocol appends the trailing newline itself. */
					int bridge_rc = ipfs_swarm_connect_v2_bridge(peer_ma, quic_protocols[qi].id,
					                                             &context->ipfsNode->identity->private_key,
					                                             &bridge);
					libp2p_v2_logger_info("bitswap_network", "send: bridge dial (%s) rc=%d bridge=%p\n",
					                      quic_protocols[qi].id, bridge_rc, (void*)bridge);
					if (bridge_rc == 0 && bridge != NULL) {
						int version = quic_protocols[qi].version;
						size_t buf_size = ipfs_bitswap_message_protobuf_encode_size_version(message, version);
						uint8_t* buf = (uint8_t*)malloc(buf_size);
						if (buf != NULL && ipfs_bitswap_message_protobuf_encode_version(message, version, buf, buf_size, &buf_size)) {
							uint8_t prefix[12];
							size_t prefix_len = 0;
							varint_encode((unsigned long long)buf_size, prefix, sizeof(prefix), &prefix_len);
							ssize_t w1 = ipfs_v2_stream_write(bridge, prefix, prefix_len);
							ssize_t w2 = (w1 == (ssize_t)prefix_len) ? ipfs_v2_stream_write(bridge, buf, buf_size) : -1;
							free(buf);
							ipfs_v2_stream_free(bridge);
							if (w2 == (ssize_t)buf_size)
								return 1;
						} else {
							free(buf);
							ipfs_v2_stream_free(bridge);
						}
					}
				}
				continue; /* try the next address class */
			}

			struct YamuxSession* session = NULL;
			if (ipfs_v2_dial_cached(peer_ma, pid,
			                        &context->ipfsNode->identity->private_key, context->ipfsNode, &session) == 0 &&
			    session != NULL) {
				if (bitswap_v2_send_on_session(session, message))
					return 1;
				/* The cached session may be dead — the peer closed it and the
				 * cache only finds out when a write fails (kubo idles sessions
				 * out; the kubo-relay 1MiB fetch died here: first fetches fine,
				 * then every send hit the stale session). Drop it and retry
				 * once on a fresh dial. */
				session = NULL;
				if (ipfs_v2_dial_fresh(peer_ma, pid,
				                       &context->ipfsNode->identity->private_key, context->ipfsNode, &session) == 0 &&
				    session != NULL) {
					if (bitswap_v2_send_on_session(session, message))
						return 1;
				}
			}
		}
		if (ncand > 0)
			libp2p_v2_logger_error("bitswap_network", "Unable to send Bitswap message to %s over any address class.\n", pid);
	}

	/* Inbound-session path: the peer dialed US, so its peerstore entry may
	 * have no dialable address — but the v2 listener holds the live session
	 * (the same registry the relay stop handler uses to open streams back).
	 * Without this, a provider cannot send blocks to a requester that
	 * connected to it (observed: C had A's want but no way to answer). */
	if (peer->id != NULL && peer->id_size > 0) {
		char pid[128];
		size_t pid_len = peer->id_size < sizeof(pid) - 1 ? peer->id_size : sizeof(pid) - 1;
		memcpy(pid, peer->id, pid_len);
		pid[pid_len] = 0;
		struct YamuxSession* inbound = ipfs_v2_listen_session_find(context->ipfsNode, pid);
		if (inbound != NULL) {
			DBG_SCOPE("bitswap_network", "send: using listener session for %s\n", pid);
			if (bitswap_v2_send_on_session(inbound, message))
				return 1;
		}
	}

	/* Arrival-stream fallback (2026-12-08 MM fix): the want for this peer
	 * arrived ON a stream we still hold — answer on it. The registry mutex
	 * is held across the write so a concurrent dispatch_close (which fires
	 * the unregister hook BEFORE freeing) cannot interleave: either we
	 * write on a stream that is still fully valid, or the entry is gone. */
	{
		char want_pid[128];
		const char* pids = libp2p_peer_id_to_string(peer);
		snprintf(want_pid, sizeof(want_pid), "%s", pids != NULL ? pids : "");
		int answered = 0;
		pthread_mutex_lock(&context->arrivals_mutex);
		for (int i = 0; i < BITSWAP_ARRIVAL_MAX && !answered; i++) {
			const struct BitswapArrival* a = &context->arrivals[i];
			if (a->in_use && strcmp(a->peer_id, want_pid) == 0 && a->stream != NULL) {
				DBG_SCOPE("bitswap_network", "send: answering %s (bitswap v%d) on the arrival stream\n",
				          want_pid, a->version);
				answered = bitswap_write_on_stream(a->stream, message, a->version);
			}
		}
		pthread_mutex_unlock(&context->arrivals_mutex);
		if (answered)
			return 1;
	}

	// get a connection to the peer
	if (peer->connection_type != CONNECTION_TYPE_CONNECTED || peer->sessionContext == NULL) {
		libp2p_peer_connect(context->ipfsNode->dialer, peer, context->ipfsNode->peerstore, context->ipfsNode->repo->config->datastore, 10);
		if (peer->connection_type != CONNECTION_TYPE_CONNECTED || peer->sessionContext == NULL)
			return 0;
	}
	struct Stream* bitswap_stream = peer->sessionContext->bitswap_stream;
	if (bitswap_stream == NULL) {
		// Open a Bitswap 1.2.0 stream lazily. Hold the default stream's socket
		// mutex so the swarm listener does not race with the synchronous
		// multistream/yamux handshake.
		struct Stream* default_stream = peer->sessionContext->default_stream;
		if (default_stream != NULL && default_stream->socket_mutex != NULL)
			pthread_mutex_lock(default_stream->socket_mutex);
		bitswap_stream = libp2p_conn_dialer_get_stream(context->ipfsNode->dialer, peer, "/ipfs/bitswap/1.2.0\n");
		if (default_stream != NULL && default_stream->socket_mutex != NULL)
			pthread_mutex_unlock(default_stream->socket_mutex);
		if (bitswap_stream == NULL) {
			libp2p_logger_error("bitswap_network", "Unable to open Bitswap 1.2.0 stream for peer %s.\n", libp2p_peer_id_to_string(peer));
			return 0;
		}
		peer->sessionContext->bitswap_stream = bitswap_stream;
	}
	// protobuf the message (Bitswap 1.2.0 messages are length-prefixed by the multistream layer)
	size_t buf_size = ipfs_bitswap_message_protobuf_encode_size(message);
	uint8_t* buf = (uint8_t*)malloc(buf_size);
	if (buf == NULL)
		return 0;
	if (!ipfs_bitswap_message_protobuf_encode(message, buf, buf_size, &buf_size)) {
		free(buf);
		return 0;
	}
	// send it on the negotiated Bitswap stream
	struct StreamMessage outgoing;
	outgoing.data = buf;
	outgoing.data_size = buf_size;
	libp2p_logger_debug("bitswap_network", "Sending %zu byte Bitswap message to %s.\n", buf_size, libp2p_peer_id_to_string(peer));
	{
		char hex[256];
		hex[0] = '\0';
		for (size_t i = 0; i < buf_size && i < sizeof(hex) / 3 - 1; i++) {
			char tmp[4];
			snprintf(tmp, sizeof(tmp), "%02x ", buf[i]);
			strncat(hex, tmp, sizeof(hex) - strlen(hex) - 1);
		}
		fprintf(stderr, "[bitswap_network] Message hex (%zu bytes): %s\n", buf_size, hex);
	}
	int bytes_written = bitswap_stream->write(bitswap_stream->stream_context, &outgoing);
	if (bytes_written <= 0) {
		free(buf);
		return 0;
	}
	free(buf);
	return 1;
}

/***
 * Remove a cid from the queue
 * @param cids the vector of cids
 * @param cid the cid to remove
 * @returns true(1) on success, false(0) otherwise
 */
int ipfs_bitswap_network_adjust_cid_queue_ex(struct Libp2pVector* collection, struct Cid* cid, int cancel,
                                             enum BitswapWantType want_type, uint8_t send_dont_have) {
	if (collection == NULL || cid == NULL)
		return 0;

	for (int i = 0; i < collection->total; i++) {
		struct CidEntry* current = (struct CidEntry*)libp2p_utils_vector_get(collection, i);
		/* Entries built from malformed stranger messages can carry a NULL
		 * cid (observed: SIGSEGV here processing inbound block presences
		 * from the public network). Skip them, don't die. */
		if (current == NULL || current->cid == NULL)
			continue;
		if (ipfs_cid_compare(current->cid, cid) == 0) {
			if (cancel) {
				libp2p_utils_vector_delete(collection, i);
				ipfs_bitswap_cid_entry_free(current);
			} else {
				/* A new want for an already-listed CID (e.g. kubo's
				 * HAVE -> BLOCK upgrade) must re-arm an entry whose
				 * previous want was fulfilled and marked cancel=1. */
				current->cancel = 0;
				current->cancel_has_been_sent = 0;
				current->request_has_been_sent = 0;
				current->want_type = want_type;
				current->send_dont_have = send_dont_have;
			}
			return 1;
		}
	}

	// not found. Add it if we're not cancelling
	if (!cancel) {
		struct CidEntry* cidEntry = ipfs_bitswap_peer_request_cid_entry_new();
		if (cidEntry == NULL)
			return 0;
		cidEntry->cid = cid;
		cidEntry->cancel = 0;
		cidEntry->want_type = want_type;
		cidEntry->send_dont_have = send_dont_have;
		libp2p_utils_vector_add(collection, cidEntry);
		return 1;
	}

	return 0;
}

int ipfs_bitswap_network_adjust_cid_queue(struct Libp2pVector* collection, struct Cid* cid, int cancel) {
	return ipfs_bitswap_network_adjust_cid_queue_ex(collection, cid, cancel, WANT_TYPE_BLOCK, 0);
}

/***
 * React to a remote peer's Bitswap 1.2.0 block presence announcement.
 * HAVE completes a WANT_TYPE_HAVE query (a WANT_TYPE_BLOCK still needs the
 * block bytes); HAVE or DONT_HAVE settles a HAVE query, and DONT_HAVE stops
 * us asking this peer for a WANT_TYPE_BLOCK it says it lacks.
 * @param peer_request the request queue entry for the remote peer
 * @param presence the received presence announcement
 * @returns true(1) on success, false(0) otherwise
 */
int ipfs_bitswap_network_handle_block_presence(struct PeerRequest* peer_request, const struct BitswapBlockPresence* presence) {
	if (peer_request == NULL || peer_request->cids_we_want == NULL ||
	    presence == NULL || presence->cid == NULL || presence->cid_size == 0)
		return 0;
	if (presence->type != BLOCK_PRESENCE_HAVE && presence->type != BLOCK_PRESENCE_DONT_HAVE)
		return 0;

	struct Cid* cid = (struct Cid*)malloc(sizeof(struct Cid));
	if (cid == NULL || !ipfs_cid_cast(presence->cid, presence->cid_size, cid)) {
		free(cid);
		return 0;
	}

	for (int i = 0; i < peer_request->cids_we_want->total; i++) {
		struct CidEntry* entry = (struct CidEntry*)libp2p_utils_vector_get(peer_request->cids_we_want, i);
		if (entry == NULL || entry->cid == NULL)
			continue;
		if (ipfs_cid_compare(entry->cid, cid) == 0) {
			if (presence->type == BLOCK_PRESENCE_DONT_HAVE || entry->want_type == WANT_TYPE_HAVE) {
				libp2p_utils_vector_delete(peer_request->cids_we_want, i);
				ipfs_bitswap_cid_entry_free(entry);
			}
			break;
		}
	}

	/* ipfs_cid_cast makes cid->hash point into presence->cid; do not
	 * ipfs_cid_free() it or we would free the caller's buffer. */
	free(cid);
	return 1;
}

/***
 * Handle a raw incoming bitswap message from the network
 * @param node us
 * @param sessionContext the connection context
 * @param bytes the message
 * @param bytes_size the size of the message
 * @returns true(1) on success, false(0) otherwise.
 */
int ipfs_bitswap_network_handle_message(const struct IpfsNode* node, const struct SessionContext* sessionContext, const uint8_t* bytes, size_t bytes_length) {
	return ipfs_bitswap_network_handle_message_ex(node, sessionContext, bytes, bytes_length, BITSWAP_VERSION_1_2);
}

int ipfs_bitswap_network_handle_message_ex(const struct IpfsNode* node, const struct SessionContext* sessionContext, const uint8_t* bytes, size_t bytes_length, int version) {
	fprintf(stderr, "[BITSWAP_NETWORK_HANDLE_MESSAGE] bytes_length=%zu first=%02x version=%d\n", bytes_length, bytes_length > 0 ? bytes[0] : 0, version);
	struct BitswapContext* bitswapContext = (struct BitswapContext*)node->exchange->exchangeContext;
	// un-protobuf the message
	struct BitswapMessage* message = NULL;
	if (!ipfs_bitswap_message_protobuf_decode(bytes, bytes_length, &message)) {
		DBG_SCOPE("bitswap_network", "protobuf decode failed (%zu bytes)\n", bytes_length);
		return 0;
	}
	DBG_SCOPE("bitswap_network", "decoded: version=%d payload=%d presences=%d wantlist_entries=%d remote_peer=%s\n",
	          version,
	          message && message->payload ? (int)message->payload->total : -1,
	          message && message->block_presences ? (int)message->block_presences->total : -1,
	          message && message->wantlist && message->wantlist->entries ? (int)message->wantlist->entries->total : -1,
	          sessionContext->remote_peer_id ? sessionContext->remote_peer_id : "(null)");
	// process the message
	// payload - what we want (Bitswap 1.2.0 prefix+data)
	if (message->payload != NULL) {
		for (int i = 0; i < message->payload->total; i++) {
			struct BitswapBlock* bitswap_block = (struct BitswapBlock*)libp2p_utils_vector_get(message->payload, i);
			struct Block* blk = ipfs_bitswap_block_to_ipfs_block(bitswap_block);
			if (blk != NULL) {
				// we need a copy of the block so it survives the destruction of the message
				node->exchange->HasBlock(node->exchange, blk);
			}
		}
	}
	// block presences - what peers can serve (Bitswap 1.2.0)
	if (message->block_presences != NULL && message->block_presences->total > 0 && sessionContext->remote_peer_id != NULL) {
		struct Libp2pPeer* presence_peer = libp2p_peerstore_get_or_add_peer_by_id(node->peerstore, (unsigned char*)sessionContext->remote_peer_id, strlen(sessionContext->remote_peer_id));
		if (presence_peer != NULL) {
			struct PeerRequest* presence_request = ipfs_peer_request_queue_find_peer(bitswapContext->peerRequestQueue, presence_peer);
			for (int i = 0; i < message->block_presences->total; i++) {
				struct BitswapBlockPresence* presence_entry = (struct BitswapBlockPresence*)libp2p_utils_vector_get(message->block_presences, i);
				ipfs_bitswap_network_handle_block_presence(presence_request, presence_entry);
			}
		}
	}

	// wantlist - what they want
	if (message->wantlist != NULL && message->wantlist->entries != NULL && message->wantlist->entries->total > 0) {
		if (sessionContext->remote_peer_id == NULL || sessionContext->remote_peer_id[0] == 0) {
			/* Empty-string ids reach here from legacy-path sessions whose
			 * attribution failed (observed vs public peers whose key type we
			 * cannot derive an id from yet — see PROTOCOL_GAPS #22). */
			libp2p_v2_logger_error("bitswap_network", "wantlist dropped: no remote_peer_id (%zu entries)\n",
			                       (size_t)message->wantlist->entries->total);
			ipfs_bitswap_message_free(message);
			return 0;
		}
		struct Libp2pPeer* peer = libp2p_peerstore_get_or_add_peer_by_id(node->peerstore, (unsigned char*)sessionContext->remote_peer_id, strlen(sessionContext->remote_peer_id));
		if (peer == NULL) {
			libp2p_v2_logger_error("bitswap_network", "Unable to find or add peer %s of length %d to peerstore.\n", sessionContext->remote_peer_id, strlen(sessionContext->remote_peer_id));
			ipfs_bitswap_message_free(message);
			return 0;
		}
		// find the queue (adds it if it is not there)
		struct PeerRequest* peerRequest = ipfs_peer_request_queue_find_peer(bitswapContext->peerRequestQueue, peer);
		if (peerRequest == NULL) {
			ipfs_bitswap_message_free(message);
			return 0;
		}
		libp2p_v2_logger_info("bitswap_network", "wantlist from peer=%s entries=%d queue=%p\n",
		                      sessionContext->remote_peer_id,
		                      message->wantlist->entries->total, (void*)peerRequest);
		for (int i = 0; i < message->wantlist->entries->total; i++) {
			struct WantlistEntry* entry = (struct WantlistEntry*)libp2p_utils_vector_get(message->wantlist->entries, i);
			if (entry == NULL || entry->block == NULL || entry->want_type > WANT_TYPE_HAVE) {
				libp2p_logger_error("bitswap_network", "Message had invalid wantlist entry\n");
				ipfs_bitswap_message_free(message);
				return 0;
			}
			// turn the "block" back into a cid
			struct Cid* cid = (struct Cid*)malloc(sizeof(struct Cid));
			if (cid == NULL || !ipfs_cid_cast(entry->block, entry->block_size, cid) || cid->hash_length == 0) {
				libp2p_logger_error("bitswap_network", "Message had invalid CID\n");
				free(cid);
				ipfs_bitswap_message_free(message);
				return 0;
			}
			/* ipfs_cid_cast points cid->hash into the message buffer, which is freed
			 * below; own a copy so the queued CID stays valid. */
			unsigned char* hash_copy = (unsigned char*)malloc(cid->hash_length);
			if (hash_copy == NULL) {
				free(cid);
				ipfs_bitswap_message_free(message);
				return 0;
			}
			DBG_SCOPE("bitswap_network", "want cid v%d codec=%d hash_len=%zu hash=%02x%02x%02x%02x...%02x%02x\n",
			          cid->version, cid->codec, cid->hash_length,
			          cid->hash_length > 0 ? cid->hash[0] : 0, cid->hash_length > 1 ? cid->hash[1] : 0,
			          cid->hash_length > 2 ? cid->hash[2] : 0, cid->hash_length > 3 ? cid->hash[3] : 0,
			          cid->hash_length > 0 ? cid->hash[cid->hash_length - 2] : 0,
			          cid->hash_length > 0 ? cid->hash[cid->hash_length - 1] : 0);
			memcpy(hash_copy, cid->hash, cid->hash_length);
			cid->hash = hash_copy;
			int total_before = peerRequest->cids_they_want->total;
			ipfs_bitswap_network_adjust_cid_queue_ex(peerRequest->cids_they_want, cid, entry->cancel,
			                                         entry->want_type, entry->send_dont_have);
			if (peerRequest->cids_they_want->total <= total_before)
				ipfs_cid_free(cid); // not queued, so we still own it
			DBG_SCOPE("bitswap_network", "queued want from peer=%s cancel=%d want_type=%d send_dont_have=%d queue_size=%d\n",
			          sessionContext->remote_peer_id, (int)entry->cancel, (int)entry->want_type,
			          (int)entry->send_dont_have, peerRequest->cids_they_want->total);
		}
	}
	ipfs_bitswap_message_free(message);
	return 1;
}
