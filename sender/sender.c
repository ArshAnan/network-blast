/*
 * sender.c — BLAST sender. Owner: Arsh
 *
 * Usage: sender [-g gap_us] [-p loss] [-s seed] <file> <host> <port> <rec_size> <M>
 *   -g  microseconds between DATA packets (default DEFAULT_GAP_US, 0 = no pacing)
 *   -p  garbler: drop each outgoing packet with this probability (default 0)
 *   -s  garbler seed (default: different every run, and printed)
 *
 * Roadmap (see PLAN.md):
 *   0.4  send one "hello" packet to the receiver
 *   1A   FILE_HDR + retransmit with select() until FILE_HDR_ACK   <- done
 *   2A   one blast of DATA + IS_BLAST_OVER                         <- done
 *   3A-1 garbler (-p, -s)                                          <- done
 *   3A-2 REC_MISS handling, retransmission                         <- done
 *   4A   multi-blast loop + DISCONNECT                             <- done
 *   5A   circular buffer + disk-reader thread
 *   6A   statistics
 */
#include "blast.h"
#include "garbler.h"
#include "net.h"
#include "packet.h"

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* Step 1A: how long to wait for FILE_HDR_ACK before re-sending FILE_HDR,
 * and when to give up on the receiver altogether. */
#define HANDSHAKE_RETRY_MS   500
#define HANDSHAKE_GIVEUP_MS  60000

/* Step 2A/3A-2: when to give up waiting for REC_MISS (the retry interval,
 * BLAST_OVER_RETRY_MS, is in net.h). The give-up clock restarts every
 * retransmission round, so a slow but progressing transfer is not cut off. */
#define BLAST_OVER_GIVEUP_MS  30000

/* Socket send buffer. macOS caps a UDP datagram at the send buffer size
 * (9 KB by default), smaller than a full DATA packet, so raise it. */
#define SEND_BUF_BYTES        (1 << 20)

/* Step 2A fix: pace DATA packets. A blast sent with no gaps arrives faster
 * than the receiver can drain its socket; on Linux the receive buffer is
 * capped at ~416 KB (net.core.rmem_max) and the kernel silently drops the
 * overflow, so even "0% loss" loses most of a large blast. Packets are sent
 * on a fixed schedule (one every gap_us), sleeping only when ahead of it, so
 * sleep overshoot does not lower the rate. Override with -g. */
#define DEFAULT_GAP_US        50

/* Everything about the transfer once the handshake is done. */
struct xfer {
    int                     fd;          /* UDP socket */
    struct sockaddr_storage dst;
    socklen_t               dstlen;
    int                     file_fd;
    uint64_t                file_size;
    uint16_t                rec_size;
    uint16_t                m;           /* agreed M */
    uint32_t                nrecs;       /* records in the file */
    uint32_t                seq;         /* next packet seq */
    uint8_t                *blast_buf;   /* one blast of records: m * rec_size */
    uint64_t                data_pkts;   /* DATA packets sent */
    unsigned                gap_us;      /* pacing between DATA packets */
    uint64_t                recs_resent; /* Step 3A-2: records sent again */
    uint64_t                rounds;      /* Step 3A-2: retransmission rounds */
};

static void usage(const char *prog) {
    fprintf(stderr, "usage: %s [-g gap_us] [-p loss] [-s seed] "
            "<file> <host> <port> <rec_size> <M>\n", prog);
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

/*
 * Step 2A: read records [m_st, m_fin] into x->blast_buf. A partial last
 * record is padded with zeros so every record on the wire is rec_size bytes.
 */
static int read_blast(struct xfer *x, uint32_t m_st, uint32_t m_fin) {
    size_t want = (size_t)(m_fin - m_st + 1) * x->rec_size;
    uint64_t off = (uint64_t)m_st * x->rec_size;
    size_t avail = x->file_size - off < want ? (size_t)(x->file_size - off) : want;

    size_t got = 0;
    while (got < avail) {
        ssize_t r = pread(x->file_fd, x->blast_buf + got, avail - got, (off_t)(off + got));
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0) {
            if (r < 0)
                perror("sender: pread");
            else
                fprintf(stderr, "sender: file shrank while sending\n");
            return -1;
        }
        got += (size_t)r;
    }
    memset(x->blast_buf + avail, 0, want - avail);
    return 0;
}

/* Sleep until the monotonic clock reaches t_us (returns at once if past).
 * Uses relative nanosleep() because macOS has no clock_nanosleep(). */
