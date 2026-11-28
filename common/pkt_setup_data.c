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
 * DATA segments must also be sorted and non-overlapping (same rule as
 * REC_MISS ranges), so a record never appears twice in one packet.
 */
#include "packet.h"

#include <string.h>

#define FILE_HDR_FIXED_LEN 13  /* file_size(8) rec_size(2) proposed_m(2) name_len(1) */
#define FILE_HDR_ACK_LEN   2   /* agreed_m(2) */

static int rec_size_ok(uint16_t s) {
    return s == REC_SIZE_SMALL || s == REC_SIZE_MEDIUM || s == REC_SIZE_LARGE;
}

static int m_ok(uint16_t m) {
    return m >= M_MIN && m <= M_MAX;
}

/* ---- FILE_HDR ---- */

int ser_file_hdr(const struct file_hdr *h, uint8_t *body, size_t buflen) {
    size_t name_len = strnlen(h->filename, sizeof h->filename);
    if (name_len == 0 || name_len > MAX_FILENAME_LEN)
        return -1;
    if (!rec_size_ok(h->rec_size) || !m_ok(h->proposed_m))
        return -1;

    size_t need = FILE_HDR_FIXED_LEN + name_len;
    if (buflen < need)
        return -1;

    put_u64(body, h->file_size);
    put_u16(body + 8, h->rec_size);
    put_u16(body + 10, h->proposed_m);
    body[12] = (uint8_t)name_len;
    memcpy(body + FILE_HDR_FIXED_LEN, h->filename, name_len);
    return (int)need;
}

int de_file_hdr(const uint8_t *body, size_t len, struct file_hdr *h) {
    if (len < FILE_HDR_FIXED_LEN)
        return -1;

    h->file_size = get_u64(body);
    h->rec_size = get_u16(body + 8);
    h->proposed_m = get_u16(body + 10);
    size_t name_len = body[12];

    if (!rec_size_ok(h->rec_size) || !m_ok(h->proposed_m))
        return -1;
    if (name_len == 0 || len != FILE_HDR_FIXED_LEN + name_len)
        return -1;

    const uint8_t *name = body + FILE_HDR_FIXED_LEN;
    if (memchr(name, '\0', name_len))   /* embedded NUL would truncate the name */
        return -1;
    memcpy(h->filename, name, name_len);
    h->filename[name_len] = '\0';
    return 0;
}

/* ---- FILE_HDR_ACK ---- */

int ser_file_hdr_ack(const struct file_hdr_ack *a, uint8_t *body, size_t buflen) {
    if (!m_ok(a->agreed_m) || buflen < FILE_HDR_ACK_LEN)
        return -1;
    put_u16(body, a->agreed_m);
    return FILE_HDR_ACK_LEN;
}

int de_file_hdr_ack(const uint8_t *body, size_t len, struct file_hdr_ack *a) {
    if (len != FILE_HDR_ACK_LEN)
        return -1;
    a->agreed_m = get_u16(body);
    return m_ok(a->agreed_m) ? 0 : -1;
}

/* ---- DATA ---- */

/*
 * Checks nseg and every segment; on success stores the total record count
 * in *nrecs. Each segment's size is checked before adding it, so a huge
 * (st, end) cannot overflow the sum.
 */
static int segs_ok(const struct data_pkt *d, uint32_t *nrecs) {
    if (d->nseg < 1 || d->nseg > MAX_SEGS_PER_PKT)
        return 0;

    uint32_t total = 0;
    for (int i = 0; i < d->nseg; i++) {
        const struct rec_range *s = &d->seg[i];
        if (s->st_rec > s->end_rec)
            return 0;
        if (i > 0 && s->st_rec <= d->seg[i - 1].end_rec)
            return 0;
        uint32_t span = s->end_rec - s->st_rec;   /* records - 1 */
        if (span >= MAX_RECS_PER_PKT)
            return 0;
        total += span + 1;
        if (total > MAX_RECS_PER_PKT)
            return 0;
    }
    *nrecs = total;
    return 1;
}

int ser_data(const struct data_pkt *d, uint8_t *body, size_t buflen) {
    uint32_t nrecs;
    if (!rec_size_ok(d->rec_size) || !d->records || !segs_ok(d, &nrecs))
        return -1;

    size_t hdr = 1 + (size_t)d->nseg * RANGE_WIRE_LEN;
    size_t rec_bytes = (size_t)nrecs * d->rec_size;
    if (buflen < hdr + rec_bytes)
        return -1;

    body[0] = d->nseg;
    uint8_t *p = body + 1;
    for (int i = 0; i < d->nseg; i++) {
        put_u32(p, d->seg[i].st_rec);
        put_u32(p + 4, d->seg[i].end_rec);
        p += RANGE_WIRE_LEN;
    }
    memcpy(p, d->records, rec_bytes);
    return (int)(hdr + rec_bytes);
}

int de_data(const uint8_t *body, size_t len, struct data_pkt *d) {
    /* d->rec_size was set by the caller (agreed in FILE_HDR). */
    if (!rec_size_ok(d->rec_size) || len < 1)
        return -1;

    d->nseg = body[0];
    if (d->nseg < 1 || d->nseg > MAX_SEGS_PER_PKT)
        return -1;

    size_t hdr = 1 + (size_t)d->nseg * RANGE_WIRE_LEN;
    if (len < hdr)
        return -1;

    const uint8_t *p = body + 1;
    for (int i = 0; i < d->nseg; i++) {
        d->seg[i].st_rec = get_u32(p);
        d->seg[i].end_rec = get_u32(p + 4);
        p += RANGE_WIRE_LEN;
    }

    uint32_t nrecs;
    if (!segs_ok(d, &nrecs))
        return -1;
    if (len != hdr + (size_t)nrecs * d->rec_size)
        return -1;

    d->records = body + hdr;   /* points into the receive buffer, no copy */
    return 0;
}
