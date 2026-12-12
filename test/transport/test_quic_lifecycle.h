#pragma once

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>

#include "libp2p/crypto/identity_key.h"
#include "libp2p/crypto/key.h"
#include "ipfs/transport/noise_v2_bridge.h"

#ifdef HAS_LSQUIC
#include <lsquic.h>
#include "libp2p/conn/tls.h"
#include "libp2p/net/quic.h"

#define QUIC_LIFECYCLE_ITERS 100

static int quic_lifecycle_test_log_buf(void* ctx, const char* buf, size_t len) {
	(void)ctx;
	return (int)fwrite(buf, 1, len, stderr);
}

static const struct lsquic_logger_if quic_lifecycle_logger_if = {
        .log_buf = quic_lifecycle_test_log_buf,
};

struct quic_lifecycle_server {
	struct Libp2pQuicListener* listener;
	int hold_open; /* 1: keep stream open in read() across listener_free */
	int ok;
};

static void* quic_lifecycle_server_thread(void* arg) {
	struct quic_lifecycle_server* sc = (struct quic_lifecycle_server*)arg;
	struct Libp2pV2Stream* inbound = libp2p_net_quic_listener_accept(sc->listener);
	if (!inbound)
		return NULL;

	unsigned char buf[16];
	ssize_t n = inbound->read(inbound, buf, sizeof(buf));
	if (n == 4 && memcmp(buf, "ping", 4) == 0 &&
	    inbound->write(inbound, (const unsigned char*)"pong", 4) == 4) {
		sc->ok = 1;
	}

	if (sc->hold_open) {
		/* The main thread stops + frees the listener while this stream is
		 * still open: read must wake with an error (never UAF/hang), and
		 * close() drops the final listener reference. */
		unsigned char extra[4];
		ssize_t after = inbound->read(inbound, extra, sizeof(extra));
		if (after >= 0)
			sc->ok = 0;
	}
	inbound->close(inbound);
	return NULL;
}

/* 100x QUIC loopback start -> ping/pong -> stop/free, alternating between
 * stopping while idle in accept() and freeing while a stream is still open,
 * plus closing the primary dial stream before a secondary stream. */
int test_quic_listener_lifecycle_100x(void) {
	if (getenv("LSQUIC_DEBUG")) {
		lsquic_logger_init(&quic_lifecycle_logger_if, NULL, LLTS_NONE);
		lsquic_set_log_level(getenv("LSQUIC_DEBUG"));
	}
	struct Libp2pIdentityKey client_key, server_key;
	memset(&client_key, 0, sizeof(client_key));
	memset(&server_key, 0, sizeof(server_key));
	client_key.key_type = KEYTYPE_ED25519;
	server_key.key_type = KEYTYPE_ED25519;
	if (!libp2p_crypto_ed25519_keypair(client_key.ed25519.seed, client_key.ed25519.pub) ||
	    !libp2p_crypto_ed25519_keypair(server_key.ed25519.seed, server_key.ed25519.pub))
		return 0;

	struct PublicKey spub;
	memset(&spub, 0, sizeof(spub));
	spub.type = KEYTYPE_ED25519;
	spub.data = server_key.ed25519.pub;
	spub.data_size = 32;
	char* server_peer_id = NULL;
	if (!libp2p_crypto_public_key_to_peer_id(&spub, &server_peer_id))
		return 0;

	int ok = 0;
	for (int i = 0; i < QUIC_LIFECYCLE_ITERS; i++) {
		struct Libp2pQuicListener* listener = libp2p_net_quic_listener_new(
		        "127.0.0.1", 0, &server_key, ipfs_tls_rsa_callbacks());
		if (!listener) {
			fprintf(stderr, "QUIC lifecycle iter %d: listener_new failed\n", i);
			goto done;
		}
		uint16_t port = libp2p_net_quic_listener_port(listener);
		if (port == 0) {
			fprintf(stderr, "QUIC lifecycle iter %d: ephemeral port is 0\n", i);
			libp2p_net_quic_listener_free(listener);
			goto done;
		}

		struct quic_lifecycle_server sc = {listener, i % 2, 0};
		pthread_t tid;
		if (pthread_create(&tid, NULL, quic_lifecycle_server_thread, &sc) != 0) {
			libp2p_net_quic_listener_free(listener);
			goto done;
		}

		struct Libp2pV2Stream* dial = libp2p_net_quic_dial(
		        "127.0.0.1", port, &client_key, server_peer_id, ipfs_tls_rsa_callbacks());
		struct Libp2pV2Stream* extra = NULL;
		unsigned char buf[16];
		int echo_ok = 0;
		if (dial && dial->write(dial, (const unsigned char*)"ping", 4) == 4 &&
		    dial->read(dial, buf, sizeof(buf)) == 4 && memcmp(buf, "pong", 4) == 0) {
			echo_ok = 1;
		}
		if (echo_ok && i % 10 == 0)
			extra = libp2p_net_quic_dial_open_stream(dial);

		libp2p_net_quic_listener_stop(listener);
		if (!libp2p_net_quic_listener_is_shutting_down(listener))
			echo_ok = 0;
		if (sc.hold_open) {
			/* Free tears down the engine and wakes the server's blocked
			 * read; the server thread drops the final listener ref. */
			libp2p_net_quic_listener_free(listener);
			pthread_join(tid, NULL);
		} else {
			pthread_join(tid, NULL);
			libp2p_net_quic_listener_free(listener);
		}

		if (dial)
			dial->close(dial);
		if (extra)
			extra->close(extra);

		if (!echo_ok || !sc.ok) {
			fprintf(stderr, "QUIC lifecycle iter %d failed: echo_ok=%d server_ok=%d\n",
			        i, echo_ok, sc.ok);
			goto done;
		}
	}
	ok = 1;
done:
	free(server_peer_id);
	return ok;
}
#endif /* HAS_LSQUIC */