static void sleep_until_us(uint64_t t_us) {
    for (;;) {
        uint64_t now = now_us();
        if (now >= t_us)
            return;
        uint64_t d = t_us - now;
        struct timespec ts = { (time_t)(d / 1000000), (long)(d % 1000000) * 1000 };
        if (nanosleep(&ts, NULL) == 0)
            return;   /* interrupted (EINTR): recompute what is left and sleep again */
    }
}

/*
 * Step 2A/3A-2: send the records in ranges[0..n-1] (all inside the blast
 * starting at m_st, whose records are in blast_buf) as DATA packets, one
 * every x->gap_us microseconds.
 *
 * Each packet carries up to MAX_RECS_PER_PKT records. Records are taken in
 * order, and each run of consecutive records in a packet is one segment, so
 * the first send of a blast (one range) gives one-segment packets of 16
 * records, and a retransmission of scattered gaps packs several short
 * segments into one packet (16 records means at most 16 segments).
 * The ranges must be sorted and non-overlapping, as REC_MISS guarantees.
 */
static int send_ranges(struct xfer *x, uint32_t m_st,
                       const struct rec_range *ranges, uint32_t n) {
    static uint8_t stage[MAX_RECS_PER_PKT * MAX_REC_SIZE];   /* one packet's records */
    struct packet p;
    memset(&p, 0, sizeof p);
    p.type = PKT_DATA;
    p.u.data.rec_size = x->rec_size;
    p.u.data.records = stage;

    struct range_cursor c;
    range_cursor_init(&c, ranges, n);
    uint64_t next = now_us();
    while (range_cursor_next(&c, MAX_RECS_PER_PKT, p.u.data.seg, &p.u.data.nseg) > 0) {
        /* Copy the segments' records next to each other, in segment order. */
        uint8_t *dst = stage;
        for (int i = 0; i < p.u.data.nseg; i++) {
            const struct rec_range *sg = &p.u.data.seg[i];
            size_t len = ((size_t)sg->end_rec - sg->st_rec + 1) * x->rec_size;
            memcpy(dst, x->blast_buf + (size_t)(sg->st_rec - m_st) * x->rec_size, len);
            dst += len;
        }
        if (x->gap_us) {
            sleep_until_us(next);
            next += x->gap_us;
        }
        p.seq = x->seq++;
        if (send_pkt(x->fd, &p, (const struct sockaddr *)&x->dst, x->dstlen) < 0)
            return -1;
        x->data_pkts++;
    }
    return 0;
}

/*
 * Step 2A/3A-2: send IS_BLAST_OVER(m_st, m_fin) and wait for the matching
 * REC_MISS, re-sending IS_BLAST_OVER every BLAST_OVER_RETRY_MS. Ignored:
 *  - a REC_MISS for a different blast (see struct rec_miss in packet.h);
 *  - a REC_MISS answering an IS_BLAST_OVER from an earlier round of this
 *    blast (the receiver echoes the IS_BLAST_OVER's seq, and seqs only grow).
 *    Such a late reply may list records that have arrived since; acting on
 *    it would only resend them for nothing. (An empty late reply would still
 *    be true, as records never go missing again, but it cannot pass this
 *    check anyway.)
 * Copies the answer into *miss. Returns 0, or -1 on error / give-up.
 */
