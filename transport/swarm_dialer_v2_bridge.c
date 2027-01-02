#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/time.h>
#include <arpa/inet.h>

#include "ipfs/transport/swarm_dialer_v2_bridge.h"
#include "ipfs/transport/noise_v2_bridge.h"
#include "libp2p/net/tcp.h"
#include "libp2p/net/ws.h"
#include "libp2p/net/quic.h"
#include "libp2p/conn/yamux.h"
#include "libp2p/conn/noise.h"
#ifdef HAS_LSQUIC
#include "libp2p/conn/tls.h"
#endif
#include "libp2p/conn/multistream.h"
#include "libp2p/identify/identify_v2_ipfs.h"
#include "libp2p/crypto/key.h"
#include "libp2p/crypto/rsa.h"
#include "libp2p/crypto/identity_key.h"
#include "libp2p/utils/logger.h"
#include "libp2p/utils/debug.h"
#include "varint.h"

/* The c-ipfs build uses the legacy libp2p logger header, so the v2 logger
 * functions are not declared there.  Declare them explicitly so we can emit
 * always-on INFO logs for the QUIC bridge path in CI. */
extern void libp2p_v2_logger_info(const char* subsystem, const char* format, ...);
extern void libp2p_v2_logger_error(const char* subsystem, const char* format, ...);

/* NOTE: keep debug prints. They are gated by DEBUG_SCOPE / DEBUG env vars
 * (see libp2p/utils/debug.h). Do not strip them when a phase is "done". */

#define IPFS_IDENTIFY_PROTO_100 "/ipfs/id/1.0.0"

#define BRIDGE_IDENTIFY_BUF_SIZE 4096

struct ipfs_v2_stream_bridge {
	struct YamuxSession* yamux_session;
	struct Libp2pV2Stream* yamux_stream;
	/* QUIC dial path: the original dial (Identify request) stream owns the
     * dial context — closing it tears down the QUIC connection and engine.
     * It is kept open here for the bridge's lifetime; closed last in
     * ipfs_v2_stream_free(). */
	struct Libp2pV2Stream* quic_owner_stream;
	int connected;
	unsigned char identify_buf[BRIDGE_IDENTIFY_BUF_SIZE];
	size_t identify_len;
	size_t identify_pos;
};

static int bridge_parse_multiaddr(const char* multiaddr_str, char* ip_out, size_t ip_len, uint16_t* port_out) {
	if (!multiaddr_str || !ip_out || !port_out)
		return 0;

	char ip[INET6_ADDRSTRLEN];
	unsigned int port = 0;
	int parsed = sscanf(multiaddr_str, "/ip4/%15[^/]/tcp/%u", ip, &port);
	if (parsed != 2) {
		parsed = sscanf(multiaddr_str, "/ip6/%45[^/]/tcp/%u", ip, &port);
	}
	if (parsed != 2)
		return 0;
	if (port == 0 || port > 65535)
		return 0;

	strncpy(ip_out, ip, ip_len - 1);
	ip_out[ip_len - 1] = '\0';
	*port_out = (uint16_t)port;
	return 1;
}

static int bridge_parse_quic_multiaddr(const char* multiaddr_str, char* ip_out, size_t ip_len,
                                       uint16_t* port_out, char* peer_id_out, size_t peer_id_len) {
	if (!multiaddr_str || !ip_out || !port_out || !peer_id_out)
		return 0;

	char ip[INET6_ADDRSTRLEN];
	unsigned int port = 0;
	int parsed = sscanf(multiaddr_str, "/ip4/%15[^/]/udp/%u/quic-v1", ip, &port);
	if (parsed != 2)
		parsed = sscanf(multiaddr_str, "/ip6/%45[^/]/udp/%u/quic-v1", ip, &port);
	if (parsed != 2)
		return 0;
	if (port == 0 || port > 65535)
		return 0;

	strncpy(ip_out, ip, ip_len - 1);
	ip_out[ip_len - 1] = '\0';
	*port_out = (uint16_t)port;

	peer_id_out[0] = '\0';
	const char* p2p = strstr(multiaddr_str, "/p2p/");
	if (p2p) {
		p2p += 5;
		size_t i = 0;
		while (p2p[i] && p2p[i] != '/' && i + 1 < peer_id_len) {
			peer_id_out[i] = p2p[i];
			i++;
		}
		peer_id_out[i] = '\0';
	}
	return 1;
}

static int bridge_negotiate_protocol(struct Libp2pV2Stream* stream, const char* protocol) {
	if (!stream || !protocol)
		return 0;

	if (!libp2p_v2_net_multistream_connect(stream))
		return 0;

	return libp2p_net_multistream_negotiate_protocol(stream, protocol);
}

