#pragma once

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/socket.h>

#include "libp2p/crypto/identity_key.h"
#include "libp2p/crypto/key.h"
#include "libp2p/net/tcp.h"
#include "ipfs/transport/noise_v2_bridge.h"

#ifdef HAS_LSQUIC
#include "libp2p/conn/tls.h"

struct tls_loopback_server_ctx {
	int fd;
	struct Libp2pTlsIdentity* tls;
	const char* expected_peer_id;
	int ok;
};

static void* tls_loopback_server(void* arg) {
	struct tls_loopback_server_ctx* sc = (struct tls_loopback_server_ctx*)arg;
	struct Libp2pV2Stream* raw = libp2p_net_tcp_wrap_fd(sc->fd);
	if (!raw)
		return NULL;
	char* peer_id = NULL;
	struct Libp2pV2Stream* tls =
	        libp2p_tls_stream_server(raw, sc->tls, ipfs_tls_rsa_callbacks(), &peer_id);
	if (!tls) {
		free(peer_id);
		return NULL;
	}
	if (peer_id && strcmp(peer_id, sc->expected_peer_id) == 0) {
		unsigned char buf[16];
		ssize_t n = tls->read(tls, buf, sizeof(buf));
		if (n == 4 && memcmp(buf, "ping", 4) == 0) {
			if (tls->write(tls, (const unsigned char*)"pong", 4) == 4)
				sc->ok = 1;
		}
	}
	free(peer_id);
	tls->close(tls);
	return NULL;
}

/* Loopback /tls/1.0.0 stream handshake (Ed25519 identities) with mutual
 * SignedKey peer-ID verification, payload echo, and wrong-peer rejection. */
int test_tls_stream_v2_loopback(void) {
	struct Libp2pIdentityKey client_key, server_key;
	memset(&client_key, 0, sizeof(client_key));
	memset(&server_key, 0, sizeof(server_key));
	client_key.key_type = KEYTYPE_ED25519;
	server_key.key_type = KEYTYPE_ED25519;
	if (!libp2p_crypto_ed25519_keypair(client_key.ed25519.seed, client_key.ed25519.pub) ||
	    !libp2p_crypto_ed25519_keypair(server_key.ed25519.seed, server_key.ed25519.pub))
		return 0;

	struct PublicKey spub, cpub;
	memset(&spub, 0, sizeof(spub));
	memset(&cpub, 0, sizeof(cpub));
	spub.type = KEYTYPE_ED25519;
	spub.data = server_key.ed25519.pub;
	spub.data_size = 32;
	cpub.type = KEYTYPE_ED25519;
	cpub.data = client_key.ed25519.pub;
	cpub.data_size = 32;
	char* server_peer_id = NULL;
	char* client_peer_id = NULL;
	if (!libp2p_crypto_public_key_to_peer_id(&spub, &server_peer_id) ||
	    !libp2p_crypto_public_key_to_peer_id(&cpub, &client_peer_id)) {
		free(server_peer_id);
		free(client_peer_id);
		return 0;
	}

	struct Libp2pTlsIdentity* client_tls =
	        libp2p_tls_identity_new(&client_key, ipfs_tls_rsa_callbacks());
	struct Libp2pTlsIdentity* server_tls =
	        libp2p_tls_identity_new(&server_key, ipfs_tls_rsa_callbacks());
	int ok = 0;
	if (!client_tls || !server_tls)
		goto done;

	/* 1. Mutual auth + echo. */
	{
		int fds[2];
		if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0)
			goto done;
		struct tls_loopback_server_ctx sc = {fds[1], server_tls, client_peer_id, 0};
		pthread_t tid;
		if (pthread_create(&tid, NULL, tls_loopback_server, &sc) != 0) {
			close(fds[0]);
			close(fds[1]);
			goto done;
		}
		struct Libp2pV2Stream* raw = libp2p_net_tcp_wrap_fd(fds[0]);
		struct Libp2pV2Stream* tls = raw ? libp2p_tls_stream_client(
		                                           raw, client_tls, ipfs_tls_rsa_callbacks(), server_peer_id) :
		                                   NULL;
		int echo_ok = 0;
		if (tls) {
			unsigned char buf[16];
			if (tls->write(tls, (const unsigned char*)"ping", 4) == 4) {
				ssize_t n = tls->read(tls, buf, sizeof(buf));
				if (n == 4 && memcmp(buf, "pong", 4) == 0)
					echo_ok = 1;
			}
			tls->close(tls);
		}
		pthread_join(tid, NULL);
		if (!echo_ok || !sc.ok)
			goto done;
	}

	/* 2. Dialing a different expected peer ID must fail verification. */
	{
		int fds[2];
		if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0)
			goto done;
		struct tls_loopback_server_ctx sc = {fds[1], server_tls, client_peer_id, 0};
		pthread_t tid;
		if (pthread_create(&tid, NULL, tls_loopback_server, &sc) != 0) {
			close(fds[0]);
			close(fds[1]);
			goto done;
		}
		struct Libp2pV2Stream* raw = libp2p_net_tcp_wrap_fd(fds[0]);
		struct Libp2pV2Stream* tls = raw ? libp2p_tls_stream_client(
		                                           raw, client_tls, ipfs_tls_rsa_callbacks(), client_peer_id) :
		                                   NULL;
		if (tls) {
			tls->close(tls);
			pthread_join(tid, NULL);
			goto done;
		}
		pthread_join(tid, NULL);
	}

	ok = 1;
done:
	if (client_tls)
		libp2p_tls_identity_free(client_tls);
	if (server_tls)
		libp2p_tls_identity_free(server_tls);
	free(server_peer_id);
	free(client_peer_id);
	return ok;
}
#endif /* HAS_LSQUIC */
