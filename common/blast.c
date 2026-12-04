/*
 * blast.c — record/blast arithmetic and the per-blast bitmap (Phase 2).
 */
#include "blast.h"

#include <stdlib.h>
#include <string.h>

uint32_t file_nrecs(uint64_t file_size, uint16_t rec_size) {
    if (rec_size == 0)
        return 0;
    return (uint32_t)((file_size + rec_size - 1) / rec_size);
}

uint32_t rec_len_in_file(uint32_t rec, uint16_t rec_size, uint64_t file_size) {
    uint64_t off = (uint64_t)rec * rec_size;
    if (off >= file_size)
        return 0;
    uint64_t left = file_size - off;
    return left < rec_size ? (uint32_t)left : rec_size;
}

uint32_t blast_start(uint32_t rec, uint16_t m) {
    return rec - rec % m;
}

uint32_t blast_end(uint32_t m_st, uint16_t m, uint32_t nrecs) {
    uint64_t end = (uint64_t)m_st + m;   /* one past, may exceed uint32 */
    if (end > nrecs)
        end = nrecs;
    return (uint32_t)(end - 1);
}

/* ---- bitmap ---- */

int bitmap_init(struct bitmap *b, uint32_t cap) {
    memset(b, 0, sizeof *b);
    b->bits = calloc((cap + 7) / 8, 1);
    if (!b->bits)
        return -1;
    b->cap = cap;
    b->m_fin = 0;
    b->m_st = 1;   /* empty: m_st > m_fin until the first reset */
    return 0;
}

void bitmap_free(struct bitmap *b) {
    free(b->bits);
    b->bits = NULL;
}

int bitmap_reset(struct bitmap *b, uint32_t m_st, uint32_t m_fin) {
    if (m_st > m_fin || m_fin - m_st >= b->cap)
        return -1;
    memset(b->bits, 0, (b->cap + 7) / 8);
    b->m_st = m_st;
    b->m_fin = m_fin;
    b->count = 0;
    return 0;
}

int bitmap_in_blast(const struct bitmap *b, uint32_t rec) {
    return b->m_st <= b->m_fin && rec >= b->m_st && rec <= b->m_fin;
}

int bitmap_set(struct bitmap *b, uint32_t rec) {
    if (!bitmap_in_blast(b, rec))
        return -1;
    uint32_t i = rec - b->m_st;
    uint8_t mask = (uint8_t)(1u << (i % 8));
    if (b->bits[i / 8] & mask)
        return 0;
    b->bits[i / 8] |= mask;
    b->count++;
    return 1;
}

int bitmap_test(const struct bitmap *b, uint32_t rec) {
    if (!bitmap_in_blast(b, rec))
        return 0;
    uint32_t i = rec - b->m_st;
    return (b->bits[i / 8] >> (i % 8)) & 1;
}

int bitmap_missing(const struct bitmap *b, struct rec_range *out, uint32_t max) {
    uint32_t n = 0, size = bitmap_size(b);
    uint32_t i = 0;
    while (i < size) {
        /* Skip a run of received records, a whole byte at a time when we can. */
        if (i % 8 == 0 && i + 8 <= size && b->bits[i / 8] == 0xff) {
            i += 8;
            continue;
        }
        if ((b->bits[i / 8] >> (i % 8)) & 1) {
            i++;
            continue;
        }
        /* i starts a gap: find where it ends. */
        uint32_t st = i;
        while (i < size && !((b->bits[i / 8] >> (i % 8)) & 1))
            i++;
        if (n == max)
            return -1;
        out[n].st_rec = b->m_st + st;
        out[n].end_rec = b->m_st + i - 1;
        n++;
    }
    return (int)n;
}

void range_cursor_init(struct range_cursor *c, const struct rec_range *r, uint32_t n) {
    c->r = r;
    c->n = n;
    c->i = 0;
    c->next = n ? r[0].st_rec : 0;
}

uint32_t range_cursor_next(struct range_cursor *c, uint32_t max_recs,
                           struct rec_range *seg, uint8_t *nseg) {
    uint32_t got = 0;
    *nseg = 0;
    while (got < max_recs && c->i < c->n) {
        uint64_t end = c->r[c->i].end_rec;   /* 64-bit: end may be UINT32_MAX */
        uint64_t take = end - c->next + 1;
        if (take > max_recs - got)
            take = max_recs - got;
        seg[(*nseg)++] = (struct rec_range){(uint32_t)c->next, (uint32_t)(c->next + take - 1)};
        got += (uint32_t)take;
        c->next += take;
        if (c->next > end && ++c->i < c->n)
            c->next = c->r[c->i].st_rec;
    }
    return got;
}

uint32_t bitmap_size(const struct bitmap *b) {
    return b->m_st <= b->m_fin ? b->m_fin - b->m_st + 1 : 0;
}
