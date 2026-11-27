/*
 * packet.h — BLAST packet format (Step 0.2, DRAFT: review together before 0.3)
 *
 * All multi-byte integers are sent in network byte order (big-endian).
 * Use the put_/get_ helpers in packet.c; never memcpy a struct onto the wire.
 *
 * Common header (every packet), 5 bytes:
 *   [0]    uint8   type   (enum pkt_type)
 *   [1..4] uint32  seq    (sender-chosen sequence number)
 *
 * Bodies (after the header):
 *   FILE_HDR       uint64 file_size | uint16 rec_size | uint16 proposed_m
 *                  | uint8 name_len | name bytes (no NUL)
 *   FILE_HDR_ACK   uint16 agreed_m
 *   DATA           uint8 nseg | nseg x (uint32 st_rec, uint32 end_rec)
 *                  | record bytes (total records x rec_size)
 *   IS_BLAST_OVER  uint32 m_st | uint32 m_fin
 *   REC_MISS       uint32 m_st | uint32 m_fin | uint16 nranges
 *                  | nranges x (uint32 st_rec, uint32 end_rec)
 *                  (nranges == 0 means "nothing missing")
 *                  m_st/m_fin echo the IS_BLAST_OVER being answered; see
 *                  struct rec_miss for why.
 *   DISCONNECT     (empty body)
 *
 * Ranges are INCLUSIVE: (5, 7) means records 5, 6, 7.
 * Record numbers are absolute (counted from the start of the file).
 */
#ifndef BLAST_PACKET_H
#define BLAST_PACKET_H

#include <stddef.h>
#include <stdint.h>

/* ---- Protocol constants ---- */
#define REC_SIZE_SMALL     256
#define REC_SIZE_MEDIUM    512
#define REC_SIZE_LARGE     1024
#define MAX_REC_SIZE       REC_SIZE_LARGE

#define M_MIN              200
#define M_MAX              10000

#define MAX_RECS_PER_PKT   16
#define MAX_SEGS_PER_PKT   MAX_RECS_PER_PKT   /* worst case: 1 record per segment */
#define MAX_FILENAME_LEN   255

/* Worst case REC_MISS: every other record missing in a blast of M_MAX. */
#define MAX_MISS_RANGES    (M_MAX / 2)

#define PKT_HDR_LEN        5   /* type + seq */
#define RANGE_WIRE_LEN     8   /* two uint32 */

/* REC_MISS fixed part: m_st(4) + m_fin(4) + nranges(2).
 * CHANGE (Step 0.3b): was just nranges(2); m_st/m_fin added to say which
 * blast this REC_MISS answers (see struct rec_miss). */
#define REC_MISS_FIXED_LEN 10

/* Largest packet we will ever build or receive (fits in one UDP datagram). */
#define MAX_PKT_SIZE \
    (PKT_HDR_LEN + REC_MISS_FIXED_LEN + MAX_MISS_RANGES * RANGE_WIRE_LEN)
/* REC_MISS max = 5 + 10 + 5000*8 = 40015.
 * DATA max = 5 + 1 + 16*8 + 16*1024 = 16518, smaller than REC_MISS max. */

/* ---- Packet types ---- */
enum pkt_type {
    PKT_FILE_HDR      = 1,
    PKT_FILE_HDR_ACK  = 2,
    PKT_DATA          = 3,
    PKT_IS_BLAST_OVER = 4,
    PKT_REC_MISS      = 5,
    PKT_DISCONNECT    = 6,
};

/* Inclusive record range. */
struct rec_range {
    uint32_t st_rec;
    uint32_t end_rec;
};

/* ---- In-memory packet bodies (NOT the wire layout) ---- */
struct file_hdr {
    uint64_t file_size;
    uint16_t rec_size;      /* 256, 512 or 1024 */
    uint16_t proposed_m;    /* M_MIN..M_MAX */
    char     filename[MAX_FILENAME_LEN + 1];  /* NUL-terminated in memory */
};

struct file_hdr_ack {
    uint16_t agreed_m;
};

