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

#include <stdio.h>
#include <stdlib.h>

static void usage(const char *prog) {
    fprintf(stderr, "usage: %s <port>\n", prog);
    exit(1);
}

int main(int argc, char **argv) {
    if (argc != 2)
        usage(argv[0]);

    int port = atoi(argv[1]);
    printf("receiver: listening on port %d (max packet %d bytes)\n",
           port, MAX_PKT_SIZE);

    /* TODO(Kritan, 0.4): create UDP socket, bind, recvfrom() one packet,
     * pkt_deserialize() it, print pkt_type_name() and fields. */
    return 0;
}
