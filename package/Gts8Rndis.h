/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Remote NDIS (the USB tethering of Android phones): the messages of the control and the data channel, after Microsoft's published
 * specification [MS-RNDIS]. Pure functions over bytes, no hardware: the same code in the kernel (Gts8Ethernet.cpp) and in the host test
 * (tests/gts8_rndis_host.c). Everything that comes from the phone is checked before it is used. */
#ifndef GTS8_RNDIS_H
#define GTS8_RNDIS_H
#include <stdint.h>
#include <string.h>

#define RNDIS_PACKET 1u
#define RNDIS_INITIALIZE 2u
#define RNDIS_QUERY 4u
#define RNDIS_SET 5u
#define RNDIS_INDICATE 7u
#define RNDIS_KEEPALIVE 8u
#define RNDIS_COMPLETE 0x80000000u
#define RNDIS_OID_FILTER 0x0001010eu
#define RNDIS_OID_ADDRESS 0x01010101u /* 802.3 permanent address: the one the phone gives its host */
#define RNDIS_FILTER 0x0fu            /* directed, multicast, all multicast, broadcast */
#define RNDIS_HEADER 44u
#define RNDIS_FRAME_MIN 14u
#define RNDIS_FRAME_MAX 1518u
#define RNDIS_CONTROL_BYTES 1025u
#define RNDIS_TRANSFER 16384u         /* the largest transfer we take: told to the phone, and the size of our read */

static inline uint32_t rndis_get(const uint8_t *p) {return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;}
static inline void rndis_put(uint8_t *p, uint32_t v) {p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);}

static inline uint32_t rndis_make_initialize(uint8_t *b, uint32_t id) {
    const uint32_t w[6] = {RNDIS_INITIALIZE, 24, id, 1, 0, RNDIS_TRANSFER};
    for (unsigned i = 0; i < 6; ++i) rndis_put(b + 4 * i, w[i]);
    return 24;
}
static inline uint32_t rndis_make_set(uint8_t *b, uint32_t id, uint32_t oid, uint32_t value) {
    const uint32_t w[8] = {RNDIS_SET, 32, id, oid, 4, 20, 0, value};   /* the offset counts from the request id */
    for (unsigned i = 0; i < 8; ++i) rndis_put(b + 4 * i, w[i]);
    return 32;
}
static inline uint32_t rndis_make_query(uint8_t *b, uint32_t id, uint32_t oid) {
    const uint32_t w[7] = {RNDIS_QUERY, 28, id, oid, 0, 20, 0};
    for (unsigned i = 0; i < 7; ++i) rndis_put(b + 4 * i, w[i]);
    return 28;
}
/* From a good query answer: a usable unicast Ethernet address. */
static inline int rndis_address(const uint8_t *b, uint32_t n, uint8_t out[6]) {
    if (n < 24 || rndis_get(b + 16) < 6) return 0;
    const uint32_t offset = rndis_get(b + 20);
    if (offset > n - 8 || n - 8 - offset < 6) return 0;
    const uint8_t *a = b + 8 + offset;
    memcpy(out, a, 6);
    return !(a[0] & 1) && (a[0] | a[1] | a[2] | a[3] | a[4] | a[5]);
}
/* The answer to request type/id: 0 ok, 1 another message (read on), -1 refused or malformed. */
static inline int rndis_answer(const uint8_t *b, uint32_t n, uint32_t type, uint32_t id) {
    if (n < 12) return -1;
    if (rndis_get(b) != (type | RNDIS_COMPLETE) || rndis_get(b + 8) != id) return 1;
    return n >= 16 && rndis_get(b + 4) <= n && rndis_get(b + 12) == 0 ? 0 : -1;
}
/* From a good initialize answer: the largest transfer the phone takes. */
static inline uint32_t rndis_max_transfer(const uint8_t *b, uint32_t n) {return n >= 40 ? rndis_get(b + 36) : 0;}

/* The header of one frame of length bytes, which follows it. A transfer that would end on a full USB packet gets one more zero byte, as Linux's host
 * side sends it. Returns the bytes to send; b holds at least RNDIS_HEADER + length + 1. */
static inline uint32_t rndis_make_packet(uint8_t *b, uint32_t length, uint32_t usbPacket) {
    memset(b, 0, RNDIS_HEADER);
    rndis_put(b, RNDIS_PACKET);
    rndis_put(b + 4, RNDIS_HEADER + length);
    rndis_put(b + 8, RNDIS_HEADER - 8);
    rndis_put(b + 12, length);
    uint32_t n = RNDIS_HEADER + length;
    if (usbPacket && n % usbPacket == 0) b[n++] = 0;
    return n;
}
/* The next frame of a received transfer of n bytes, from *at on; *at moves behind its message. 1 a frame, 0 the end, -1 malformed (drop the rest). */
static inline int rndis_next(const uint8_t *b, uint32_t n, uint32_t *at, uint32_t *frame, uint32_t *length) {
    while (*at < n && n - *at >= 8) {
        const uint8_t *m = b + *at;
        const uint32_t left = n - *at, type = rndis_get(m), size = rndis_get(m + 4);
        if (size == 0 && type == 0) return 0;                  /* padding */
        if (size < 8 || size > left) return -1;
        if (type != RNDIS_PACKET) {*at += size; continue;}
        if (size < RNDIS_HEADER) return -1;
        const uint32_t offset = rndis_get(m + 8), bytes = rndis_get(m + 12);
        if (offset > size - 8 || bytes > size - 8 - offset) return -1;
        *frame = *at + 8 + offset;
        *length = bytes;
        *at += size;
        if (bytes >= RNDIS_FRAME_MIN && bytes <= RNDIS_FRAME_MAX) return 1;
    }
    return 0;
}
/* The interrupt-in endpoint of interface number, setting 0; 0 when there is none. */
static inline uint8_t rndis_notify(const uint8_t *c, uint32_t total, uint8_t number, uint16_t *packet) {
    int here = 0;
    for (uint32_t i = 0; i + 2 <= total && c[i] >= 2 && c[i] <= total - i; i += c[i]) {
        if (c[i + 1] == 4 && c[i] >= 9) here = c[i + 2] == number && c[i + 3] == 0;
        else if (here && c[i + 1] == 5 && c[i] >= 7 && (c[i + 3] & 3) == 3 && c[i + 2] & 0x80) {
            *packet = (uint16_t)((c[i + 4] | c[i + 5] << 8) & 0x7ff);
            return c[i + 2];
        }
    }
    return 0;
}
/* The bulk endpoints of interface number, setting 0, in a configuration descriptor of total bytes. 1 when both are there. */
static inline int rndis_endpoints(const uint8_t *c, uint32_t total, uint8_t number, uint8_t *in, uint8_t *out, uint16_t *packet) {
    int here = 0;
    *in = *out = 0;
    *packet = 0;
    for (uint32_t i = 0; i + 2 <= total && c[i] >= 2 && c[i] <= total - i; i += c[i]) {
        if (c[i + 1] == 4 && c[i] >= 9) here = c[i + 2] == number && c[i + 3] == 0;
        else if (here && c[i + 1] == 5 && c[i] >= 7 && (c[i + 3] & 3) == 2) {
            if (c[i + 2] & 0x80) *in = c[i + 2];
            else {*out = c[i + 2]; *packet = (uint16_t)((c[i + 4] | c[i + 5] << 8) & 0x7ff);}
        }
    }
    return *in && *out && *packet;
}
#endif
