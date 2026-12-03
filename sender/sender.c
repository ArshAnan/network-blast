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
 *   3A-2 REC_MISS handling, retransmission
 *   4A   multi-blast loop + DISCONNECT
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

/* Step 2A: how long to wait for REC_MISS before re-sending IS_BLAST_OVER,
 * and when to give up. (3A-2 builds the full retransmission loop on this.) */
#define BLAST_OVER_RETRY_MS   500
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
 * Step 2A: send records [m_st, m_fin] (already in blast_buf) as DATA
 * packets of up to MAX_RECS_PER_PKT records each, one segment per packet,
 * one packet every x->gap_us microseconds.
 */
static int send_blast(struct xfer *x, uint32_t m_st, uint32_t m_fin) {
    struct packet p;
    memset(&p, 0, sizeof p);
    p.type = PKT_DATA;
    p.u.data.rec_size = x->rec_size;
    p.u.data.nseg = 1;

    uint64_t next = now_us();
    /* 64-bit loop variable: st + MAX_RECS_PER_PKT must not wrap. */
    for (uint64_t st = m_st; st <= m_fin; st += MAX_RECS_PER_PKT) {
        if (x->gap_us) {
            sleep_until_us(next);
            next += x->gap_us;
        }
        uint64_t end = st + MAX_RECS_PER_PKT - 1;
        if (end > m_fin)
            end = m_fin;
        p.seq = x->seq++;
        p.u.data.seg[0] = (struct rec_range){(uint32_t)st, (uint32_t)end};
        p.u.data.records = x->blast_buf + (size_t)(st - m_st) * x->rec_size;
        if (send_pkt(x->fd, &p, (const struct sockaddr *)&x->dst, x->dstlen) < 0)
            return -1;
        x->data_pkts++;
    }
    return 0;
}

/*
 * Step 2A: send IS_BLAST_OVER(m_st, m_fin) and wait for the matching
 * REC_MISS, re-sending IS_BLAST_OVER every BLAST_OVER_RETRY_MS. A REC_MISS
 * for a different blast is ignored (see struct rec_miss in packet.h).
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
            *miss = in.u.rec_miss;
            return 0;
        }
    }
    fprintf(stderr, "sender: no REC_MISS for blast (%u, %u) after %d s; giving up\n",
            m_st, m_fin, BLAST_OVER_GIVEUP_MS / 1000);
    return -1;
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

    if (x.nrecs == 0) {
        printf("sender: empty file; nothing to send\n");
        goto out;
    }

    x.blast_buf = malloc((size_t)x.m * x.rec_size);
    if (!x.blast_buf) {
        perror("sender: malloc");
        rc = 1;
        goto out;
    }

    /* Step 2A: one blast, starting at record 0.
     * TODO(Arsh, 4A): loop m_st = 0, M, 2M, ... until the whole file is sent. */
    uint32_t m_st = 0;
    uint32_t m_fin = blast_end(m_st, x.m, x.nrecs);
    if (m_fin + 1 < x.nrecs)
        printf("sender: file has %u records but one blast is %u; sending only "
               "the first blast (Step 4A sends the rest)\n", x.nrecs, x.m);

    static struct rec_miss miss;
    uint64_t t0 = now_ms();
    if (read_blast(&x, m_st, m_fin) < 0 || send_blast(&x, m_st, m_fin) < 0 ||
        end_blast(&x, m_st, m_fin, &miss) < 0) {
        rc = 1;
        goto out;
    }
    printf("sender: blast (%u, %u): %u records in %llu DATA packets, %llu ms\n",
           m_st, m_fin, m_fin - m_st + 1, (unsigned long long)x.data_pkts,
           (unsigned long long)(now_ms() - t0));

    if (miss.nranges == 0) {
        printf("sender: REC_MISS empty: blast complete\n");
    } else {
        /* TODO(Arsh, 3A-2): resend the missing ranges and ask again. */
        printf("sender: REC_MISS lists %u missing range(s):", miss.nranges);
        for (uint16_t i = 0; i < miss.nranges; i++)
            printf(" (%u,%u)", miss.ranges[i].st_rec, miss.ranges[i].end_rec);
        printf("\nsender: retransmission is not implemented yet (Step 3A-2)\n");
        rc = 1;
    }

out:
    garbler_print("sender");
    free(x.blast_buf);
    close(file_fd);
    close(fd);
    return rc;
}
