/*
 * test_tls.c -- server-side TLS timeouts (built only when mbedTLS is present)
 */

#include "greatest.h"
#include "rss_tls.h"
#include "rss_common.h"

#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/ssl.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static rss_tls_ctx_t *server_ctx(void)
{
    static rss_tls_ctx_t *ctx;
    if (!ctx) {
        if (system("openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes "
                   "-keyout /tmp/rss_test_tls.key -out /tmp/rss_test_tls.crt -days 1 "
                   "-subj /CN=test >/dev/null 2>&1") != 0)
            return NULL;
        ctx = rss_tls_init("/tmp/rss_test_tls.crt", "/tmp/rss_test_tls.key");
    }
    return ctx;
}

static int64_t now_ms(void)
{
    return rss_timestamp_us() / 1000;
}

/* ── a peer that drips one byte of a ClientHello every 300 ms ── */

struct drip {
    int fd;
    int bytes;
};

static void *drip_thread(void *arg)
{
    struct drip *d = arg;
    static const unsigned char hello[] = {0x16, 0x03, 0x01, 0x02, 0x00, 0x01, 0x00, 0x01,
                                          0xfc, 0x03, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00,
                                          0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    for (int i = 0; i < d->bytes && i < (int)sizeof(hello); i++) {
        if (send(d->fd, &hello[i], 1, MSG_NOSIGNAL) != 1)
            break;
        usleep(300000);
    }
    return NULL;
}

/* The handshake timeout bounds the whole handshake, not each read */
TEST accept_drip_is_bounded(void)
{
    rss_tls_ctx_t *ctx = server_ctx();
    ASSERT(ctx);
    int sv[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
    struct drip d = {.fd = sv[1], .bytes = 24}; /* ~7 s of dripping */
    pthread_t t;
    pthread_create(&t, NULL, drip_thread, &d);
    int64_t t0 = now_ms();
    rss_tls_conn_t *c = rss_tls_accept(ctx, sv[0], 1000);
    int64_t took = now_ms() - t0;
    if (c)
        rss_tls_close(c);
    shutdown(sv[0], SHUT_RDWR);
    close(sv[0]);
    pthread_join(t, NULL);
    close(sv[1]);
    ASSERT_EQ(NULL, c);
    ASSERTm("handshake outlived its timeout", took < 2000);
    PASS();
}

/* ── a real client: handshake, then optionally send one record ── */

static int fd_send(void *ctx, const unsigned char *b, size_t n)
{
    ssize_t r = write(*(int *)ctx, b, n);
    return r < 0 ? MBEDTLS_ERR_NET_SEND_FAILED : (int)r;
}

static int fd_recv(void *ctx, unsigned char *b, size_t n)
{
    ssize_t r = read(*(int *)ctx, b, n);
    return r < 0 ? MBEDTLS_ERR_NET_RECV_FAILED
                 : (r == 0 ? MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY : (int)r);
}

struct client {
    int fd;
    const char *send; /* NULL: complete the handshake and go quiet */
    int done;
};

static void *client_thread(void *arg)
{
    struct client *cl = arg;
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
    mbedtls_entropy_context ent;
    mbedtls_ctr_drbg_context drbg;
    mbedtls_ssl_init(&ssl);
    mbedtls_ssl_config_init(&conf);
    mbedtls_entropy_init(&ent);
    mbedtls_ctr_drbg_init(&drbg);
    mbedtls_ctr_drbg_seed(&drbg, mbedtls_entropy_func, &ent, NULL, 0);
    mbedtls_ssl_config_defaults(&conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                MBEDTLS_SSL_PRESET_DEFAULT);
    mbedtls_ssl_conf_authmode(&conf, MBEDTLS_SSL_VERIFY_NONE);
    mbedtls_ssl_conf_rng(&conf, mbedtls_ctr_drbg_random, &drbg);
    mbedtls_ssl_setup(&ssl, &conf);
    mbedtls_ssl_set_bio(&ssl, &cl->fd, fd_send, fd_recv, NULL);
    int ret;
    while ((ret = mbedtls_ssl_handshake(&ssl)) == MBEDTLS_ERR_SSL_WANT_READ ||
           ret == MBEDTLS_ERR_SSL_WANT_WRITE)
        ;
    if (ret == 0 && cl->send)
        mbedtls_ssl_write(&ssl, (const unsigned char *)cl->send, strlen(cl->send));
    cl->done = ret == 0;
    /* hold the connection open until the server side is finished */
    struct pollfd p = {.fd = cl->fd, .events = POLLIN};
    poll(&p, 1, 8000);
    mbedtls_ssl_free(&ssl);
    mbedtls_ssl_config_free(&conf);
    mbedtls_ctr_drbg_free(&drbg);
    mbedtls_entropy_free(&ent);
    return NULL;
}

TEST accept_and_read(void)
{
    rss_tls_ctx_t *ctx = server_ctx();
    ASSERT(ctx);
    int sv[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
    struct client cl = {.fd = sv[1], .send = "hello"};
    pthread_t t;
    pthread_create(&t, NULL, client_thread, &cl);
    rss_tls_conn_t *c = rss_tls_accept(ctx, sv[0], 3000);
    char buf[16] = {0};
    ssize_t n = c ? rss_tls_read(c, buf, sizeof(buf) - 1) : -1;
    if (c)
        rss_tls_close(c);
    shutdown(sv[0], SHUT_RDWR);
    close(sv[0]);
    pthread_join(t, NULL);
    close(sv[1]);
    ASSERT(cl.done);
    ASSERT_EQ(5, n);
    ASSERT_STR_EQ("hello", buf);
    PASS();
}

/* After the handshake, a deadline bounds a read the peer never feeds */
TEST read_deadline(void)
{
    rss_tls_ctx_t *ctx = server_ctx();
    ASSERT(ctx);
    int sv[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
    struct client cl = {.fd = sv[1], .send = NULL};
    pthread_t t;
    pthread_create(&t, NULL, client_thread, &cl);
    rss_tls_conn_t *c = rss_tls_accept(ctx, sv[0], 3000);
    ASSERT(c);
    char buf[16];
    rss_tls_set_deadline(c, rss_timestamp_us() + 800000);
    int64_t t0 = now_ms();
    ssize_t n = rss_tls_read(c, buf, sizeof(buf));
    int64_t took = now_ms() - t0;
    rss_tls_close(c);
    shutdown(sv[0], SHUT_RDWR);
    close(sv[0]);
    pthread_join(t, NULL);
    close(sv[1]);
    ASSERT_EQ(-1, n);
    ASSERTm("read outlived its deadline", took < 1500);
    PASS();
}

/* A write that reaches its deadline with nothing taken says so with EAGAIN,
 * the way a non-blocking write() would: callers keep such a client */
TEST write_deadline_is_eagain(void)
{
    rss_tls_ctx_t *ctx = server_ctx();
    ASSERT(ctx);
    int sv[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
    int small = 4096;
    setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &small, sizeof(small));
    setsockopt(sv[1], SOL_SOCKET, SO_RCVBUF, &small, sizeof(small));
    struct client cl = {.fd = sv[1], .send = NULL}; /* handshakes, then never reads */
    pthread_t t;
    pthread_create(&t, NULL, client_thread, &cl);
    rss_tls_conn_t *c = rss_tls_accept(ctx, sv[0], 3000);
    ASSERT(c);
    fcntl(sv[0], F_SETFL, fcntl(sv[0], F_GETFL) | O_NONBLOCK);

    static char chunk[16384];
    ssize_t n = 1;
    int err = 0, rounds = 0;
    while (n > 0 && rounds++ < 200) {
        rss_tls_set_deadline(c, rss_timestamp_us());
        errno = EBADF; /* anything but EAGAIN */
        n = rss_tls_write(c, chunk, sizeof(chunk));
        err = errno;
    }
    rss_tls_close(c);
    shutdown(sv[0], SHUT_RDWR);
    close(sv[0]);
    pthread_join(t, NULL);
    close(sv[1]);
    ASSERT_EQ(-1, n);
    ASSERT_EQ_FMT(EAGAIN, err, "%d");
    PASS();
}

/* Handshakes on several threads share one server context */
struct side {
    rss_tls_ctx_t *ctx;
    int fd;
    int ok;
};

static void *server_side(void *arg)
{
    struct side *sd = arg;
    rss_tls_conn_t *c = rss_tls_accept(sd->ctx, sd->fd, 5000);
    char buf[8];
    sd->ok = c && rss_tls_read(c, buf, sizeof(buf)) == 5;
    if (c)
        rss_tls_close(c);
    shutdown(sd->fd, SHUT_RDWR);
    return NULL;
}

TEST concurrent_handshakes(void)
{
    rss_tls_ctx_t *ctx = server_ctx();
    ASSERT(ctx);
    enum { N = 4 };
    int sv[N][2];
    struct client cl[N];
    struct side sd[N];
    pthread_t tc[N], ts[N];
    for (int i = 0; i < N; i++) {
        ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv[i]));
        cl[i] = (struct client){.fd = sv[i][1], .send = "hello"};
        sd[i] = (struct side){.ctx = ctx, .fd = sv[i][0]};
        pthread_create(&tc[i], NULL, client_thread, &cl[i]);
        pthread_create(&ts[i], NULL, server_side, &sd[i]);
    }
    int ok = 0;
    for (int i = 0; i < N; i++) {
        pthread_join(ts[i], NULL);
        pthread_join(tc[i], NULL);
        close(sv[i][0]);
        close(sv[i][1]);
        ok += sd[i].ok;
    }
    ASSERT_EQ(N, ok);
    PASS();
}

SUITE(tls_suite)
{
    RUN_TEST(accept_drip_is_bounded);
    RUN_TEST(accept_and_read);
    RUN_TEST(read_deadline);
    RUN_TEST(concurrent_handshakes);
    RUN_TEST(write_deadline_is_eagain);
}
