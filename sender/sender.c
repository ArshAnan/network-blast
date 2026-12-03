/*
 * sender.c — BLAST sender. Owner: Arsh
 *
 * Usage: sender <file> <host> <port> <rec_size> <M>
 *
 * Roadmap (see PLAN.md):
 *   0.4  send one "hello" packet to the receiver
 *   1A   FILE_HDR + retransmit with select() until FILE_HDR_ACK   <- done
 *   2A   one blast of DATA + IS_BLAST_OVER
 *   3A   garbler, REC_MISS handling, retransmission
 *   4A   multi-blast loop + DISCONNECT
 *   5A   circular buffer + disk-reader thread
 *   6A   statistics
 */
#include "net.h"
#include "packet.h"

#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

/* Step 1A: how long to wait for FILE_HDR_ACK before re-sending FILE_HDR,
 * and when to give up on the receiver altogether. */
#define HANDSHAKE_RETRY_MS   500
#define HANDSHAKE_GIVEUP_MS  60000

static void usage(const char *prog) {
    fprintf(stderr, "usage: %s <file> <host> <port> <rec_size> <M>\n", prog);
    exit(1);
}

/*
 * Resolve host:port and open a UDP socket for it. On success fills *dst
 * and *dstlen with the destination address and returns the socket.
 */
static int udp_socket_for(const char *host, const char *port,
                          struct sockaddr_storage *dst, socklen_t *dstlen) {
    struct addrinfo hints, *res, *ai;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;   /* receiver binds IPv4 only */
    hints.ai_socktype = SOCK_DGRAM;

    int err = getaddrinfo(host, port, &hints, &res);
    if (err) {
        fprintf(stderr, "sender: %s:%s: %s\n", host, port, gai_strerror(err));
        return -1;
    }

    int fd = -1;
    for (ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd >= 0) {
            memset(dst, 0, sizeof *dst);
            memcpy(dst, ai->ai_addr, ai->ai_addrlen);
            *dstlen = ai->ai_addrlen;
            break;
        }
    }
    freeaddrinfo(res);
    if (fd < 0)
        perror("sender: socket");
    return fd;
}

/*
 * Step 1A: send FILE_HDR and re-send it every HANDSHAKE_RETRY_MS until a
 * valid FILE_HDR_ACK comes back from the receiver. Anything else (other
 * packet types, packets from other addresses, malformed packets, ACKs
 * for a different seq) is ignored without resetting the retry timer.
 * Returns the agreed M, or -1 on error / give-up.
 */
static int handshake(int fd, const struct sockaddr_storage *dst, socklen_t dstlen,
                     const struct packet *hdr) {
    static uint8_t buf[MAX_PKT_SIZE];
    uint64_t start = now_ms();
    int tries = 0;

    while (now_ms() - start < HANDSHAKE_GIVEUP_MS) {
        if (send_pkt(fd, hdr, (const struct sockaddr *)dst, dstlen) < 0)
            return -1;
        tries++;
        if (tries > 1)
            printf("sender: no FILE_HDR_ACK yet, re-sent FILE_HDR (try %d)\n", tries);

        uint64_t deadline = now_ms() + HANDSHAKE_RETRY_MS;
        for (;;) {
            uint64_t now = now_ms();
            if (now >= deadline)
                break;                       /* timed out: re-send */
            int r = wait_readable(fd, (int)(deadline - now));
            if (r < 0) {
                perror("sender: select");
                return -1;
            }
            if (r == 0)
                break;

            struct packet in;
            struct sockaddr_storage from;
            socklen_t fromlen;
            int n = recv_pkt(fd, buf, sizeof buf, 0, &in, &from, &fromlen);
            if (n < 0)
                return -1;
            if (n == 0 || !sockaddr_same(&from, dst))
                continue;                    /* malformed or not our receiver */
            if (in.type != PKT_FILE_HDR_ACK || in.seq != hdr->seq)
                continue;

            uint16_t m = in.u.file_hdr_ack.agreed_m;
            if (m > hdr->u.file_hdr.proposed_m) {
                fprintf(stderr, "sender: receiver agreed M=%u, more than proposed %u; "
                        "ignoring\n", m, hdr->u.file_hdr.proposed_m);
                continue;
            }
            printf("sender: got FILE_HDR_ACK after %d tr%s\n",
                   tries, tries == 1 ? "y" : "ies");
            return m;
        }
    }

    fprintf(stderr, "sender: no FILE_HDR_ACK after %d s (%d tries); giving up\n",
            HANDSHAKE_GIVEUP_MS / 1000, tries);
    return -1;
}

int main(int argc, char **argv) {
    if (argc != 6)
        usage(argv[0]);

    const char *path = argv[1];
    const char *host = argv[2];
    const char *port = argv[3];
    int rec_size = atoi(argv[4]);
    int m = atoi(argv[5]);

    if (rec_size != REC_SIZE_SMALL && rec_size != REC_SIZE_MEDIUM &&
        rec_size != REC_SIZE_LARGE) {
        fprintf(stderr, "rec_size must be 256, 512 or 1024\n");
        return 1;
    }
    if (m < M_MIN || m > M_MAX) {
        fprintf(stderr, "M must be in [%d, %d]\n", M_MIN, M_MAX);
        return 1;
    }

    struct stat st;
    if (stat(path, &st) < 0) {
        perror(path);
        return 1;
    }
    if (!S_ISREG(st.st_mode)) {
        fprintf(stderr, "sender: %s is not a regular file\n", path);
        return 1;
    }
    /* Record numbers are uint32 on the wire. */
    uint64_t nrecs = ((uint64_t)st.st_size + rec_size - 1) / rec_size;
    if (nrecs > UINT32_MAX) {
        fprintf(stderr, "sender: file too large for %d-byte records\n", rec_size);
        return 1;
    }

    /* Only the basename goes on the wire; the receiver picks the directory. */
    const char *name = strrchr(path, '/');
    name = name ? name + 1 : path;
    if (strlen(name) == 0 || strlen(name) > MAX_FILENAME_LEN) {
        fprintf(stderr, "sender: filename must be 1-%d bytes\n", MAX_FILENAME_LEN);
        return 1;
    }

    printf("sender: file=%s (%lld bytes, %llu records) host=%s port=%s "
           "rec_size=%d proposed M=%d\n",
           path, (long long)st.st_size, (unsigned long long)nrecs,
           host, port, rec_size, m);

    struct sockaddr_storage dst;
    socklen_t dstlen;
    int fd = udp_socket_for(host, port, &dst, &dstlen);
    if (fd < 0)
        return 1;

    struct packet hdr;
    memset(&hdr, 0, sizeof hdr);
    hdr.type = PKT_FILE_HDR;
    hdr.seq = 0;   /* every re-send of FILE_HDR uses the same seq; the ACK echoes it */
    hdr.u.file_hdr.file_size = (uint64_t)st.st_size;
    hdr.u.file_hdr.rec_size = (uint16_t)rec_size;
    hdr.u.file_hdr.proposed_m = (uint16_t)m;
    strcpy(hdr.u.file_hdr.filename, name);

    int agreed_m = handshake(fd, &dst, dstlen, &hdr);
    if (agreed_m < 0) {
        close(fd);
        return 1;
    }
    printf("sender: agreed M=%d\n", agreed_m);

    /* TODO(Arsh, 2A): send one blast of DATA, then IS_BLAST_OVER. */
    close(fd);
    return 0;
}
