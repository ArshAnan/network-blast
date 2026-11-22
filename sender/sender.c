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

#include <stdio.h>
#include <stdlib.h>

static void usage(const char *prog) {
    fprintf(stderr, "usage: %s <file> <host> <port> <rec_size> <M>\n", prog);
    exit(1);
}

int main(int argc, char **argv) {
    if (argc != 6)
        usage(argv[0]);

    const char *path = argv[1];
    const char *host = argv[2];
    int port = atoi(argv[3]);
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

    printf("sender: file=%s host=%s port=%d rec_size=%d M=%d\n",
           path, host, port, rec_size, m);

    /* TODO(Arsh, 0.4): create UDP socket, sendto() one packet. */
    return 0;
}
