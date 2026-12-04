/*
 * sender.c — BLAST sender. Owner: Arsh
 *
 * Usage: sender [-g gap_us] [-D read_us] [-t retry_ms] [-p loss] [-s seed] [-c csv] <file> <host> <port> <rec_size> <M>
 *   -g  microseconds between DATA packets (default DEFAULT_GAP_US, 0 = no pacing)
 *   -D  disk-reader delay per record in microseconds (default 0); makes the
 *       reader slower than the network, so packets carry fewer than 16 records
 *   -t  re-send IS_BLAST_OVER after this many ms without a REC_MISS
 *       (default BLAST_OVER_RETRY_MS, Step 7.1)
 *   -p  garbler: drop each outgoing packet with this probability (default 0)
 *   -s  garbler seed (default: different every run, and printed)
 *   -c  append one CSV line of statistics for this run to this file (Step 6A)
 *
 * Roadmap (see PLAN.md):
 *   0.4  send one "hello" packet to the receiver
 *   1A   FILE_HDR + retransmit with select() until FILE_HDR_ACK   <- done
 *   2A   one blast of DATA + IS_BLAST_OVER                         <- done
 *   3A-1 garbler (-p, -s)                                          <- done
 *   3A-2 REC_MISS handling, retransmission                         <- done
 *   4A   multi-blast loop + DISCONNECT                             <- done
 *   5A   circular buffer + disk-reader thread                      <- done
 *   6A   statistics: counters printed at exit, -c CSV line          <- done
 *
 * Threads (Step 5A): a disk-reader thread fills the record buffer B'
 * (recbuf.h) in file order; the main thread does all the networking and
 * sends whatever records are ready, 1-16 per DATA packet. Only the main
 * thread ever sends or receives packets (the garbler and seq are not
 * thread-safe).
 */
#include "blast.h"
#include "garbler.h"
#include "net.h"
#include "packet.h"
#include "recbuf.h"
#include "stats.h"

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <pthread.h>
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
 * BLAST_OVER_RETRY_MS by default, is in net.h; -t changes it). The give-up clock restarts every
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

/* Step 5A: records the disk reader reads per pread() (1 when -D is set,
 * so the delay is per record and records trickle out one at a time). */
#define READ_CHUNK_RECS       64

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
    uint64_t                data_pkts;   /* DATA packets sent */
    unsigned                gap_us;      /* pacing between DATA packets */
    unsigned                retry_ms;    /* Step 7.1: IS_BLAST_OVER retry (-t) */
    uint64_t                recs_resent; /* Step 3A-2: records sent again */
    uint64_t                rounds;      /* Step 3A-2: retransmission rounds */
    uint64_t                blast_overs; /* Step 6A: IS_BLAST_OVER packets sent */
    uint64_t                bo_timeouts; /* Step 6A: of those, re-sent after no REC_MISS */
    uint64_t                rec_miss;    /* Step 6A: REC_MISS replies acted on */
    uint64_t                disconnects; /* Step 6A: DISCONNECT copies sent */

    /* Step 5A: the record buffer B' and the disk-reader thread. Fields
     * marked (mu) are shared with the reader: hold mu to touch them. */
    struct recbuf           rb;          /* 2 blasts of records */
    pthread_t               reader;
    int                     reader_running;
    pthread_mutex_t         mu;
    pthread_cond_t          ready_cv;    /* reader -> main: more records read */
    pthread_cond_t          space_cv;    /* main -> reader: a blast released, or stop */
    uint32_t                read_upto;   /* (mu) records [0, read_upto) are in rb */
    uint32_t                free_upto;   /* (mu) records [0, free_upto) released */
    int                     stop;        /* (mu) main -> reader: quit */
    int                     read_err;    /* (mu) reader -> main: read failed */
    unsigned                read_delay_us;  /* -D: reader's delay per record */

    /* Step 5A: records per DATA packet on a blast's first send (main only). */
    uint64_t                fresh_pkts;
    uint64_t                fresh_recs;
    uint32_t                fresh_min, fresh_max;
};

static void usage(const char *prog) {
    fprintf(stderr, "usage: %s [-g gap_us] [-D read_us] [-t retry_ms] [-p loss] [-s seed] [-c csv] "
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
                     const struct packet *hdr, int *tries_out) {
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
            *tries_out = tries;
            return m;
        }
    }

    fprintf(stderr, "sender: no FILE_HDR_ACK after %d s (%d tries); giving up\n",
            HANDSHAKE_GIVEUP_MS / 1000, tries);
    *tries_out = tries;
    return -1;
}

