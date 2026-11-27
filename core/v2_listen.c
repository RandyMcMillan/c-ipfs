#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>

#include "libp2p/conn/multistream.h"
#include "libp2p/conn/noise.h"
#include "libp2p/conn/yamux.h"
#include "libp2p/identify/identify_v2.h"
#include "libp2p/identify/identify_v2_ipfs.h"
#include "libp2p/net/tcp.h"
#include "libp2p/peer/peerstore.h"
#include "libp2p/utils/logger.h"
#include "ipfs/core/v2_dispatch.h"
#include "ipfs/core/v2_listen.h"
#include "ipfs/core/ipfs_node.h"

struct v2_listen_thread_ctx {
    struct YamuxSession *yamux_session;
    struct Libp2pPeer remote_peer;
    struct IpfsNode *local_node;
};

int ipfs_v2_listen_read_protocol(struct Libp2pV2Stream *stream, char *protocol, size_t maxlen)
{
    if (!stream || !protocol || maxlen == 0)
        return 0;

    char msg[256];

    /* Read and echo /multistream/1.0.0 header (preserve trailing newline). */
    if (!libp2p_net_multistream_read_protocol(stream, msg, sizeof(msg)))
        return 0;
    if (strcmp(msg, "/multistream/1.0.0\n") != 0)
        return 0;
    if (!libp2p_net_multistream_write_protocol(stream, "/multistream/1.0.0\n"))
        return 0;

    /* Read protocol proposal. */
    if (!libp2p_net_multistream_read_protocol(stream, msg, sizeof(msg)))
        return 0;

    size_t len = strlen(msg);
    if (len > 0 && msg[len - 1] == '\n')
        msg[len - 1] = '\0';

    /* Confirm the protocol so the initiator can proceed. */
    char confirm[256];
    snprintf(confirm, sizeof(confirm), "%s\n", msg);
    if (!libp2p_net_multistream_write_protocol(stream, confirm))
        return 0;

    strncpy(protocol, msg, maxlen - 1);
    protocol[maxlen - 1] = '\0';
    return 1;
}

void ipfs_v2_listen_send_identify(struct Libp2pV2Stream *stream, struct IpfsNode *local_node)
{
    char **listen_addrs = NULL;
    size_t listen_count = 0;
    if (local_node->repo && local_node->repo->config &&
        local_node->repo->config->addresses &&
        local_node->repo->config->addresses->swarm_head) {
        struct Libp2pLinkedList *cur = local_node->repo->config->addresses->swarm_head;
        while (cur) { listen_count++; cur = cur->next; }
        listen_addrs = (char **)calloc(listen_count, sizeof(char *));
        if (listen_addrs) {
            size_t idx = 0;
            cur = local_node->repo->config->addresses->swarm_head;
            while (cur && idx < listen_count) {
                if (cur->item)
                    listen_addrs[idx++] = (char *)cur->item;
                cur = cur->next;
            }
            listen_count = idx;
        }
    }

    struct RsaPrivateKey *rsa = &local_node->identity->private_key;
    libp2p_identify_send_response_ipfs(
        stream,
        local_node->identity->peer ? local_node->identity->peer->id : NULL,
        (const unsigned char *)rsa->public_key_der,
        rsa->public_key_length,
        listen_addrs,
        listen_count);

    free(listen_addrs);
}

static void *ipfs_v2_listen_session_thread(void *arg)
{
    struct v2_listen_thread_ctx *ctx = (struct v2_listen_thread_ctx *)arg;
    struct YamuxSession *session = ctx->yamux_session;
    struct IpfsNode *local_node = ctx->local_node;
    struct Libp2pPeer remote_peer = ctx->remote_peer;
    free(ctx);

    for (;;) {
        struct Libp2pV2Stream *stream = libp2p_yamux_stream_accept(session);
        if (!stream)
            break;

        char protocol[128];
        if (!ipfs_v2_listen_read_protocol(stream, protocol, sizeof(protocol))) {
            libp2p_logger_error("v2_listen", "Failed to read protocol on new stream\n");
            stream->close(stream);
            continue;
        }

        if (strcmp(protocol, "/ipfs/id/1.0.0") == 0) {
            /* go-libp2p identify is a push protocol: the initiator opens a
             * stream and the responder sends its Identify info immediately. */
            ipfs_v2_listen_send_identify(stream, local_node);
            stream->close(stream);
        } else {
            /* Dispatch takes ownership of the stream and closes it in all
             * paths (handler thread on success, immediately on failure). */
            ipfs_v2_dispatch_stream(stream, protocol, local_node, &remote_peer);
        }
    }

    libp2p_yamux_session_free(session);
    if (remote_peer.id != NULL)
        free(remote_peer.id);

    libp2p_logger_info("v2_listen", "v2 session handler exiting\n");
    return NULL;
}

