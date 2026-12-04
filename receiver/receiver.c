/*
 * receiver.c — BLAST receiver. Owner: Kritan
 *
 * Usage: receiver [-v] [-m max_M] [-d out_dir] [-t retry_ms] [-p loss] [-s seed] [-W write_us] [-c csv] <port>
 *   -m  largest blast this receiver accepts (default M_MAX); the agreed M
 *       is min(sender's proposed M, max_M)
 *   -d  directory to write the received file into (default ".")
 *   -t  the sender's IS_BLAST_OVER retry in ms; the receiver lingers 2x this
 *       after DISCONNECT (default BLAST_OVER_RETRY_MS, so LINGER_MS; Step 7.1)
 *   -p  garbler: drop each outgoing packet with this probability (default 0)
 *   -s  garbler seed (default: different every run, and printed)
 *   -v  print every missing range in each REC_MISS (default: the first few)
 *   -W  writer delay per disk write in microseconds (default 0); makes the
 *       writer thread slower than the network, to test the buffer filling up
 *   -c  append one CSV line of statistics for this run to this file (Step 6K)
 *
 * Serves one transfer, then exits: 0 if every record of the file arrived
 * and was written to disk, 1 otherwise (Steps 4K, 5K). It exits after lingering 2 x retry_ms past the first
 * DISCONNECT, or, if no DISCONNECT ever arrives, after IDLE_TIMEOUT_MS of
 * silence (see net.h).
 *
 * Roadmap (see PLAN.md):
 *   0.4  recvfrom() one packet and print its decoded fields
 *   1K   FILE_HDR -> create file, agree on M, FILE_HDR_ACK   <- done
 *   2K   DATA -> pwrite records, per-blast bitmap                <- done
 *   3K   IS_BLAST_OVER -> REC_MISS ranges                        <- done
 *   4K   multi-blast, DISCONNECT + linger                        <- done
 *   5K   circular buffer + writer thread                         <- done
 *   6K   statistics: counters printed at exit, -c CSV line      <- done
 *
 * Threads (Step 5K): the main thread does all the networking and puts each
 * new record into the record buffer B' (recbuf.h); a writer thread flushes
 * runs of consecutive records from B' to disk in file order. Only the main
 * thread ever sends or receives packets.
 */
#include "blast.h"
#include "garbler.h"
#include "net.h"
#include "packet.h"
#include "recbuf.h"
#include "stats.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

/* Step 2K: a blast arrives as a burst of back-to-back packets. If the
 * socket's receive buffer is too small the kernel drops what does not fit
 * before we can read it, so ask for a big one. The send buffer must hold
 * one REC_MISS (macOS caps a datagram at the send buffer, 9 KB by default). */
#define RECV_BUF_BYTES (8 << 20)
#define SEND_BUF_BYTES (1 << 20)

/* One transfer in progress. */
struct session {
    struct sockaddr_storage peer;
    socklen_t               peerlen;
    struct file_hdr         hdr;       /* FILE_HDR as received */
    uint32_t                hdr_seq;   /* echoed in FILE_HDR_ACK */
    uint16_t                agreed_m;
    int                     out_fd;
    char                    out_path[PATH_MAX];
    uint32_t                nrecs;     /* records in the file */
    struct bitmap           bm;        /* Step 2K: records received in the current blast */
    uint64_t                recs_done; /* Step 4K: records of the blasts before bm's */
    uint64_t                recs_dup;  /* already had it (this or an earlier blast): not stored again */
    uint64_t                recs_bad;  /* record number past end of file */

    /* Step 6K: counters and times (main thread only). */
    uint64_t                recs_new;      /* records stored (first copy) */
    uint64_t                data_pkts;     /* DATA packets received */
    uint64_t                blast_overs;   /* IS_BLAST_OVER received */
    uint64_t                rec_miss;      /* REC_MISS sent (empty or not) */
    uint64_t                rec_miss_empty;/* of those, empty */
    uint64_t                hdr_dups;      /* duplicate FILE_HDRs re-ACKed */
    uint64_t                t_start_us;    /* first packet after the handshake (0 = not yet) */
    uint64_t                t_done_us;     /* last missing record stored (0 = not yet) */

