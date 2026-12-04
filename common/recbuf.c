/*
 * recbuf.c — the record buffer B' (Phase 5). See recbuf.h.
 */
#include "recbuf.h"

#include <stdlib.h>
#include <string.h>

int recbuf_init(struct recbuf *b, uint16_t m, uint16_t rec_size) {
    memset(b, 0, sizeof *b);
    b->nslots = (uint32_t)RECBUF_BLASTS * m;
    b->rec_size = rec_size;
    b->data = malloc((size_t)b->nslots * rec_size);
    b->slot_rec = calloc(b->nslots, sizeof *b->slot_rec);
    b->full = calloc(b->nslots, 1);
    if (!b->data || !b->slot_rec || !b->full || b->nslots == 0) {
        recbuf_free(b);
        return -1;
    }
    return 0;
}

void recbuf_free(struct recbuf *b) {
    free(b->data);
    free(b->slot_rec);
    free(b->full);
    memset(b, 0, sizeof *b);
}

uint32_t recbuf_slot(const struct recbuf *b, uint32_t rec) {
    return rec % b->nslots;
}

uint8_t *recbuf_ptr(const struct recbuf *b, uint32_t rec) {
    return b->data + (size_t)recbuf_slot(b, rec) * b->rec_size;
}

int recbuf_holds(const struct recbuf *b, uint32_t rec) {
    uint32_t s = recbuf_slot(b, rec);
    return b->full[s] && b->slot_rec[s] == rec;
}

int recbuf_busy(const struct recbuf *b, uint32_t rec) {
    uint32_t s = recbuf_slot(b, rec);
    return b->full[s] && b->slot_rec[s] != rec;
}

void recbuf_fill(struct recbuf *b, uint32_t rec) {
    uint32_t s = recbuf_slot(b, rec);
    b->slot_rec[s] = rec;
    b->full[s] = 1;
}

void recbuf_empty(struct recbuf *b, uint32_t rec) {
    b->full[recbuf_slot(b, rec)] = 0;
}

uint32_t recbuf_contig(const struct recbuf *b, uint32_t from, uint32_t max) {
    uint32_t to_wrap = b->nslots - recbuf_slot(b, from);
    return max < to_wrap ? max : to_wrap;
}

uint32_t recbuf_run(const struct recbuf *b, uint32_t from, uint32_t max) {
    uint32_t lim = recbuf_contig(b, from, max), n = 0;
    while (n < lim && recbuf_holds(b, from + n))
        n++;
    return n;
}
