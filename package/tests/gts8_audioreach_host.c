// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests of package/Gts8AudioReach.c: every packet the graph step (Gts8AudioGraph.cpp) sends. Run by scripts/check-gts8-audioreach.py.
#include <stdio.h>
#include <stdlib.h>
#include "../Gts8AudioReach.h"
#include "../ShengGpr.h"

static unsigned checks;
#define CHECK(x) do {if (!(x)) {fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1);} ++checks;} while (0)
static uint32_t le32(const uint8_t *p) {return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;}
static uint32_t le16(const uint8_t *p) {return (uint32_t)p[0] | (uint32_t)p[1] << 8;}

/* Walks the parameter blocks of an in-band command. */
static unsigned blocks(const uint8_t *pkt, uint32_t n, uint32_t *iid, uint32_t *id, const uint8_t **body)
{
    GprPacket p;
    CHECK(n && n <= GPR_MAX_PACKET && gpr_decode(pkt, n, &p) == GprOk && p.size == n);
    CHECK(p.payload_bytes >= 16 && le32(p.payload + 12) == p.payload_bytes - 16);
    unsigned count = 0;
    for (uint32_t at = 16; at < p.payload_bytes; ++count) {
        const uint32_t size = le32(p.payload + at + 8);
        CHECK(count < 8 && size % 8 == 0 && at + 16 + size <= p.payload_bytes && le32(p.payload + at + 12) == 0);
        iid[count] = le32(p.payload + at); id[count] = le32(p.payload + at + 4); body[count] = p.payload + at + 16;
        at += 16 + size;
    }
    return count;
}

