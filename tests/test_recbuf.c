/*
 * test_recbuf.c — unit tests for the record buffer B' in common/recbuf.c
 * (Phase 5). Run with: make unit
 */
#include "recbuf.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;

#define CHECK(name, cond) do { \
    if (cond) printf("PASS  %s\n", name); \
    else { printf("FAIL  %s\n", name); failures++; } \
} while (0)

static void test_init_and_slots(void) {
    struct recbuf b;
    CHECK("init: 2 blasts of M=200", recbuf_init(&b, 200, 512) == 0 &&
          b.nslots == 400 && b.rec_size == 512);
    CHECK("slot: record 0", recbuf_slot(&b, 0) == 0);
    CHECK("slot: blast 1 starts at 200", recbuf_slot(&b, 200) == 200);
    CHECK("slot: blast 2 reuses blast 0's slots", recbuf_slot(&b, 400) == 0 &&
          recbuf_slot(&b, 599) == 199);
    CHECK("slot: blast 3 reuses blast 1's slots", recbuf_slot(&b, 600) == 200);
    CHECK("ptr: slots are rec_size apart",
          recbuf_ptr(&b, 1) - recbuf_ptr(&b, 0) == 512 &&
          recbuf_ptr(&b, 400) == recbuf_ptr(&b, 0));
    CHECK("ptr: last slot in bounds",
          recbuf_ptr(&b, 399) == b.data + 399 * 512);
    CHECK("slot: near UINT32_MAX", recbuf_slot(&b, UINT32_MAX) == UINT32_MAX % 400);
    recbuf_free(&b);
    CHECK("free: clears", b.data == NULL && b.nslots == 0);
}

static void test_flags(void) {
    struct recbuf b;
    recbuf_init(&b, 200, 256);
    CHECK("flags: starts empty", !recbuf_holds(&b, 0) && !recbuf_busy(&b, 0));
    recbuf_fill(&b, 5);
    CHECK("flags: holds after fill", recbuf_holds(&b, 5) && !recbuf_busy(&b, 5));
    CHECK("flags: same slot, other record is busy",
          recbuf_busy(&b, 405) && !recbuf_holds(&b, 405));
    CHECK("flags: neighbours untouched", !recbuf_holds(&b, 4) && !recbuf_holds(&b, 6));
    recbuf_empty(&b, 5);
    CHECK("flags: empty frees the slot", !recbuf_holds(&b, 5) && !recbuf_busy(&b, 405));
    recbuf_fill(&b, 405);
    CHECK("flags: slot reused by later record",
          recbuf_holds(&b, 405) && recbuf_busy(&b, 5));
    recbuf_free(&b);
}

static void test_runs(void) {
    struct recbuf b;
    recbuf_init(&b, 200, 256);   /* 400 slots */
    for (uint32_t r = 10; r < 20; r++)
        recbuf_fill(&b, r);
    CHECK("run: none at a gap", recbuf_run(&b, 9, 100) == 0);
    CHECK("run: stops at the gap", recbuf_run(&b, 10, 100) == 10);
    CHECK("run: capped by max", recbuf_run(&b, 10, 4) == 4);
    CHECK("run: from the middle", recbuf_run(&b, 15, 100) == 5);
    recbuf_fill(&b, 21);
    CHECK("run: hole inside", recbuf_run(&b, 10, 100) == 10);

    /* A run must not cross the end of the slot array. */
    for (uint32_t r = 390; r < 410; r++)
        recbuf_fill(&b, r);
    CHECK("run: stops at the wrap", recbuf_run(&b, 390, 100) == 10);
    CHECK("run: continues after the wrap", recbuf_run(&b, 400, 100) == 10);
    CHECK("contig: up to the wrap", recbuf_contig(&b, 390, 100) == 10);
    CHECK("contig: capped by max", recbuf_contig(&b, 0, 16) == 16);
    CHECK("contig: whole array", recbuf_contig(&b, 400, 1000) == 400);

    /* A record held by the slot is not "held" for a record nslots away. */
    recbuf_empty(&b, 12);
    recbuf_fill(&b, 412);
    CHECK("run: other record in slot ends the run", recbuf_run(&b, 10, 100) == 2);
    recbuf_free(&b);
}