    /* Step 5K: the record buffer B' and the writer thread. Fields marked
     * (mu) are shared with the writer: hold mu to touch them. */
    struct recbuf           rb;        /* 2 blasts of records */
    pthread_t               writer;
    int                     writer_running;
    pthread_mutex_t         mu;
    pthread_cond_t          data_cv;   /* main -> writer: records stored, or stop */
    pthread_cond_t          space_cv;  /* writer -> main: slots flushed, or error */
    uint32_t                flushed;   /* (mu) records [0, flushed) are on disk */
    int                     stop;      /* (mu) main -> writer: flush what you can, then quit */
    int                     write_err; /* (mu) writer -> main: pwrite failed */
    unsigned                write_delay_us;  /* -W */
    uint64_t                space_waits;     /* times main waited for a free slot */
};

static void *writer_main(void *arg);

static void usage(const char *prog) {
    fprintf(stderr, "usage: %s [-v] [-m max_M] [-d out_dir] [-t retry_ms] [-p loss] [-s seed] "
            "[-W write_us] [-c csv] <port>\n", prog);
    exit(1);
}

/* Print every decoded field of a packet on one line (debug aid from 0.4). */
static void print_packet(const char *what, const struct packet *p) {
    printf("receiver: %s %s seq=%u", what, pkt_type_name(p->type), p->seq);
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
        break;
    default:
        break;
    }
    printf("\n");
}

/*
 * The filename comes off the network, so make sure it cannot escape
 * out_dir: no '/', and not "." or "..".
 */
static int filename_safe(const char *name) {
    return name[0] != '\0' && strchr(name, '/') == NULL &&
           strcmp(name, ".") != 0 && strcmp(name, "..") != 0;
}

/* Same transfer as the one we already ACKed (a re-sent FILE_HDR)? */
static int same_file_hdr(const struct session *s, const struct packet *p,
                         const struct sockaddr_storage *from) {
    const struct file_hdr *a = &s->hdr, *b = &p->u.file_hdr;
    return sockaddr_same(&s->peer, from) && p->seq == s->hdr_seq &&
           a->file_size == b->file_size && a->rec_size == b->rec_size &&
           a->proposed_m == b->proposed_m && strcmp(a->filename, b->filename) == 0;
}

static int send_file_hdr_ack(int fd, const struct session *s) {
    struct packet ack;
    memset(&ack, 0, sizeof ack);
    ack.type = PKT_FILE_HDR_ACK;
    ack.seq = s->hdr_seq;
    ack.u.file_hdr_ack.agreed_m = s->agreed_m;
    return send_pkt(fd, &ack, (const struct sockaddr *)&s->peer, s->peerlen);
}

/*
 * Step 1K: start a session from a FILE_HDR. Creates the output file at
 * its full size and picks the agreed M. Returns 0 on success, 1 if the
 * FILE_HDR should just be ignored, -1 on a fatal error.
 */