static int end_blast(struct xfer *x, uint32_t m_st, uint32_t m_fin,
                     struct rec_miss *miss) {
    static uint8_t buf[MAX_PKT_SIZE];
    static struct packet in;   /* big (REC_MISS ranges): keep off the stack */
    struct packet over;
    memset(&over, 0, sizeof over);
    over.type = PKT_IS_BLAST_OVER;
    over.u.blast_over = (struct blast_over){m_st, m_fin};

    uint64_t start = now_ms();
    uint32_t round_seq = x->seq;   /* first IS_BLAST_OVER seq of this round */
    int tries = 0;
    while (now_ms() - start < BLAST_OVER_GIVEUP_MS) {
        over.seq = x->seq++;
        if (send_pkt(x->fd, &over, (const struct sockaddr *)&x->dst, x->dstlen) < 0)
            return -1;
        if (++tries > 1)
            printf("sender: no REC_MISS yet, re-sent IS_BLAST_OVER(%u, %u) (try %d)\n",
                   m_st, m_fin, tries);

        uint64_t deadline = now_ms() + BLAST_OVER_RETRY_MS;
        for (;;) {
            uint64_t now = now_ms();
            if (now >= deadline)
                break;
            int r = wait_readable(x->fd, (int)(deadline - now));
            if (r < 0) {
                perror("sender: select");
                return -1;
            }
            if (r == 0)
                break;

            struct sockaddr_storage from;
            socklen_t fromlen;
            int n = recv_pkt(x->fd, buf, sizeof buf, x->rec_size, &in, &from, &fromlen);
            if (n < 0)
                return -1;
            if (n == 0 || !sockaddr_same(&from, &x->dst) || in.type != PKT_REC_MISS)
                continue;   /* malformed, stranger, or e.g. a late FILE_HDR_ACK */
            if (in.u.rec_miss.m_st != m_st || in.u.rec_miss.m_fin != m_fin)
                continue;   /* answer to some other blast */
            if (in.seq < round_seq)
                continue;   /* answer to an earlier round of this blast */
            *miss = in.u.rec_miss;
            return 0;
        }
    }
    fprintf(stderr, "sender: no REC_MISS for blast (%u, %u) after %d s; giving up\n",
            m_st, m_fin, BLAST_OVER_GIVEUP_MS / 1000);
    return -1;
}

/*
 * Step 3A-2: send blast [m_st, m_fin] until the receiver has all of it.
 * Round 0 sends every record; each later round resends only the ranges the
 * last REC_MISS listed, then asks again with IS_BLAST_OVER, until a
 * REC_MISS comes back empty. Returns 0, or -1 on error / give-up.
 */
static int run_blast(struct xfer *x, uint32_t m_st, uint32_t m_fin) {
    static struct rec_miss miss;   /* big: keep off the stack */
    static struct rec_range todo[MAX_MISS_RANGES];
    uint32_t ntodo = 1;
    todo[0] = (struct rec_range){m_st, m_fin};

    if (read_blast(x, m_st, m_fin) < 0)
        return -1;
    for (uint32_t round = 0;; round++) {
        if (send_ranges(x, m_st, todo, ntodo) < 0 || end_blast(x, m_st, m_fin, &miss) < 0)
            return -1;
        if (miss.nranges == 0) {
            printf("sender: REC_MISS empty: blast (%u, %u) complete after %u "
                   "retransmission round(s)\n", m_st, m_fin, round);
            return 0;
        }

        /* de_rec_miss() already checked the ranges are sorted, disjoint and
         * inside [m_st, m_fin], so they are safe to resend from blast_buf. */
        uint64_t count = 0;
        for (uint16_t i = 0; i < miss.nranges; i++) {
            todo[i] = miss.ranges[i];
            count += (uint64_t)todo[i].end_rec - todo[i].st_rec + 1;
        }
        ntodo = miss.nranges;
        x->recs_resent += count;
        x->rounds++;
        printf("sender: round %u: REC_MISS lists %llu record(s) in %u range(s):",
               round + 1, (unsigned long long)count, ntodo);
        for (uint32_t i = 0; i < ntodo && i < 10; i++)
            printf(" (%u,%u)", todo[i].st_rec, todo[i].end_rec);
        printf("%s; resending\n", ntodo > 10 ? " ..." : "");
    }
}

/*
 * Step 4A: tell the receiver the transfer is over. DISCONNECT has no ACK,
 * so send DISCONNECT_COPIES copies DISCONNECT_GAP_MS apart; each goes
 * through the garbler like any other packet. If every copy is lost, the
 * receiver exits on its idle timeout instead (see net.h).
 */
static int send_disconnect(struct xfer *x) {
    struct packet p;
    memset(&p, 0, sizeof p);
    p.type = PKT_DISCONNECT;
    for (int i = 0; i < DISCONNECT_COPIES; i++) {
        if (i > 0)
            nanosleep(&(struct timespec){0, DISCONNECT_GAP_MS * 1000000L}, NULL);
        p.seq = x->seq++;
        if (send_pkt(x->fd, &p, (const struct sockaddr *)&x->dst, x->dstlen) < 0)
            return -1;
    }
    printf("sender: sent %d DISCONNECT copies\n", DISCONNECT_COPIES);
    return 0;
}

