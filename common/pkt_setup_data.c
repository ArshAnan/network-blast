/*
 * pkt_setup_data.c — FILE_HDR, FILE_HDR_ACK, DATA bodies.
 * Step 0.3a — owner: Arsh
 *
 * Wire layouts are documented at the top of packet.h.
 * Each ser_* returns the number of BODY bytes written (header excluded) or -1.
 * Each de_* returns 0 on success or -1 if the body is malformed/truncated.
 * Validate: rec_size in {256,512,1024}, M in [M_MIN, M_MAX],
 *           nseg in [1, MAX_SEGS_PER_PKT], st_rec <= end_rec,
 *           total records <= MAX_RECS_PER_PKT, exact record byte count.
 */
#include "packet.h"

#include <string.h>

int ser_file_hdr(const struct file_hdr *h, uint8_t *body, size_t buflen) {
    /* TODO(Arsh, 0.3a): file_size(8) rec_size(2) proposed_m(2) name_len(1) name */
    (void)h; (void)body; (void)buflen;
    return -1;
}

int de_file_hdr(const uint8_t *body, size_t len, struct file_hdr *h) {
    /* TODO(Arsh, 0.3a): remember to NUL-terminate h->filename */
    (void)body; (void)len; (void)h;
    return -1;
}

int ser_file_hdr_ack(const struct file_hdr_ack *a, uint8_t *body, size_t buflen) {
    /* TODO(Arsh, 0.3a): agreed_m(2) */
    (void)a; (void)body; (void)buflen;
    return -1;
}

int de_file_hdr_ack(const uint8_t *body, size_t len, struct file_hdr_ack *a) {
    /* TODO(Arsh, 0.3a) */
    (void)body; (void)len; (void)a;
    return -1;
}

int ser_data(const struct data_pkt *d, uint8_t *body, size_t buflen) {
    /* TODO(Arsh, 0.3a): nseg(1) | nseg x (st,end) | data_nrecs(d)*rec_size bytes */
    (void)d; (void)body; (void)buflen;
    return -1;
}

int de_data(const uint8_t *body, size_t len, struct data_pkt *d) {
    /* TODO(Arsh, 0.3a): d->rec_size is set by the caller; point d->records
     * into body (no copy) and check the remaining length matches exactly. */
    (void)body; (void)len; (void)d;
    return -1;
}