static int start_session(struct session *s, const struct packet *p,
                         const struct sockaddr_storage *from, socklen_t fromlen,
                         const char *out_dir, uint16_t max_m, unsigned write_us) {
    const struct file_hdr *h = &p->u.file_hdr;

    if (!filename_safe(h->filename)) {
        fprintf(stderr, "receiver: unsafe filename \"%s\"; ignoring FILE_HDR\n",
                h->filename);
        return 1;
    }

    memset(s, 0, sizeof *s);
    s->peer = *from;
    s->peerlen = fromlen;
    s->hdr = *h;
    s->hdr_seq = p->seq;
    s->agreed_m = h->proposed_m < max_m ? h->proposed_m : max_m;

    int len = snprintf(s->out_path, sizeof s->out_path, "%s/%s", out_dir, h->filename);
    if (len < 0 || (size_t)len >= sizeof s->out_path) {
        fprintf(stderr, "receiver: output path too long\n");
        return -1;
    }

    /* Create (or overwrite) the file and size it now, so later steps can
     * pwrite() records at any offset in any order. */
    s->out_fd = open(s->out_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (s->out_fd < 0) {
        perror(s->out_path);
        return -1;
    }
    if (ftruncate(s->out_fd, (off_t)h->file_size) < 0) {
        perror("receiver: ftruncate");
        close(s->out_fd);
        return -1;
    }

    /* Step 2K: one bit per record of a blast; start on blast 0. */
    s->nrecs = file_nrecs(h->file_size, h->rec_size);
    if (bitmap_init(&s->bm, s->agreed_m) < 0) {
        perror("receiver: bitmap");
        close(s->out_fd);
        return -1;
    }
    if (s->nrecs > 0)
        bitmap_reset(&s->bm, 0, blast_end(0, s->agreed_m, s->nrecs));

    /* Step 5K: the record buffer and the writer thread that empties it. */
    s->write_delay_us = write_us;
    if (recbuf_init(&s->rb, s->agreed_m, h->rec_size) < 0) {
        perror("receiver: record buffer");
        close(s->out_fd);
        return -1;
    }
    if (pthread_mutex_init(&s->mu, NULL) || pthread_cond_init(&s->data_cv, NULL) ||
        pthread_cond_init(&s->space_cv, NULL)) {
        fprintf(stderr, "receiver: cannot create mutex/condition variables\n");
        close(s->out_fd);
        return -1;
    }
    int err = pthread_create(&s->writer, NULL, writer_main, s);
    if (err) {
        fprintf(stderr, "receiver: pthread_create: %s\n", strerror(err));
        close(s->out_fd);
        return -1;
    }
    s->writer_running = 1;
    return 0;
}

/*
 * Step 4K: move the bitmap forward to the blast starting at m_st, banking
 * how many records the blast we leave had. The sender only starts a blast
 * after an empty REC_MISS for the previous one, so the blast we leave is
 * complete; if it ever were not (or a whole blast were skipped), recs_done
 * would come up short and all_received() would say so at the end.
 * Returns 0, or -1 if the blast does not fit the bitmap.
 */
static int move_blast(struct session *s, uint32_t m_st) {
    s->recs_done += s->bm.count;
    return bitmap_reset(&s->bm, m_st, blast_end(m_st, s->agreed_m, s->nrecs));
}

/* Step 4K: every record of the file has arrived (it may not all be on
 * disk yet: see finish_writer()). */
static int all_received(const struct session *s) {
    return s->recs_done + s->bm.count == s->nrecs;
}

static void end_session(struct session *s) {
    bitmap_free(&s->bm);
    recbuf_free(&s->rb);
    close(s->out_fd);
}

/* pwrite all of buf, retrying short writes. */
static int pwrite_full(int fd, const uint8_t *buf, size_t len, off_t off) {
    while (len > 0) {
        ssize_t w = pwrite(fd, buf, len, off);
        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0) {
            perror("receiver: pwrite");
            return -1;
        }
        buf += w;
        len -= (size_t)w;
        off += w;
    }
    return 0;
}

/*
 * Step 5K: the writer thread. Writes the run of consecutive records the
 * buffer holds starting at `flushed`, in one pwrite(), then empties their
 * slots and wakes the main thread, which may be waiting for one of them.
 * At a gap (a record not received yet) it waits for the main thread. The
 * run never crosses the end of the slot array, so it is one block of
 * memory; a partial last record is written at its real length.
 *
 * On stop it flushes whatever consecutive records it can and returns, so
 * a complete transfer ends with everything on disk. The bytes are written
 * without the lock: the slots stay full until afterwards, and the main
 * thread never writes into a full slot.
 */
