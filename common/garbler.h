/*
 * garbler.h — packet-loss injection (Step 3A-1).
 *
 * Every outgoing packet passes through garbled_sendto() (called by
 * send_pkt() in net.c), which drops it with probability p instead of
 * sending it. This applies to every packet type, data and control, in
 * both programs, so lost ACKs and lost REC_MISS replies get tested too.
 *
 * The random numbers come from our own splitmix64 generator, not rand(),
 * so the same seed drops the same packets on Linux and macOS alike.
 */
#ifndef BLAST_GARBLER_H
#define BLAST_GARBLER_H

#include <stdint.h>
#include <sys/socket.h>
#include <sys/types.h>

/* Salts mixed into the seed so that a sender and a receiver started with
 * the same -s value do not drop packets in lockstep. */
#define GARBLER_SALT_SENDER    0x53454e4445520000ull   /* "SENDER" */
#define GARBLER_SALT_RECEIVER  0x5245434549564552ull   /* "RECEIVER" */

struct garbler_stats {
    uint64_t packets;   /* packets handed to garbled_sendto() */
    uint64_t dropped;   /* of those, dropped on purpose */
};

/* Drop each packet with probability p (0 <= p < 1). Seeds the generator
 * with seed ^ salt and clears the counters. Without a call, p = 0. */
void garbler_init(double p, uint64_t seed, uint64_t salt);

/* One drop decision: 1 = drop this packet, 0 = send it. Counts it. */
int garbler_drop(void);

/*
 * Drop the datagram with probability p; otherwise sendto() it, retrying
 * briefly if the OS send queue is full (ENOBUFS on macOS/BSD). A dropped
 * datagram returns len, as if it had been sent: to the caller, it was.
 * Returns len, or -1 on a real socket error.
 */
ssize_t garbled_sendto(int fd, const void *buf, size_t len,
                       const struct sockaddr *to, socklen_t tolen);

/* Parse a -p value: a probability in [0, 1). Returns 0, or -1 if invalid. */
int garbler_parse_prob(const char *s, double *out);

/* Parse a -s value: an unsigned 64-bit integer. Returns 0, or -1 if invalid. */
int garbler_parse_seed(const char *s, uint64_t *out);

/* Seed to use when -s is not given: differs from run to run. Print it, so
 * the run can be repeated with -s. */
uint64_t garbler_default_seed(void);

struct garbler_stats garbler_stats(void);

/* "dropped X of Y packets (Z%)" for the exit summary. */
void garbler_print(const char *who);

/* Exposed for tests: next 64-bit output / next double in [0, 1). */
uint64_t garbler_next_u64(void);
double   garbler_next_double(void);

#endif /* BLAST_GARBLER_H */
