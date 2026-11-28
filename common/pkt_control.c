/*
 * pkt_control.c — IS_BLAST_OVER, REC_MISS bodies (DISCONNECT is empty).
 * Step 0.3b — owner: Kritan
 *
 * Wire layouts are documented at the top of packet.h.
 * Each ser_* returns the number of BODY bytes written (header excluded) or -1.
 * Each de_* returns 0 on success or -1 if the body is malformed/truncated.
 * Validate: m_st <= m_fin, nranges <= MAX_MISS_RANGES, st_rec <= end_rec,
 *           exact body length.
 * REC_MISS also validates (CHANGE, Step 0.3b): every range lies inside
 *           [m_st, m_fin], and ranges are sorted and non-overlapping.
 */
#include "packet.h"

#define BLAST_OVER_LEN 8   /* m_st(4) m_fin(4) */

/* ---- IS_BLAST_OVER ---- */

int ser_blast_over(const struct blast_over *b, uint8_t *body, size_t buflen) {
    if (b->m_st > b->m_fin || buflen < BLAST_OVER_LEN)
        return -1;
    put_u32(body, b->m_st);
    put_u32(body + 4, b->m_fin);
    return BLAST_OVER_LEN;
}

int de_blast_over(const uint8_t *body, size_t len, struct blast_over *b) {
    if (len != BLAST_OVER_LEN)
        return -1;
    b->m_st = get_u32(body);
    b->m_fin = get_u32(body + 4);
    return b->m_st <= b->m_fin ? 0 : -1;
}

/* ---- REC_MISS ---- */

/*
 * A range is valid if st <= end, it lies inside the blast [m_st, m_fin]
 * (CHANGE, Step 0.3b: only checkable now that REC_MISS carries m_st/m_fin),
 * and it starts after the previous range ends (sorted, no overlap).
 * prev_end is NULL for the first range.
 */
static int range_ok(const struct rec_range *r, uint32_t m_st, uint32_t m_fin,
                    const uint32_t *prev_end) {
    if (r->st_rec > r->end_rec)
        return 0;
    if (r->st_rec < m_st || r->end_rec > m_fin)
        return 0;
    if (prev_end && r->st_rec <= *prev_end)
        return 0;
    return 1;
}

int ser_rec_miss(const struct rec_miss *m, uint8_t *body, size_t buflen) {
    if (m->m_st > m->m_fin || m->nranges > MAX_MISS_RANGES)
        return -1;

    size_t need = REC_MISS_FIXED_LEN + (size_t)m->nranges * RANGE_WIRE_LEN;
    if (buflen < need)
        return -1;

    /* CHANGE (Step 0.3b): echo which blast this answers. */
    put_u32(body, m->m_st);
    put_u32(body + 4, m->m_fin);
    put_u16(body + 8, m->nranges);

    uint8_t *p = body + REC_MISS_FIXED_LEN;
    for (uint16_t i = 0; i < m->nranges; i++) {
        const struct rec_range *r = &m->ranges[i];
        if (!range_ok(r, m->m_st, m->m_fin, i ? &m->ranges[i - 1].end_rec : NULL))
            return -1;
        put_u32(p, r->st_rec);
        put_u32(p + 4, r->end_rec);
        p += RANGE_WIRE_LEN;
    }
    return (int)need;
}

int de_rec_miss(const uint8_t *body, size_t len, struct rec_miss *m) {
    if (len < REC_MISS_FIXED_LEN)
        return -1;

    /* CHANGE (Step 0.3b): read which blast this answers. */
    m->m_st = get_u32(body);
    m->m_fin = get_u32(body + 4);
    m->nranges = get_u16(body + 8);

    if (m->m_st > m->m_fin || m->nranges > MAX_MISS_RANGES)
        return -1;
    if (len != REC_MISS_FIXED_LEN + (size_t)m->nranges * RANGE_WIRE_LEN)
        return -1;

    const uint8_t *p = body + REC_MISS_FIXED_LEN;
    for (uint16_t i = 0; i < m->nranges; i++) {
        struct rec_range *r = &m->ranges[i];
        r->st_rec = get_u32(p);
        r->end_rec = get_u32(p + 4);
        if (!range_ok(r, m->m_st, m->m_fin, i ? &m->ranges[i - 1].end_rec : NULL))
            return -1;
        p += RANGE_WIRE_LEN;
    }
    return 0;
}