static void *writer_main(void *arg) {
    struct session *s = arg;
    const uint16_t rs = s->hdr.rec_size;

    pthread_mutex_lock(&s->mu);
    while (s->flushed < s->nrecs) {
        uint32_t st = s->flushed;
        uint32_t n = recbuf_run(&s->rb, st, s->nrecs - st);
        if (n == 0) {
            if (s->stop)
                break;
            pthread_cond_wait(&s->data_cv, &s->mu);
            continue;
        }
        pthread_mutex_unlock(&s->mu);

        uint64_t off = (uint64_t)st * rs;
        uint64_t end = (uint64_t)(st + n) * rs;
        if (end > s->hdr.file_size)
            end = s->hdr.file_size;   /* partial last record */
        int rc = pwrite_full(s->out_fd, recbuf_ptr(&s->rb, st), (size_t)(end - off), (off_t)off);
        if (s->write_delay_us)
            nanosleep(&(struct timespec){(time_t)(s->write_delay_us / 1000000),
                                         (long)(s->write_delay_us % 1000000) * 1000}, NULL);

        pthread_mutex_lock(&s->mu);
        if (rc < 0) {
            s->write_err = 1;
            pthread_cond_broadcast(&s->space_cv);
            break;
        }
        for (uint32_t i = 0; i < n; i++)
            recbuf_empty(&s->rb, st + i);
        s->flushed = st + n;
        pthread_cond_broadcast(&s->space_cv);
    }
    pthread_mutex_unlock(&s->mu);
    return NULL;
}

/* Step 5K: tell the writer to finish (flush what it can) and wait for it.
 * Returns 1 if every record is on disk. */
static int finish_writer(struct session *s) {
    if (s->writer_running) {
        pthread_mutex_lock(&s->mu);
        s->stop = 1;
        pthread_cond_signal(&s->data_cv);
        pthread_mutex_unlock(&s->mu);
        pthread_join(s->writer, NULL);
        s->writer_running = 0;
    }
    return s->flushed == s->nrecs && !s->write_err;
}

/* Step 5K: has the writer hit a disk error? */
static int writer_failed(struct session *s) {
    pthread_mutex_lock(&s->mu);
    int e = s->write_err;
    pthread_mutex_unlock(&s->mu);
    return e;
}

/*
 * Step 2K/5K: store every new record of a DATA packet in its slot of the
 * record buffer and mark it in the current blast's bitmap; the writer
 * thread puts it on disk at rec_no * rec_size. The order records arrive
 * in does not matter.
 *
 * If a record's slot still holds an unflushed record from two blasts back,
 * wait for the writer to flush it. That cannot hang: every record before
 * the current blast has arrived (recs_done == bm.m_st, checked first), so
 * the writer can always get past the old record. With two blasts of slots
 * the wait is rare: the writer is never more than one blast behind.
 *
 * Which blast is "current" comes from the record numbers: blasts are
 * aligned to M (see blast.h), so a record from a later blast means the
 * sender has moved on, and the bitmap moves with it (move_blast(); an
 * IS_BLAST_OVER for a later blast moves it too, see handle_blast_over()).
 *
 * A record from an earlier blast is a late duplicate: that blast was
 * complete before the bitmap left it, so it is counted, not written again.
 * Returns 0, or -1 on a disk error or an impossible state.
 */
static int handle_data(struct session *s, const struct data_pkt *d) {
    const uint16_t rs = s->hdr.rec_size;
    const uint8_t *rec = d->records;
    int stored = 0, rc = 0;

    pthread_mutex_lock(&s->mu);
    for (int i = 0; i < d->nseg && rc == 0; i++) {
        /* 64-bit loop variable: end_rec may be UINT32_MAX. */
        for (uint64_t r = d->seg[i].st_rec; r <= d->seg[i].end_rec; r++, rec += rs) {
            uint32_t rn = (uint32_t)r;
            if (rn >= s->nrecs) {
                s->recs_bad++;
                continue;
            }

            uint32_t b_st = blast_start(rn, s->agreed_m);
            if (b_st > s->bm.m_st && move_blast(s, b_st) < 0) {
                fprintf(stderr, "receiver: blast at %u does not fit the bitmap\n", b_st);
                rc = -1;
                break;
            }

            if (b_st < s->bm.m_st || bitmap_test(&s->bm, rn)) {
                s->recs_dup++;
                continue;
            }

            if (recbuf_busy(&s->rb, rn)) {
                if (s->recs_done != s->bm.m_st) {
                    fprintf(stderr, "receiver: records before blast %u are missing; "
                            "cannot reuse their slots\n", s->bm.m_st);
                    rc = -1;
                    break;
                }
                s->space_waits++;
                if (stored)
                    pthread_cond_signal(&s->data_cv);   /* let the writer see what we stored */
                while (recbuf_busy(&s->rb, rn) && !s->write_err)
                    pthread_cond_wait(&s->space_cv, &s->mu);
                if (s->write_err) {
                    rc = -1;
                    break;
                }
            }
            memcpy(recbuf_ptr(&s->rb, rn), rec, rs);
            recbuf_fill(&s->rb, rn);
            bitmap_set(&s->bm, rn);
            stored++;
        }
    }
    if (stored)
        pthread_cond_signal(&s->data_cv);
    pthread_mutex_unlock(&s->mu);
    s->data_pkts++;
    s->recs_new += (uint64_t)stored;
    if (stored && !s->t_done_us && all_received(s))
        s->t_done_us = now_us();   /* Step 6K: end of the transfer */
    return rc;
}