#ifdef HAS_LSQUIC

#include "libp2p/net/quic.h"
#include "varint.h"

static int v2_quic_negotiate_outbound_identify(struct Libp2pV2Stream *stream)
{
    if (!stream)
        return 0;
    if (!libp2p_net_multistream_write_protocol(stream, "/multistream/1.0.0\n"))
        return 0;
    if (!libp2p_net_multistream_write_protocol(stream, "/ipfs/id/1.0.0\n"))
        return 0;
    char msg[256];
    if (!libp2p_net_multistream_read_protocol(stream, msg, sizeof(msg)))
        return 0;
    if (strcmp(msg, "/ipfs/id/1.0.0\n") != 0)
        return 0;
    return 1;
}

static int v2_quic_read_identify_response(struct Libp2pV2Stream *stream, unsigned char *buf, size_t buf_size, size_t *out_len)
{
    if (!stream || !buf || !out_len)
        return 0;

    unsigned char prefix_buf[16];
    size_t prefix_len = 0;
    size_t payload_len = 0;
    size_t prefix_consumed = 0;
    while (prefix_len < sizeof(prefix_buf)) {
        ssize_t n = stream->read(stream, prefix_buf + prefix_len, sizeof(prefix_buf) - prefix_len);
        if (n <= 0)
            break;
        prefix_len += (size_t)n;
        size_t decoded_bytes = 0;
        unsigned long long v = varint_decode(prefix_buf, (int)prefix_len, &decoded_bytes);
        if (decoded_bytes > 0 && decoded_bytes <= prefix_len) {
            payload_len = (size_t)v;
            prefix_consumed = decoded_bytes;
            break;
        }
    }

    size_t payload_in_prefix = 0;
    if (prefix_consumed > 0 && prefix_len > prefix_consumed) {
        payload_in_prefix = prefix_len - prefix_consumed;
        if (payload_in_prefix > buf_size)
            payload_in_prefix = buf_size;
        memcpy(buf, prefix_buf + prefix_consumed, payload_in_prefix);
    }

    size_t total = payload_in_prefix;
    while (payload_len > 0 && total < payload_len && total < buf_size) {
        ssize_t n = stream->read(stream, buf + total, buf_size - total);
        if (n <= 0)
            break;
        total += (size_t)n;
    }
    *out_len = total;
    return 1;
}

void ipfs_v2_quic_listen_handler(struct Libp2pQuicListener *listener, struct IpfsNode *local_node)
{
    if (!listener || !local_node)
        return;

    libp2p_logger_info("v2_quic_listen", "QUIC listener handler started\n");

    for (;;) {
        struct Libp2pV2Stream *inbound = libp2p_net_quic_listener_accept(listener);
        if (!inbound) {
            libp2p_logger_debug("v2_quic_listen", "No inbound QUIC stream, retrying\n");
            continue;
        }

        char protocol[128];
        if (!ipfs_v2_listen_read_protocol(inbound, protocol, sizeof(protocol))) {
            libp2p_logger_error("v2_quic_listen", "Failed to read inbound protocol\n");
            inbound->close(inbound);
            continue;
        }

        if (strcmp(protocol, "/ipfs/id/1.0.0") != 0) {
            /* Takes ownership of the inbound stream (closes it in all paths). */
            ipfs_v2_dispatch_stream(inbound, protocol, local_node, NULL);
            continue;
        }

        /* Inbound stream: Kubo initiated it as an Identify request.  Send our
         * Identify response and close it so Kubo sees EOF, then open our own
         * outbound Identify request stream and read Kubo's response. */
        ipfs_v2_listen_send_identify(inbound, local_node);
        libp2p_logger_info("v2_quic_listen", "Sent QUIC Identify response on inbound stream; closing it\n");
        inbound->close(inbound);

        /* Open our outbound Identify stream before doing anything else;
         * the accepted stream context is needed to locate the QUIC connection. */
        struct Libp2pV2Stream *outbound = libp2p_net_quic_conn_open_stream(inbound);
        if (!outbound) {
            libp2p_logger_error("v2_quic_listen", "Failed to open outbound QUIC Identify stream\n");
            continue;
        }

        if (!v2_quic_negotiate_outbound_identify(outbound)) {
            libp2p_logger_error("v2_quic_listen", "Outbound QUIC Identify negotiation failed\n");
            outbound->close(outbound);
            continue;
        }

        unsigned char identify_buf[4096];
        size_t identify_len = 0;
        if (!v2_quic_read_identify_response(outbound, identify_buf, sizeof(identify_buf), &identify_len)) {
            libp2p_logger_error("v2_quic_listen", "Failed to read outbound QUIC Identify response\n");
        } else {
            libp2p_logger_info("v2_quic_listen", "Read %zu bytes of peer QUIC Identify response\n", identify_len);
        }
        outbound->close(outbound);
    }
}

