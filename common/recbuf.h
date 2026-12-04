/*
 * recbuf.h — the record buffer B' (Phase 5).
 *
 * A circular buffer of record slots shared by two threads on each side:
 *   sender:   a disk-reader thread fills it, the network thread sends from it;
 *   receiver: the network thread fills it, a writer thread flushes it to disk.
 *
 * It holds RECBUF_BLASTS blasts: nslots = RECBUF_BLASTS * M, and record r
 * lives in slot r % nslots. Blasts start at multiples of M (blast.h), so a
 * blast always occupies one contiguous block of M slots, and with two
 * blasts one side can work on blast k+1 while the other finishes blast k.
 *
 * Each slot remembers which record it holds and whether it is "full":
 *   sender:   read from disk and not yet released (its blast's REC_MISS
 *             has not come back empty);
 *   receiver: received and not yet written to disk.
 *
 * This module does no locking. The caller owns the mutex and condition
 * variables, and must hold the lock around the flag functions below when
 * another thread can touch the same slots. The record bytes themselves
 * may be copied without the lock, because a slot belongs to one thread at
 * a time: the full flag, set or cleared under the lock, hands it over.
 */
#ifndef BLAST_RECBUF_H
#define BLAST_RECBUF_H

#include <stdint.h>

/* Blasts the buffer holds (see above for why 2). */
#define RECBUF_BLASTS 2

struct recbuf {
    uint8_t  *data;       /* nslots * rec_size bytes */
    uint32_t *slot_rec;   /* record each slot holds (meaningful while full) */
    uint8_t  *full;       /* 1 = slot holds slot_rec[s] */
    uint32_t  nslots;
    uint16_t  rec_size;
};

/* Allocate RECBUF_BLASTS * m slots of rec_size bytes, all empty.
 * Returns 0, or -1 if out of memory. */
int  recbuf_init(struct recbuf *b, uint16_t m, uint16_t rec_size);
void recbuf_free(struct recbuf *b);

/* Slot of record rec, and a pointer to its rec_size bytes. */
uint32_t recbuf_slot(const struct recbuf *b, uint32_t rec);
uint8_t *recbuf_ptr(const struct recbuf *b, uint32_t rec);

/* 1 if rec's slot is full and holds rec. */
int recbuf_holds(const struct recbuf *b, uint32_t rec);

/* 1 if rec's slot is full and holds a DIFFERENT record (one nslots or more
 * away), so rec cannot be put there yet. */
int recbuf_busy(const struct recbuf *b, uint32_t rec);

/* Mark rec's slot full (holding rec) / empty. */
void recbuf_fill(struct recbuf *b, uint32_t rec);
void recbuf_empty(struct recbuf *b, uint32_t rec);

/* Records from `from` that are contiguous in memory: at most max, and
 * never past the end of the slot array (where the buffer wraps). */
uint32_t recbuf_contig(const struct recbuf *b, uint32_t from, uint32_t max);

/* How many consecutive records starting at `from` the buffer holds (each
 * slot full with exactly that record): at most max, and never past the
 * end of the slot array, so the run is one block of memory. */
uint32_t recbuf_run(const struct recbuf *b, uint32_t from, uint32_t max);

#endif /* BLAST_RECBUF_H */