/* Step 3K: how many missing ranges to print per REC_MISS without -v. */
#define PRINT_RANGES 10
static int verbose = 0;

/*
 * Step 3K: answer IS_BLAST_OVER(m_st, m_fin) with a REC_MISS that echoes the
 * blast and lists the records of that blast we do not have yet, as sorted,
 * non-overlapping inclusive ranges (empty = blast complete). Every
 * IS_BLAST_OVER is answered from the bitmap as it is now, so a duplicate
 * (the sender timed out, or our REC_MISS was lost) gets an up-to-date reply.
 *
 * Which blast the bitmap holds, compared with m_st:
 *   same     the normal case: report its gaps.
 *   later    the sender is on a blast none of whose DATA reached us (all
 *            dropped): move the bitmap there, so every record is missing.
 *   earlier  a delayed duplicate for a blast we have moved past. The bitmap
 *            only moves on when DATA of a later blast arrives, and the sender
 *            only sends that after an empty REC_MISS for this one, so we had
 *            every record of it: answer empty. (The sender drops replies for
 *            blasts it is not waiting on anyway; see struct rec_miss.)
 * Returns 0, 1 if the IS_BLAST_OVER was bogus and ignored, -1 on error.
 */
static int handle_blast_over(int fd, struct session *s, const struct packet *p) {
    uint32_t m_st = p->u.blast_over.m_st, m_fin = p->u.blast_over.m_fin;

    s->blast_overs++;
    if (m_st >= s->nrecs || m_st != blast_start(m_st, s->agreed_m) ||
        m_fin != blast_end(m_st, s->agreed_m, s->nrecs)) {
        print_packet("ignoring bad", p);
        return 1;
    }

    static struct packet miss;   /* big: keep off the stack */
    memset(&miss, 0, sizeof miss);
    miss.type = PKT_REC_MISS;
    miss.seq = p->seq;
    miss.u.rec_miss.m_st = m_st;
    miss.u.rec_miss.m_fin = m_fin;

    uint32_t total = m_fin - m_st + 1, got = total;
    if (m_st >= s->bm.m_st) {
        if (m_st > s->bm.m_st && move_blast(s, m_st) < 0) {
            fprintf(stderr, "receiver: blast at %u does not fit the bitmap\n", m_st);
            return -1;
        }
        int n = bitmap_missing(&s->bm, miss.u.rec_miss.ranges, MAX_MISS_RANGES);
        if (n < 0) {   /* cannot happen while agreed M <= M_MAX */
            fprintf(stderr, "receiver: too many missing ranges for one REC_MISS\n");
            return -1;
        }
        miss.u.rec_miss.nranges = (uint16_t)n;
        got = s->bm.count;
    }

    const struct rec_miss *rm = &miss.u.rec_miss;
    printf("receiver: IS_BLAST_OVER(%u, %u): have %u of %u records, "
           "%u missing in %u range(s)", m_st, m_fin, got, total, total - got, rm->nranges);
    int shown = verbose ? rm->nranges : (rm->nranges < PRINT_RANGES ? rm->nranges : PRINT_RANGES);
    for (int i = 0; i < shown; i++)
        printf(" (%u,%u)", rm->ranges[i].st_rec, rm->ranges[i].end_rec);
    if (shown < rm->nranges)
        printf(" ... (-v shows all)");
    printf("\n");

    s->rec_miss++;
    if (rm->nranges == 0)
        s->rec_miss_empty++;
    return send_pkt(fd, &miss, (const struct sockaddr *)&s->peer, s->peerlen) < 0 ? -1 : 0;
}

