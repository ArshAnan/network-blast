/*
 * test_garbler.c — unit tests for the packet-loss garbler (Step 3A-1).
 * Run with: make unit
 *
 * Done-when from PLAN.md: about half the packets are dropped at p = 0.5,
 * and the same seed drops the same packets.
 */
#include "garbler.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static int failures = 0;

#define CHECK(name, cond) do { \
    if (cond) printf("PASS  %s\n", name); \
    else { printf("FAIL  %s\n", name); failures++; } \
} while (0)

#define N 100000

/* Drop decisions for N packets as a bit string. */
static void decisions(double p, uint64_t seed, uint64_t salt, unsigned char *out) {
    garbler_init(p, seed, salt);
    for (int i = 0; i < N; i++)
        out[i] = (unsigned char)garbler_drop();
}

static double drop_rate(double p, uint64_t seed) {
    garbler_init(p, seed, GARBLER_SALT_SENDER);
    for (int i = 0; i < N; i++)
        garbler_drop();
    struct garbler_stats st = garbler_stats();
    return (double)st.dropped / (double)st.packets;
}

static void test_rates(void) {
    /* Binomial std dev at N = 100000 is at most 0.0016; allow ~5 sigma. */
    const double p_values[] = {0.01, 0.05, 0.10, 0.20, 0.50};
    for (size_t i = 0; i < sizeof p_values / sizeof p_values[0]; i++) {
        double p = p_values[i], r = drop_rate(p, 12345 + i);
        char name[96];
        snprintf(name, sizeof name, "rate: p=%.2f drops %.4f of %d", p, r, N);
        CHECK(name, fabs(r - p) < 0.008);
    }
    CHECK("rate: p=0 drops nothing", drop_rate(0.0, 1) == 0.0);
    struct garbler_stats st = garbler_stats();
    CHECK("rate: counters count every packet", st.packets == N && st.dropped == 0);
}

static void test_determinism(void) {
    static unsigned char a[N], b[N], c[N], d[N];
    decisions(0.5, 42, GARBLER_SALT_SENDER, a);
    decisions(0.5, 42, GARBLER_SALT_SENDER, b);
    decisions(0.5, 43, GARBLER_SALT_SENDER, c);
    decisions(0.5, 42, GARBLER_SALT_RECEIVER, d);
    CHECK("seed: same seed, same drops", memcmp(a, b, N) == 0);
    CHECK("seed: different seed, different drops", memcmp(a, c, N) != 0);
    CHECK("seed: sender and receiver salts differ", memcmp(a, d, N) != 0);

    /* Pin the first outputs so a change to the generator is noticed:
     * the same seed must keep giving the same drops on every machine. */
    garbler_init(0.5, 0, 0);
    CHECK("seed: splitmix64 reference value",
          garbler_next_u64() == 0xe220a8397b1dcdafull);
}

static void test_doubles(void) {
    garbler_init(0.5, 7, 0);
    int ok = 1;
    for (int i = 0; i < N; i++) {
        double x = garbler_next_double();
        ok &= x >= 0.0 && x < 1.0;
    }
    CHECK("double: always in [0, 1)", ok);
}

static void test_parse(void) {
    double p;
    uint64_t s;
    CHECK("parse: p=0.05", garbler_parse_prob("0.05", &p) == 0 && p == 0.05);
    CHECK("parse: p=0", garbler_parse_prob("0", &p) == 0 && p == 0.0);
    CHECK("parse: reject p=1", garbler_parse_prob("1", &p) < 0);
    CHECK("parse: reject p<0", garbler_parse_prob("-0.1", &p) < 0);
    CHECK("parse: reject junk", garbler_parse_prob("0.1x", &p) < 0 &&
                                garbler_parse_prob("", &p) < 0);
    CHECK("parse: seed", garbler_parse_seed("18446744073709551615", &s) == 0 &&
                         s == UINT64_MAX);
    CHECK("parse: reject negative seed", garbler_parse_seed("-1", &s) < 0);
    CHECK("parse: reject junk seed", garbler_parse_seed("12ab", &s) < 0);
}

int main(void) {
    test_rates();
    test_determinism();
    test_doubles();
    test_parse();
    printf("\n%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