int main(int argc, char **argv) {
    long gap_us = DEFAULT_GAP_US;
    double loss = 0.0;
    uint64_t seed = garbler_default_seed();
    int opt;
    while ((opt = getopt(argc, argv, "g:p:s:")) != -1) {
        switch (opt) {
        case 'g': gap_us = strtol(optarg, NULL, 10); break;
        case 'p':
            if (garbler_parse_prob(optarg, &loss) < 0) {
                fprintf(stderr, "-p must be a probability in [0, 1)\n");
                return 1;
            }
            break;
        case 's':
            if (garbler_parse_seed(optarg, &seed) < 0) {
                fprintf(stderr, "-s must be an unsigned integer\n");
                return 1;
            }
            break;
        default:  usage(argv[0]);
        }
    }
    if (argc - optind != 5)
        usage(argv[0]);
    if (gap_us < 0 || gap_us > 1000000) {
        fprintf(stderr, "gap_us must be in [0, 1000000]\n");
        return 1;
    }

    const char *path = argv[optind];
    const char *host = argv[optind + 1];
    const char *port = argv[optind + 2];
    int rec_size = atoi(argv[optind + 3]);
    int m = atoi(argv[optind + 4]);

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
           "rec_size=%d proposed M=%d gap=%ld us\n",
           path, (long long)st.st_size, (unsigned long long)nrecs,
           host, port, rec_size, m, gap_us);
    garbler_init(loss, seed, GARBLER_SALT_SENDER);
    printf("sender: garbler p=%.3f seed=%llu\n", loss, (unsigned long long)seed);

    struct sockaddr_storage dst;
    socklen_t dstlen;
    int fd = udp_socket_for(host, port, &dst, &dstlen);
    if (fd < 0)
        return 1;
    if (set_sockbuf(fd, SO_SNDBUF, SEND_BUF_BYTES) < MAX_PKT_SIZE)
        fprintf(stderr, "sender: warning: send buffer smaller than a packet\n");

    int file_fd = open(path, O_RDONLY);
    if (file_fd < 0) {
        perror(path);
        close(fd);
        return 1;
    }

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
        garbler_print("sender");
        close(file_fd);
        close(fd);
        return 1;
    }
    printf("sender: agreed M=%d\n", agreed_m);

    struct xfer x = {
        .fd = fd, .dst = dst, .dstlen = dstlen, .file_fd = file_fd,
        .file_size = (uint64_t)st.st_size, .rec_size = (uint16_t)rec_size,
        .m = (uint16_t)agreed_m, .nrecs = (uint32_t)nrecs, .seq = hdr.seq + 1,
        .gap_us = (unsigned)gap_us,
    };
    int rc = 0;

    /* Step 4A: blasts start at 0, M, 2M, ... (blast.h); the last one may be
     * short. An empty file has no blasts but still gets a DISCONNECT. */
    uint32_t nblasts = (uint32_t)(((uint64_t)x.nrecs + x.m - 1) / x.m);
    if (nblasts > 0) {
        x.blast_buf = malloc((size_t)x.m * x.rec_size);
        if (!x.blast_buf) {
            perror("sender: malloc");
            rc = 1;
            goto out;
        }
    } else {
        printf("sender: empty file; no blasts to send\n");
    }

    uint64_t t0 = now_ms();
    /* 64-bit: m_st + M must not wrap near UINT32_MAX records. */
    for (uint64_t m_st = 0; m_st < x.nrecs; m_st += x.m) {
        uint32_t m_fin = blast_end((uint32_t)m_st, x.m, x.nrecs);
        if (run_blast(&x, (uint32_t)m_st, m_fin) < 0) {
            rc = 1;
            goto out;
        }
    }
    uint64_t ms = now_ms() - t0;

    /* Transfer time: end of the handshake to the last empty REC_MISS
     * (the DISCONNECT copies below are not counted). */
    printf("sender: done: %llu bytes, %u records in %u blast(s), %llu resent in "
           "%llu round(s), %llu DATA packets, %llu ms",
           (unsigned long long)x.file_size, x.nrecs, nblasts,
           (unsigned long long)x.recs_resent, (unsigned long long)x.rounds,
           (unsigned long long)x.data_pkts, (unsigned long long)ms);
    if (ms > 0)
        printf(", %.2f MB/s", (double)x.file_size / 1e6 / ((double)ms / 1e3));
    printf("\n");

    if (send_disconnect(&x) < 0)
        rc = 1;

out:
    garbler_print("sender");
    free(x.blast_buf);
    close(file_fd);
    close(fd);
    return rc;
}
