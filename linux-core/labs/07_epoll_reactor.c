#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#define NUM_CONNS 3
#define SERVER_READ_CHUNK 64
#define MAX_PENDING_OUT 8192

typedef struct {
    int fd;
    int active;
    int peer_closed;
    uint8_t out_buf[MAX_PENDING_OUT];
    size_t out_len;
    size_t out_sent;
    size_t bytes_echoed;
} conn_t;

typedef struct {
    int client_fds[NUM_CONNS];
    int ok;
    size_t total_sent;
    size_t total_recv;
} client_ctx_t;

static int set_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return -1;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static ssize_t write_all_blocking(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, p + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        off += (size_t)n;
    }
    return (ssize_t)off;
}

static ssize_t read_exact_blocking(int fd, void *buf, size_t len) {
    uint8_t *p = (uint8_t *)buf;
    size_t off = 0;
    while (off < len) {
        ssize_t n = read(fd, p + off, len - off);
        if (n == 0) return (ssize_t)off;
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        off += (size_t)n;
    }
    return (ssize_t)off;
}

static void *client_thread_fn(void *arg) {
    client_ctx_t *ctx = (client_ctx_t *)arg;
    ctx->ok = 0;

    /* Send varied payloads, including > 1 KiB multi-chunk bursts */
    const size_t sizes[4] = {17, 128, 777, 1600};
    uint8_t send_buf[2048];
    uint8_t recv_buf[2048];

    for (int round = 0; round < 4; round++) {
        size_t len = sizes[round];
        for (int c = 0; c < NUM_CONNS; c++) {
            for (size_t i = 0; i < len; i++) {
                send_buf[i] = (uint8_t)('A' + ((c + round + (int)i) % 26));
            }
            if (write_all_blocking(ctx->client_fds[c], send_buf, len) != (ssize_t)len) {
                perror("client write");
                return NULL;
            }
            ctx->total_sent += len;

            ssize_t r = read_exact_blocking(ctx->client_fds[c], recv_buf, len);
            if (r != (ssize_t)len || memcmp(send_buf, recv_buf, len) != 0) {
                fprintf(stderr, "Client %d round %d echo mismatch (got=%zd expected=%zu)\n",
                        c, round, r, len);
                return NULL;
            }
            ctx->total_recv += (size_t)r;
        }
    }

    for (int c = 0; c < NUM_CONNS; c++) {
        close(ctx->client_fds[c]);
        ctx->client_fds[c] = -1;
    }
    ctx->ok = 1;
    return NULL;
}

static int flush_outbound(int epfd, conn_t *conn) {
    while (conn->out_sent < conn->out_len) {
        size_t rem = conn->out_len - conn->out_sent;
        ssize_t n = write(conn->fd, conn->out_buf + conn->out_sent, rem);
        if (n > 0) {
            conn->out_sent += (size_t)n;
            conn->bytes_echoed += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            /* Kernel send buffer temporarily full: register EPOLLOUT */
            struct epoll_event ev = {
                .events = EPOLLIN | EPOLLET | EPOLLRDHUP | EPOLLOUT,
                .data.ptr = conn,
            };
            if (epoll_ctl(epfd, EPOLL_CTL_MOD, conn->fd, &ev) != 0) {
                perror("epoll_ctl mod EPOLLOUT");
                return -1;
            }
            return 0;
        }
        return -1;
    }

    /* Outbound buffer drained cleanly */
    conn->out_len = 0;
    conn->out_sent = 0;
    struct epoll_event ev = {
        .events = EPOLLIN | EPOLLET | EPOLLRDHUP,
        .data.ptr = conn,
    };
    if (epoll_ctl(epfd, EPOLL_CTL_MOD, conn->fd, &ev) != 0) {
        perror("epoll_ctl mod clear EPOLLOUT");
        return -1;
    }
    return 0;
}

