/*
 * sender.c — BLAST sender. Owner: Arsh
 *
 * Usage: sender <file> <host> <port> <rec_size> <M>
 *
 * Roadmap (see PLAN.md):
 *   0.4  send one "hello" packet to the receiver
 *   1A   FILE_HDR + retransmit with select() until FILE_HDR_ACK
 *   2A   one blast of DATA + IS_BLAST_OVER
 *   3A   garbler, REC_MISS handling, retransmission
 *   4A   multi-blast loop + DISCONNECT
 *   5A   circular buffer + disk-reader thread
 *   6A   statistics
 */
#include "packet.h"

#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

/*
 * Resolve host:port and open a UDP socket for it. On success fills *dst
 * and *dstlen with the destination address and returns the socket.
 */
static int udp_connect_addr(const char *host, const char *port,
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

static void usage(const char *prog) {
    fprintf(stderr, "usage: %s <file> <host> <port> <rec_size> <M>\n", prog);
    exit(1);
}

int main(int argc, char **argv) {
    if (argc != 6)
        usage(argv[0]);

    const char *path = argv[1];
    const char *host = argv[2];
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

    printf("sender: file=%s host=%s port=%s rec_size=%d M=%d\n",
           path, host, argv[3], rec_size, m);

    /* Step 0.4: send one FILE_HDR as a "hello" packet. Step 1A will add
     * retransmission until FILE_HDR_ACK arrives. */
    struct stat st;
    if (stat(path, &st) < 0) {
        perror(path);
        return 1;
    }

    /* Only the basename goes on the wire; the receiver picks the directory. */
    const char *name = strrchr(path, '/');
    name = name ? name + 1 : path;
    if (strlen(name) == 0 || strlen(name) > MAX_FILENAME_LEN) {
        fprintf(stderr, "sender: filename must be 1-%d bytes\n", MAX_FILENAME_LEN);
        return 1;
    }

    struct packet p;
    memset(&p, 0, sizeof p);
    p.type = PKT_FILE_HDR;
    p.seq = 0;
    p.u.file_hdr.file_size = (uint64_t)st.st_size;
    p.u.file_hdr.rec_size = (uint16_t)rec_size;
    p.u.file_hdr.proposed_m = (uint16_t)m;
    strcpy(p.u.file_hdr.filename, name);

    uint8_t buf[MAX_PKT_SIZE];
    int n = pkt_serialize(&p, buf, sizeof buf);
    if (n < 0) {
        fprintf(stderr, "sender: failed to serialize FILE_HDR\n");
        return 1;
    }

    struct sockaddr_storage dst;
    socklen_t dstlen;
    int fd = udp_connect_addr(host, argv[3], &dst, &dstlen);
    if (fd < 0)
        return 1;

    if (sendto(fd, buf, (size_t)n, 0, (struct sockaddr *)&dst, dstlen) != n) {
        perror("sender: sendto");
        close(fd);
        return 1;
    }
    printf("sender: sent %s (%d bytes) seq=%u file_size=%llu rec_size=%u "
           "proposed_m=%u filename=\"%s\"\n",
           pkt_type_name(p.type), n, p.seq,
           (unsigned long long)p.u.file_hdr.file_size, p.u.file_hdr.rec_size,
           p.u.file_hdr.proposed_m, p.u.file_hdr.filename);

    close(fd);
    return 0;
}
