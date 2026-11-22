/*
 * test_packet.c — round-trip tests for every packet type (Steps 0.3a / 0.3b).
 * Run with: make test
 * Each test serializes a packet, deserializes it, and checks the fields match.
 * They FAIL until the TODOs in pkt_setup_data.c / pkt_control.c are done.
 */
#include "packet.h"

#include <stdio.h>
#include <string.h>

static uint8_t buf[MAX_PKT_SIZE];
static struct packet in, out;
static int failures = 0;

#define CHECK(name, cond) do { \
    if (cond) printf("PASS  %s\n", name); \
    else { printf("FAIL  %s\n", name); failures++; } \
} while (0)

static int roundtrip(void) {
    int n = pkt_serialize(&in, buf, sizeof buf);
    if (n < 0)
        return 0;
    memset(&out, 0, sizeof out);
    if (in.type == PKT_DATA)
        out.u.data.rec_size = in.u.data.rec_size;
    return pkt_deserialize(buf, (size_t)n, &out) == 0 &&
           out.type == in.type && out.seq == in.seq;
}

static void test_file_hdr(void) {
    memset(&in, 0, sizeof in);
    in.type = PKT_FILE_HDR;
    in.seq = 1;
    in.u.file_hdr.file_size = 12345678;
    in.u.file_hdr.rec_size = 512;
    in.u.file_hdr.proposed_m = 1000;
    strcpy(in.u.file_hdr.filename, "out/test_file.bin");
    CHECK("FILE_HDR", roundtrip() &&
          out.u.file_hdr.file_size == 12345678 &&
          out.u.file_hdr.rec_size == 512 &&
          out.u.file_hdr.proposed_m == 1000 &&
          strcmp(out.u.file_hdr.filename, "out/test_file.bin") == 0);
}

static void test_file_hdr_ack(void) {
    memset(&in, 0, sizeof in);
    in.type = PKT_FILE_HDR_ACK;
    in.seq = 2;
    in.u.file_hdr_ack.agreed_m = 800;
    CHECK("FILE_HDR_ACK", roundtrip() && out.u.file_hdr_ack.agreed_m == 800);
}

static void test_data(void) {
    static uint8_t recs[3 * 256];
    for (size_t i = 0; i < sizeof recs; i++)
        recs[i] = (uint8_t)i;

    memset(&in, 0, sizeof in);
    in.type = PKT_DATA;
    in.seq = 3;
    in.u.data.rec_size = 256;
    in.u.data.nseg = 2;
    in.u.data.seg[0] = (struct rec_range){10, 11};
    in.u.data.seg[1] = (struct rec_range){20, 20};
    in.u.data.records = recs;
    CHECK("DATA", roundtrip() &&
          out.u.data.nseg == 2 &&
          out.u.data.seg[0].st_rec == 10 && out.u.data.seg[0].end_rec == 11 &&
          out.u.data.seg[1].st_rec == 20 && out.u.data.seg[1].end_rec == 20 &&
          data_nrecs(&out.u.data) == 3 &&
          out.u.data.records != NULL &&
          memcmp(out.u.data.records, recs, sizeof recs) == 0);
}

static void test_blast_over(void) {
    memset(&in, 0, sizeof in);
    in.type = PKT_IS_BLAST_OVER;
    in.seq = 4;
    in.u.blast_over = (struct blast_over){1000, 1999};
    CHECK("IS_BLAST_OVER", roundtrip() &&
          out.u.blast_over.m_st == 1000 && out.u.blast_over.m_fin == 1999);
}

static void test_rec_miss(void) {
    memset(&in, 0, sizeof in);
    in.type = PKT_REC_MISS;
    in.seq = 5;
    in.u.rec_miss.nranges = 2;
    in.u.rec_miss.ranges[0] = (struct rec_range){5, 7};
    in.u.rec_miss.ranges[1] = (struct rec_range){42, 42};
    CHECK("REC_MISS", roundtrip() &&
          out.u.rec_miss.nranges == 2 &&
          out.u.rec_miss.ranges[0].st_rec == 5 &&
          out.u.rec_miss.ranges[0].end_rec == 7 &&
          out.u.rec_miss.ranges[1].st_rec == 42 &&
          out.u.rec_miss.ranges[1].end_rec == 42);

    memset(&in, 0, sizeof in);
    in.type = PKT_REC_MISS;
    in.seq = 6;
    CHECK("REC_MISS (empty)", roundtrip() && out.u.rec_miss.nranges == 0);
}

static void test_disconnect(void) {
    memset(&in, 0, sizeof in);
    in.type = PKT_DISCONNECT;
    in.seq = 7;
    CHECK("DISCONNECT", roundtrip());
}

int main(void) {
    test_file_hdr();
    test_file_hdr_ack();
    test_data();
    test_blast_over();
    test_rec_miss();
    test_disconnect();
    printf("\n%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