int ipfs_swarm_connect_v2_bridge(const char* multiaddr_str,
                                 const char* protocol,
                                 void* private_key,
                                 ipfs_v2_stream_bridge_t** out_bridge) {
	if (!multiaddr_str || !private_key || !out_bridge)
		return -EINVAL;

	/* ------------------------------------------------------------------
     * QUIC path: TLS 1.3 + QUIC provides both security and multiplexing,
     * so we skip Noise and yamux entirely.
     * ------------------------------------------------------------------ */
#ifdef HAS_LSQUIC
	if (strstr(multiaddr_str, "/quic-v1") != NULL) {
		char ip[INET6_ADDRSTRLEN];
		uint16_t port = 0;
		char expected_peer_id[128];
		if (!bridge_parse_quic_multiaddr(multiaddr_str, ip, sizeof(ip), &port,
		                                 expected_peer_id, sizeof(expected_peer_id))) {
			libp2p_logger_error("v2_bridge", "Cannot parse QUIC multiaddr: %s\n", multiaddr_str);
			return -EINVAL;
		}

		const noise_identity_callbacks_t* tls_cbs = ipfs_tls_rsa_callbacks();
		const char* peer_id = expected_peer_id[0] ? expected_peer_id : NULL;
		struct Libp2pV2Stream* outbound = libp2p_net_quic_dial(ip, port, private_key,
		                                                       peer_id, tls_cbs);
		if (!outbound) {
			libp2p_logger_error("v2_bridge", "QUIC dial to %s:%u failed\n", ip, port);
			return -ECONNREFUSED;
		}
		libp2p_v2_logger_info("v2_bridge", "QUIC outbound stream acquired for %s:%u\n", ip, port);

		char msg[256];

		/* Build our Identify response from the repo identity key (private_key
         * is the identity box; the identify helper wraps the DER as
         * KEYTYPE_RSA, so ed25519 identities omit the pubkey field). */
		struct RsaPrivateKey* rsa = &((struct Libp2pIdentityKey*)private_key)->rsa;
		char* our_peer_id = NULL;
		const unsigned char* pubkey_der = NULL;
		size_t pubkey_len = 0;
		if (rsa && rsa->public_key_der && rsa->public_key_length > 0) {
			pubkey_der = (const unsigned char*)rsa->public_key_der;
			pubkey_len = rsa->public_key_length;
			struct PublicKey pubkey;
			memset(&pubkey, 0, sizeof(pubkey));
			pubkey.type = KEYTYPE_RSA;
			pubkey.data = (unsigned char*)rsa->public_key_der;
			pubkey.data_size = rsa->public_key_length;
			libp2p_crypto_public_key_to_peer_id(&pubkey, &our_peer_id);
		}

		/* Identify exchange over QUIC: libp2p Identify is request-response per
         * stream.  We are the dialer, so our outbound stream is the request:
         * negotiate /ipfs/id/1.0.0 and read Kubo's Identify response there.
         * Kubo opens its own stream to us; we accept it as the responder,
         * complete its multistream-select handshake, send our Identify, and
         * close it promptly so Kubo sees EOF and finishes reading. */
		libp2p_v2_logger_info("v2_bridge", "QUIC outbound multistream handshake start\n");
		if (!libp2p_net_multistream_write_protocol(outbound, "/multistream/1.0.0\n") ||
		    !libp2p_net_multistream_read_protocol(outbound, msg, sizeof(msg)) ||
		    strcmp(msg, "/multistream/1.0.0\n") != 0 ||
		    !libp2p_net_multistream_write_protocol(outbound, "/ipfs/id/1.0.0\n") ||
		    !libp2p_net_multistream_read_protocol(outbound, msg, sizeof(msg)) ||
		    strcmp(msg, "/ipfs/id/1.0.0\n") != 0) {
			libp2p_logger_error("v2_bridge", "Outbound QUIC Identify protocol negotiation failed: '%s'\n", msg);
			if (our_peer_id)
				free(our_peer_id);
			outbound->close(outbound);
			return -EPROTO;
		}
		libp2p_v2_logger_info("v2_bridge", "QUIC outbound Identify negotiated\n");

		/* Accept Kubo's inbound Identify request stream and respond on it. */
		libp2p_v2_logger_info("v2_bridge", "QUIC waiting for inbound Identify stream\n");
		struct Libp2pV2Stream* inbound = libp2p_net_quic_accept_stream(outbound);
		if (!inbound) {
			libp2p_v2_logger_error("v2_bridge", "QUIC accept inbound identify stream failed\n");
			if (our_peer_id)
				free(our_peer_id);
			outbound->close(outbound);
			return -ECONNABORTED;
		}
		libp2p_v2_logger_info("v2_bridge", "QUIC inbound stream acquired\n");

		/* Inbound stream: peer opened it, so we are the multistream-select
         * responder. Read and echo its header, then read and confirm its
         * /ipfs/id/1.0.0 proposal. */
		if (!libp2p_net_multistream_read_protocol(inbound, msg, sizeof(msg)) ||
		    strcmp(msg, "/multistream/1.0.0\n") != 0 ||
		    !libp2p_net_multistream_write_protocol(inbound, "/multistream/1.0.0\n") ||
		    !libp2p_net_multistream_read_protocol(inbound, msg, sizeof(msg)) ||
		    strcmp(msg, "/ipfs/id/1.0.0\n") != 0 ||
		    !libp2p_net_multistream_write_protocol(inbound, "/ipfs/id/1.0.0\n")) {
			libp2p_logger_error("v2_bridge", "Inbound QUIC Identify protocol negotiation failed: '%s'\n", msg);
			if (our_peer_id)
				free(our_peer_id);
			inbound->close(inbound);
			outbound->close(outbound);
			return -EPROTO;
		}
		libp2p_v2_logger_info("v2_bridge", "QUIC inbound Identify negotiated; sending our response (peer_id=%s)\n",
		                      our_peer_id ? our_peer_id : "?");

		if (!libp2p_identify_send_response_ipfs(inbound, our_peer_id, pubkey_der, pubkey_len, NULL, 0, NULL, 0, NULL, 0, NULL, NULL)) {
			libp2p_logger_error("v2_bridge", "Failed to send QUIC Identify response on inbound stream\n");
			if (our_peer_id)
				free(our_peer_id);
			inbound->close(inbound);
			outbound->close(outbound);
			return -EPROTO;
		}
		libp2p_v2_logger_info("v2_bridge", "QUIC Identify response sent on inbound stream; closing it so peer sees EOF\n");
		inbound->close(inbound);
		DBG_SCOPE("v2_bridge", "QUIC inbound stream closed\n");

		/* Outbound stream: Kubo is the responder. Read its length-delimited
         * Identify response into a temporary bridge buffer. */
		ipfs_v2_stream_bridge_t* bridge = (ipfs_v2_stream_bridge_t*)calloc(1, sizeof(*bridge));
		if (!bridge) {
			if (our_peer_id)
				free(our_peer_id);
			outbound->close(outbound);
			return -ENOMEM;
		}
		bridge->connected = 1;

		unsigned char prefix_buf[16];
		size_t prefix_len = 0;
		size_t payload_len = 0;
		size_t prefix_consumed = 0;
		while (prefix_len < sizeof(prefix_buf)) {
			ssize_t n = outbound->read(outbound, prefix_buf + prefix_len,
			                           sizeof(prefix_buf) - prefix_len);
			DBG_SCOPE("v2_bridge", "QUIC outbound prefix read n=%zd prefix_len=%zu\n", n, prefix_len);
			if (n <= 0)
				break;
			prefix_len += (size_t)n;
			size_t decoded_bytes = 0;
			unsigned long long v = varint_decode(prefix_buf, (int)prefix_len, &decoded_bytes);
			if (decoded_bytes > 0 && decoded_bytes <= prefix_len) {
				payload_len = (size_t)v;
				prefix_consumed = decoded_bytes;
				DBG_SCOPE("v2_bridge", "QUIC outbound identify payload_len=%zu\n", payload_len);
				break;
			}
		}
		size_t payload_in_prefix = 0;
		if (prefix_consumed > 0 && prefix_len > prefix_consumed) {
			payload_in_prefix = prefix_len - prefix_consumed;
			if (payload_in_prefix > sizeof(bridge->identify_buf))
				payload_in_prefix = sizeof(bridge->identify_buf);
			memcpy(bridge->identify_buf, prefix_buf + prefix_consumed, payload_in_prefix);
		}
		size_t total = payload_in_prefix;
		while (payload_len > 0 && total < payload_len && total < sizeof(bridge->identify_buf)) {
			ssize_t n = outbound->read(outbound, bridge->identify_buf + total,
			                           sizeof(bridge->identify_buf) - total);
			DBG_SCOPE("v2_bridge", "QUIC outbound payload read n=%zd total=%zu/%zu\n", n, total, payload_len);
			if (n <= 0)
				break;
			total += (size_t)n;
		}
		bridge->identify_len = total;
		DBG_SCOPE("v2_bridge", "QUIC read %zu bytes outbound Identify response\n", total);

		if (our_peer_id)
			free(our_peer_id);

		/* The Identify request stream owns the dial context (closing it
         * kills the QUIC connection and engine).  Keep it open for the
         * bridge's lifetime; it is closed last in ipfs_v2_stream_free(). */
		bridge->quic_owner_stream = outbound;

		/* When the caller asked for an application protocol (e.g. bitswap),
         * open a second outbound stream and negotiate it there; the bridge's
         * read/write then operate on that stream. */
		if (protocol != NULL && protocol[0] != 0) {
			struct Libp2pV2Stream* proto_stream = libp2p_net_quic_dial_open_stream(outbound);
			if (!proto_stream) {
				libp2p_v2_logger_error("v2_bridge", "QUIC: failed to open protocol stream for %s\n", protocol);
				bridge->quic_owner_stream->close(bridge->quic_owner_stream);
				free(bridge);
				return -EPROTO;
			}
			if (!bridge_negotiate_protocol(proto_stream, protocol)) {
				libp2p_v2_logger_error("v2_bridge", "QUIC: protocol negotiation failed for %s\n", protocol);
				proto_stream->close(proto_stream);
				bridge->quic_owner_stream->close(bridge->quic_owner_stream);
				free(bridge);
				return -EPROTO;
			}
			bridge->yamux_stream = proto_stream;
			libp2p_v2_logger_info("v2_bridge", "QUIC: negotiated %s on dedicated stream\n", protocol);
		}

		/* NOTE: `outbound` (the Identify request stream) is NOT closed here;
         * it owns the dial context and is kept as quic_owner_stream. */

		*out_bridge = bridge;
		libp2p_v2_logger_info("v2_bridge", "QUIC identify exchange complete, returning bridge\n");
		return 0;
	}
#else
	if (strstr(multiaddr_str, "/quic-v1") != NULL) {
		libp2p_logger_error("v2_bridge", "QUIC support not compiled in (HAS_LSQUIC missing)\n");
		return -EPROTONOSUPPORT;
	}
#endif

	char ip[INET6_ADDRSTRLEN];
	uint16_t port = 0;
	if (!bridge_parse_multiaddr(multiaddr_str, ip, sizeof(ip), &port)) {
		libp2p_logger_error("v2_bridge", "Cannot parse multiaddr: %s\n", multiaddr_str);
		return -EINVAL;
	}

	struct Libp2pV2Stream* transport_stream = NULL;
	int is_ws = (strstr(multiaddr_str, "/ws") != NULL);
	if (is_ws) {
		transport_stream = libp2p_net_ws_dial(ip, port);
	} else {
		transport_stream = libp2p_net_tcp_dial(ip, port);
	}
	if (!transport_stream) {
		libp2p_logger_error("v2_bridge", "%s dial to %s:%u failed\n",
		                    is_ws ? "WebSocket" : "TCP", ip, port);
		return -ECONNREFUSED;
	}

	if (!libp2p_v2_net_multistream_connect(transport_stream)) {
		libp2p_logger_error("v2_bridge", "Multistream handshake failed\n");
		transport_stream->close(transport_stream);
		return -EPROTO;
	}

	char expected_peer_id[128] = {0};
	const char* p2p_tag = strstr(multiaddr_str, "/p2p/");
	if (!p2p_tag)
		p2p_tag = strstr(multiaddr_str, "/ipfs/");
	if (p2p_tag) {
		p2p_tag += 5;
		size_t n = strcspn(p2p_tag, "/");
		if (n > 0 && n < sizeof(expected_peer_id)) {
			memcpy(expected_peer_id, p2p_tag, n);
			expected_peer_id[n] = '\0';
		}
	}

	struct Libp2pV2Stream* secure_stream = NULL;
	int negotiated_tls = 0;
#ifdef HAS_LSQUIC
	if (libp2p_net_multistream_negotiate_protocol(transport_stream, "/tls/1.0.0")) {
		struct Libp2pTlsIdentity* dial_tls =
		        libp2p_tls_identity_new(private_key, ipfs_tls_rsa_callbacks());
		if (dial_tls) {
			secure_stream = libp2p_tls_stream_client(transport_stream, dial_tls,
			                                         ipfs_tls_rsa_callbacks(),
			                                         expected_peer_id[0] ? expected_peer_id : NULL);
			libp2p_tls_identity_free(dial_tls);
		}
		if (!secure_stream) {
			libp2p_logger_error("v2_bridge", "TLS 1.3 initiator handshake failed\n");
			return -ECONNABORTED;
		}
		negotiated_tls = 1;
		libp2p_v2_logger_info("v2_bridge", "Outbound /tls/1.0.0 session established\n");
	}
#endif
	if (!negotiated_tls) {
		if (!libp2p_net_multistream_negotiate_protocol(transport_stream, "/noise")) {
			libp2p_logger_error("v2_bridge", "Peer accepted neither /tls/1.0.0 nor /noise\n");
			transport_stream->close(transport_stream);
			return -EPROTONOSUPPORT;
		}
		const noise_identity_callbacks_t* noise_cbs = ipfs_noise_rsa_callbacks();
		secure_stream = libp2p_noise_handshake_raw(transport_stream, private_key, NULL, noise_cbs);
		if (!secure_stream) {
			libp2p_logger_error("v2_bridge", "Noise initiator handshake failed\n");
			transport_stream->close(transport_stream);
			return -ECONNABORTED;
		}
	}

	/* Muxer negotiation: /yamux/1.0.0 over the secure channel. */
	if (!libp2p_v2_net_multistream_connect(secure_stream)) {
		libp2p_logger_error("v2_bridge", "Multistream handshake for yamux failed\n");
		secure_stream->close(secure_stream);
		return -EPROTO;
	}
	if (!libp2p_net_multistream_negotiate_protocol(secure_stream, "/yamux/1.0.0")) {
		libp2p_logger_error("v2_bridge", "Peer did not accept /yamux/1.0.0\n");
		secure_stream->close(secure_stream);
		return -EPROTONOSUPPORT;
	}

	/* Yamux client session */
	struct YamuxSession* session = libp2p_yamux_session_new(secure_stream, 0);
	if (!session) {
		libp2p_logger_error("v2_bridge", "Yamux client session creation failed\n");
		secure_stream->close(secure_stream);
		return -ENOMEM;
	}
	ipfs_v2_yamux_keepalive_default(session);

	/* Identify exchange: libp2p Identify opens one stream in each direction.
     *  - outbound stream: we open it, negotiate /ipfs/id/1.0.0, and send our Identify.
     *  - inbound stream: Kubo opens it; we accept it, accept /ipfs/id/1.0.0, and read Kubo's Identify.
     */
	struct Libp2pV2Stream* outbound_id = libp2p_yamux_stream_open(session);
	if (!outbound_id) {
		libp2p_logger_error("v2_bridge", "Yamux identify stream open failed\n");
		libp2p_yamux_session_free(session);
		return -ECONNABORTED;
	}

	libp2p_logger_info("v2_bridge", "Negotiating outbound identify protocol on stream %p\n", (void*)outbound_id);

	/* Send our outbound multistream header immediately so Kubo has traffic to
     * respond to, then accept its inbound stream. */
	char msg[256];
	if (!libp2p_net_multistream_write_protocol(outbound_id, "/multistream/1.0.0\n")) {
		libp2p_logger_error("v2_bridge", "Failed to write outbound multistream header\n");
		outbound_id->close(outbound_id);
		libp2p_yamux_session_free(session);
		return -EPROTO;
	}

	struct Libp2pV2Stream* inbound_id = libp2p_yamux_stream_accept(session);
	if (!inbound_id) {
		libp2p_logger_error("v2_bridge", "Yamux inbound identify stream accept failed\n");
		outbound_id->close(outbound_id);
		libp2p_yamux_session_free(session);
		return -ECONNABORTED;
	}
	libp2p_logger_info("v2_bridge", "Accepted inbound identify stream %p\n", (void*)inbound_id);


	/* Multistream-select Identify handshake.
     * Kubo opened inbound_id, so it is the initiator on that stream. Read and
     * echo its header, then finish our outbound identify handshake and send our
     * Identify. Only after that do we read Kubo's inbound protocol proposal and
     * Identify payload; this prevents circular waits when go-libp2p defers its
     * outbound response until it has seen our Identify. */
	if (!libp2p_net_multistream_read_protocol(inbound_id, msg, sizeof(msg)) ||
	    strcmp(msg, "/multistream/1.0.0\n") != 0) {
		libp2p_logger_error("v2_bridge", "Failed to read inbound multistream header: '%s'\n", msg);
		inbound_id->close(inbound_id);
		outbound_id->close(outbound_id);
		libp2p_yamux_session_free(session);
		return -EPROTO;
	}
	if (!libp2p_net_multistream_write_protocol(inbound_id, "/multistream/1.0.0\n")) {
		libp2p_logger_error("v2_bridge", "Failed to echo inbound multistream header\n");
		inbound_id->close(inbound_id);
		outbound_id->close(outbound_id);
		libp2p_yamux_session_free(session);
		return -EPROTO;
	}

	/* Finish our outbound identify handshake and send our Identify. */
	if (!libp2p_net_multistream_read_protocol(outbound_id, msg, sizeof(msg)) ||
	    strcmp(msg, "/multistream/1.0.0\n") != 0) {
		libp2p_logger_error("v2_bridge", "Outbound multistream handshake failed\n");
		inbound_id->close(inbound_id);
		outbound_id->close(outbound_id);
		libp2p_yamux_session_free(session);
		return -EPROTO;
	}

	if (!libp2p_net_multistream_write_protocol(outbound_id, "/ipfs/id/1.0.0\n")) {
		libp2p_logger_error("v2_bridge", "Failed to write outbound identify proposal\n");
		inbound_id->close(inbound_id);
		outbound_id->close(outbound_id);
		libp2p_yamux_session_free(session);
		return -EPROTO;
	}
	if (!libp2p_net_multistream_read_protocol(outbound_id, msg, sizeof(msg))) {
		libp2p_logger_error("v2_bridge", "Failed to read outbound identify confirmation\n");
		inbound_id->close(inbound_id);
		outbound_id->close(outbound_id);
		libp2p_yamux_session_free(session);
		return -EPROTO;
	}
	if (strcmp(msg, "/ipfs/id/1.0.0\n") != 0) {
		libp2p_logger_error("v2_bridge", "Outbound identify protocol negotiation failed: got '%s'\n", msg);
		inbound_id->close(inbound_id);
		outbound_id->close(outbound_id);
		libp2p_yamux_session_free(session);
		return -EPROTO;
	}

	/* Now read and confirm Kubo's inbound protocol proposal. */
	if (!libp2p_net_multistream_read_protocol(inbound_id, msg, sizeof(msg)) ||
	    strcmp(msg, "/ipfs/id/1.0.0\n") != 0) {
		libp2p_logger_error("v2_bridge", "Unexpected inbound protocol proposal: '%s'\n", msg);
		inbound_id->close(inbound_id);
		outbound_id->close(outbound_id);
		libp2p_yamux_session_free(session);
		return -EPROTO;
	}
	/* Confirm the inbound protocol.  Best effort: the peer may already have
     * closed the stream after pushing its Identify (identify is a push
     * protocol — the responder's info needs no acknowledgement), and yamux
     * rejects writes after FIN.  The pushed Identify payload is already
     * buffered and readable regardless. */
	if (!libp2p_net_multistream_write_protocol(inbound_id, "/ipfs/id/1.0.0\n")) {
		libp2p_v2_logger_info("v2_bridge", "Inbound identify confirm write skipped (stream closed by peer); continuing\n");
	}
	libp2p_logger_info("v2_bridge", "Identify multistream handshake complete\n");

	/* Build our Identify response from the repo identity key.
     * private_key is &identity->private_key, i.e. the identity box; use the
     * RSA member (ed25519 identities omit the pubkey field). */
	struct RsaPrivateKey* rsa = &((struct Libp2pIdentityKey*)private_key)->rsa;
	char* peer_id = NULL;
	const unsigned char* pubkey_der = NULL;
	size_t pubkey_len = 0;
	if (rsa && rsa->public_key_der && rsa->public_key_length > 0) {
		pubkey_der = (const unsigned char*)rsa->public_key_der;
		pubkey_len = rsa->public_key_length;
		struct PublicKey pubkey;
		memset(&pubkey, 0, sizeof(pubkey));
		pubkey.type = KEYTYPE_RSA;
		pubkey.data = (unsigned char*)rsa->public_key_der;
		pubkey.data_size = rsa->public_key_length;
		libp2p_crypto_public_key_to_peer_id(&pubkey, &peer_id);
	}

	/* Inbound stream: Kubo initiated it, so we are the responder. Send our
     * Identify and let Kubo read it. */
	DBG_SCOPE("v2_bridge", "About to send Identify response on inbound stream (peer_id=%s pubkey_len=%zu)\n",
	          peer_id ? peer_id : "?", pubkey_len);
	int send_ok = libp2p_identify_send_response_ipfs(inbound_id, peer_id, pubkey_der, pubkey_len, NULL, 0, NULL, 0, NULL, 0, NULL, NULL);
	if (!send_ok) {
		DBG_SCOPE("v2_bridge", "Failed to send Identify response on inbound stream\n");
	} else {
		DBG_SCOPE("v2_bridge", "Sent Identify response on inbound stream (peer_id=%s)\n", peer_id ? peer_id : "?");
	}
	if (peer_id)
		free(peer_id);

	/* Outbound stream: we initiated it, so Kubo is the responder. Read Kubo's
     * length-delimited (msgio) Identify response. */
	ipfs_v2_stream_bridge_t* bridge = (ipfs_v2_stream_bridge_t*)calloc(1, sizeof(*bridge));
	if (!bridge) {
		inbound_id->close(inbound_id);
		if (outbound_id)
			outbound_id->close(outbound_id);
		libp2p_yamux_session_free(session);
		return -ENOMEM;
	}
	bridge->yamux_session = session;
	bridge->connected = 1;

	DBG_SCOPE("v2_bridge", "About to read outbound Identify response\n");
	fflush(stderr);

	unsigned char prefix_buf[16];
	size_t prefix_len = 0;
	size_t payload_len = 0;
	size_t prefix_consumed = 0;
	while (prefix_len < sizeof(prefix_buf)) {
		ssize_t n = outbound_id->read(outbound_id, prefix_buf + prefix_len,
		                              sizeof(prefix_buf) - prefix_len);
		DBG_SCOPE("v2_bridge", "prefix read n=%zd prefix_len=%zu\n", n, prefix_len);
		if (n <= 0)
			break;
		prefix_len += (size_t)n;

		size_t decoded_bytes = 0;
		unsigned long long v = varint_decode(prefix_buf, (int)prefix_len, &decoded_bytes);
		DBG_SCOPE("v2_bridge", "varint_decode v=%llu decoded_bytes=%zu\n", v, decoded_bytes);
		if (decoded_bytes > 0 && decoded_bytes <= prefix_len) {
			payload_len = (size_t)v;
			prefix_consumed = decoded_bytes;
			DBG_SCOPE("v2_bridge", "outbound Identify payload_len=%zu prefix_consumed=%zu\n",
			          payload_len, prefix_consumed);
			fflush(stderr);
			break;
		}
	}

	size_t payload_in_prefix = 0;
	if (prefix_consumed > 0 && prefix_len > prefix_consumed) {
		payload_in_prefix = prefix_len - prefix_consumed;
		if (payload_in_prefix > sizeof(bridge->identify_buf))
			payload_in_prefix = sizeof(bridge->identify_buf);
		memcpy(bridge->identify_buf, prefix_buf + prefix_consumed, payload_in_prefix);
	}

	size_t total = payload_in_prefix;
	DBG_SCOPE("v2_bridge", "payload loop start payload_len=%zu total=%zu\n", payload_len, total);
	while (payload_len > 0 && total < payload_len && total < sizeof(bridge->identify_buf)) {
		ssize_t n = outbound_id->read(outbound_id, bridge->identify_buf + total,
		                              sizeof(bridge->identify_buf) - total);
		DBG_SCOPE("v2_bridge", "payload read n=%zd total=%zu\n", n, total);
		if (n <= 0)
			break;
		total += (size_t)n;
	}
	bridge->identify_len = total;
	libp2p_logger_info("v2_bridge", "Read %zu bytes of outbound Identify response\n", total);

	/* When the caller asked for an application protocol (e.g. relay hop,
     * bitswap), open a dedicated stream and negotiate it there — same as
     * the QUIC path.  Until this landed, the TCP branch silently ignored
     * `protocol`, leaving yamux_stream NULL so the caller's first write
     * failed with EINVAL. */
	if (protocol != NULL && protocol[0] != 0) {
		struct Libp2pV2Stream* proto_stream = libp2p_yamux_stream_open(session);
		if (!proto_stream) {
			libp2p_v2_logger_error("v2_bridge", "Failed to open protocol stream for %s\n", protocol);
			free(bridge);
			inbound_id->close(inbound_id);
			if (outbound_id)
				outbound_id->close(outbound_id);
			libp2p_yamux_session_free(session);
			return -EPROTO;
		}
		if (!bridge_negotiate_protocol(proto_stream, protocol)) {
			libp2p_v2_logger_error("v2_bridge", "Protocol negotiation failed for %s\n", protocol);
			proto_stream->close(proto_stream);
			free(bridge);
			inbound_id->close(inbound_id);
			if (outbound_id)
				outbound_id->close(outbound_id);
			libp2p_yamux_session_free(session);
			return -EPROTO;
		}
		bridge->yamux_stream = proto_stream;
		libp2p_v2_logger_info("v2_bridge", "Negotiated %s on dedicated stream\n", protocol);
	}

	inbound_id->close(inbound_id);
	if (outbound_id)
		outbound_id->close(outbound_id);

	*out_bridge = bridge;
	return 0;
}

