/*
 * pkt_control.c — IS_BLAST_OVER, REC_MISS bodies (DISCONNECT is empty).
 * Step 0.3b — owner: Kritan
 *
 * Wire layouts are documented at the top of packet.h.
 * Each ser_* returns the number of BODY bytes written (header excluded) or -1.
 * Each de_* returns 0 on success or -1 if the body is malformed/truncated.
 * Validate: m_st <= m_fin, nranges <= MAX_MISS_RANGES, st_rec <= end_rec,
 *           exact body length.
 */
#include "packet.h"

int ser_blast_over(const struct blast_over *b, uint8_t *body, size_t buflen) {
    /* TODO(Kritan, 0.3b): m_st(4) m_fin(4) */
    (void)b; (void)body; (void)buflen;
    return -1;
}

int de_blast_over(const uint8_t *body, size_t len, struct blast_over *b) {
    /* TODO(Kritan, 0.3b) */
    (void)body; (void)len; (void)b;
    return -1;
}

int ser_rec_miss(const struct rec_miss *m, uint8_t *body, size_t buflen) {
    /* TODO(Kritan, 0.3b): nranges(2) | nranges x (st(4), end(4)) */
    (void)m; (void)body; (void)buflen;
    return -1;
}

int de_rec_miss(const uint8_t *body, size_t len, struct rec_miss *m) {
    /* TODO(Kritan, 0.3b) */
    (void)body; (void)len; (void)m;
    return -1;
}