int main(void) {
    printf("=== Lab 07: High-Concurrency epoll Edge-Triggered (EPOLLET) Reactor ===\n\n");

    conn_t conns[NUM_CONNS];
    memset(conns, 0, sizeof(conns));

    client_ctx_t client_ctx;
    memset(&client_ctx, 0, sizeof(client_ctx));

    int epfd = epoll_create1(EPOLL_CLOEXEC);
    if (epfd < 0) {
        perror("epoll_create1");
        return 1;
    }

    for (int i = 0; i < NUM_CONNS; i++) {
        int sv[2];
        if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) {
            perror("socketpair");
            close(epfd);
            return 1;
        }
        if (set_nonblocking(sv[0]) != 0) {
            perror("set_nonblocking");
            close(sv[0]);
            close(sv[1]);
            close(epfd);
            return 1;
        }

        conns[i].fd = sv[0];
        conns[i].active = 1;
        client_ctx.client_fds[i] = sv[1];

        struct epoll_event ev = {
            .events = EPOLLIN | EPOLLET | EPOLLRDHUP,
            .data.ptr = &conns[i],
        };
        if (epoll_ctl(epfd, EPOLL_CTL_ADD, sv[0], &ev) != 0) {
            perror("epoll_ctl add");
            close(epfd);
            return 1;
        }
    }

    pthread_t ctid;
    assert(pthread_create(&ctid, NULL, client_thread_fn, &client_ctx) == 0);

    int active_clients = NUM_CONNS;
    int wakeups = 0;
    size_t server_read_calls = 0;
    struct epoll_event events[16];

    while (active_clients > 0) {
        int nfds = epoll_wait(epfd, events, 16, 5000);
        if (nfds < 0) {
            if (errno == EINTR) continue;
            perror("epoll_wait");
            break;
        }
        assert(nfds > 0); /* No unexpected timeout */
        wakeups++;

        for (int i = 0; i < nfds; i++) {
            conn_t *c = (conn_t *)events[i].data.ptr;
            uint32_t rev = events[i].events;

            if (rev & (EPOLLIN | EPOLLRDHUP | EPOLLHUP)) {
                /* ET rule: drain read() in a loop until EAGAIN/EWOULDBLOCK or EOF */
                uint8_t rbuf[SERVER_READ_CHUNK];
                for (;;) {
                    ssize_t n = read(c->fd, rbuf, sizeof(rbuf));
                    server_read_calls++;
                    if (n > 0) {
                        assert(c->out_len + (size_t)n <= MAX_PENDING_OUT);
                        memcpy(c->out_buf + c->out_len, rbuf, (size_t)n);
                        c->out_len += (size_t)n;
                        continue;
                    }
                    if (n == 0) {
                        c->peer_closed = 1;
                        break;
                    }
                    if (errno == EINTR) continue;
                    if (errno == EAGAIN || errno == EWOULDBLOCK) {
                        break;
                    }
                    c->peer_closed = 1;
                    break;
                }
            }

            if (c->out_sent < c->out_len) {
                assert(flush_outbound(epfd, c) == 0);
            }

            if ((rev & (EPOLLERR | EPOLLHUP)) || (c->peer_closed && c->out_sent == c->out_len)) {
                if (c->active) {
                    epoll_ctl(epfd, EPOLL_CTL_DEL, c->fd, NULL);
                    close(c->fd);
                    c->fd = -1;
                    c->active = 0;
                    active_clients--;
                }
            }
        }
    }

    pthread_join(ctid, NULL);
    close(epfd);

    size_t total_echoed = 0;
    for (int i = 0; i < NUM_CONNS; i++) {
        total_echoed += conns[i].bytes_echoed;
        printf("[Server] Conn %d echoed %zu bytes cleanly.\n", i, conns[i].bytes_echoed);
    }

    printf("\n[Summary] epoll wakeups=%d, read(64B) calls=%zu, total echoed=%zu bytes\n",
           wakeups, server_read_calls, total_echoed);
    assert(client_ctx.ok == 1);
    assert(client_ctx.total_sent == client_ctx.total_recv);
    assert(total_echoed == client_ctx.total_sent);

    printf("Lab 07 assertions PASSED.\n");
    return 0;
}
