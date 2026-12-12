#include "../test_helper.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <signal.h>
#include <sys/socket.h>
#include <time.h>

#include "libp2p/net/tcp.h"
#include "libp2p/conn/yamux.h"

static void yamux_test_ignore_sigpipe(void) {
    signal(SIGPIPE, SIG_IGN);
}

struct yamux_server_ctx {
    int fd;
    int ok;
};

static void* yamux_echo_server(void* arg)
{
    struct yamux_server_ctx* ctx = (struct yamux_server_ctx*)arg;
    struct Libp2pV2Stream* raw = libp2p_net_tcp_wrap_fd(ctx->fd);
    if (!raw) return NULL;

    struct YamuxSession* session = libp2p_yamux_session_new(raw, 1);
    if (!session) {
        raw->close(raw);
        return NULL;
    }

    struct Libp2pV2Stream* stream = libp2p_yamux_stream_accept(session);
    if (!stream) {
        libp2p_yamux_session_free(session);
        return NULL;
    }

    char buf[256];
    ssize_t n = stream->read(stream, (unsigned char*)buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = '\0';
        if (strcmp(buf, "hello yamux") == 0) {
            const char* reply = "echo: hello yamux";
            if (stream->write(stream, (const unsigned char*)reply, strlen(reply)) == (ssize_t)strlen(reply))
                ctx->ok = 1;
        }
    }

    stream->close(stream);
    libp2p_yamux_session_free(session);
    return NULL;
}

int test_yamux_v2_stream_roundtrip(void)
{
    yamux_test_ignore_sigpipe();
    int fds[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0)
        return 0;

    struct yamux_server_ctx server_ctx = { fds[1], 0 };
    pthread_t tid;
    if (pthread_create(&tid, NULL, yamux_echo_server, &server_ctx) != 0) {
        close(fds[0]);
        close(fds[1]);
        return 0;
    }

    struct Libp2pV2Stream* raw = libp2p_net_tcp_wrap_fd(fds[0]);
    int ok = 0;
    if (raw) {
        struct YamuxSession* session = libp2p_yamux_session_new(raw, 0);
        if (session) {
            struct Libp2pV2Stream* stream = libp2p_yamux_stream_open(session);
            if (stream) {
                const char* msg = "hello yamux";
                if (stream->write(stream, (const unsigned char*)msg, strlen(msg)) == (ssize_t)strlen(msg)) {
                    char buf[256];
                    ssize_t n = stream->read(stream, (unsigned char*)buf, sizeof(buf) - 1);
                    if (n > 0) {
                        buf[n] = '\0';
                        if (strcmp(buf, "echo: hello yamux") == 0)
                            ok = 1;
                    }
                }
                stream->close(stream);
            }
            libp2p_yamux_session_free(session);
        }
    }

    pthread_join(tid, NULL);
    return ok && server_ctx.ok;
}

static void* yamux_ping_server(void* arg)
{
    struct yamux_server_ctx* ctx = (struct yamux_server_ctx*)arg;
    struct Libp2pV2Stream* raw = libp2p_net_tcp_wrap_fd(ctx->fd);
    if (!raw) return NULL;

    struct YamuxSession* session = libp2p_yamux_session_new(raw, 1);
    if (!session) {
        raw->close(raw);
        return NULL;
    }

    struct Libp2pV2Stream* stream = libp2p_yamux_stream_accept(session);
    if (!stream) {
        libp2p_yamux_session_free(session);
        return NULL;
    }

    /* Block reading data; incoming ping requests are answered automatically. */
    char buf[64];
    ssize_t n = stream->read(stream, (unsigned char*)buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = '\0';
        if (strcmp(buf, "ping") == 0) {
            const char* reply = "pong";
            if (stream->write(stream, (const unsigned char*)reply, strlen(reply)) == (ssize_t)strlen(reply))
                ctx->ok = 1;
        }
    }

    stream->close(stream);
    libp2p_yamux_session_free(session);
    return NULL;
}