ssize_t ipfs_v2_stream_write(ipfs_v2_stream_bridge_t* bridge, const void* buf, size_t count) {
	if (!bridge || !bridge->yamux_stream || !bridge->connected)
		return -EINVAL;

	return bridge->yamux_stream->write(bridge->yamux_stream, (const unsigned char*)buf, count);
}

struct YamuxSession* ipfs_v2_stream_session(ipfs_v2_stream_bridge_t* bridge) {
	if (!bridge)
		return NULL;
	return bridge->yamux_session;
}

ssize_t ipfs_v2_stream_read(ipfs_v2_stream_bridge_t* bridge, void* buf, size_t count) {
	if (!bridge || !bridge->connected)
		return -EINVAL;

	/* Serve the buffered Identify response first. */
	if (bridge->identify_pos < bridge->identify_len) {
		size_t avail = bridge->identify_len - bridge->identify_pos;
		size_t to_copy = count < avail ? count : avail;
		memcpy(buf, bridge->identify_buf + bridge->identify_pos, to_copy);
		bridge->identify_pos += to_copy;
		return (ssize_t)to_copy;
	}

	if (!bridge->yamux_stream)
		return -EINVAL;

	return bridge->yamux_stream->read(bridge->yamux_stream, (unsigned char*)buf, count);
}

