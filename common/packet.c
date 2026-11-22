/*
 * packet.c — byte-order helpers, common header, and per-type dispatch.
 * The per-type bodies live in pkt_setup_data.c (Arsh) and pkt_control.c (Kritan).
 */
#include "packet.h"

/* ---- Byte-order helpers ---- */
void put_u16(uint8_t *b, uint16_t v) {
    b[0] = (uint8_t)(v >> 8);
    b[1] = (uint8_t)v;
}

void put_u32(uint8_t *b, uint32_t v) {
    b[0] = (uint8_t)(v >> 24);
    b[1] = (uint8_t)(v >> 16);
    b[2] = (uint8_t)(v >> 8);
    b[3] = (uint8_t)v;
}

void put_u64(uint8_t *b, uint64_t v) {
    put_u32(b, (uint32_t)(v >> 32));
    put_u32(b + 4, (uint32_t)v);
}

uint16_t get_u16(const uint8_t *b) {
    return (uint16_t)((b[0] << 8) | b[1]);
}

uint32_t get_u32(const uint8_t *b) {
    return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) |
           ((uint32_t)b[2] << 8)  |  (uint32_t)b[3];
}

uint64_t get_u64(const uint8_t *b) {
    return ((uint64_t)get_u32(b) << 32) | get_u32(b + 4);
}

/* ---- Misc ---- */
uint32_t data_nrecs(const struct data_pkt *d) {
    uint32_t n = 0;
    for (int i = 0; i < d->nseg; i++)
        n += d->seg[i].end_rec - d->seg[i].st_rec + 1;
    return n;
}

const char *pkt_type_name(uint8_t type) {
    switch (type) {
    case PKT_FILE_HDR:      return "FILE_HDR";
    case PKT_FILE_HDR_ACK:  return "FILE_HDR_ACK";
    case PKT_DATA:          return "DATA";
    case PKT_IS_BLAST_OVER: return "IS_BLAST_OVER";
    case PKT_REC_MISS:      return "REC_MISS";
    case PKT_DISCONNECT:    return "DISCONNECT";
    default:                return "UNKNOWN";
    }
}

/* ---- Dispatch ---- */
int pkt_serialize(const struct packet *p, uint8_t *buf, size_t buflen) {
    if (buflen < PKT_HDR_LEN)
        return -1;
    buf[0] = p->type;
    put_u32(buf + 1, p->seq);

    uint8_t *body = buf + PKT_HDR_LEN;
    size_t room = buflen - PKT_HDR_LEN;
    int n;

    switch (p->type) {
    case PKT_FILE_HDR:      n = ser_file_hdr(&p->u.file_hdr, body, room); break;
    case PKT_FILE_HDR_ACK:  n = ser_file_hdr_ack(&p->u.file_hdr_ack, body, room); break;
    case PKT_DATA:          n = ser_data(&p->u.data, body, room); break;
    case PKT_IS_BLAST_OVER: n = ser_blast_over(&p->u.blast_over, body, room); break;
    case PKT_REC_MISS:      n = ser_rec_miss(&p->u.rec_miss, body, room); break;
    case PKT_DISCONNECT:    n = 0; break;
    default:                return -1;
    }
    return n < 0 ? -1 : PKT_HDR_LEN + n;
}

int pkt_deserialize(const uint8_t *buf, size_t len, struct packet *out) {
    if (len < PKT_HDR_LEN)
        return -1;
    out->type = buf[0];
    out->seq = get_u32(buf + 1);

    const uint8_t *body = buf + PKT_HDR_LEN;
    size_t blen = len - PKT_HDR_LEN;

    switch (out->type) {
    case PKT_FILE_HDR:      return de_file_hdr(body, blen, &out->u.file_hdr);
    case PKT_FILE_HDR_ACK:  return de_file_hdr_ack(body, blen, &out->u.file_hdr_ack);
    case PKT_DATA:          return de_data(body, blen, &out->u.data);
    case PKT_IS_BLAST_OVER: return de_blast_over(body, blen, &out->u.blast_over);
    case PKT_REC_MISS:      return de_rec_miss(body, blen, &out->u.rec_miss);
    case PKT_DISCONNECT:    return blen == 0 ? 0 : -1;
    default:                return -1;
    }
}