/* Step 6K: the CSV columns, in the order write_csv() prints them. */
#define RECEIVER_CSV_HEADER \
    "unix_time,file,file_bytes,rec_size,M,p,seed,write_us,records,data_pkts," \
    "recs_new,recs_dup,recs_bad,blast_overs,rec_miss,rec_miss_empty,hdr_dups," \
    "disconnects,pkts_sent,pkts_dropped,slot_waits,transfer_ms,throughput_MBps,complete"

/* Step 6K: transfer time, from the first packet after the handshake to the
 * last missing record; if the file never completed, until now. */
static uint64_t transfer_us(const struct session *s) {
    if (!s->t_start_us)
        return 0;
    uint64_t end = s->t_done_us ? s->t_done_us : now_us();
    return end - s->t_start_us;
}

/* Step 6K: the counters, printed when the receiver exits. */
static void print_stats(const struct session *s, uint64_t disconnects) {
    struct garbler_stats g = garbler_stats();
    uint64_t us = transfer_us(s);
    printf("receiver: stats: %llu DATA packets, %llu new records, %llu duplicate, "
           "%llu IS_BLAST_OVER, %llu REC_MISS sent (%llu empty), %llu duplicate "
           "FILE_HDR, %llu DISCONNECT\n",
           (unsigned long long)s->data_pkts, (unsigned long long)s->recs_new,
           (unsigned long long)s->recs_dup, (unsigned long long)s->blast_overs,
           (unsigned long long)s->rec_miss, (unsigned long long)s->rec_miss_empty,
           (unsigned long long)s->hdr_dups, (unsigned long long)disconnects);
    printf("receiver: stats: %llu packets sent (%llu dropped by garbler), "
           "transfer %.1f ms%s, %.2f MB/s\n",
           (unsigned long long)g.packets, (unsigned long long)g.dropped,
           (double)us / 1e3, s->t_done_us ? "" : " (did not complete)",
           s->t_done_us ? mbps(s->hdr.file_size, us) : 0.0);
}

/* Step 6K: append this run's line to the -c file. */
static int write_csv(const char *path, const struct session *s, double loss,
                     uint64_t seed, uint64_t disconnects, int complete) {
    struct garbler_stats g = garbler_stats();
    uint64_t us = transfer_us(s);
    char qname[2 * MAX_FILENAME_LEN + 3];
    return csv_append(path, RECEIVER_CSV_HEADER,
        "%lld,%s,%llu,%u,%u,%.4f,%llu,%u,%u,%llu,"
        "%llu,%llu,%llu,%llu,%llu,%llu,%llu,"
        "%llu,%llu,%llu,%llu,%.3f,%.4f,%d",
        (long long)time(NULL), csv_quote(s->hdr.filename, qname, sizeof qname),
        (unsigned long long)s->hdr.file_size, s->hdr.rec_size, s->agreed_m, loss,
        (unsigned long long)seed, s->write_delay_us, s->nrecs,
        (unsigned long long)s->data_pkts,
        (unsigned long long)s->recs_new, (unsigned long long)s->recs_dup,
        (unsigned long long)s->recs_bad, (unsigned long long)s->blast_overs,
        (unsigned long long)s->rec_miss, (unsigned long long)s->rec_miss_empty,
        (unsigned long long)s->hdr_dups,
        (unsigned long long)disconnects, (unsigned long long)g.packets,
        (unsigned long long)g.dropped, (unsigned long long)s->space_waits,
        (double)us / 1e3, complete ? mbps(s->hdr.file_size, us) : 0.0, complete);
}