size_t ipfs_v2_stream_drain_identify(ipfs_v2_stream_bridge_t* bridge) {
	if (!bridge)
		return 0;
	size_t n = bridge->identify_len - bridge->identify_pos;
	bridge->identify_pos = 0;
	bridge->identify_len = 0;
	return n;
}

void ipfs_v2_stream_free(ipfs_v2_stream_bridge_t* bridge) {
	if (!bridge)
		return;

	if (bridge->yamux_stream)
		bridge->yamux_stream->close(bridge->yamux_stream);

	if (bridge->yamux_session)
		libp2p_yamux_session_free(bridge->yamux_session);

	/* Last: the QUIC owner stream's close tears down the connection and
     * engine that every stream above was using. */
	if (bridge->quic_owner_stream)
		bridge->quic_owner_stream->close(bridge->quic_owner_stream);

	free(bridge);
}

/* ---------------------------------------------------------------------------
 * Cached v2 client sessions with inbound dispatch.
 *
 * The daemon's swarm connect dials through the v2 stack and KEEPS the
 * session, so when the remote peer reuses the connection (e.g. kubo's ping
 * after `swarm connect`), its inbound streams arrive on the v2 client
 * session and are dispatched to the same handlers as listener-accepted
 * streams. This replaces the legacy v1 connection for reused traffic.
 * ------------------------------------------------------------------------- */

