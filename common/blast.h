/*
 * blast.h — record/blast arithmetic and the per-blast bitmap (Phase 2).
 *
 * Shared by sender and receiver so both agree on where blasts start and
 * end, and unit-tested on their own in tests/test_blast.c.
 *
 * Blasts are aligned to M: blast k covers records [k*M, min((k+1)*M, nrecs) - 1].
 * So the receiver can tell which blast any record belongs to from its
 * number alone: blast_start(rec, M) = rec - rec % M.
 *
 * The last record of the file may be partial. On the wire every record is
 * a full rec_size bytes (the sender pads the tail with zeros); only the
 * first rec_len_in_file() bytes of it are written to disk.
 */
#ifndef BLAST_BLAST_H
#define BLAST_BLAST_H

#include <stdint.h>

/* Number of records in a file (last one may be partial). */
uint32_t file_nrecs(uint64_t file_size, uint16_t rec_size);

/* Bytes of record rec that hold file data: rec_size, less for a partial
 * last record, 0 if rec is past the end of the file. */
uint32_t rec_len_in_file(uint32_t rec, uint16_t rec_size, uint64_t file_size);

/* First record of the blast that contains rec. */
uint32_t blast_start(uint32_t rec, uint16_t m);

/* Last record (inclusive) of the blast starting at m_st. nrecs must be > m_st. */
uint32_t blast_end(uint32_t m_st, uint16_t m, uint32_t nrecs);

/*
 * One bit per record of the current blast [m_st, m_fin].
 * bitmap_init allocates room for cap records (use the agreed M);
 * bitmap_reset clears it and moves it to a new blast.
 */
struct bitmap {
    uint32_t  m_st;
    uint32_t  m_fin;
    uint32_t  cap;     /* max records per blast */
    uint32_t  count;   /* bits currently set */
    uint8_t  *bits;
};

int      bitmap_init(struct bitmap *b, uint32_t cap);    /* 0 or -1 (no memory) */
void     bitmap_free(struct bitmap *b);
int      bitmap_reset(struct bitmap *b, uint32_t m_st, uint32_t m_fin); /* 0 or -1 if too big */
int      bitmap_in_blast(const struct bitmap *b, uint32_t rec);
/* 1 if newly set, 0 if it was already set, -1 if rec is outside the blast. */
int      bitmap_set(struct bitmap *b, uint32_t rec);
int      bitmap_test(const struct bitmap *b, uint32_t rec);   /* 0 outside blast */
/* Records in the blast. */
uint32_t bitmap_size(const struct bitmap *b);

#endif /* BLAST_BLAST_H */
