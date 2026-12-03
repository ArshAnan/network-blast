/*
 * net.c — UDP helpers shared by sender and receiver (Phase 1).
 */
#include "net.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/select.h>
#include <time.h>

/* send_pkt: how often and how long to back off when the send queue is full. */
#define SEND_RETRY_MAX 1000
#define SEND_RETRY_NS  200000L   /* 0.2 ms */

uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000 + (uint64_t)ts.tv_nsec / 1000;
}

int wait_readable(int fd, int timeout_ms) {
    for (;;) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(fd, &rfds);

        struct timeval tv, *tvp = NULL;
        if (timeout_ms >= 0) {
            tv.tv_sec = timeout_ms / 1000;
            tv.tv_usec = (timeout_ms % 1000) * 1000;
            tvp = &tv;
        }

        int r = select(fd + 1, &rfds, NULL, NULL, tvp);
        if (r < 0 && errno == EINTR)
            continue;   /* interrupted by a signal: just wait again */
        return r < 0 ? -1 : (r > 0 ? 1 : 0);
    }
}

int send_pkt(int fd, const struct packet *p,
             const struct sockaddr *to, socklen_t tolen) {
    uint8_t buf[MAX_PKT_SIZE];
    int n = pkt_serialize(p, buf, sizeof buf);
    if (n < 0) {
        fprintf(stderr, "send_pkt: cannot serialize %s\n", pkt_type_name(p->type));
        return -1;
    }
    /* TODO(Arsh, 3A-1): garbler drops the packet here with probability p. */

    /* Step 2A: a blast sends packets back to back. Linux blocks when the
     * socket's send queue is full, but macOS/BSD return ENOBUFS instead;
     * back off briefly and try again rather than failing the transfer. */
    for (int tries = 0;; tries++) {
        ssize_t r = sendto(fd, buf, (size_t)n, 0, to, tolen);
        if (r == n)
            return n;
        if (r < 0 && (errno == ENOBUFS || errno == EAGAIN || errno == EINTR) &&
            tries < SEND_RETRY_MAX) {
            if (errno != EINTR)
                nanosleep(&(struct timespec){0, SEND_RETRY_NS}, NULL);
            continue;
        }
        perror("sendto");
        return -1;
    }
}

int set_sockbuf(int fd, int which, int want) {
    for (int size = want; size >= 64 * 1024; size /= 2)
        if (setsockopt(fd, SOL_SOCKET, which, &size, sizeof size) == 0)
            break;
    int got = 0;
    socklen_t len = sizeof got;
    if (getsockopt(fd, SOL_SOCKET, which, &got, &len) < 0)
        return -1;
    return got;
}

int recv_pkt(int fd, uint8_t *buf, size_t buflen, uint16_t rec_size,
             struct packet *p, struct sockaddr_storage *from, socklen_t *fromlen) {
    *fromlen = sizeof *from;
    ssize_t n;
    do {
        n = recvfrom(fd, buf, buflen, 0, (struct sockaddr *)from, fromlen);
    } while (n < 0 && errno == EINTR);
    if (n < 0) {
        perror("recvfrom");
        return -1;
    }

    memset(p, 0, sizeof *p);
    p->u.data.rec_size = rec_size;   /* only used if this turns out to be DATA */
    if (pkt_deserialize(buf, (size_t)n, p) < 0)
        return 0;
    return n > 0 ? (int)n : 0;
}

int sockaddr_same(const struct sockaddr_storage *a, const struct sockaddr_storage *b) {
    if (a->ss_family != b->ss_family)
        return 0;
    if (a->ss_family == AF_INET) {
        const struct sockaddr_in *x = (const struct sockaddr_in *)a;
        const struct sockaddr_in *y = (const struct sockaddr_in *)b;
        return x->sin_port == y->sin_port && x->sin_addr.s_addr == y->sin_addr.s_addr;
    }
    if (a->ss_family == AF_INET6) {
        const struct sockaddr_in6 *x = (const struct sockaddr_in6 *)a;
        const struct sockaddr_in6 *y = (const struct sockaddr_in6 *)b;
        return x->sin6_port == y->sin6_port &&
               memcmp(&x->sin6_addr, &y->sin6_addr, sizeof x->sin6_addr) == 0;
    }
    return 0;
}

const char *sockaddr_str(const struct sockaddr_storage *addr, char *out, size_t outlen) {
    char ip[INET6_ADDRSTRLEN] = "?";
    unsigned port = 0;
    if (addr->ss_family == AF_INET) {
        const struct sockaddr_in *s = (const struct sockaddr_in *)addr;
        inet_ntop(AF_INET, &s->sin_addr, ip, sizeof ip);
        port = ntohs(s->sin_port);
    } else if (addr->ss_family == AF_INET6) {
        const struct sockaddr_in6 *s = (const struct sockaddr_in6 *)addr;
        inet_ntop(AF_INET6, &s->sin6_addr, ip, sizeof ip);
        port = ntohs(s->sin6_port);
    }
    snprintf(out, outlen, "%s:%u", ip, port);
    return out;
}