#include <pthread.h>
#include "ipfs/core/ipfs_node.h"
#include "ipfs/core/v2_dispatch.h"
#include "ipfs/core/v2_listen.h"
#include "ipfs/pubsub/pubsub.h"

struct v2_session_entry {
	char peer_id[128];
	struct YamuxSession* session;
	struct IpfsNode* node;
	struct v2_session_entry* next;
};

static struct v2_session_entry* g_v2_sessions;
static pthread_mutex_t g_v2_sessions_lock = PTHREAD_MUTEX_INITIALIZER;

/* Copy cached dialed-session peer ids into ids (each >=128 bytes); returns
 * the count. Lets swarm/peers reflect v2 dialed state. */
int ipfs_v2_dial_sessions_snapshot(struct IpfsNode* node, char ids[][128], int max) {
	int n = 0;
	pthread_mutex_lock(&g_v2_sessions_lock);
	struct v2_session_entry** pp = &g_v2_sessions;
	while (*pp != NULL && n < max) {
		struct v2_session_entry* e = *pp;
		/* evict corpses lazily (#6): a keepalive/goaway'd session must not
         * keep its peer in swarm/peers or be handed to the next dial */
		if (libp2p_yamux_session_is_closed(e->session)) {
			*pp = e->next;
			free(e);
			continue;
		}
		if (node != NULL && e->node != node) {
			pp = &e->next;
			continue; /* sessions are per-node (#49: N in-process nodes) */
		}
		snprintf(ids[n], 128, "%s", e->peer_id);
		n++;
		pp = &e->next;
	}
	pthread_mutex_unlock(&g_v2_sessions_lock);
	return n;
}

