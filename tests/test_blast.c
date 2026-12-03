/*
 * test_blast.c — unit tests for the record/blast arithmetic and the
 * per-blast bitmap in common/blast.c (Phase 2).
 * Run with: make test
 */
#include "blast.h"

#include <stdio.h>
#include <stdlib.h>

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

/* ---- Step 3K: bitmap_missing ---- */

static struct rec_range ranges[MAX_MISS_RANGES + 1];

/* 1 if bitmap_missing(b) returns exactly the n expected ranges. */
static int missing_is(const struct bitmap *b, const struct rec_range *want, int n) {
    int got = bitmap_missing(b, ranges, MAX_MISS_RANGES);
    if (got != n)
        return 0;
    for (int i = 0; i < n; i++)
        if (ranges[i].st_rec != want[i].st_rec || ranges[i].end_rec != want[i].end_rec)
            return 0;
    return 1;
}

static void test_missing(void) {
    struct bitmap b;
    bitmap_init(&b, M_MAX);

    bitmap_reset(&b, 0, 199);
    CHECK("missing: nothing received = one range",
          missing_is(&b, (struct rec_range[]){{0, 199}}, 1));

    for (uint32_t r = 0; r < 200; r++)
        bitmap_set(&b, r);
    CHECK("missing: everything received = no ranges", missing_is(&b, NULL, 0));

    /* Have everything except 0, 5-7, 100, 198-199. */
    bitmap_reset(&b, 0, 199);
    for (uint32_t r = 0; r < 200; r++)
        if (!(r == 0 || (r >= 5 && r <= 7) || r == 100 || r >= 198))
            bitmap_set(&b, r);
    CHECK("missing: gaps at start, middle, single, end",
          missing_is(&b, (struct rec_range[]){{0, 0}, {5, 7}, {100, 100}, {198, 199}}, 4));

    /* Later blast: ranges use absolute record numbers. */
    bitmap_reset(&b, 400, 436);   /* 37 records: not a multiple of 8 */
    for (uint32_t r = 400; r <= 432; r++)
        bitmap_set(&b, r);
    CHECK("missing: absolute numbers, short last blast, tail gap",
          missing_is(&b, (struct rec_range[]){{433, 436}}, 1));

    /* Worst case: every other record missing in a blast of M_MAX. */
    bitmap_reset(&b, 0, M_MAX - 1);
    for (uint32_t r = 1; r < M_MAX; r += 2)
        bitmap_set(&b, r);
    int n = bitmap_missing(&b, ranges, MAX_MISS_RANGES);
    CHECK("missing: worst case fits MAX_MISS_RANGES",
          n == MAX_MISS_RANGES && ranges[0].st_rec == 0 && ranges[0].end_rec == 0 &&
          ranges[n - 1].st_rec == M_MAX - 2 && ranges[n - 1].end_rec == M_MAX - 2);
    CHECK("missing: -1 when ranges do not fit",
          bitmap_missing(&b, ranges, MAX_MISS_RANGES - 1) == -1);

    /* Random bitmaps against a one-record-at-a-time reference. */
    srand(412);
    int ok = 1;
    for (int t = 0; t < 3000 && ok; t++) {
        uint32_t size = 1 + (uint32_t)rand() % 300, base = 1000 * (uint32_t)(rand() % 50);
        int density = rand() % 101;   /* % of records received */
        bitmap_reset(&b, base, base + size - 1);
        for (uint32_t r = base; r < base + size; r++)
            if (rand() % 100 < density)
                bitmap_set(&b, r);

        struct rec_range want[200];
        int nw = 0;
        for (uint32_t r = base; r < base + size; r++) {
            if (bitmap_test(&b, r))
                continue;
            if (nw > 0 && want[nw - 1].end_rec == r - 1)
                want[nw - 1].end_rec = r;
            else
                want[nw++] = (struct rec_range){r, r};
        }
        ok = missing_is(&b, want, nw);
    }
    CHECK("missing: 3000 random bitmaps match reference", ok);
    bitmap_free(&b);
}

int main(void) {
    test_file_nrecs();
    test_rec_len();
    test_blast_bounds();
    test_bitmap();
    test_missing();
    printf("\n%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
