/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test of Gts8Rndis.h: cc -fsanitize=address,undefined gts8_rndis_host.c */
#include <stdio.h>
#include <stdlib.h>
#include "../Gts8Rndis.h"
#define CHECK(c) do {if (!(c)) {printf("%s:%d: %s\n", __FILE__, __LINE__, #c); return 1;}} while (0)
int main(void) {
    uint8_t b[4096] = {0}; uint32_t at = 0, f, l; uint8_t in, out; uint16_t p;
    CHECK(rndis_make_initialize(b, 7) == 24 && rndis_get(b + 4) == 24 && rndis_get(b + 20) == 16384);
    CHECK(rndis_make_set(b, 8, RNDIS_OID_FILTER, RNDIS_FILTER) == 32 && rndis_get(b + 4) == 32 && rndis_get(b + 8 + rndis_get(b + 20)) == RNDIS_FILTER);
    memset(b, 0, 52); rndis_put(b, 0x80000002u); rndis_put(b + 4, 52); rndis_put(b + 8, 7); rndis_put(b + 36, 4000);
    CHECK(rndis_answer(b, 52, RNDIS_INITIALIZE, 7) == 0 && rndis_max_transfer(b, 52) == 4000 && rndis_answer(b, 52, RNDIS_INITIALIZE, 8) == 1 && rndis_answer(b, 8, 2, 7) == -1);
    rndis_put(b + 12, 0xc0000001u); CHECK(rndis_answer(b, 52, RNDIS_INITIALIZE, 7) == -1);
    uint32_t n = rndis_make_packet(b, 60, 512); CHECK(n == 104);
    n += rndis_make_packet(b + n, 1514, 512); CHECK(n == 104 + 1558);
    CHECK(rndis_next(b, n, &at, &f, &l) == 1 && f == 44 && l == 60 && rndis_next(b, n, &at, &f, &l) == 1 && f == 148 && l == 1514 && rndis_next(b, n, &at, &f, &l) == 0);
    CHECK(rndis_make_packet(b, 468, 512) == 513); at = 0;
    CHECK(rndis_next(b, 513, &at, &f, &l) == 1 && l == 468 && rndis_next(b, 513, &at, &f, &l) == 0);
    static const uint8_t c[] = {9,2,62,0,2,1,0,0x80,50, 9,4,0,0,1,224,1,3,0, 5,0x24,0,0x10,1, 7,5,0x82,3,8,0,9, 9,4,1,0,2,10,0,0,0, 7,5,0x81,2,0,2,0, 7,5,1,2,0,2,0};
    CHECK(rndis_endpoints(c, sizeof c, 1, &in, &out, &p) && in == 0x81 && out == 1 && p == 512 && !rndis_endpoints(c, sizeof c, 0, &in, &out, &p));
    CHECK(rndis_notify(c, sizeof c, 0, &p) == 0x82 && p == 8 && !rndis_notify(c, sizeof c, 1, &p));
    uint8_t mac[6]; CHECK(rndis_make_query(b, 9, RNDIS_OID_ADDRESS) == 28);
    memset(b, 0, 30); rndis_put(b + 16, 6); rndis_put(b + 20, 16); memcpy(b + 24, "\x02\x11\x22\x33\x44\x55", 6);
    CHECK(rndis_address(b, 30, mac) && mac[5] == 0x55 && !rndis_address(b, 29, mac)); b[24] = 3; CHECK(!rndis_address(b, 30, mac));
    srand(1);
    for (int r = 0; r < 2000000; ++r) {                        /* anything from the phone: no read outside the transfer */
        uint32_t size = (uint32_t)rand() % 200; uint8_t *x = malloc(size ? size : 1);
        for (uint32_t i = 0; i < size; ++i) x[i] = rand() % 3 ? 0 : (uint8_t)rand();
        if (size >= 60) {rndis_put(x, 1); rndis_put(x + 4, 44 + (uint32_t)rand() % 160); rndis_put(x + 8, (uint32_t)rand() % 60); rndis_put(x + 12, (uint32_t)rand() % 160); if (!(rand() % 9)) rndis_put(x + 8 + 4 * (rand() % 2), 0xfffffff0u + (uint32_t)rand() % 16);}
        at = 0; int steps = 0;
        while (rndis_next(x, size, &at, &f, &l) == 1) {CHECK(f <= size && l <= size - f && l >= 14 && ++steps < 100); volatile uint8_t sum = 0; for (uint32_t i = 0; i < l; ++i) sum = (uint8_t)(sum + x[f + i]);}
        rndis_endpoints(x, size, 1, &in, &out, &p); rndis_answer(x, size, 2, 1); rndis_max_transfer(x, size); rndis_notify(x, size, 0, &p); rndis_address(x, size, mac);
        free(x);
    }
    puts("PASS gts8 rndis");
    return 0;
}