/* Find a live cached dialed session by peer id (#49 phase 3: pubsub mesh
 * announce opens streams on existing sessions). Borrowed reference — the
 * cache owns it. */
struct YamuxSession* ipfs_v2_dial_session_find(struct IpfsNode* node, const char* peer_id) {
	if (peer_id == NULL)
		return NULL;
	struct YamuxSession* session = NULL;
	pthread_mutex_lock(&g_v2_sessions_lock);
	for (struct v2_session_entry* e = g_v2_sessions; e != NULL; e = e->next) {
		if (node != NULL && e->node != node)
			continue;
		if (strcmp(e->peer_id, peer_id) == 0) {
			session = e->session;
			break;
		}
	}
	pthread_mutex_unlock(&g_v2_sessions_lock);
	return session;
}

struct v2_accept_args {
	struct YamuxSession* session;
	struct IpfsNode* node;
	char peer_id[128];
	/* the transport addr WE dialed — our observed addr for the peer (#14) */
	char dialed_addr[256];
};

/* Active detached v2 dial accept threads. ipfs_node_free drains them
 * (ipfs_v2_bridge_wait_accept_threads) before freeing node->protocol_handlers,
 * which the threads negotiate against (ASan heap-use-after-free, 2027-01-02). */
static pthread_mutex_t g_accept_threads_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_accept_threads_cond = PTHREAD_COND_INITIALIZER;
static unsigned g_accept_threads_active = 0;

static void* v2_cached_accept_thread(void* arg) {
	struct v2_accept_args* a = (struct v2_accept_args*)arg;
	pthread_mutex_lock(&g_accept_threads_lock);
	g_accept_threads_active++;
	pthread_mutex_unlock(&g_accept_threads_lock);
	libp2p_v2_logger_info("v2-bridge", "client accept loop started\n");

	struct Libp2pPeer remote_peer;
	memset(&remote_peer, 0, sizeof(remote_peer));
	if (a->peer_id[0] != 0) {
		remote_peer.id = a->peer_id;
		remote_peer.id_size = strlen(a->peer_id);
	}

	for (;;) {
		struct Libp2pV2Stream* stream = libp2p_yamux_stream_accept(a->session);
		if (stream == NULL)
			break;

		char protocol[128];
		if (!ipfs_v2_listen_negotiate_protocol(stream, a->node, NULL, protocol, sizeof(protocol))) {
			stream->close(stream);
			continue;
		}

		if (strcmp(protocol, "/ipfs/id/1.0.0") == 0) {
			/* Peer-initiated identify: respond and close, like the listener.
             * #14: report the transport addr WE dialed as observedAddr. */
			ipfs_v2_listen_send_identify(stream, a->node,
			                             a->dialed_addr[0] ? a->dialed_addr : NULL);
			stream->close(stream);
			continue;
		}

		if (strcmp(protocol, "/ipfs/id/push/1.0.0") == 0) {
			/* Identify push on our OUTBOUND session — this is the path a
             * relay reports our NAT-observed address on (it dials back over
             * the connection we made to it). Records observedAddr for the
             * DCUtR CONNECT payload; takes the stream. */
			ipfs_v2_listen_handle_identify_push(stream);
			continue;
		}

		/* Takes ownership of the stream (closes in all paths). The peer
         * identity lets handlers (e.g. bitswap) attribute the message. */
		ipfs_v2_dispatch_stream(stream, protocol, a->node,
		                        remote_peer.id != NULL ? &remote_peer : NULL);
	}

	libp2p_v2_logger_info("v2-bridge", "client accept loop ended; dropping cached session\n");
	pthread_mutex_lock(&g_v2_sessions_lock);
	struct v2_session_entry** cur = &g_v2_sessions;
	while (*cur != NULL) {
		if ((*cur)->session == a->session) {
			struct v2_session_entry* dead = *cur;
			*cur = dead->next;
			free(dead);
			break;
		}
		cur = &(*cur)->next;
	}
	pthread_mutex_unlock(&g_v2_sessions_lock);

	pthread_mutex_lock(&g_accept_threads_lock);
	if (g_accept_threads_active > 0)
		g_accept_threads_active--;
	pthread_cond_broadcast(&g_accept_threads_cond);
	pthread_mutex_unlock(&g_accept_threads_lock);
	libp2p_yamux_session_free(a->session);
	free(a);
	return NULL;
}

void ipfs_v2_bridge_wait_accept_threads(unsigned timeout_ms) {
	struct timespec ts;
	if (timeout_ms > 0) {
		struct timeval tv;
		gettimeofday(&tv, NULL);
		ts.tv_sec = tv.tv_sec + timeout_ms / 1000;
		ts.tv_nsec = (tv.tv_usec + (long)(timeout_ms % 1000) * 1000L) * 1000L;
		if (ts.tv_nsec >= 1000000000L) {
			ts.tv_sec++;
			ts.tv_nsec -= 1000000000L;
		}
	}
	pthread_mutex_lock(&g_accept_threads_lock);
	while (g_accept_threads_active > 0) {
		if (timeout_ms == 0) {
			pthread_cond_wait(&g_accept_threads_cond, &g_accept_threads_lock);
			continue;
		}
		if (pthread_cond_timedwait(&g_accept_threads_cond, &g_accept_threads_lock, &ts) == ETIMEDOUT)
			break;
	}
	pthread_mutex_unlock(&g_accept_threads_lock);
}

/* Detach (remove without closing) the cached session entry for peer_id.
 * Used by the DCUtR punch: a cached session for this peer is likely the
 * RELAYED connection being upgraded away from — dial_cached would "reuse"
 * it and the upgrade would silently stay relayed (#24 remnant). */
static struct YamuxSession* v2_cache_take(const char* peer_id) {
	if (peer_id == NULL || peer_id[0] == 0)
		return NULL;
	struct YamuxSession* s = NULL;
	pthread_mutex_lock(&g_v2_sessions_lock);
	struct v2_session_entry** cur = &g_v2_sessions;
	while (*cur != NULL) {
		if (strcmp((*cur)->peer_id, peer_id) == 0) {
			struct v2_session_entry* dead = *cur;
			s = dead->session;
			*cur = dead->next;
			free(dead);
			break;
		}
		cur = &(*cur)->next;
	}
	pthread_mutex_unlock(&g_v2_sessions_lock);
	/* Ownership transfers to the caller: the registry only borrowed the
	 * session, and the previous owner (e.g. the keepalive thread's ref)
	 * can free it while the caller is still using the pointer (ASan
	 * heap-use-after-free in ipfs_v2_dial_fresh, 2027-01-02). Every
	 * successful take MUST be paired with a release. */
	if (s != NULL)
		libp2p_yamux_session_acquire(s);
	return s;
}

