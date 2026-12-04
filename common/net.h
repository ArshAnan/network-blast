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

/*
 * Timing shared by sender and receiver (Phase 4). The receiver's linger and
 * idle timeouts only make sense relative to the sender's retry timer, so
 * both programs read them from here.
 */

/* Step 2A/3A-2: the sender re-sends IS_BLAST_OVER if no REC_MISS arrives
 * within this long. Step 7.1: this is the default; both programs take -t to
 * change it (the receiver lingers 2 x -t), within [1, RETRY_MS_MAX]. */
#define BLAST_OVER_RETRY_MS   500
#define RETRY_MS_MAX          4000

/* Step 1K/4K: after the handshake, the receiver gives up if nothing at all
 * arrives for this long. Phase 4 also uses it as the fallback when every
 * DISCONNECT copy is lost. */
#define IDLE_TIMEOUT_MS       10000

/* Step 4K: after DISCONNECT, the receiver stays this long to answer any
 * delayed or duplicate IS_BLAST_OVER, then exits. */
#define LINGER_MS             (2 * BLAST_OVER_RETRY_MS)

/* Step 4A: DISCONNECT has no ACK (the protocol defines none), so the sender
 * sends this many copies, DISCONNECT_GAP_MS apart. If all of them are lost,
 * the receiver exits on IDLE_TIMEOUT_MS instead. */
#define DISCONNECT_COPIES     5
#define DISCONNECT_GAP_MS     10

_Static_assert(LINGER_MS > BLAST_OVER_RETRY_MS,
               "linger must outlast at least one IS_BLAST_OVER retry");
_Static_assert(IDLE_TIMEOUT_MS > LINGER_MS,
               "idle timeout is the fallback: it must be longer than the linger");
_Static_assert(IDLE_TIMEOUT_MS > 2 * RETRY_MS_MAX,
               "the longest -t linger must still end before the idle timeout");
_Static_assert(IDLE_TIMEOUT_MS > DISCONNECT_COPIES * DISCONNECT_GAP_MS,
               "the receiver must not idle out while DISCONNECT copies are still coming");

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
