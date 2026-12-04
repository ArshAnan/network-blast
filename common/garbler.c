/*
 * garbler.c — packet-loss injection (Step 3A-1). See garbler.h.
 */
#include "garbler.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

/* garbled_sendto: how often and how long to back off when the send queue is full. */
#define SEND_RETRY_MAX 1000
#define SEND_RETRY_NS  200000L   /* 0.2 ms */

static double   drop_p = 0.0;
static uint64_t rng_state = 0;
static struct garbler_stats stats;

/* splitmix64 (Steele, Lea & Flood, 2014): tiny, fast, and well mixed
 * enough for coin flips; the same seed gives the same sequence everywhere. */
uint64_t garbler_next_u64(void) {
    uint64_t z = (rng_state += 0x9e3779b97f4a7c15ull);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
}

double garbler_next_double(void) {
    return (double)(garbler_next_u64() >> 11) * 0x1.0p-53;   /* 53 random bits */
}

void garbler_init(double p, uint64_t seed, uint64_t salt) {
    drop_p = p;
    rng_state = seed ^ salt;
    stats.packets = 0;
    stats.dropped = 0;
}

int garbler_drop(void) {
    stats.packets++;
    if (drop_p <= 0.0)
        return 0;   /* p = 0: do not even draw, so p = 0 runs stay byte-identical */
    if (garbler_next_double() < drop_p) {
        stats.dropped++;
        return 1;
    }
    return 0;
}

ssize_t garbled_sendto(int fd, const void *buf, size_t len,
                       const struct sockaddr *to, socklen_t tolen) {
    /* Decide once per packet, before any send-queue retries below. */
    if (garbler_drop())
        return (ssize_t)len;

    /* Step 2A: a blast sends packets back to back. Linux blocks when the
     * socket's send queue is full, but macOS/BSD return ENOBUFS instead;
     * back off briefly and try again rather than failing the transfer. */
    for (int tries = 0;; tries++) {
        ssize_t r = sendto(fd, buf, len, 0, to, tolen);
        if (r == (ssize_t)len)
            return r;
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

int garbler_parse_prob(const char *s, double *out) {
    char *end;
    errno = 0;
    double p = strtod(s, &end);
    if (errno || end == s || *end != '\0' || !(p >= 0.0 && p < 1.0))
        return -1;
    *out = p;
    return 0;
}

int garbler_parse_seed(const char *s, uint64_t *out) {
    char *end;
    errno = 0;
    if (*s == '-')
        return -1;
    unsigned long long v = strtoull(s, &end, 0);
    if (errno || end == s || *end != '\0')
        return -1;
    *out = (uint64_t)v;
    return 0;
}

uint64_t garbler_default_seed(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return ((uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec) ^
           ((uint64_t)getpid() << 40);
}

struct garbler_stats garbler_stats(void) {
    return stats;
}

void garbler_print(const char *who) {
    double pct = stats.packets ? 100.0 * (double)stats.dropped / (double)stats.packets : 0.0;
    printf("%s: garbler dropped %llu of %llu packets (%.1f%%, p=%.3f)\n", who,
           (unsigned long long)stats.dropped, (unsigned long long)stats.packets,
           pct, drop_p);
}
