#ifndef TEST_TRANSPORT_TEST_WS_STREAM_H
#define TEST_TRANSPORT_TEST_WS_STREAM_H

#include <string.h>
#include <time.h>

#include "libp2p/net/ws.h"

/* Deadline reads on v2 ws streams: a silent peer must yield
 * read_timeout()==0 within the window, not hang the reader forever.
 *
 * Regression: on a filtered public Wi-Fi the wss handshake to a relay
 * completed ("ws-dial: wss connection established") but the data plane
 * then went silent — TCP open, zero frames. ws_dial_stream_read blocked
 * unconditionally in pthread_cond_wait, so relay_read's deadline polling
 * never regained control and `ipfs nostr req` hung past its 30s deadline
 * (observed >11 min). The read_timeout fn pointer gives transports an
 * explicit deadline contract: >0 bytes, 0 on expiry, -1 on error/close. */
int test_ws_stream_v2_read_timeout(void) {
	struct WsListener* listener = NULL;
	uint16_t port = 0;
	for (uint16_t p = 47381; p < 47391; p++) {
		listener = libp2p_net_ws_listener_new("127.0.0.1", p);
		if (listener != NULL) {
			port = p;
			break;
		}
	}
	if (listener == NULL)
		return 1; /* libwebsockets absent at compile time: stubs, skip */

	struct Libp2pV2Stream* client = libp2p_net_ws_dial_ex("127.0.0.1", port, 0);
	if (client == NULL) {
		libp2p_net_ws_listener_free(listener);
		return 0;
	}
	struct Libp2pV2Stream* server = libp2p_net_ws_listener_accept(listener);
	if (server == NULL) {
		client->close(client);
		libp2p_net_ws_listener_free(listener);
		return 0;
	}

	int ok = 0;
	unsigned char buf[64];
	if (client->read_timeout == NULL) {
		/* transport predates deadline reads: nothing to measure */
		ok = 1;
	} else {
		/* 1. silent server: deadline read must return 0, quickly */
		time_t start = time(NULL);
		ssize_t n = client->read_timeout(client, buf, sizeof(buf), 400);
		time_t elapsed = time(NULL) - start;
		if (n != 0 || elapsed > 5) {
			fprintf(stderr, "read_timeout on silent peer: n=%zd elapsed=%lds (want 0, <=5s)\n",
			        n, (long)elapsed);
		} else {
			/* 2. data path: server writes, client deadline-read returns it */
			if (server->write(server, (const unsigned char*)"pong", 4) != 4) {
				fprintf(stderr, "listener-side write failed\n");
			} else {
				n = client->read_timeout(client, buf, sizeof(buf), 3000);
				if (n != 4 || memcmp(buf, "pong", 4) != 0) {
					fprintf(stderr, "read_timeout data path: n=%zd\n", n);
				} else {
					/* 3. blocking read still delivers queued data (no regression) */
					if (server->write(server, (const unsigned char*)"xy", 2) != 2) {
						fprintf(stderr, "listener-side write 2 failed\n");
					} else {
						n = client->read(client, buf, sizeof(buf));
						ok = (n == 2 && memcmp(buf, "xy", 2) == 0);
						if (!ok)
							fprintf(stderr, "blocking read regression: n=%zd\n", n);
					}
				}
			}
		}
	}

	server->close(server);
	client->close(client);
	libp2p_net_ws_listener_free(listener);
	return ok;
}

#endif /* TEST_TRANSPORT_TEST_WS_STREAM_H */