int main(void)
{
    uint8_t b[GPR_MAX_PACKET];
    uint32_t iid[8], id[8];
    const uint8_t *d[8];
    const ArFormat f = {48000, 16, 4};
    GprPacket p;

    /* Device graph: one TDM sink in an endpoint container, no connections. */
    uint32_t n = ar_open_speaker_device(b, sizeof b, 0x2001, 7);
    CHECK(blocks(b, n, iid, id, d) == 5 && gpr_decode(b, n, &p) == GprOk && p.opcode == AR_OP_GRAPH_OPEN && p.token == 7);
    CHECK(p.src_port == 0x2001 && p.dst_port == AR_APM_IID && p.dst_domain == GPR_DOMAIN_ADSP && p.src_domain == GPR_DOMAIN_APPS);
    CHECK(le32(d[1] + 12) == 0x08001011 && le32(d[1] + 20) == 1 && le32(d[1] + 24) == 3);
    CHECK(le32(d[2] + 16) == 0x0700100E && le32(d[2] + 20) == AR_IID_SPEAKER_TDM && le32(d[3] + 20) == 1 && le32(d[3] + 24) == 0 && le32(d[4]) == 0);

    /* TDM interface: the words a stock SM7475 phone sends for its tertiary TDM are 0, 2, 0x10001, 7, 0x200004, 0, 1; this tablet's are
     * primary, data-out 0 and all four slots. */
    n = ar_config_speaker_device(b, sizeof b, 0x2001, 8, &f);
    CHECK(blocks(b, n, iid, id, d) == 3 && iid[0] == AR_IID_SPEAKER_TDM && id[0] == 0x0800101B && le32(d[0] - 8) == 32);
    static const uint32_t tdm[7] = {0, 0, 0x00000001, 0xf, 0x00200004, 0, 1};
    for (unsigned i = 0; i < 7; ++i) CHECK(le32(d[0] + 4 * i) == tdm[i]);
    CHECK(id[1] == 0x08001017 && le32(d[1]) == 48000 && le32(d[1] + 4) == 0x00040010 && le32(d[1] + 8) == 1);
    CHECK(id[2] == 0x08001018 && le32(d[2]) == 1);

    /* Stream graph: three modules in a decoder container, connected into the TDM sink. */
    n = ar_open_playback_stream(b, sizeof b, 0x2001, 9);
    CHECK(blocks(b, n, iid, id, d) == 5 && le32(d[1] + 24) == 2 && le32(d[2] + 12) == 3 && le32(d[4]) == 3);
    CHECK(le32(d[4] + 36) == AR_IID_PLAY_CNV && le32(d[4] + 40) == 1 && le32(d[4] + 44) == AR_IID_SPEAKER_TDM && le32(d[4] + 48) == 2);

    /* Formats: four channels FL FR LS RS; the payload size is exact. */
    static const uint8_t map[4] = {1, 2, 4, 5};
    n = ar_config_playback_stream(b, sizeof b, 0x2001, 10, &f);
    CHECK(blocks(b, n, iid, id, d) == 2 && iid[0] == AR_IID_PLAY_DEC && iid[1] == AR_IID_PLAY_CNV && id[1] == 0x08001008);
    CHECK(le32(d[0] + 8) == 20 && le16(d[0] + 22) == 1 && le16(d[1] + 22) == 3 && le16(d[1] + 26) == 4);
    for (unsigned i = 0; i < 4; ++i) CHECK(d[1][28 + i] == map[i]);
    n = ar_config_playback_shmem(b, sizeof b, 0x2001, 11, &f);
    CHECK(blocks(b, n, iid, id, d) == 1 && id[0] == 0x0800100C && gpr_decode(b, n, &p) == GprOk && p.dst_port == AR_IID_PLAY_SHMEM);
    CHECK(le32(d[0] + 8) == 20 && le32(d[0] + 12) == 48000 && le16(d[0] + 26) == 4);
    for (unsigned i = 0; i < 4; ++i) CHECK(d[0][28 + i] == map[i]);

    n = ar_graph_command(b, sizeof b, 0x2001, 12, AR_OP_GRAPH_START, AR_SG_SPEAKER);
    CHECK(blocks(b, n, iid, id, d) == 1 && id[0] == 0x08001005 && le32(d[0]) == 1 && le32(d[0] + 4) == AR_SG_SPEAKER);

    /* The bit clock and its release. */
    n = ar_prm_clock_attr(b, sizeof b, 0x2001, 13, AR_CLK_PRI_TDM_IBIT, 6144000, 1);
    CHECK(n && gpr_decode(b, n, &p) == GprOk && p.dst_port == AR_PRM_IID && p.opcode == AR_OP_PRM_REQUEST && le32(b + 44) == 0x0800102C);
    CHECK(le32(b + 48) == 20 && le32(b + 56) == 1 && le32(b + 60) == 0x200 && le32(b + 64) == 6144000 && le32(b + 68) == 1 && le32(b + 72) == 0);
    n = ar_prm_clock_attr(b, sizeof b, 0x2001, 14, AR_CLK_PRI_TDM_IBIT, 0, 1);
    CHECK(n && gpr_decode(b, n, &p) == GprOk && p.opcode == AR_OP_PRM_RELEASE && le32(b + 48) == 8 && le32(b + 60) == 0x200);

    /* The PCM buffer: address | stream index 1 << 32, one period of 480 frames x 4 x 16 bits, and the map and unmap around it. */
    n = ar_map(b, sizeof b, 0x2001, 15, 0x1d0001000ull, 0x8000);
    CHECK(n == 60 && gpr_decode(b, n, &p) == GprOk && p.opcode == AR_OP_MEM_MAP && p.dst_port == AR_APM_IID);
    CHECK(le32(b + 24) == 0x00010003 && le32(b + 32) == 0xd0001000 && le32(b + 36) == 1 && le32(b + 40) == 0x8000);
    n = ar_write(b, sizeof b, 0x2001, 0x10000, 0x1d0002000ull, 0x55, 3840);
    CHECK(n == 68 && gpr_decode(b, n, &p) == GprOk && p.token == 0x10000 && p.dst_port == AR_IID_PLAY_SHMEM && p.opcode == AR_OP_WRITE);
    CHECK(le32(b + 24) == 0xd0002000 && le32(b + 28) == 1 && le32(b + 32) == 0x55 && le32(b + 36) == 3840);
    n = ar_unmap(b, sizeof b, 0x2001, 16, 0x55);
    CHECK(n && gpr_decode(b, n, &p) == GprOk && p.opcode == AR_OP_MEM_UNMAP && le32(b + 24) == 0x55);

    /* Answers: a refusal keeps its status, a short packet is bad. */
    GprPacket r = {.dst_domain = GPR_DOMAIN_APPS, .src_domain = GPR_DOMAIN_ADSP, .src_port = 1, .dst_port = 0x2001, .token = 5, .opcode = GPR_OP_BASIC_RESULT};
    uint32_t words[2] = {AR_OP_GRAPH_OPEN, 2};
    ArAnswer a;
    n = gpr_encode(b, sizeof b, &r, words, 8);
    CHECK(ar_parse(b, n, &a) == ArBasicResult && a.result_opcode == AR_OP_GRAPH_OPEN && a.status == 2);
    CHECK(ar_parse(b, 10, &a) == ArBad && ar_open_playback_stream(b, 100, 1, 1) == 0);
    printf("PASS gts8 audioreach: %u checks\n", checks);
    return 0;
}
