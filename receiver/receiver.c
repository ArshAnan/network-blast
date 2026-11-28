/*
 * receiver.c — BLAST receiver. Owner: Kritan
 *
 * Usage: receiver <port>
 *
 * Roadmap (see PLAN.md):
 *   0.4  recvfrom() one packet and print its decoded fields
 *   1K   FILE_HDR -> create file, agree on M, FILE_HDR_ACK
 *   2K   DATA -> pwrite records, per-blast bitmap
 *   3K   IS_BLAST_OVER -> REC_MISS ranges
 *   4K   multi-blast, DISCONNECT + linger
 *   5K   circular buffer + writer thread
 *   6K   statistics + CSV
 */
#include "packet.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/* Print every decoded field of a packet on one line. */
static void print_packet(const struct packet *p, int len) {
    printf("receiver: got %s (%d bytes) seq=%u", pkt_type_name(p->type), len, p->seq);
    switch (p->type) {
    case PKT_FILE_HDR:
        printf(" file_size=%llu rec_size=%u proposed_m=%u filename=\"%s\"",
               (unsigned long long)p->u.file_hdr.file_size,
               p->u.file_hdr.rec_size, p->u.file_hdr.proposed_m,
               p->u.file_hdr.filename);
        break;
    case PKT_FILE_HDR_ACK:
        printf(" agreed_m=%u", p->u.file_hdr_ack.agreed_m);
        break;
    case PKT_DATA:
        printf(" nseg=%u nrecs=%u", p->u.data.nseg, data_nrecs(&p->u.data));
        for (int i = 0; i < p->u.data.nseg; i++)
            printf(" (%u,%u)", p->u.data.seg[i].st_rec, p->u.data.seg[i].end_rec);
        break;
    case PKT_IS_BLAST_OVER:
        printf(" m_st=%u m_fin=%u", p->u.blast_over.m_st, p->u.blast_over.m_fin);
        break;
    case PKT_REC_MISS:
        printf(" m_st=%u m_fin=%u nranges=%u", p->u.rec_miss.m_st,
               p->u.rec_miss.m_fin, p->u.rec_miss.nranges);
        for (int i = 0; i < p->u.rec_miss.nranges; i++)
            printf(" (%u,%u)", p->u.rec_miss.ranges[i].st_rec,
                   p->u.rec_miss.ranges[i].end_rec);
        break;
    default:
        break;
    }
    printf("\n");
}

static void usage(const char *prog) {
    fprintf(stderr, "usage: %s <port>\n", prog);
    exit(1);
}

int main(int argc, char **argv) {
    if (argc != 2)
        usage(argv[0]);

    int port = atoi(argv[1]);
    if (port <= 0 || port > 65535) {
        fprintf(stderr, "port must be 1-65535\n");
        return 1;
    }

    /* Step 0.4: bind, receive one packet, decode and print it. */
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        perror("receiver: socket");
        return 1;
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)port);
    if (bind(fd, (struct sockaddr *)&addr, sizeof addr) < 0) {
        perror("receiver: bind");
        close(fd);
        return 1;
    }
    printf("receiver: listening on port %d (max packet %d bytes)\n",
           port, MAX_PKT_SIZE);
    fflush(stdout);

    static uint8_t buf[MAX_PKT_SIZE];
    struct sockaddr_in from;
    socklen_t fromlen = sizeof from;
    ssize_t n = recvfrom(fd, buf, sizeof buf, 0, (struct sockaddr *)&from, &fromlen);
    if (n < 0) {
        perror("receiver: recvfrom");
        close(fd);
        return 1;
    }

    char ip[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &from.sin_addr, ip, sizeof ip);
    printf("receiver: %zd bytes from %s:%u\n", n, ip, ntohs(from.sin_port));

    /* DATA needs the agreed record size; there is none yet in 0.4, so a
     * DATA packet here fails to decode. Step 2K sets it from FILE_HDR. */
    struct packet p;
    memset(&p, 0, sizeof p);
    if (pkt_deserialize(buf, (size_t)n, &p) < 0) {
        fprintf(stderr, "receiver: malformed %s packet\n", pkt_type_name(buf[0]));
        close(fd);
        return 1;
    }
    print_packet(&p, (int)n);

    close(fd);
    return 0;
}