/*
 * Single-threaded model of the receiver: DATA for each blast arrives in a
 * random order with random losses and retransmissions, records go into the
 * buffer as they arrive, and a "writer" flushes the run at the flush point
 * now and then. Every record must land in a free slot (the sender only
 * starts blast k+1 once blast k is complete, so with 2 blasts of slots the
 * writer is never more than one blast behind), and the flushed file must
 * equal the input.
 */
static uint32_t rnd(uint32_t *s) {
    *s ^= *s << 13; *s ^= *s >> 17; *s ^= *s << 5;
    return *s;
}

static int model_run(uint32_t seed, uint16_t m, uint32_t nrecs) {
    const uint16_t rs = 4;
    struct recbuf b;
    if (recbuf_init(&b, m, rs) < 0)
        return 0;
    uint8_t *out = calloc(nrecs ? nrecs : 1, rs);
    uint8_t *got = calloc(nrecs ? nrecs : 1, 1);
    uint32_t *order = malloc(m * sizeof *order);
    uint32_t flushed = 0;
    int ok = 1;

    for (uint32_t st = 0; st < nrecs && ok; st += m) {
        uint32_t fin = st + m - 1 < nrecs - 1 ? st + m - 1 : nrecs - 1;
        uint32_t left = fin - st + 1;
        while (left > 0 && ok) {
            /* One round: each missing record arrives with probability 0.7, in a random order. */
            uint32_t n = 0;
            for (uint32_t r = st; r <= fin; r++)
                if (!got[r])
                    order[n++] = r;
            for (uint32_t i = n; i > 1; i--) {
                uint32_t j = rnd(&seed) % i, t = order[i - 1];
                order[i - 1] = order[j]; order[j] = t;
            }
            for (uint32_t i = 0; i < n; i++) {
                if (rnd(&seed) % 10 >= 7)
                    continue;   /* lost */
                uint32_t r = order[i];
                if (recbuf_busy(&b, r)) {
                    /* The older record must be flushable: let the writer catch up. */
                    while (recbuf_busy(&b, r)) {
                        uint32_t k = recbuf_run(&b, flushed, nrecs - flushed);
                        if (k == 0) { ok = 0; break; }   /* would deadlock */
                        for (uint32_t j = 0; j < k; j++, flushed++) {
                            memcpy(out + (size_t)flushed * rs, recbuf_ptr(&b, flushed), rs);
                            recbuf_empty(&b, flushed);
                        }
                    }
                    if (!ok)
                        break;
                }
                uint32_t v = r * 2654435761u;
                memcpy(recbuf_ptr(&b, r), &v, rs);
                recbuf_fill(&b, r);
                got[r] = 1;
                left--;
                /* The writer runs now and then, and flushes at most a few records. */
                if (rnd(&seed) % 4 == 0) {
                    uint32_t k = recbuf_run(&b, flushed, 1 + rnd(&seed) % 40);
                    for (uint32_t j = 0; j < k; j++, flushed++) {
                        memcpy(out + (size_t)flushed * rs, recbuf_ptr(&b, flushed), rs);
                        recbuf_empty(&b, flushed);
                    }
                }
            }
        }
    }
    /* Drain. */
    while (ok && flushed < nrecs) {
        uint32_t k = recbuf_run(&b, flushed, nrecs - flushed);
        if (k == 0) { ok = 0; break; }
        for (uint32_t j = 0; j < k; j++, flushed++) {
            memcpy(out + (size_t)flushed * rs, recbuf_ptr(&b, flushed), rs);
            recbuf_empty(&b, flushed);
        }
    }
    for (uint32_t r = 0; ok && r < nrecs; r++) {
        uint32_t v;
        memcpy(&v, out + (size_t)r * rs, rs);
        if (v != r * 2654435761u)
            ok = 0;
    }
    free(order); free(got); free(out);
    recbuf_free(&b);
    return ok;
}

static void test_receiver_model(void) {
    int ok = 1;
    for (uint32_t seed = 1; seed <= 300 && ok; seed++) {
        uint16_t m = (uint16_t)(200 + seed % 7 * 50);
        uint32_t nrecs = 1 + (seed * 7919u) % 3000;
        ok = model_run(seed, m, nrecs);
        if (!ok)
            printf("      model failed: seed %u, M %u, nrecs %u\n", seed, m, nrecs);
    }
    CHECK("model: 300 random transfers flush the exact file, never deadlock", ok);
}

int main(void) {
    test_init_and_slots();
    test_flags();
    test_runs();
    test_receiver_model();
    printf("\n%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