int test_yamux_v2_ping(void)
{
    yamux_test_ignore_sigpipe();
    int fds[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0)
        return 0;

    struct yamux_server_ctx server_ctx = { fds[1], 0 };
    pthread_t tid;
    if (pthread_create(&tid, NULL, yamux_ping_server, &server_ctx) != 0) {
        close(fds[0]);
        close(fds[1]);
        return 0;
    }

    int ok = 0;
    struct Libp2pV2Stream* raw = libp2p_net_tcp_wrap_fd(fds[0]);
    if (raw) {
        struct YamuxSession* session = libp2p_yamux_session_new(raw, 0);
        if (session) {
            struct Libp2pV2Stream* stream = libp2p_yamux_stream_open(session);
            if (stream) {
                if (libp2p_yamux_session_ping(session)) {
                    const char* msg = "ping";
                    if (stream->write(stream, (const unsigned char*)msg, strlen(msg)) == (ssize_t)strlen(msg)) {
                        char buf[64];
                        ssize_t n = stream->read(stream, (unsigned char*)buf, sizeof(buf) - 1);
                        if (n > 0) {
                            buf[n] = '\0';
                            if (strcmp(buf, "pong") == 0)
                                ok = 1;
                        }
                    }
                }
                stream->close(stream);
            }
            libp2p_yamux_session_free(session);
        }
    }

    pthread_join(tid, NULL);
    return ok && server_ctx.ok;
}

static void* yamux_goaway_server(void* arg)
{
    struct yamux_server_ctx* ctx = (struct yamux_server_ctx*)arg;
    struct Libp2pV2Stream* raw = libp2p_net_tcp_wrap_fd(ctx->fd);
    if (!raw) return NULL;

    struct YamuxSession* session = libp2p_yamux_session_new(raw, 1);
    if (!session) {
        raw->close(raw);
        return NULL;
    }

    struct Libp2pV2Stream* stream = libp2p_yamux_stream_accept(session);
    if (stream) {
        char buf[64];
        ssize_t n = stream->read(stream, (unsigned char*)buf, sizeof(buf));
        (void)n;
    }

    /* Send GO_AWAY while the stream is still open; the client read must fail. */
    libp2p_yamux_session_goaway(session, 0);
    libp2p_yamux_session_free(session);
    ctx->ok = 1;
    return NULL;
}

int test_yamux_v2_goaway(void)
{
    yamux_test_ignore_sigpipe();
    int fds[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0)
        return 0;

    struct yamux_server_ctx server_ctx = { fds[1], 0 };
    pthread_t tid;
    if (pthread_create(&tid, NULL, yamux_goaway_server, &server_ctx) != 0) {
        close(fds[0]);
        close(fds[1]);
        return 0;
    }

    int ok = 0;
    struct Libp2pV2Stream* raw = libp2p_net_tcp_wrap_fd(fds[0]);
    if (raw) {
        struct YamuxSession* session = libp2p_yamux_session_new(raw, 0);
        if (session) {
            struct Libp2pV2Stream* stream = libp2p_yamux_stream_open(session);
            if (stream) {
                const char* msg = "ping";
                if (stream->write(stream, (const unsigned char*)msg, strlen(msg)) == (ssize_t)strlen(msg)) {
                    char buf[64];
                    ssize_t n = stream->read(stream, (unsigned char*)buf, sizeof(buf));
                    if (n < 0)
                        ok = 1;
                }
                stream->close(stream);
            }
            libp2p_yamux_session_free(session);
        }
    }

    pthread_join(tid, NULL);
    return ok && server_ctx.ok;
}

#define WINDOW_TEST_TOTAL ((256 * 1024) + 4096)
#define WINDOW_TEST_CHUNK 4096

struct yamux_window_ctx {
    int fd;
    size_t bytes_read;
    int ok;
};