/*
 * Step 2A/5A: read records [st, st + n) from the file into their slots in
 * the record buffer (they must be contiguous there: see recbuf_contig()).
 * A partial last record is padded with zeros so every record on the wire
 * is rec_size bytes. Called by the reader thread only.
 */
static int read_records(struct xfer *x, uint32_t st, uint32_t n) {
    uint8_t *dst = recbuf_ptr(&x->rb, st);
    size_t want = (size_t)n * x->rec_size;
    uint64_t off = (uint64_t)st * x->rec_size;
    size_t avail = x->file_size - off < want ? (size_t)(x->file_size - off) : want;

    size_t got = 0;
    while (got < avail) {
        ssize_t r = pread(x->file_fd, dst + got, avail - got, (off_t)(off + got));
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
    memset(dst + avail, 0, want - avail);
    return 0;
}

/*
 * Step 5A: the disk-reader thread. Reads the file in order into the record
 * buffer and publishes read_upto after each chunk. Record r may only go
 * into its slot once the record nslots before it has been released, i.e.
 * once r < free_upto + nslots: a record stays in the buffer until its
 * blast's REC_MISS comes back empty, because a retransmission may need it.
 * With two blasts of slots, the reader fills blast k+1 while blast k is
 * still being retransmitted.
 */
static void *reader_main(void *arg) {
    struct xfer *x = arg;
    uint32_t r = 0;
    while (r < x->nrecs) {
        pthread_mutex_lock(&x->mu);
        while (!x->stop && (uint64_t)r >= (uint64_t)x->free_upto + x->rb.nslots)
            pthread_cond_wait(&x->space_cv, &x->mu);
        int stop = x->stop;
        uint64_t limit = (uint64_t)x->free_upto + x->rb.nslots;   /* 64-bit: no wrap */
        pthread_mutex_unlock(&x->mu);
        if (stop)
            break;

        uint64_t n = x->read_delay_us ? 1 : READ_CHUNK_RECS;
        if (n > limit - r)
            n = limit - r;
        if (n > x->nrecs - r)
            n = x->nrecs - r;
        n = recbuf_contig(&x->rb, r, (uint32_t)n);

        if (read_records(x, r, (uint32_t)n) < 0) {
            pthread_mutex_lock(&x->mu);
            x->read_err = 1;
            pthread_cond_signal(&x->ready_cv);
            pthread_mutex_unlock(&x->mu);
            return NULL;
        }
        if (x->read_delay_us) {
            uint64_t d = (uint64_t)x->read_delay_us * n;
            nanosleep(&(struct timespec){(time_t)(d / 1000000), (long)(d % 1000000) * 1000}, NULL);
        }

        r += (uint32_t)n;
        pthread_mutex_lock(&x->mu);
        x->read_upto = r;
        pthread_cond_signal(&x->ready_cv);
        pthread_mutex_unlock(&x->mu);
    }
    return NULL;
}

/* Step 5A: start / stop the reader thread. */
static int start_reader(struct xfer *x) {
    if (pthread_mutex_init(&x->mu, NULL) || pthread_cond_init(&x->ready_cv, NULL) ||
        pthread_cond_init(&x->space_cv, NULL)) {
        fprintf(stderr, "sender: cannot create mutex/condition variables\n");
        return -1;
    }
    int err = pthread_create(&x->reader, NULL, reader_main, x);
    if (err) {
        fprintf(stderr, "sender: pthread_create: %s\n", strerror(err));
        return -1;
    }
    x->reader_running = 1;
    return 0;
}

static void stop_reader(struct xfer *x) {
    if (!x->reader_running)
        return;
    pthread_mutex_lock(&x->mu);
    x->stop = 1;
    pthread_cond_broadcast(&x->space_cv);
    pthread_mutex_unlock(&x->mu);
    pthread_join(x->reader, NULL);
    x->reader_running = 0;
}

/* Step 5A: blast [m_st, m_fin] got an empty REC_MISS: its slots are free. */
static void release_blast(struct xfer *x, uint32_t m_fin) {
    pthread_mutex_lock(&x->mu);
    x->free_upto = m_fin + 1;
    pthread_cond_signal(&x->space_cv);
    pthread_mutex_unlock(&x->mu);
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
 * Step 3A-2: resend the records in ranges[0..n-1] (all inside one blast,
 * whose records are all in the record buffer by now) as DATA packets, one
 * every x->gap_us microseconds.
 *
 * Each packet carries up to MAX_RECS_PER_PKT records. Records are taken in
 * order, and each run of consecutive records in a packet is one segment, so
 * a retransmission of scattered gaps packs several short segments into one
 * packet (16 records means at most 16 segments). The ranges must be sorted
 * and non-overlapping, as REC_MISS guarantees. A blast is one contiguous
 * block of the buffer (recbuf.h), so each segment is too.
 */
static int send_ranges(struct xfer *x, const struct rec_range *ranges, uint32_t n) {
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
            memcpy(dst, recbuf_ptr(&x->rb, sg->st_rec), len);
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
 * Step 2A/5A: first send of blast [m_st, m_fin]. On the pacing schedule,
 * each DATA packet takes the records the reader has made ready but not yet
 * sent: up to MAX_RECS_PER_PKT, but as few as 1 if that is all the reader
 * has (the PDF's Figure 2). Waits only when no record is ready. The ready
 * records are consecutive, so each packet is one segment.
 */
static int send_fresh(struct xfer *x, uint32_t m_st, uint32_t m_fin) {
    static uint8_t stage[MAX_RECS_PER_PKT * MAX_REC_SIZE];
    struct packet p;
    memset(&p, 0, sizeof p);
    p.type = PKT_DATA;
    p.u.data.rec_size = x->rec_size;
    p.u.data.records = stage;
    p.u.data.nseg = 1;

    uint64_t next = now_us();
    for (uint64_t r = m_st; r <= m_fin;) {
        if (x->gap_us) {
            sleep_until_us(next);
            next += x->gap_us;
        }

        pthread_mutex_lock(&x->mu);
        int waited = 0;
        while (!x->read_err && x->read_upto <= r) {
            pthread_cond_wait(&x->ready_cv, &x->mu);
            waited = 1;
        }
        int err = x->read_err;
        uint64_t avail = x->read_upto > r ? x->read_upto - r : 0;
        pthread_mutex_unlock(&x->mu);
        if (err)
            return -1;
        /* After waiting on the reader, do not burst to catch up with the
         * schedule: that could overflow the receiver's socket buffer. */
        if (waited && next < now_us())
            next = now_us();

        uint32_t k = MAX_RECS_PER_PKT;
        if (avail < k)
            k = (uint32_t)avail;
        if (m_fin - r + 1 < k)
            k = (uint32_t)(m_fin - r + 1);
        p.u.data.seg[0] = (struct rec_range){(uint32_t)r, (uint32_t)(r + k - 1)};
        memcpy(stage, recbuf_ptr(&x->rb, (uint32_t)r), (size_t)k * x->rec_size);
        p.seq = x->seq++;
        if (send_pkt(x->fd, &p, (const struct sockaddr *)&x->dst, x->dstlen) < 0)
            return -1;
        x->data_pkts++;
        x->fresh_pkts++;
        x->fresh_recs += k;
        if (x->fresh_pkts == 1 || k < x->fresh_min)
            x->fresh_min = k;
        if (k > x->fresh_max)
            x->fresh_max = k;
        r += k;
    }
    return 0;
}

/*
 * Step 2A/3A-2: send IS_BLAST_OVER(m_st, m_fin) and wait for the matching
 * REC_MISS, re-sending IS_BLAST_OVER every x->retry_ms (-t). Ignored:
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
        x->blast_overs++;
        if (++tries > 1) {
            x->bo_timeouts++;
            printf("sender: no REC_MISS yet, re-sent IS_BLAST_OVER(%u, %u) (try %d)\n",
                   m_st, m_fin, tries);
        }

        uint64_t deadline = now_ms() + x->retry_ms;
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
            x->rec_miss++;
            return 0;
        }
    }
    fprintf(stderr, "sender: no REC_MISS for blast (%u, %u) after %d s; giving up\n",
            m_st, m_fin, BLAST_OVER_GIVEUP_MS / 1000);
    return -1;
}

/*
 * Step 3A-2: send blast [m_st, m_fin] until the receiver has all of it.
 * Round 0 sends every record as the reader makes it ready (send_fresh);
 * each later round resends only the ranges the last REC_MISS listed, then
 * asks again with IS_BLAST_OVER, until a REC_MISS comes back empty. Then
 * the blast's slots are released to the reader (Step 5A).
 * Returns 0, or -1 on error / give-up.
 */
static int run_blast(struct xfer *x, uint32_t m_st, uint32_t m_fin) {
    static struct rec_miss miss;   /* big: keep off the stack */
    static struct rec_range todo[MAX_MISS_RANGES];
    uint32_t ntodo = 0;

    for (uint32_t round = 0;; round++) {
        int r = round == 0 ? send_fresh(x, m_st, m_fin) : send_ranges(x, todo, ntodo);
        if (r < 0 || end_blast(x, m_st, m_fin, &miss) < 0)
            return -1;
        if (miss.nranges == 0) {
            printf("sender: REC_MISS empty: blast (%u, %u) complete after %u "
                   "retransmission round(s)\n", m_st, m_fin, round);
            release_blast(x, m_fin);
            return 0;
        }

        /* de_rec_miss() already checked the ranges are sorted, disjoint and
         * inside [m_st, m_fin], so they are safe to resend from the buffer. */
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
        x->disconnects++;
    }
    printf("sender: sent %d DISCONNECT copies\n", DISCONNECT_COPIES);
    return 0;
}

/* Step 6A: the CSV columns, in the order write_csv() prints them. */
#define SENDER_CSV_HEADER \
    "unix_time,file,file_bytes,rec_size,M,p,seed,gap_us,read_us,timeout_ms,records,blasts," \
    "pkts_sent,pkts_dropped,data_pkts,blast_overs,blast_over_timeouts,rec_miss," \
    "disconnects,recs_resent,rounds,handshake_tries,handshake_ms,transfer_ms," \
    "throughput_MBps,ok"

/* What main() measured around the transfer, for print_stats()/write_csv(). */
struct run {
    const char *name;            /* file name sent */
    double      loss;
    uint64_t    seed;
    unsigned    nblasts;
    int         hs_tries;
    uint64_t    hs_us;           /* first FILE_HDR to FILE_HDR_ACK */
    uint64_t    xfer_us;         /* end of handshake to last empty REC_MISS */
    int         ok;              /* every blast confirmed complete; if not,
                                    throughput is reported as 0, like the
                                    receiver does for an incomplete file */
};

/* Step 6A: the counters, printed when the sender exits. */
static void print_stats(const struct xfer *x, const struct run *r) {
    struct garbler_stats g = garbler_stats();
    printf("sender: stats: %llu packets sent (%llu dropped by garbler), "
           "%llu DATA, %llu IS_BLAST_OVER (%llu after a timeout), %llu REC_MISS "
           "received, %llu DISCONNECT\n",
           (unsigned long long)g.packets, (unsigned long long)g.dropped,
           (unsigned long long)x->data_pkts, (unsigned long long)x->blast_overs,
           (unsigned long long)x->bo_timeouts, (unsigned long long)x->rec_miss,
           (unsigned long long)x->disconnects);
    printf("sender: stats: %llu of %u records retransmitted in %llu round(s), "
           "handshake %d tr%s / %.1f ms, transfer %.1f ms, %.2f MB/s%s\n",
           (unsigned long long)x->recs_resent, x->nrecs, (unsigned long long)x->rounds,
           r->hs_tries, r->hs_tries == 1 ? "y" : "ies", (double)r->hs_us / 1e3,
           (double)r->xfer_us / 1e3, r->ok ? mbps(x->file_size, r->xfer_us) : 0.0,
           r->ok ? "" : " [FAILED]");
}

/* Step 6A: append this run's line to the -c file. */
static int write_csv(const char *path, const struct xfer *x, const struct run *r) {
    struct garbler_stats g = garbler_stats();
    char qname[2 * MAX_FILENAME_LEN + 3];
    return csv_append(path, SENDER_CSV_HEADER,
        "%lld,%s,%llu,%u,%u,%.4f,%llu,%u,%u,%u,%u,%u,"
        "%llu,%llu,%llu,%llu,%llu,%llu,"
        "%llu,%llu,%llu,%d,%.3f,%.3f,"
        "%.4f,%d",
        (long long)time(NULL), csv_quote(r->name, qname, sizeof qname),
        (unsigned long long)x->file_size, x->rec_size, x->m, r->loss,
        (unsigned long long)r->seed, x->gap_us, x->read_delay_us, x->retry_ms,
        x->nrecs, r->nblasts,
        (unsigned long long)g.packets, (unsigned long long)g.dropped,
        (unsigned long long)x->data_pkts, (unsigned long long)x->blast_overs,
        (unsigned long long)x->bo_timeouts, (unsigned long long)x->rec_miss,
        (unsigned long long)x->disconnects, (unsigned long long)x->recs_resent,
        (unsigned long long)x->rounds, r->hs_tries, (double)r->hs_us / 1e3,
        (double)r->xfer_us / 1e3, r->ok ? mbps(x->file_size, r->xfer_us) : 0.0, r->ok);
}

int main(int argc, char **argv) {
    long gap_us = DEFAULT_GAP_US;
    long read_us = 0;
    long retry_ms = BLAST_OVER_RETRY_MS;
    double loss = 0.0;
    uint64_t seed = garbler_default_seed();
    const char *csv_path = NULL;
    int opt;
    while ((opt = getopt(argc, argv, "g:D:t:p:s:c:")) != -1) {
        switch (opt) {
        case 'c': csv_path = optarg; break;
        case 'g': gap_us = strtol(optarg, NULL, 10); break;
        case 'D': read_us = strtol(optarg, NULL, 10); break;
        case 't': retry_ms = strtol(optarg, NULL, 10); break;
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
    if (read_us < 0 || read_us > 1000000) {
        fprintf(stderr, "read_us must be in [0, 1000000]\n");
        return 1;
    }
    if (retry_ms < 1 || retry_ms > RETRY_MS_MAX) {
        fprintf(stderr, "retry_ms must be in [1, %d]\n", RETRY_MS_MAX);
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
           "rec_size=%d proposed M=%d gap=%ld us retry=%ld ms\n",
           path, (long long)st.st_size, (unsigned long long)nrecs,
           host, port, rec_size, m, gap_us, retry_ms);
    garbler_init(loss, seed, GARBLER_SALT_SENDER);
    printf("sender: garbler p=%.3f seed=%llu\n", loss, (unsigned long long)seed);

    struct sockaddr_storage dst;
    socklen_t dstlen = 0;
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

    struct run run = { .name = name, .loss = loss, .seed = seed };
    uint64_t hs0 = now_us();
    int agreed_m = handshake(fd, &dst, dstlen, &hdr, &run.hs_tries);
    run.hs_us = now_us() - hs0;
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
        .gap_us = (unsigned)gap_us, .read_delay_us = (unsigned)read_us,
        .retry_ms = (unsigned)retry_ms,
    };
    int rc = 0;

    /* Step 4A: blasts start at 0, M, 2M, ... (blast.h); the last one may be
     * short. An empty file has no blasts but still gets a DISCONNECT. */
    uint32_t nblasts = (uint32_t)(((uint64_t)x.nrecs + x.m - 1) / x.m);
    run.nblasts = nblasts;
    uint64_t t0 = now_us();
    if (nblasts > 0) {
        /* Step 5A: the record buffer, and the reader thread that fills it. */
        if (recbuf_init(&x.rb, x.m, x.rec_size) < 0) {
            perror("sender: record buffer");
            rc = 1;
            goto out;
        }
        if (start_reader(&x) < 0) {
            rc = 1;
            goto out;
        }
    } else {
        printf("sender: empty file; no blasts to send\n");
    }

    /* 64-bit: m_st + M must not wrap near UINT32_MAX records. */
    for (uint64_t m_st = 0; m_st < x.nrecs; m_st += x.m) {
        uint32_t m_fin = blast_end((uint32_t)m_st, x.m, x.nrecs);
        if (run_blast(&x, (uint32_t)m_st, m_fin) < 0) {
            rc = 1;
            goto out;
        }
    }
    /* Transfer time: end of the handshake to the last empty REC_MISS
     * (the DISCONNECT copies below are not counted). */
    run.xfer_us = now_us() - t0;
    run.ok = 1;
    uint64_t ms = run.xfer_us / 1000;
    printf("sender: done: %llu bytes, %u records in %u blast(s), %llu resent in "
           "%llu round(s), %llu DATA packets, %llu ms",
           (unsigned long long)x.file_size, x.nrecs, nblasts,
           (unsigned long long)x.recs_resent, (unsigned long long)x.rounds,
           (unsigned long long)x.data_pkts, (unsigned long long)ms);
    if (run.xfer_us > 0)
        printf(", %.2f MB/s", mbps(x.file_size, run.xfer_us));
    printf("\n");
    if (x.fresh_pkts)
        printf("sender: first sends: %llu DATA packets carrying %u-%u records "
               "(avg %.1f)%s\n", (unsigned long long)x.fresh_pkts, x.fresh_min,
               x.fresh_max, (double)x.fresh_recs / (double)x.fresh_pkts,
               x.read_delay_us ? " [reader slowed by -D]" : "");

    if (send_disconnect(&x) < 0)
        rc = 1;

out:
    if (!run.ok)
        run.xfer_us = now_us() - t0;   /* time until it failed */
    garbler_print("sender");
    print_stats(&x, &run);
    if (csv_path && write_csv(csv_path, &x, &run) < 0)
        rc = 1;
    stop_reader(&x);
    recbuf_free(&x.rb);
    close(file_fd);
    close(fd);
    return rc;
}
