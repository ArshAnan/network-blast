/*
 * receiver.c — BLAST receiver. Owner: Kritan
 *
 * Usage: receiver [-v] [-m max_M] [-d out_dir] [-p loss] [-s seed] <port>
 *   -m  largest blast this receiver accepts (default M_MAX); the agreed M
 *       is min(sender's proposed M, max_M)
 *   -d  directory to write the received file into (default ".")
 *   -p  garbler: drop each outgoing packet with this probability (default 0)
 *   -s  garbler seed (default: different every run, and printed)
 *   -v  print every missing range in each REC_MISS (default: the first few)
 *
 * Serves one transfer, then exits: 0 if every record of the file arrived,
 * 1 otherwise (Step 4K). It exits after lingering LINGER_MS past the first
 * DISCONNECT, or, if no DISCONNECT ever arrives, after IDLE_TIMEOUT_MS of
 * silence (see net.h).
 *
 * Roadmap (see PLAN.md):
 *   0.4  recvfrom() one packet and print its decoded fields
 *   1K   FILE_HDR -> create file, agree on M, FILE_HDR_ACK   <- done
 *   2K   DATA -> pwrite records, per-blast bitmap                <- done
 *   3K   IS_BLAST_OVER -> REC_MISS ranges                        <- done
 *   4K   multi-blast, DISCONNECT + linger                        <- done
 *   5K   circular buffer + writer thread
 *   6K   statistics + CSV
 */
#include "blast.h"
#include "garbler.h"
#include "net.h"
#include "packet.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/* Step 2K: a blast arrives as a burst of back-to-back packets. If the
 * socket's receive buffer is too small the kernel drops what does not fit
 * before we can read it, so ask for a big one. The send buffer must hold
 * one REC_MISS (macOS caps a datagram at the send buffer, 9 KB by default). */
#define RECV_BUF_BYTES (8 << 20)
#define SEND_BUF_BYTES (1 << 20)

/* One transfer in progress. Later steps add counters, etc. */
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
    uint64_t                recs_written;
    uint64_t                recs_dup;  /* already had it (this or an earlier blast): not written again */
    uint64_t                recs_bad;  /* record number past end of file */
};

static void usage(const char *prog) {
    fprintf(stderr, "usage: %s [-v] [-m max_M] [-d out_dir] [-p loss] [-s seed] <port>\n", prog);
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
                         const char *out_dir, uint16_t max_m) {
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
    return 0;
}

/*
 * Step 4K: move the bitmap forward to the blast starting at m_st, banking
 * how many records the blast we leave had. The sender only starts a blast
 * after an empty REC_MISS for the previous one, so the blast we leave is
 * complete; if it ever were not (or a whole blast were skipped), recs_done
 * would come up short and file_complete() would say so at the end.
 * Returns 0, or -1 if the blast does not fit the bitmap.
 */
static int move_blast(struct session *s, uint32_t m_st) {
    s->recs_done += s->bm.count;
    return bitmap_reset(&s->bm, m_st, blast_end(m_st, s->agreed_m, s->nrecs));
}

/* Step 4K: every record of the file has arrived. */
static int file_complete(const struct session *s) {
    return s->recs_done + s->bm.count == s->nrecs;
}

static void end_session(struct session *s) {
    bitmap_free(&s->bm);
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
 * Step 2K: write every record of a DATA packet at rec_no * rec_size and
 * mark it in the current blast's bitmap. Records are written in place, so
 * the order they arrive in does not matter.
 *
 * Which blast is "current" comes from the record numbers: blasts are
 * aligned to M (see blast.h), so a record from a later blast means the
 * sender has moved on, and the bitmap moves with it (move_blast(); an
 * IS_BLAST_OVER for a later blast moves it too, see handle_blast_over()).
 *
 * A record from an earlier blast is a late duplicate: that blast was
 * complete before the bitmap left it, so it is counted, not written again.
 * Returns 0, or -1 on a disk error.
 */
static int handle_data(struct session *s, const struct data_pkt *d) {
    const uint16_t rs = s->hdr.rec_size;
    const uint8_t *rec = d->records;

    for (int i = 0; i < d->nseg; i++) {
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
                return -1;
            }

            if (b_st < s->bm.m_st || bitmap_test(&s->bm, rn)) {
                s->recs_dup++;
                continue;
            }
            uint32_t len = rec_len_in_file(rn, rs, s->hdr.file_size);
            if (pwrite_full(s->out_fd, rec, len, (off_t)rn * rs) < 0)
                return -1;
            bitmap_set(&s->bm, rn);
            s->recs_written++;
        }
    }
    return 0;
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

    return send_pkt(fd, &miss, (const struct sockaddr *)&s->peer, s->peerlen) < 0 ? -1 : 0;
}

int main(int argc, char **argv) {
    const char *out_dir = ".";
    int max_m = M_MAX;
    double loss = 0.0;
    uint64_t seed = garbler_default_seed();
    int opt;

    while ((opt = getopt(argc, argv, "vm:d:p:s:")) != -1) {
        switch (opt) {
        case 'v': verbose = 1; break;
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
    if (max_m < M_MIN || max_m > M_MAX) {
        fprintf(stderr, "max_M must be in [%d, %d]\n", M_MIN, M_MAX);
        return 1;
    }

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
    int lingering = 0;           /* Step 4K: got DISCONNECT, waiting out LINGER_MS */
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
            if (file_complete(&s)) {
                printf("receiver: file complete, but no DISCONNECT arrived "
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
            int rc = start_session(&s, &p, &from, fromlen, out_dir, (uint16_t)max_m);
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

        switch (p.type) {
        case PKT_FILE_HDR:
            /* Our ACK was lost (or delayed): answer again, but do not
             * recreate the file. */
            if (same_file_hdr(&s, &p, &from)) {
                printf("receiver: duplicate FILE_HDR; re-sending FILE_HDR_ACK\n");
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
            if (handle_blast_over(fd, &s, &p) < 0)
                return 1;
            break;
        case PKT_DISCONNECT:
            /* Step 4K: the sender got an empty REC_MISS for the last blast.
             * Stay LINGER_MS to answer delayed or duplicate IS_BLAST_OVERs
             * (handled above as usual), then exit. Later copies are ignored. */
            disconnects++;
            if (lingering)
                continue;
            if (!file_complete(&s)) {
                fprintf(stderr, "receiver: DISCONNECT but only %llu of %u records "
                        "arrived; exiting\n",
                        (unsigned long long)(s.recs_done + s.bm.count), s.nrecs);
                goto done;
            }
            lingering = 1;
            linger_until = now_ms() + LINGER_MS;
            printf("receiver: DISCONNECT: all %u records arrived; lingering %d ms\n",
                   s.nrecs, LINGER_MS);
            break;
        default:
            print_packet("ignoring (not handled yet)", &p);
            break;
        }
        fflush(stdout);
    }

done:
    if (have_session) {
        printf("receiver: %llu records written, %llu duplicates, %llu bad, "
               "%llu DISCONNECT(s)\n",
               (unsigned long long)s.recs_written, (unsigned long long)s.recs_dup,
               (unsigned long long)s.recs_bad, (unsigned long long)disconnects);
        printf("receiver: %s: %llu of %u records\n",
               file_complete(&s) ? "file complete" : "file INCOMPLETE",
               (unsigned long long)(s.recs_done + s.bm.count), s.nrecs);
        end_session(&s);
    }
    garbler_print("receiver");
    close(fd);
    return rc;
}