static void* yamux_window_server(void* arg)
{
    struct yamux_window_ctx* ctx = (struct yamux_window_ctx*)arg;
    struct Libp2pV2Stream* raw = libp2p_net_tcp_wrap_fd(ctx->fd);
    if (!raw) return NULL;

    struct YamuxSession* session = libp2p_yamux_session_new(raw, 1);
    if (!session) {
        raw->close(raw);
        return NULL;
    }

    struct Libp2pV2Stream* stream = libp2p_yamux_stream_accept(session);
    if (!stream) {
        libp2p_yamux_session_free(session);
        return NULL;
    }

    unsigned char buf[WINDOW_TEST_CHUNK];
    size_t first_phase = 128 * 1024;
    size_t total = 0;
    while (total < first_phase) {
        ssize_t n = stream->read(stream, buf, sizeof(buf));
        if (n <= 0)
            break;
        total += (size_t)n;
    }

    if (total == first_phase) {
        const char* go = "go";
        if (stream->write(stream, (const unsigned char*)go, strlen(go)) != (ssize_t)strlen(go))
            total = 0;
    }

    while (total < WINDOW_TEST_TOTAL) {
        ssize_t n = stream->read(stream, buf, sizeof(buf));
        if (n <= 0)
            break;
        total += (size_t)n;
    }

    ctx->bytes_read = total;
    if (total == WINDOW_TEST_TOTAL) {
        const char* ack = "ok";
        if (stream->write(stream, (const unsigned char*)ack, strlen(ack)) == (ssize_t)strlen(ack))
            ctx->ok = 1;
    }

    stream->close(stream);
    libp2p_yamux_session_free(session);
    return NULL;
}

int test_yamux_v2_window_update(void)
{
    yamux_test_ignore_sigpipe();
    int fds[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0)
        return 0;

    struct yamux_window_ctx server_ctx = { fds[1], 0, 0 };
    pthread_t tid;
    if (pthread_create(&tid, NULL, yamux_window_server, &server_ctx) != 0) {
        close(fds[0]);
        close(fds[1]);
        return 0;
    }

    unsigned char* data = (unsigned char*)malloc(WINDOW_TEST_CHUNK);
    if (!data) {
        pthread_join(tid, NULL);
        return 0;
    }
    for (int i = 0; i < WINDOW_TEST_CHUNK; i++)
        data[i] = (unsigned char)(i & 0xff);

    int ok = 0;
    struct Libp2pV2Stream* raw = libp2p_net_tcp_wrap_fd(fds[0]);
    if (raw) {
        struct YamuxSession* session = libp2p_yamux_session_new(raw, 0);
        if (session) {
            struct Libp2pV2Stream* stream = libp2p_yamux_stream_open(session);
            if (stream) {
                size_t sent = 0;
                size_t first_phase = 128 * 1024;
                while (sent < first_phase) {
                    size_t to_send = WINDOW_TEST_CHUNK;
                    if (to_send > first_phase - sent)
                        to_send = first_phase - sent;
                    ssize_t n = stream->write(stream, data, to_send);
                    if (n <= 0)
                        break;
                    sent += (size_t)n;
                }

                /* Read the "go" signal; the read loop also processes incoming
                 * WINDOW_UPDATE frames and replenishes the send window. */
                if (sent == first_phase) {
                    char go[8];
                    ssize_t n = stream->read(stream, (unsigned char*)go, sizeof(go) - 1);
                    if (n > 0) {
                        go[n] = '\0';
                        if (strcmp(go, "go") == 0) {
                            while (sent < WINDOW_TEST_TOTAL) {
                                size_t to_send = WINDOW_TEST_CHUNK;
                                if (to_send > WINDOW_TEST_TOTAL - sent)
                                    to_send = WINDOW_TEST_TOTAL - sent;
                                ssize_t n2 = stream->write(stream, data, to_send);
                                if (n2 <= 0)
                                    break;
                                sent += (size_t)n2;
                            }
                        }
                    }
                }

                if (sent == WINDOW_TEST_TOTAL) {
                    char ack[8];
                    ssize_t n = stream->read(stream, (unsigned char*)ack, sizeof(ack) - 1);
                    if (n > 0) {
                        ack[n] = '\0';
                        if (strcmp(ack, "ok") == 0)
                            ok = 1;
                    }
                }
                stream->close(stream);
            }
            libp2p_yamux_session_free(session);
        }
    }

    free(data);
    pthread_join(tid, NULL);
    return ok && server_ctx.ok;
}

