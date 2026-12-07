// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests of package/Gts8Cs35l45.c: the amplifier sequence on simulated chips, with every transfer failing once, every checked register
// stuck and every fault bit, and the tone's level, length, ramps and channel.
#include "gts8_fake_amps.h"
#include "../Gts8Cs35l45.h"

static int stopAt = -1;
static void nap(void *c, uint32_t ms) {(void)c; (void)ms;}
static int stopped(void *c) {(void)c; return stopAt >= 0 && (int)fakeOps >= stopAt;}
static const Cs45Bus bus = {0, fakeRead, fakeWrite, nap, stopped};
static int up(unsigned target, Cs45Report *r)
{
    fakeReset(); fakeOps = 0; fakeAudible = 0;
    const int e = cs45_prepare(&bus, target, r);
    CHECK(!fakeAudible);
    return e ? e : cs45_enable(&bus, target, r);
}

int main(void)
{
    Cs45Report r;
    for (unsigned t = 0; t < 4; ++t) {
        CHECK(up(t, &r) == Cs45Ok && fakeAudible == 1u << t && fakeOn(t));
        CHECK(r.gain == 0x2000 && r.volume == 0x00100760 && (r.block & 0x35) == 0x11 && (r.hvlv & 3) == 1);
        CHECK(*fakeReg(t, 0x4808) == 0x20180040 && *fakeReg(t, 0x4840) == 16 && *fakeReg(t, 0x4800) == 0x10000 && *fakeReg(t, 0x201c) == 0x08000010);
        for (unsigned o = 0; o < 4; ++o) if (o != t)
            CHECK(!(*fakeReg(o, 0x2014) & 1) && !(*fakeReg(o, 0x2018) & 0x31) && (*fakeReg(o, 0x7c04) & 1) && !*fakeReg(o, 0x4c00));
        CHECK(cs45_check(&bus, t, &r) == Cs45Ok);
        /* every fault bit, and a lost bit clock */
        static const uint32_t f[][2] = {{0xe010, 1u << 7}, {0xe010, 1u << 8}, {0xe010, 1u << 13}, {0xe010, 1u << 17}, {0xe010, 1u << 29}, {0xe010, 1u << 31},
                                        {0xe018, 1u << 25}, {0xe018, 1u << 4}, {0xe054, 1u << 15}, {0xe054, 1u << 16}};
        for (unsigned i = 0; i < sizeof f / sizeof f[0]; ++i) {
            *fakeReg(t, f[i][0]) |= f[i][1];
            CHECK(cs45_check(&bus, t, &r) == Cs45Fault && r.reg == f[i][0] && r.got == f[i][1]);
            *fakeReg(t, f[i][0]) &= ~f[i][1];
        }
        CHECK(cs45_disable(&bus, t, &r) == Cs45Ok && !fakeOn(t) && !(*fakeReg(t, 0x2014) & 1) && !(*fakeReg(t, 0x2018) & 0x31) && (*fakeReg(t, 0x7c04) & 1));
    }
    CHECK(up(1, &r) == Cs45Ok);
    const unsigned total = fakeOps;

    /* every transfer failing once, and the cutoff firing before every transfer: an error, and never audible before the last write */
    for (unsigned i = 0; i < total; ++i) {
        fakeFailAt = (int)i;
        CHECK(up(1, &r) == Cs45BusError && (!fakeAudible || i == total - 1));
        fakeFailAt = -1; stopAt = (int)i;
        CHECK(up(1, &r) == Cs45Stopped && (!fakeAudible || i == total - 1));
        stopAt = -1;
    }
    /* what bounds the loudness reads back wrong: refused before the output is on */
    static const uint32_t stuck[][2] = {{0x7800, 0x2300}, {0x7800, 0x2100}, {0x7000, 0x00100000}, {0x7000, 0x00100761}, {0x2018, 0x3323}, {0x2018, 0x3305},
                                        {0x6400, 0x00440017}, {0x201c, 0x08100010}, {0x2c04, 0x530}, {0x7c04, 0}};
    for (unsigned i = 0; i < sizeof stuck / sizeof stuck[0]; ++i) {
        fakeStuckReg = stuck[i][0]; fakeStuckValue = stuck[i][1];
        CHECK(up(2, &r) == Cs45Mismatch && r.reg == stuck[i][0] && !fakeAudible);
    }
    fakeStuckReg = 0; fakeStuckValue = 0x35a40; CHECK(up(2, &r) == Cs45WrongChip && !fakeAudible);
    fakeStuckReg = 0xe01c; fakeStuckValue = 1; CHECK(up(2, &r) == Cs45NotReady && !fakeAudible);
    fakeStuckReg = 0xe010; fakeStuckValue = 1u << 17; CHECK(up(2, &r) == Cs45Fault && !fakeAudible);
    fakeStuckReg = 0xffffffff;
    fakeNoLock = 1; CHECK(up(2, &r) == Cs45NoLock && !fakeAudible); fakeNoLock = 0;
    CHECK(cs45_prepare(&bus, 4, &r) == Cs45WrongChip);

    /* the tone: level, 1 kHz, ramps, silence at both ends and after */
    int peak = 0, crossings = 0, step = 0, last = 0;
    for (uint32_t n = 0; n < CS45_TONE_FRAMES + 1000; ++n) {
        const int v = cs45_tone_sample(n), a = v < 0 ? -v : v, s = v - last < 0 ? last - v : v - last;
        if (a > peak) peak = a;
        if (s > step) step = s;
        if (last <= 0 && v > 0) ++crossings;
        if (n < 480) CHECK(a <= 3276 * 480 / 960);
        if (n >= CS45_TONE_FRAMES - 48) CHECK(a <= 3276 * 48 / 960);
        if (n >= CS45_TONE_FRAMES) CHECK(!v);
        last = v;
    }
    CHECK(peak == CS45_TONE_PEAK && crossings == 300 && step <= 428 && !cs45_tone_sample(0) && !cs45_tone_sample(CS45_TONE_FRAMES - 1));
    int16_t p[480 * 4];
    for (unsigned slot = 0; slot <= 4; ++slot) {
        cs45_fill(p, 480, 4800, slot);
        for (unsigned i = 0; i < 480 * 4; ++i) if (i % 4 != slot) CHECK(!p[i]);
        CHECK(cs45_within_limits(p, 480, slot));
        if (slot < 4) {CHECK(!cs45_within_limits(p, 480, 4) && !cs45_within_limits(p, 480, (slot + 1) % 4)); p[4 * 7 + slot] = CS45_TONE_PEAK + 1; CHECK(!cs45_within_limits(p, 480, slot));}
    }
    printf("PASS gts8 tone: %u checks, %u transfers per power-up\n", checks, total);
    return 0;
}