void ipfs_v2_yamux_keepalive_default(struct YamuxSession* session) {
	if (session == NULL)
		return;
	const char* off = getenv("IPFS_YAMUX_KEEPALIVE");
	if (off != NULL && strcmp(off, "0") == 0)
		return;
	uint32_t interval = 30000; /* go-yamux KeepAliveInterval default */
	const char* ms = getenv("IPFS_YAMUX_KEEPALIVE_MS");
	if (ms != NULL && ms[0] != 0) {
		long v = strtol(ms, NULL, 10);
		if (v >= 100)
			interval = (uint32_t)v;
	}
	libp2p_yamux_session_start_keepalive(session, interval);
}

void ipfs_v2_dial_goaway_all(void) {
	/* Goaway under the lock: goaway never takes g_v2_sessions_lock itself
     * (a racing unregister from a dying reader just waits for us), and the
     * registry only borrows the sessions — owners free through their
     * normal teardown paths. */
	pthread_mutex_lock(&g_v2_sessions_lock);
	struct v2_session_entry* e = g_v2_sessions;
	while (e != NULL) {
		libp2p_yamux_session_goaway(e->session, 0);
		e = e->next;
	}
	pthread_mutex_unlock(&g_v2_sessions_lock);
}

/* Dial bypassing the session cache (DCUtR hole-punch dial). On success the
 * new direct session is the cached one and any superseded session is shut
 * down (goaway; its accept loop performs the final release). On failure the
 * old session goes back into the cache so the relayed path survives. */
int ipfs_v2_dial_fresh(const char* multiaddr_str, const char* peer_id, void* private_key,
                       struct IpfsNode* node, struct YamuxSession** out_session) {
	struct YamuxSession* old = v2_cache_take(peer_id);
	int rc = ipfs_v2_dial_cached(multiaddr_str, peer_id, private_key, node, out_session);
	if (rc == 0 && out_session != NULL && *out_session != NULL) {
		if (old != NULL && old != *out_session) {
			libp2p_v2_logger_info("v2-bridge",
			                      "dcutr upgrade: closing superseded session for %s\n", peer_id);
			libp2p_yamux_session_goaway(old, 0);
		}
		if (old != NULL)
			libp2p_yamux_session_release(old);
		return 0;
	}
	if (old != NULL) {
		struct v2_session_entry* e = (struct v2_session_entry*)calloc(1, sizeof(*e));
		if (e != NULL) {
			snprintf(e->peer_id, sizeof(e->peer_id), "%s", peer_id);
			e->session = old;
			e->node = node;
			pthread_mutex_lock(&g_v2_sessions_lock);
			e->next = g_v2_sessions;
			g_v2_sessions = e;
			pthread_mutex_unlock(&g_v2_sessions_lock);
			/* The registry borrows again; drop the take reference. The
			 * session's own owners keep it alive while registered. */
			libp2p_yamux_session_release(old);
		} else {
			/* Could not re-register: this reference is all that keeps
			 * the superseded session alive; close it and release. */
			libp2p_yamux_session_goaway(old, 0);
			libp2p_yamux_session_release(old);
		}
	}
	return rc != 0 ? rc : -ECONNABORTED;
}

int ipfs_v2_dial_cached(const char* multiaddr_str, const char* peer_id, void* private_key,
                        struct IpfsNode* node, struct YamuxSession** out_session) {
	if (out_session != NULL)
		*out_session = NULL;
	if (multiaddr_str == NULL || private_key == NULL || node == NULL)
		return -EINVAL;

	if (peer_id != NULL && peer_id[0] != 0) {
		pthread_mutex_lock(&g_v2_sessions_lock);
		struct v2_session_entry** pp = &g_v2_sessions;
		while (*pp != NULL) {
			struct v2_session_entry* e = *pp;
			if (strcmp(e->peer_id, peer_id) == 0) {
				if (libp2p_yamux_session_is_closed(e->session)) {
					/* keepalive/goaway reaped it (#6) — evict the corpse and
                     * fall through to a fresh dial instead of handing it out */
					*pp = e->next;
					free(e);
					break;
				}
				pthread_mutex_unlock(&g_v2_sessions_lock);
				libp2p_v2_logger_info("v2-bridge", "reusing cached v2 session for %s\n", peer_id);
				if (out_session != NULL)
					*out_session = e->session;
				return 0;
			}
			pp = &e->next;
		}
		pthread_mutex_unlock(&g_v2_sessions_lock);
	}

	char ip[INET6_ADDRSTRLEN];
	uint16_t port = 0;
	struct Libp2pV2Stream* transport_stream = NULL;
	if (strstr(multiaddr_str, "/ws") != NULL) {
		/* WebSocket addresses (ip or dns4 host, /ws or /wss): dial via the
         * ws transport. The session_over_stream below registers the session
         * in the cache like any TCP one, so repeat sends to a wss provider
         * reuse it instead of re-handshaking (~5-15s) every time. */
		char whost[256] = "";
		unsigned int wport = 0;
		/* /tls/ws (AutoTLS libp2p.direct addrs) is TLS websocket like /wss. */
		int tls = strstr(multiaddr_str, "/wss") != NULL || strstr(multiaddr_str, "/tls/ws") != NULL;
		if (sscanf(multiaddr_str, "/ip4/%255[^/]/tcp/%u", whost, &wport) != 2 &&
		    sscanf(multiaddr_str, "/dns4/%255[^/]/tcp/%u", whost, &wport) != 2 &&
		    sscanf(multiaddr_str, "/dns6/%255[^/]/tcp/%u", whost, &wport) != 2 &&
		    sscanf(multiaddr_str, "/dns/%255[^/]/tcp/%u", whost, &wport) != 2 &&
		    sscanf(multiaddr_str, "/ip6/%255[^/]/tcp/%u", whost, &wport) != 2)
			return -EINVAL;
		if (wport == 0 || wport > 65535)
			return -EINVAL;
		transport_stream = libp2p_net_ws_dial_ex(whost, (uint16_t)wport, tls);
		if (transport_stream == NULL)
			return -ECONNREFUSED;
		return ipfs_v2_session_over_stream(transport_stream, peer_id, private_key, node, out_session, multiaddr_str);
	}
	if (!bridge_parse_multiaddr(multiaddr_str, ip, sizeof(ip), &port))
		return -EINVAL;

	transport_stream = libp2p_net_tcp_dial(ip, port);
	if (transport_stream == NULL)
		return -ECONNREFUSED;

	return ipfs_v2_session_over_stream(transport_stream, peer_id, private_key, node, out_session, multiaddr_str);
}

/* Run the v2 client pipeline (multistream -> noise -> yamux -> cached accept
 * loop -> Identify push) over an already-established transport stream and
 * register the session under peer_id. ipfs_v2_dial_cached uses this for TCP;
 * the circuit relay dial uses it with the hop stream that a successful hop
 * CONNECT turned into a raw relayed transport. Takes ownership of
 * transport_stream in all cases. */
