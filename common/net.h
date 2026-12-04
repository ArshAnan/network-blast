/*
 * net.h — small UDP helpers shared by sender and receiver (Phase 1).
 *
 * send_pkt() is the single place packets leave the program; it sends
 * through the garbler (garbler.h, Step 3A-1).
 */
#ifndef BLAST_NET_H
#define BLAST_NET_H

#include "packet.h"

#include <sys/socket.h>

/* Milliseconds / microseconds from a monotonic clock (not wall time). */
uint64_t now_ms(void);
uint64_t now_us(void);

/*
 * Wait up to timeout_ms for fd to become readable (timeout_ms < 0 waits
 * forever). Returns 1 if readable, 0 on timeout, -1 on error.
 */
int wait_readable(int fd, int timeout_ms);

/* Serialize p and send it through the garbler, which drops it with
 * probability p (a drop still counts as sent). Returns bytes or -1. */
int send_pkt(int fd, const struct packet *p,
             const struct sockaddr *to, socklen_t tolen);

/*
 * recvfrom() one datagram into buf and decode it into *p.
 * rec_size is the agreed record size, needed to decode DATA (0 if not
 * agreed yet; DATA then fails to decode).
 * Returns bytes received if it decoded, 0 if it was malformed (caller
 * should ignore it), or -1 on a socket error.
 */
int recv_pkt(int fd, uint8_t *buf, size_t buflen, uint16_t rec_size,
             struct packet *p, struct sockaddr_storage *from, socklen_t *fromlen);

/*
 * Ask for a socket buffer of `want` bytes (which = SO_RCVBUF or SO_SNDBUF),
 * halving the request until the OS accepts it. Returns the size the OS
 * reports afterwards, or -1. A blast arrives in a burst, so the receiver
 * needs a big SO_RCVBUF or the kernel drops packets before we read them.
 */
int set_sockbuf(int fd, int which, int want);

/* 1 if a and b are the same IPv4/IPv6 address and port. */
int sockaddr_same(const struct sockaddr_storage *a, const struct sockaddr_storage *b);

/* Format addr as "ip:port" into out. Returns out. */
const char *sockaddr_str(const struct sockaddr_storage *addr, char *out, size_t outlen);

#endif /* BLAST_NET_H */
