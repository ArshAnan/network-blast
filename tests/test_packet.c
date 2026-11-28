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

/* Bad setup/data packets must be rejected too (Step 0.3a). */
static void test_setup_data_rejects(void) {
    static uint8_t recs[MAX_RECS_PER_PKT * 256];
    int n;

    /* FILE_HDR with a record size that is not 256/512/1024 */
    memset(&in, 0, sizeof in);
    in.type = PKT_FILE_HDR;
    in.u.file_hdr.file_size = 100;
    in.u.file_hdr.rec_size = 300;
    in.u.file_hdr.proposed_m = 1000;
    strcpy(in.u.file_hdr.filename, "f");
    CHECK("reject FILE_HDR bad rec_size", pkt_serialize(&in, buf, sizeof buf) < 0);

    /* FILE_HDR with M out of range */
    in.u.file_hdr.rec_size = 256;
    in.u.file_hdr.proposed_m = M_MAX + 1;
    CHECK("reject FILE_HDR M > M_MAX", pkt_serialize(&in, buf, sizeof buf) < 0);

    /* FILE_HDR with an empty filename */
    in.u.file_hdr.proposed_m = 1000;
    in.u.file_hdr.filename[0] = '\0';
    CHECK("reject FILE_HDR empty filename", pkt_serialize(&in, buf, sizeof buf) < 0);

    /* FILE_HDR truncated by one byte (name_len says more than is there) */
    strcpy(in.u.file_hdr.filename, "name.bin");
    n = pkt_serialize(&in, buf, sizeof buf);
    CHECK("reject truncated FILE_HDR",
          n > 0 && pkt_deserialize(buf, (size_t)n - 1, &out) < 0);

    /* FILE_HDR_ACK with M below M_MIN */
    memset(&in, 0, sizeof in);
    in.type = PKT_FILE_HDR_ACK;
    in.u.file_hdr_ack.agreed_m = M_MIN - 1;
    CHECK("reject FILE_HDR_ACK M < M_MIN", pkt_serialize(&in, buf, sizeof buf) < 0);

    /* DATA with no segments */
    memset(&in, 0, sizeof in);
    in.type = PKT_DATA;
    in.u.data.rec_size = 256;
    in.u.data.records = recs;
    CHECK("reject DATA nseg = 0", pkt_serialize(&in, buf, sizeof buf) < 0);

    /* DATA with more than MAX_RECS_PER_PKT records */
    in.u.data.nseg = 1;
    in.u.data.seg[0] = (struct rec_range){0, MAX_RECS_PER_PKT};
    CHECK("reject DATA > 16 records", pkt_serialize(&in, buf, sizeof buf) < 0);

    /* DATA with a huge segment that would overflow a naive count */
    in.u.data.seg[0] = (struct rec_range){0, UINT32_MAX};
    CHECK("reject DATA overflowing segment", pkt_serialize(&in, buf, sizeof buf) < 0);

    /* DATA with overlapping segments */
    in.u.data.nseg = 2;
    in.u.data.seg[0] = (struct rec_range){10, 12};
    in.u.data.seg[1] = (struct rec_range){12, 13};
    CHECK("reject DATA overlapping segments", pkt_serialize(&in, buf, sizeof buf) < 0);

    /* DATA missing its last record byte */
    in.u.data.seg[1] = (struct rec_range){20, 21};
    n = pkt_serialize(&in, buf, sizeof buf);
    out.u.data.rec_size = 256;
    CHECK("reject truncated DATA",
          n > 0 && pkt_deserialize(buf, (size_t)n - 1, &out) < 0);

    /* DATA parsed with the wrong record size: byte count no longer matches */
    out.u.data.rec_size = 512;
    CHECK("reject DATA with wrong rec_size",
          n > 0 && pkt_deserialize(buf, (size_t)n, &out) < 0);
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
    /* CHANGE (Step 0.3b): REC_MISS echoes the blast it answers. */
    in.u.rec_miss.m_st = 1;
    in.u.rec_miss.m_fin = 50;
    in.u.rec_miss.nranges = 2;
    in.u.rec_miss.ranges[0] = (struct rec_range){5, 7};
    in.u.rec_miss.ranges[1] = (struct rec_range){42, 42};
    CHECK("REC_MISS", roundtrip() &&
          out.u.rec_miss.m_st == 1 && out.u.rec_miss.m_fin == 50 &&
          out.u.rec_miss.nranges == 2 &&
          out.u.rec_miss.ranges[0].st_rec == 5 &&
          out.u.rec_miss.ranges[0].end_rec == 7 &&
          out.u.rec_miss.ranges[1].st_rec == 42 &&
          out.u.rec_miss.ranges[1].end_rec == 42);

    memset(&in, 0, sizeof in);
    in.type = PKT_REC_MISS;
    in.seq = 6;
    in.u.rec_miss.m_st = 1000;
    in.u.rec_miss.m_fin = 1999;
    CHECK("REC_MISS (empty)", roundtrip() &&
          out.u.rec_miss.m_st == 1000 && out.u.rec_miss.m_fin == 1999 &&
          out.u.rec_miss.nranges == 0);
}

/* Bad packets must be rejected, not silently accepted. */
static void test_control_rejects(void) {
    int n;

    /* IS_BLAST_OVER with m_st > m_fin */
    memset(&in, 0, sizeof in);
    in.type = PKT_IS_BLAST_OVER;
    in.u.blast_over = (struct blast_over){50, 10};
    CHECK("reject IS_BLAST_OVER m_st > m_fin",
          pkt_serialize(&in, buf, sizeof buf) < 0);

    /* IS_BLAST_OVER truncated by one byte */
    in.u.blast_over = (struct blast_over){10, 50};
    n = pkt_serialize(&in, buf, sizeof buf);
    CHECK("reject truncated IS_BLAST_OVER",
          n > 0 && pkt_deserialize(buf, (size_t)n - 1, &out) < 0);

    /* REC_MISS range outside its blast (CHANGE, Step 0.3b) */
    memset(&in, 0, sizeof in);
    in.type = PKT_REC_MISS;
    in.u.rec_miss.m_st = 100;
    in.u.rec_miss.m_fin = 199;
    in.u.rec_miss.nranges = 1;
    in.u.rec_miss.ranges[0] = (struct rec_range){150, 250};
    CHECK("reject REC_MISS range outside blast",
          pkt_serialize(&in, buf, sizeof buf) < 0);

    /* REC_MISS ranges overlapping / out of order */
    in.u.rec_miss.nranges = 2;
    in.u.rec_miss.ranges[0] = (struct rec_range){120, 130};
    in.u.rec_miss.ranges[1] = (struct rec_range){125, 140};
    CHECK("reject REC_MISS overlapping ranges",
          pkt_serialize(&in, buf, sizeof buf) < 0);

    /* REC_MISS whose nranges claims more ranges than the bytes hold */
    in.u.rec_miss.ranges[1] = (struct rec_range){140, 150};
    n = pkt_serialize(&in, buf, sizeof buf);
    CHECK("reject truncated REC_MISS",
          n > 0 && pkt_deserialize(buf, (size_t)n - RANGE_WIRE_LEN, &out) < 0);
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
    test_setup_data_rejects();
    test_blast_over();
    test_rec_miss();
    test_control_rejects();
    test_disconnect();
    printf("\n%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