/* Regression: local teardown must wake blocked readers.
 *
 * The pre-fix stack had two related hangs (daemon shutdown wedged behind
 * topic_assoc's pass_lock when a kad query read a stream on a superseded
 * session):
 *   A. libp2p_yamux_session_goaway() closed the underlying fd with close()
 *      only; on macOS a reader blocked in recv() is NOT woken by close(),
 *      so the session reader never exited and never broadcast buf_cond —
 *      stream readers slept forever.
 *   B. yamux_stream_close() set ctx->closed without broadcasting buf_cond,
 *      so a read parked on a locally-closed (but peer-silent) stream never
 *      returned (dispatch_close of an in-flight kad query).
 * Both scenarios are exercised here with a silent peer and no frames in
 * flight; the blocked read must return < 0 promptly in each. */
struct yamux_blocked_reader_ctx {
    struct Libp2pV2Stream* stream;
    ssize_t result;
    int done;
    pthread_mutex_t m;
    pthread_cond_t c;
};

static void* yamux_blocked_reader(void* arg)
{
    struct yamux_blocked_reader_ctx* br = (struct yamux_blocked_reader_ctx*)arg;
    char buf[64];
    ssize_t n = br->stream->read(br->stream, (unsigned char*)buf, sizeof(buf));
    pthread_mutex_lock(&br->m);
    br->result = n;
    br->done = 1;
    pthread_cond_signal(&br->c);
    pthread_mutex_unlock(&br->m);
    return NULL;
}

/* Accept the client's stream, then block in a read: the client never sends
 * a frame, so the read only returns when the client tears the session down
 * (goaway closes the fd with shutdown, waking this recv). Exits promptly on
 * teardown instead of sleeping a fixed budget. */
static void* yamux_silent_server(void* arg)
{
    struct yamux_server_ctx* ctx = (struct yamux_server_ctx*)arg;
    struct Libp2pV2Stream* raw = libp2p_net_tcp_wrap_fd(ctx->fd);
    if (!raw) return NULL;

    struct YamuxSession* session = libp2p_yamux_session_new(raw, 1);
    if (!session) {
        raw->close(raw);
        return NULL;
    }

    struct Libp2pV2Stream* stream = libp2p_yamux_stream_accept(session);
    if (stream) {
        char buf[64];
        ssize_t n = stream->read(stream, (unsigned char*)buf, sizeof(buf));
        (void)n; /* EOF/RST expected once the client goes away */
        stream->close(stream);
    }
    libp2p_yamux_session_free(session);
    ctx->ok = 1;
    return NULL;
}

static int yamux_blocked_read_result(struct yamux_blocked_reader_ctx* br, pthread_t rtid)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 3;
    pthread_mutex_lock(&br->m);
    while (!br->done) {
        if (pthread_cond_timedwait(&br->c, &br->m, &ts) != 0)
            break; /* timeout: the reader is still parked (regression) */
    }
    int woke = br->done;
    ssize_t result = br->result;
    pthread_mutex_unlock(&br->m);
    pthread_join(rtid, NULL);
    return woke && result < 0;
}

