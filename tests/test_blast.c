/*
 * test_blast.c — unit tests for the record/blast arithmetic and the
 * per-blast bitmap in common/blast.c (Phase 2).
 * Run with: make test
 */
#include "blast.h"

#include <stdio.h>

static int failures = 0;

#define CHECK(name, cond) do { \
    if (cond) printf("PASS  %s\n", name); \
    else { printf("FAIL  %s\n", name); failures++; } \
} while (0)

static void test_file_nrecs(void) {
    CHECK("nrecs: empty file", file_nrecs(0, 512) == 0);
    CHECK("nrecs: 1 byte", file_nrecs(1, 512) == 1);
    CHECK("nrecs: exact multiple", file_nrecs(1024, 512) == 2);
    CHECK("nrecs: partial last", file_nrecs(1025, 512) == 3);
    CHECK("nrecs: large file", file_nrecs(15ull << 20, 256) == 61440);
}

static void test_rec_len(void) {
    /* 1300-byte file, 512-byte records: 512, 512, 276 */
    CHECK("rec_len: full first", rec_len_in_file(0, 512, 1300) == 512);
    CHECK("rec_len: full middle", rec_len_in_file(1, 512, 1300) == 512);
    CHECK("rec_len: partial last", rec_len_in_file(2, 512, 1300) == 276);
    CHECK("rec_len: past end", rec_len_in_file(3, 512, 1300) == 0);
    CHECK("rec_len: exact last", rec_len_in_file(1, 512, 1024) == 512);
    CHECK("rec_len: empty file", rec_len_in_file(0, 512, 0) == 0);
    /* offset rec*rec_size must not overflow 32 bits */
    CHECK("rec_len: 64-bit offset",
          rec_len_in_file(5000000, 1024, 5000000ull * 1024 + 10) == 10);
}

static void test_blast_bounds(void) {
    CHECK("blast_start: first", blast_start(0, 200) == 0);
    CHECK("blast_start: last of blast 0", blast_start(199, 200) == 0);
    CHECK("blast_start: first of blast 1", blast_start(200, 200) == 200);
    CHECK("blast_start: middle", blast_start(1234, 1000) == 1000);

    CHECK("blast_end: full blast", blast_end(0, 200, 1000) == 199);
    CHECK("blast_end: short last blast", blast_end(800, 300, 1000) == 999);
    CHECK("blast_end: file smaller than M", blast_end(0, 10000, 37) == 36);
    CHECK("blast_end: exactly M records", blast_end(0, 200, 200) == 199);
    CHECK("blast_end: no uint32 wrap",
          blast_end(UINT32_MAX - 100, 10000, UINT32_MAX) == UINT32_MAX - 1);
}

static void test_bitmap(void) {
    struct bitmap b;
    CHECK("bitmap: init", bitmap_init(&b, 200) == 0);
    CHECK("bitmap: empty before reset",
          bitmap_size(&b) == 0 && !bitmap_in_blast(&b, 0) && bitmap_set(&b, 0) == -1);

    CHECK("bitmap: reset to blast 0", bitmap_reset(&b, 0, 199) == 0 &&
          bitmap_size(&b) == 200 && b.count == 0);
    CHECK("bitmap: set new", bitmap_set(&b, 0) == 1 && bitmap_set(&b, 199) == 1);
    CHECK("bitmap: set duplicate", bitmap_set(&b, 0) == 0 && b.count == 2);
    CHECK("bitmap: test", bitmap_test(&b, 0) && bitmap_test(&b, 199) &&
          !bitmap_test(&b, 1) && !bitmap_test(&b, 198));
    CHECK("bitmap: outside blast", bitmap_set(&b, 200) == -1 && !bitmap_test(&b, 200));

    int all = 1;
    for (uint32_t r = 0; r < 200; r++)
        bitmap_set(&b, r);
    for (uint32_t r = 0; r < 200; r++)
        all &= bitmap_test(&b, r);
    CHECK("bitmap: fill whole blast", all && b.count == 200);

    CHECK("bitmap: reset to blast 1 clears", bitmap_reset(&b, 200, 399) == 0 &&
          b.count == 0 && !bitmap_test(&b, 200) && !bitmap_test(&b, 0));
    CHECK("bitmap: offsets in later blast",
          bitmap_set(&b, 207) == 1 && bitmap_test(&b, 207) &&
          !bitmap_test(&b, 206) && !bitmap_test(&b, 208));
    CHECK("bitmap: short last blast", bitmap_reset(&b, 400, 436) == 0 &&
          bitmap_size(&b) == 37 && bitmap_set(&b, 437) == -1);
    CHECK("bitmap: reject blast bigger than cap", bitmap_reset(&b, 0, 200) < 0);
    CHECK("bitmap: reject m_st > m_fin", bitmap_reset(&b, 10, 9) < 0);
    bitmap_free(&b);
}

int main(void) {
    test_file_nrecs();
    test_rec_len();
    test_blast_bounds();
    test_bitmap();
    printf("\n%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