#endif /* HAS_LSQUIC */

int ipfs_v2_listen_handler(int fd, struct IpfsNode *local_node)
{
    if (fd < 0 || !local_node) {
        if (fd >= 0)
            close(fd);
        return 0;
    }

    struct Libp2pV2Stream *tcp_stream = libp2p_net_tcp_wrap_fd(fd);
    if (!tcp_stream) {
        close(fd);
        return 0;
    }

    libp2p_logger_info("v2_listen", "New connection on fd %d\n", fd);

    /* 1. Security negotiation. go-libp2p dialers (Kubo) propose /tls/1.0.0
     * first and only fall back to /noise after a "na". Reject unknown
     * proposals with "na" and keep reading instead of closing. */
    {
        int secured = 0;
        int saw_header = 0;
        for (int tries = 0; tries < 4 && !secured; tries++) {
            char proposal[128];
            if (!libp2p_net_multistream_read_protocol(tcp_stream, proposal, sizeof(proposal)))
                break;
            if (!saw_header) {
                if (strcmp(proposal, "/multistream/1.0.0\n") != 0)
                    break;
                if (!libp2p_net_multistream_write_protocol(tcp_stream, "/multistream/1.0.0\n"))
                    break;
                saw_header = 1;
                continue;
            }
            size_t plen = strlen(proposal);
            if (plen > 0 && proposal[plen - 1] == '\n')
                proposal[plen - 1] = '\0';
            if (strcmp(proposal, "/noise") == 0) {
                if (!libp2p_net_multistream_write_protocol(tcp_stream, "/noise\n"))
                    break;
                secured = 1;
            } else {
                libp2p_logger_info("v2_listen", "Rejecting security proposal %s with na (fd %d)\n",
                                   proposal, fd);
                if (!libp2p_net_multistream_write_protocol(tcp_stream, "na\n"))
                    break;
            }
        }
        if (!secured) {
            libp2p_logger_error("v2_listen", "Security negotiation failed on fd %d\n", fd);
            tcp_stream->close(tcp_stream);
            return 0;
        }
    }
    libp2p_logger_info("v2_listen", "Multistream accepted /noise on fd %d\n", fd);

    /* 2. Noise responder handshake */
    noise_identity_callbacks_t noise_cbs;
    libp2p_noise_identity_callbacks_init(&noise_cbs);

    struct Libp2pPeer remote_peer;
    memset(&remote_peer, 0, sizeof(remote_peer));

    struct Libp2pV2Stream *noise_stream = libp2p_noise_handshake_responder_raw(
        tcp_stream, &local_node->identity->private_key, &remote_peer, &noise_cbs);
    if (!noise_stream) {
        libp2p_logger_error("v2_listen", "Noise responder handshake failed on fd %d\n", fd);
        tcp_stream->close(tcp_stream);
        return 0;
    }
    libp2p_logger_info("v2_listen", "Noise handshake completed on fd %d\n", fd);

    /* 2b. Muxer negotiation over the secure channel: the dialer runs
     * multistream-select here (header, then /yamux/1.0.0 proposal). Echo
     * both before starting the server-side yamux session. */
    char muxer_protocol[128];
    if (!ipfs_v2_listen_read_protocol(noise_stream, muxer_protocol, sizeof(muxer_protocol)) ||
        strcmp(muxer_protocol, "/yamux/1.0.0") != 0) {
        libp2p_logger_error("v2_listen", "Muxer negotiation failed on fd %d (got %s)\n", fd,
                            muxer_protocol);
        noise_stream->close(noise_stream);
        return 0;
    }
    libp2p_logger_info("v2_listen", "Muxer /yamux/1.0.0 negotiated on fd %d\n", fd);

    /* 3. Yamux server session */
    struct YamuxSession *yamux_sess = libp2p_yamux_session_new(noise_stream, 1);
    if (!yamux_sess) {
        libp2p_logger_error("v2_listen", "Yamux session creation failed on fd %d\n", fd);
        noise_stream->close(noise_stream);
        return 0;
    }

    /* 4. Hand the session off to a background thread so the main listen loop
     *    can accept more connections. The thread keeps the Yamux session alive
     *    and dispatches incoming streams. */
    struct v2_listen_thread_ctx *ctx = (struct v2_listen_thread_ctx *)malloc(sizeof(*ctx));
    if (!ctx) {
        libp2p_yamux_session_free(yamux_sess);
        return 0;
    }

    ctx->yamux_session = yamux_sess;
    ctx->remote_peer = remote_peer;
    ctx->local_node = local_node;

    pthread_t tid;
    if (pthread_create(&tid, NULL, ipfs_v2_listen_session_thread, ctx) != 0) {
        free(ctx);
        libp2p_yamux_session_free(yamux_sess);
        return 0;
    }
    pthread_detach(tid);

    return 1;
}