int test_yamux_v2_teardown_wakes_blocked_readers(void)
{
    yamux_test_ignore_sigpipe();
    int variant_a = 0, variant_b = 0;

    /* Variant A: session goaway (supersede/teardown shape). */
    {
        int fds[2];
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0) {
            struct yamux_server_ctx server_ctx = { fds[1], 0 };
            pthread_t tid;
            if (pthread_create(&tid, NULL, yamux_silent_server, &server_ctx) == 0) {
                struct Libp2pV2Stream* raw = libp2p_net_tcp_wrap_fd(fds[0]);
                if (raw) {
                    struct YamuxSession* session = libp2p_yamux_session_new(raw, 0);
                    if (session) {
                        struct Libp2pV2Stream* stream = libp2p_yamux_stream_open(session);
                        if (stream) {
                            struct yamux_blocked_reader_ctx br;
                            memset(&br, 0, sizeof(br));
                            br.stream = stream;
                            pthread_mutex_init(&br.m, NULL);
                            pthread_cond_init(&br.c, NULL);
                            pthread_t rtid;
                            if (pthread_create(&rtid, NULL, yamux_blocked_reader, &br) == 0) {
                                usleep(300 * 1000); /* let the read actually block */
                                libp2p_yamux_session_goaway(session, 0);
                                variant_a = yamux_blocked_read_result(&br, rtid);
                            }
                            pthread_mutex_destroy(&br.m);
                            pthread_cond_destroy(&br.c);
                            stream->close(stream);
                        }
                        libp2p_yamux_session_free(session);
                    }
                }
                pthread_join(tid, NULL);
            } else {
                close(fds[0]);
                close(fds[1]);
            }
        }
    }

    /* Variant B: local stream close while a read is parked (dispatch_close
     * of an in-flight query stream with a silent peer). */
    {
        int fds[2];
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0) {
            struct yamux_server_ctx server_ctx = { fds[1], 0 };
            pthread_t tid;
            if (pthread_create(&tid, NULL, yamux_silent_server, &server_ctx) == 0) {
                struct Libp2pV2Stream* raw = libp2p_net_tcp_wrap_fd(fds[0]);
                if (raw) {
                    struct YamuxSession* session = libp2p_yamux_session_new(raw, 0);
                    if (session) {
                        struct Libp2pV2Stream* stream = libp2p_yamux_stream_open(session);
                        if (stream) {
                            struct yamux_blocked_reader_ctx br;
                            memset(&br, 0, sizeof(br));
                            br.stream = stream;
                            pthread_mutex_init(&br.m, NULL);
                            pthread_cond_init(&br.c, NULL);
                            pthread_t rtid;
                            if (pthread_create(&rtid, NULL, yamux_blocked_reader, &br) == 0) {
                                usleep(300 * 1000); /* let the read actually block */
                                stream->close(stream); /* single-winner: NULLs stream_context */
                                variant_b = yamux_blocked_read_result(&br, rtid);
                            }
                            pthread_mutex_destroy(&br.m);
                            pthread_cond_destroy(&br.c);
                        }
                        /* The session itself must goaway before free or its
                         * reader stays parked on the silent peer and the
                         * join below eats the whole server budget. */
                        libp2p_yamux_session_goaway(session, 0);
                        libp2p_yamux_session_free(session);
                    }
                }
                pthread_join(tid, NULL);
            } else {
                close(fds[0]);
                close(fds[1]);
            }
        }
    }

    return variant_a && variant_b;
}

/* A stream read parked on a silent peer must wake with <0 once its read
 * deadline expires (guards DHT queries against dead public peers). */
int test_yamux_v2_read_timeout(void)
{
    yamux_test_ignore_sigpipe();
    int ok = 0;
    int fds[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0)
        return 0;
    struct yamux_server_ctx server_ctx = { fds[1], 0 };
    pthread_t tid;
    if (pthread_create(&tid, NULL, yamux_silent_server, &server_ctx) != 0) {
        close(fds[0]);
        close(fds[1]);
        return 0;
    }
    struct Libp2pV2Stream* raw = libp2p_net_tcp_wrap_fd(fds[0]);
    if (raw) {
        struct YamuxSession* session = libp2p_yamux_session_new(raw, 0);
        if (session) {
            struct Libp2pV2Stream* stream = libp2p_yamux_stream_open(session);
            if (stream) {
                struct yamux_blocked_reader_ctx br;
                memset(&br, 0, sizeof(br));
                br.stream = stream;
                pthread_mutex_init(&br.m, NULL);
                pthread_cond_init(&br.c, NULL);
                pthread_t rtid;
                if (pthread_create(&rtid, NULL, yamux_blocked_reader, &br) == 0) {
                    usleep(100 * 1000); /* let the read park with no deadline */
                    libp2p_yamux_stream_set_read_timeout(stream, 250);
                    ok = yamux_blocked_read_result(&br, rtid);
                }
                pthread_mutex_destroy(&br.m);
                pthread_cond_destroy(&br.c);
                stream->close(stream);
            }
            libp2p_yamux_session_goaway(session, 0);
            libp2p_yamux_session_free(session);
        }
    }
    pthread_join(tid, NULL);
    return ok && server_ctx.ok;
}