struct data_pkt {
    uint8_t          nseg;
    struct rec_range seg[MAX_SEGS_PER_PKT];
    uint16_t         rec_size;   /* not on the wire; caller sets it */
    /* Serialize: points at nrecs*rec_size bytes to copy in.
     * Deserialize: points INTO the receive buffer (no copy). */
    const uint8_t   *records;
};

struct blast_over {
    uint32_t m_st;   /* first record of this blast */
    uint32_t m_fin;  /* last record of this blast (inclusive) */
};

/*
 * CHANGE (Step 0.3b): REC_MISS now carries m_st/m_fin, copied from the
 * IS_BLAST_OVER it answers.
 *
 * Why: UDP can delay and duplicate packets. If the sender times out and
 * re-sends IS_BLAST_OVER for blast k, two REC_MISS replies may come back,
 * and one can arrive late, while the sender is already on blast k+1. An
 * EMPTY late reply would look like "blast k+1 complete", and the sender
 * would move on without resending blast k+1's lost records -> corrupt file.
 *
 * Rule for the sender: ignore any REC_MISS whose (m_st, m_fin) does not
 * match the IS_BLAST_OVER it is currently waiting on.
 * Every missing range must lie inside [m_st, m_fin].
 */
struct rec_miss {
    uint32_t         m_st;      /* echoed from IS_BLAST_OVER */
    uint32_t         m_fin;     /* echoed from IS_BLAST_OVER */
    uint16_t         nranges;
    struct rec_range ranges[MAX_MISS_RANGES];
};

struct packet {
    uint8_t  type;   /* enum pkt_type */
    uint32_t seq;
    union {
        struct file_hdr     file_hdr;
        struct file_hdr_ack file_hdr_ack;
        struct data_pkt     data;
        struct blast_over   blast_over;
        struct rec_miss     rec_miss;
        /* DISCONNECT has no body */
    } u;
};

/* ---- API ----
 * pkt_serialize: writes p into buf. Returns bytes written, or -1 on error
 *                (bad field, or buf too small).
 * pkt_deserialize: parses len bytes of buf into out. Returns 0 or -1.
 *                For DATA, set out->u.data.rec_size BEFORE calling, because
 *                record size is not in the DATA packet (agreed in FILE_HDR).
 */
int pkt_serialize(const struct packet *p, uint8_t *buf, size_t buflen);
int pkt_deserialize(const uint8_t *buf, size_t len, struct packet *out);

/* Number of records covered by a DATA packet's segments. */
uint32_t data_nrecs(const struct data_pkt *d);

const char *pkt_type_name(uint8_t type);

/* ---- Byte-order helpers (big-endian) ---- */
void     put_u16(uint8_t *b, uint16_t v);
void     put_u32(uint8_t *b, uint32_t v);
void     put_u64(uint8_t *b, uint64_t v);
uint16_t get_u16(const uint8_t *b);
uint32_t get_u32(const uint8_t *b);
uint64_t get_u64(const uint8_t *b);

/* ---- Per-type body functions (internal; called by the dispatchers) ----
 * body/buflen exclude the 5-byte common header.
 * ser_* return body bytes written or -1; de_* return 0 or -1.
 */
/* Step 0.3a — Arsh — pkt_setup_data.c */
int ser_file_hdr(const struct file_hdr *h, uint8_t *body, size_t buflen);
int de_file_hdr(const uint8_t *body, size_t len, struct file_hdr *h);
int ser_file_hdr_ack(const struct file_hdr_ack *a, uint8_t *body, size_t buflen);
int de_file_hdr_ack(const uint8_t *body, size_t len, struct file_hdr_ack *a);
int ser_data(const struct data_pkt *d, uint8_t *body, size_t buflen);
int de_data(const uint8_t *body, size_t len, struct data_pkt *d);

/* Step 0.3b — Kritan — pkt_control.c */
int ser_blast_over(const struct blast_over *b, uint8_t *body, size_t buflen);
int de_blast_over(const uint8_t *body, size_t len, struct blast_over *b);
int ser_rec_miss(const struct rec_miss *m, uint8_t *body, size_t buflen);
int de_rec_miss(const uint8_t *body, size_t len, struct rec_miss *m);
/* DISCONNECT has an empty body: handled directly in packet.c. */

#endif /* BLAST_PACKET_H */
