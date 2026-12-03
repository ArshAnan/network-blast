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

/* ---- Step 3A-2: range_cursor (packing DATA packets) ---- */

static void test_cursor(void) {
    struct range_cursor c;
    struct rec_range seg[MAX_RECS_PER_PKT];
    uint8_t nseg;

    /* First send of a blast: one range of 977 records -> 61 x 16 + 1. */
    struct rec_range whole[] = {{0, 976}};
    range_cursor_init(&c, whole, 1);
    int pkts = 0, ok = 1;
    uint32_t k, last = 0;
    while ((k = range_cursor_next(&c, MAX_RECS_PER_PKT, seg, &nseg)) > 0) {
        ok &= nseg == 1 && seg[0].st_rec == (uint32_t)pkts * 16 && seg[0].end_rec - seg[0].st_rec + 1 == k;
        last = k;
        pkts++;
    }
    CHECK("cursor: one range = one-segment packets of 16", ok && pkts == 62 && last == 1);

    /* Scattered gaps share packets. */
    struct rec_range gaps[] = {{0, 0}, {5, 7}, {100, 100}, {198, 199}, {300, 330}};
    range_cursor_init(&c, gaps, 5);
    k = range_cursor_next(&c, MAX_RECS_PER_PKT, seg, &nseg);
    CHECK("cursor: packet 1 packs 5 segments, 16 records",
          k == 16 && nseg == 5 && seg[0].st_rec == 0 && seg[0].end_rec == 0 &&
          seg[1].st_rec == 5 && seg[1].end_rec == 7 && seg[2].st_rec == 100 &&
          seg[3].st_rec == 198 && seg[3].end_rec == 199 &&
          seg[4].st_rec == 300 && seg[4].end_rec == 308);
    k = range_cursor_next(&c, MAX_RECS_PER_PKT, seg, &nseg);
    CHECK("cursor: packet 2 continues the split range",
          k == 16 && nseg == 1 && seg[0].st_rec == 309 && seg[0].end_rec == 324);
    k = range_cursor_next(&c, MAX_RECS_PER_PKT, seg, &nseg);
    CHECK("cursor: packet 3 has the rest",
          k == 6 && nseg == 1 && seg[0].st_rec == 325 && seg[0].end_rec == 330);
    CHECK("cursor: then done", range_cursor_next(&c, MAX_RECS_PER_PKT, seg, &nseg) == 0);

    /* 16 single-record gaps fill one packet with 16 segments. */
    struct rec_range singles[17];
    for (int i = 0; i < 17; i++)
        singles[i] = (struct rec_range){(uint32_t)i * 2, (uint32_t)i * 2};
    range_cursor_init(&c, singles, 17);
    k = range_cursor_next(&c, MAX_RECS_PER_PKT, seg, &nseg);
    CHECK("cursor: 16 single records = 16 segments", k == 16 && nseg == 16 && seg[15].st_rec == 30);
    k = range_cursor_next(&c, MAX_RECS_PER_PKT, seg, &nseg);
    CHECK("cursor: 17th single record in its own packet", k == 1 && nseg == 1 && seg[0].st_rec == 32);

    range_cursor_init(&c, NULL, 0);
    CHECK("cursor: empty list", range_cursor_next(&c, MAX_RECS_PER_PKT, seg, &nseg) == 0);

    /* Random range lists: packets must cover exactly the listed records, in
     * order, with <= 16 records and ascending, in-range segments. */
    srand(3);
    ok = 1;
    static struct rec_range list[600];
    for (int t = 0; t < 2000 && ok; t++) {
        uint32_t n = 0, r = (uint32_t)(rand() % 5);
        while (n < 600 && r < 9000) {
            uint32_t len = 1 + (uint32_t)rand() % (rand() % 4 ? 3 : 40);
            list[n++] = (struct rec_range){r, r + len - 1};
            r += len + 1 + (uint32_t)rand() % 20;
            if (rand() % 50 == 0)
                break;
        }
        uint32_t li = 0, lnext = n ? list[0].st_rec : 0;   /* expected next record */
        range_cursor_init(&c, list, n);
        while (ok && (k = range_cursor_next(&c, MAX_RECS_PER_PKT, seg, &nseg)) > 0) {
            uint32_t sum = 0;
            ok &= k <= MAX_RECS_PER_PKT && nseg >= 1;
            for (int i = 0; i < nseg && ok; i++) {
                ok &= seg[i].st_rec <= seg[i].end_rec && (i == 0 || seg[i].st_rec > seg[i - 1].end_rec);
                for (uint32_t x = seg[i].st_rec; x <= seg[i].end_rec && ok; x++) {
                    ok &= li < n && x == lnext;
                    if (++lnext > list[li].end_rec && ++li < n)
                        lnext = list[li].st_rec;
                }
                sum += seg[i].end_rec - seg[i].st_rec + 1;
            }
            ok &= sum == k;
        }
        ok &= li == n;
    }
    CHECK("cursor: 2000 random range lists packed exactly", ok);
}

int main(void) {
    test_file_nrecs();
    test_rec_len();
    test_blast_bounds();
    test_bitmap();
    test_missing();
    test_cursor();
    printf("\n%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