int ipfs_v2_session_over_stream(struct Libp2pV2Stream* transport_stream, const char* peer_id,
                                void* private_key, struct IpfsNode* node,
                                struct YamuxSession** out_session, const char* dialed_addr) {
	if (out_session != NULL)
		*out_session = NULL;

	/* #14: observedAddr is a TRANSPORT address — strip any /p2p/<id> suffix
     * from the dialed multiaddr before it is reported to the peer. */
	char obs_transport[256];
	obs_transport[0] = 0;
	if (dialed_addr != NULL) {
		snprintf(obs_transport, sizeof(obs_transport), "%s", dialed_addr);
		char* p2p = strstr(obs_transport, "/p2p/");
		if (p2p != NULL)
			*p2p = 0;
	}
	dialed_addr = obs_transport[0] ? obs_transport : NULL;

	if (!libp2p_v2_net_multistream_connect(transport_stream)) {
		transport_stream->close(transport_stream);
		return -EPROTO;
	}

	struct Libp2pV2Stream* secure_stream = NULL;
	int negotiated_tls = 0;
#ifdef HAS_LSQUIC
	/* Prefer /tls/1.0.0 (Kubo/Helia default); on "na" multistream-select
	 * keeps the stream open so we can propose /noise next. */
	if (libp2p_net_multistream_negotiate_protocol(transport_stream, "/tls/1.0.0")) {
		struct Libp2pTlsIdentity* dial_tls =
		        libp2p_tls_identity_new(private_key, ipfs_tls_rsa_callbacks());
		if (dial_tls) {
			secure_stream = libp2p_tls_stream_client(transport_stream, dial_tls,
			                                         ipfs_tls_rsa_callbacks(),
			                                         (peer_id && peer_id[0]) ? peer_id : NULL);
			libp2p_tls_identity_free(dial_tls);
		}
		if (secure_stream == NULL) {
			/* tls_stream_client closed transport_stream on failure. */
			libp2p_logger_error("v2_bridge", "TLS 1.3 initiator handshake failed\n");
			return -ECONNABORTED;
		}
		negotiated_tls = 1;
		libp2p_v2_logger_info("v2_bridge", "Outbound /tls/1.0.0 session established\n");
	}
#endif
	if (!negotiated_tls) {
		if (!libp2p_net_multistream_negotiate_protocol(transport_stream, "/noise")) {
			transport_stream->close(transport_stream);
			return -EPROTO;
		}
		const noise_identity_callbacks_t* noise_cbs = ipfs_noise_rsa_callbacks();
		secure_stream = libp2p_noise_handshake_raw(transport_stream, private_key, NULL, noise_cbs);
		if (secure_stream == NULL) {
			transport_stream->close(transport_stream);
			return -ECONNABORTED;
		}
	}

	if (!libp2p_v2_net_multistream_connect(secure_stream) ||
	    !libp2p_net_multistream_negotiate_protocol(secure_stream, "/yamux/1.0.0")) {
		secure_stream->close(secure_stream);
		return -EPROTONOSUPPORT;
	}

	struct YamuxSession* session = libp2p_yamux_session_new(secure_stream, 0);
	if (session == NULL) {
		secure_stream->close(secure_stream);
		return -ENOMEM;
	}
	ipfs_v2_yamux_keepalive_default(session);

	/* Start the client accept loop BEFORE pushing our Identify. The accept loop
     * echoes the peer's inbound streams; if the peer (e.g. another c-ipfs
     * listener) also pushes Identify before its own accept loop, doing our push
     * first would deadlock — each side blocks reading the other's echo while
     * neither echo loop is running. Starting the accept loop first breaks that. */
	struct v2_accept_args* args = (struct v2_accept_args*)calloc(1, sizeof(*args));
	struct v2_session_entry* entry = (struct v2_session_entry*)calloc(1, sizeof(*entry));
	if (args == NULL || entry == NULL) {
		free(args);
		free(entry);
		libp2p_yamux_session_free(session);
		return -ENOMEM;
	}
	args->session = session;
	args->node = node;
	if (peer_id != NULL)
		snprintf(args->peer_id, sizeof(args->peer_id), "%s", peer_id);
	if (dialed_addr != NULL)
		snprintf(args->dialed_addr, sizeof(args->dialed_addr), "%s", dialed_addr);
	if (peer_id != NULL)
		snprintf(entry->peer_id, sizeof(entry->peer_id), "%s", peer_id);
	entry->session = session;
	entry->node = node;
	pthread_mutex_lock(&g_v2_sessions_lock);
	entry->next = g_v2_sessions;
	g_v2_sessions = entry;
	pthread_mutex_unlock(&g_v2_sessions_lock);

	pthread_t tid;
	if (pthread_create(&tid, NULL, v2_cached_accept_thread, args) != 0) {
		pthread_mutex_lock(&g_v2_sessions_lock);
		g_v2_sessions = entry->next;
		pthread_mutex_unlock(&g_v2_sessions_lock);
		free(entry);
		free(args);
		libp2p_yamux_session_free(session);
		return -EIO;
	}
	pthread_detach(tid);

	/* Session-up announce kick (#49 re-eval finding g): a fresh session is
     * the earliest moment a (re)connected peer can receive our
     * subscriptions — without this, first propagation waited for the 60s
     * announce cadence (kubo's heartbeat is ~1s). */
	ipfs_pubsub_announce_kick(node);

	/* Send our Identify on an outbound stream (best effort). The accept loop is
     * already running, so the peer's own push is echoed concurrently. */
	struct Libp2pV2Stream* id_stream = libp2p_yamux_stream_open(session);
	if (id_stream != NULL) {
		DBG_SCOPE("v2_bridge", "dial_cached: identify push start\n");
		if (libp2p_net_multistream_write_protocol(id_stream, "/multistream/1.0.0\n")) {
			char msg[256];
			msg[0] = 0;
			if (!libp2p_net_multistream_read_protocol(id_stream, msg, sizeof(msg))) {
				libp2p_v2_logger_error("v2-bridge", "dial_cached: no /multistream echo\n");
			} else if (!libp2p_net_multistream_write_protocol(id_stream, "/ipfs/id/1.0.0\n")) {
				libp2p_v2_logger_error("v2-bridge", "dial_cached: id proposal write failed\n");
			} else if (!libp2p_net_multistream_read_protocol(id_stream, msg, sizeof(msg))) {
				libp2p_v2_logger_error("v2-bridge", "dial_cached: no /ipfs/id/1.0.0 echo\n");
			} else {
				DBG_SCOPE("v2_bridge", "dial_cached: id negotiated (%s); sending identify\n", msg);
				/* #14: on a dialed connection our observed addr for the peer
                 * is the transport addr we dialed. */
				ipfs_v2_listen_send_identify(id_stream, node,
				                             (dialed_addr != NULL && dialed_addr[0] != 0) ? dialed_addr : NULL);
			}
		}
		id_stream->close(id_stream);
		DBG_SCOPE("v2_bridge", "dial_cached: identify push done\n");
	}

	if (out_session != NULL)
		*out_session = session;
	return 0;
}