int main(int argc, char **argv) {
    const char *out_dir = ".";
    int max_m = M_MAX;
    double loss = 0.0;
    uint64_t seed = garbler_default_seed();
    long write_us = 0;
    long retry_ms = BLAST_OVER_RETRY_MS;
    const char *csv_path = NULL;
    int opt;

    while ((opt = getopt(argc, argv, "vm:d:t:p:s:W:c:")) != -1) {
        switch (opt) {
        case 'c': csv_path = optarg; break;
        case 'v': verbose = 1; break;
        case 'W': write_us = strtol(optarg, NULL, 10); break;
        case 't': retry_ms = strtol(optarg, NULL, 10); break;
        case 'm': max_m = atoi(optarg); break;
        case 'd': out_dir = optarg; break;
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
    garbler_init(loss, seed, GARBLER_SALT_RECEIVER);
    if (argc - optind != 1)
        usage(argv[0]);

    int port = atoi(argv[optind]);
    if (port <= 0 || port > 65535) {
        fprintf(stderr, "port must be 1-65535\n");
        return 1;
    }
    if (write_us < 0 || write_us > 1000000) {
        fprintf(stderr, "write_us must be in [0, 1000000]\n");
        return 1;
    }
    if (max_m < M_MIN || max_m > M_MAX) {
        fprintf(stderr, "max_M must be in [%d, %d]\n", M_MIN, M_MAX);
        return 1;
    }
    if (retry_ms < 1 || retry_ms > RETRY_MS_MAX) {
        fprintf(stderr, "retry_ms must be in [1, %d]\n", RETRY_MS_MAX);
        return 1;
    }
    const int linger_ms = (int)(2 * retry_ms);   /* Step 7.1: LINGER_MS by default */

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
    int rcvbuf = set_sockbuf(fd, SO_RCVBUF, RECV_BUF_BYTES);
    set_sockbuf(fd, SO_SNDBUF, SEND_BUF_BYTES);
    printf("receiver: listening on port %d, max M=%d, out_dir=%s, rcvbuf=%d\n",
           port, max_m, out_dir, rcvbuf);
    printf("receiver: garbler p=%.3f seed=%llu\n", loss, (unsigned long long)seed);
    if (rcvbuf < RECV_BUF_BYTES)
        fprintf(stderr, "receiver: warning: asked for a %d-byte receive buffer, got %d; "
                "an unpaced blast will overflow it (Linux: raise net.core.rmem_max)\n",
                RECV_BUF_BYTES, rcvbuf);
    fflush(stdout);

    static uint8_t buf[MAX_PKT_SIZE];
    struct session s;
    int have_session = 0;
    char who[INET6_ADDRSTRLEN + 8];
    int rc = 1;                  /* exit status: 0 only if the file is complete */
    int lingering = 0;           /* Step 4K: got DISCONNECT, waiting out linger_ms */
    uint64_t linger_until = 0;
    uint64_t disconnects = 0;    /* DISCONNECT copies received */

    for (;;) {
        /* Before the handshake wait forever; after it, give up when idle;
         * after DISCONNECT, wait only until the linger ends. */
        int timeout = have_session ? IDLE_TIMEOUT_MS : -1;
        if (lingering) {
            uint64_t now = now_ms();
            if (now >= linger_until) {
                printf("receiver: linger over; exiting\n");
                rc = 0;
                break;
            }
            timeout = (int)(linger_until - now);
        }
        int r = wait_readable(fd, timeout);
        if (r < 0) {
            perror("receiver: select");
            break;
        }
        if (r == 0) {
            if (lingering)
                continue;   /* the check at the top ends the linger */
            printf("receiver: idle for %d s; exiting\n", IDLE_TIMEOUT_MS / 1000);
            if (all_received(&s)) {
                printf("receiver: all records arrived, but no DISCONNECT arrived "
                       "(all copies lost?)\n");
                rc = 0;
            }
            break;
        }

        struct packet p;
        struct sockaddr_storage from;
        socklen_t fromlen;
        int n = recv_pkt(fd, buf, sizeof buf,
                         have_session ? s.hdr.rec_size : 0, &p, &from, &fromlen);
        if (n < 0)
            break;
        sockaddr_str(&from, who, sizeof who);
        if (n == 0) {
            fprintf(stderr, "receiver: malformed packet from %s; ignoring\n", who);
            continue;
        }

        if (!have_session) {
            if (p.type != PKT_FILE_HDR) {
                print_packet("ignoring (no FILE_HDR yet)", &p);
                continue;
            }
            print_packet("got", &p);
            int rc = start_session(&s, &p, &from, fromlen, out_dir, (uint16_t)max_m,
                                   (unsigned)write_us);
            if (rc < 0)
                return 1;
            if (rc > 0)
                continue;
            have_session = 1;
            printf("receiver: created %s (%llu bytes) for %s\n", s.out_path,
                   (unsigned long long)s.hdr.file_size, who);
            printf("receiver: agreed M=%u (proposed %u, max %d)\n",
                   s.agreed_m, s.hdr.proposed_m, max_m);
            if (send_file_hdr_ack(fd, &s) < 0)
                return 1;
            if (s.nrecs == 0)   /* empty file: nothing to wait for */
                s.t_start_us = s.t_done_us = now_us();
            fflush(stdout);
            continue;
        }

        if (!sockaddr_same(&from, &s.peer)) {
            char peer[INET6_ADDRSTRLEN + 8];
            printf("receiver: busy with %s; ignoring %s from %s\n",
                   sockaddr_str(&s.peer, peer, sizeof peer),
                   pkt_type_name(p.type), who);
            continue;
        }

        /* Step 6K: the transfer starts with the first packet the sender sends
         * after it got our FILE_HDR_ACK, as the sender's clock does, so a
         * lost ACK (and the sender's 500 ms retry) is not counted. */
        if (!s.t_start_us && p.type != PKT_FILE_HDR)
            s.t_start_us = now_us();

        switch (p.type) {
        case PKT_FILE_HDR:
            /* Our ACK was lost (or delayed): answer again, but do not
             * recreate the file. */
            if (same_file_hdr(&s, &p, &from)) {
                printf("receiver: duplicate FILE_HDR; re-sending FILE_HDR_ACK\n");
                s.hdr_dups++;
                if (send_file_hdr_ack(fd, &s) < 0)
                    return 1;
            } else {
                print_packet("ignoring different", &p);
            }
            break;
        case PKT_DATA:
            if (handle_data(&s, &p.u.data) < 0)
                return 1;
            continue;   /* one per packet: skip the fflush below */
        case PKT_IS_BLAST_OVER:
            if (writer_failed(&s))
                goto done;      /* Step 5K: a disk write failed: give up */
            if (handle_blast_over(fd, &s, &p) < 0)
                return 1;
            break;
        case PKT_DISCONNECT:
            /* Step 4K: the sender got an empty REC_MISS for the last blast.
             * Stay linger_ms to answer delayed or duplicate IS_BLAST_OVERs
             * (handled above as usual), then exit. Later copies are ignored. */
            disconnects++;
            if (lingering)
                continue;
            if (!all_received(&s)) {
                fprintf(stderr, "receiver: DISCONNECT but only %llu of %u records "
                        "arrived; exiting\n",
                        (unsigned long long)(s.recs_done + s.bm.count), s.nrecs);
                goto done;
            }
            lingering = 1;
            linger_until = now_ms() + linger_ms;
            printf("receiver: DISCONNECT: all %u records arrived; lingering %d ms\n",
                   s.nrecs, linger_ms);
            break;
        default:
            print_packet("ignoring (not handled yet)", &p);
            break;
        }
        fflush(stdout);
    }

done:
    if (have_session) {
        /* Step 5K: "complete" means every record arrived AND is on disk. */
        int on_disk = finish_writer(&s);
        int complete = all_received(&s) && on_disk;
        if (!complete)
            rc = 1;
        printf("receiver: %u records written, %llu duplicates, %llu bad, "
               "%llu DISCONNECT(s), waited for a free slot %llu time(s)%s\n",
               s.flushed, (unsigned long long)s.recs_dup,
               (unsigned long long)s.recs_bad, (unsigned long long)disconnects,
               (unsigned long long)s.space_waits,
               s.write_err ? ", DISK WRITE FAILED" : "");
        printf("receiver: %s: %llu of %u records received, %u on disk\n",
               complete ? "file complete" : "file INCOMPLETE",
               (unsigned long long)(s.recs_done + s.bm.count), s.nrecs, s.flushed);
        print_stats(&s, disconnects);
        if (csv_path && write_csv(csv_path, &s, loss, seed, disconnects, complete) < 0)
            rc = 1;
        end_session(&s);
    }
    garbler_print("receiver");
    close(fd);
    return rc;
}
