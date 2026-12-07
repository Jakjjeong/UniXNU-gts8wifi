/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "Gts8Cs35l45.h"

enum {
    DEVID = 0x0, GLOBAL_ENABLES = 0x2014, BLOCK_ENABLES = 0x2018, BLOCK_ENABLES2 = 0x201c, REFCLK_INPUT = 0x2c04, GLOBAL_SAMPLE_RATE = 0x2c0c,
    ASP_ENABLES1 = 0x4800, ASP_CONTROL2 = 0x4808, ASP_FRAME_CONTROL5 = 0x4820, ASP_DATA_CONTROL5 = 0x4840, DACPCM1_INPUT = 0x4c00,
    HVLV_CONFIG = 0x6400, AMP_PCM_CONTROL = 0x7000, AMP_GAIN = 0x7800, AMP_OUTPUT_MUTE = 0x7c04 /* S */,
    EINT_1 = 0xe010, EINT_3 = 0xe018, EINT_4 = 0xe01c, EINT_18 = 0xe054,
};
/* BLOCK_ENABLES: boost 5:4 (0 off with its FET off, 1 off with the FET on, 2 on), receiver mode 2, output stage 0 (L). */
#define BST_MASK 0x30u
#define BST_FET_OFF 0x00u
#define BST_FET_ON 0x10u
#define RCV_EN 0x4u
#define AMP_EN 0x1u
#define ASP_EN (1u << 27)
#define AMP_DRE_EN (1u << 20)
#define SYNC_EN (1u << 8)
#define GAIN_MASK 0x300u
#define GAIN_10DBV 0x000u
#define VOLUME_MASK 0x7ffu
/* 11-bit two's complement in 1/8 dB (L: a 1/4 dB scale on bits 10:1, -409 = -102.25 dB, bit 0 "beyond the resolution"): -160. */
#define VOLUME_M20DB 0x760u
#define HVLV_MASK 0x3u
#define HVLV_FORCE_LV 0x1u
#define PLL_LOCK (1u << 1)
#define PLL_UNLOCK (1u << 4)
/* Boost undervoltage 7, boost short 8, boost start-up 13 (S), overtemperature 17, battery undervoltage 29, output short 31. */
#define FAULT_1 (1u << 7 | 1u << 8 | 1u << 13 | 1u << 17 | 1u << 29 | 1u << 31)
#define FAULT_3 (1u << 25)                /* calibration; the PLL unlock flag joins it once the PLL has locked */
#define FAULT_18 (1u << 15 | 1u << 16)    /* global error, low-voltage supply */

/* The errata both drivers write after every reset (L cs35l45_patch, S cs35l45_init_patch; identical). */
static const struct {uint32_t reg, value;} kPatch[] = {
    {0x40, 0x55}, {0x40, 0xaa}, {0x44, 0x55}, {0x44, 0xaa}, {0x6480, 0x0830500a}, {0x7c60, 0x1000850b}, {0x382c, 0x007000d0},
    {0x6404, 0x0001b636}, {0x2c08, 0x9}, {0x6850, 0x0a30ffc4}, {0x3820, 0x00040100}, {0x3824, 0}, {0x7cfc, 0x62870004},
    {0x7c60, 0x1001850b}, {0x40, 0}, {0x44, 0}, {0x3808, 0xf0000003}, {0x380c, 0x08710220}, {0x2034, 0x00200000},
};

static int rd(const Cs45Bus *b, Cs45Report *r, uint32_t reg, uint32_t *value)
{
    if (b->stopped(b->context)) return Cs45Stopped;
    r->reg = reg;
    return b->read(b->context, r->address, reg, value) ? Cs45BusError : Cs45Ok;
}
static int wr(const Cs45Bus *b, Cs45Report *r, uint32_t reg, uint32_t value)
{
    if (b->stopped(b->context)) return Cs45Stopped;
    r->reg = reg;
    return b->write(b->context, r->address, reg, value) ? Cs45BusError : Cs45Ok;
}
/* The whole register must read back as written. */
static int set(const Cs45Bus *b, Cs45Report *r, uint32_t reg, uint32_t mask, uint32_t value)
{
    uint32_t now = 0, got = 0;
    int e = rd(b, r, reg, &now);
    const uint32_t want = (now & ~mask) | (value & mask);
    if (!e && want != now) e = wr(b, r, reg, want);
    if (!e) e = rd(b, r, reg, &got);
    if (!e && got != want) {r->want = want; r->got = got; e = Cs45Mismatch;}
    return e;
}
static int expect(const Cs45Bus *b, Cs45Report *r, uint32_t reg, uint32_t mask, uint32_t value, uint32_t *keep)
{
    uint32_t got = 0;
    const int e = rd(b, r, reg, &got);
    if (e) return e;
    if (keep) *keep = got;
    if ((got & mask) == value) return Cs45Ok;
    r->want = value; r->got = got & mask;
    return Cs45Mismatch;
}
/* What bounds the loudness, read from the chip. */
static int limits(const Cs45Bus *b, Cs45Report *r, uint32_t boost)
{
    int e = expect(b, r, AMP_GAIN, GAIN_MASK, GAIN_10DBV, &r->gain);
    if (!e) e = expect(b, r, AMP_PCM_CONTROL, VOLUME_MASK, VOLUME_M20DB, &r->volume);
    if (!e) e = expect(b, r, BLOCK_ENABLES, BST_MASK | RCV_EN | AMP_EN, boost | AMP_EN, &r->block);
    if (!e) e = expect(b, r, HVLV_CONFIG, HVLV_MASK, HVLV_FORCE_LV, &r->hvlv);
    if (!e) e = expect(b, r, BLOCK_ENABLES2, AMP_DRE_EN, 0, 0);
    return e;
}
static int faults(const Cs45Bus *b, Cs45Report *r, uint32_t mask3)
{
    int e = rd(b, r, EINT_1, &r->eint1);
    if (!e && (r->eint1 & FAULT_1)) {r->got = r->eint1 & FAULT_1; return Cs45Fault;}
    if (!e) e = rd(b, r, EINT_3, &r->eint3);
    if (!e && (r->eint3 & mask3)) {r->got = r->eint3 & mask3; return Cs45Fault;}
    if (!e) e = rd(b, r, EINT_18, &r->eint18);
    if (!e && (r->eint18 & FAULT_18)) {r->got = r->eint18 & FAULT_18; return Cs45Fault;}
    return e;
}
static void begin(Cs45Report *r, unsigned amp)
{
    r->address = (uint8_t)(CS45_FIRST_ADDRESS + amp);
    r->reg = r->want = r->got = 0;
}

/* One amplifier, still muted and off. */
static int configure(const Cs45Bus *b, unsigned target, Cs45Report *r)
{
    int e = Cs45Ok;
    begin(r, target);
    for (unsigned i = 0; i < sizeof kPatch / sizeof kPatch[0]; ++i) if ((e = wr(b, r, kPatch[i].reg, kPatch[i].value))) return e;
    /* Boost off, speaker mode, forced low-voltage operation, no dynamic range enhancement. Both drivers use boost off with forced low
     * voltage and without DRE in receiver mode (at 13 dBV); with the speaker output and 10 dBV the combination is inferred. */
    if ((e = set(b, r, BLOCK_ENABLES, BST_MASK | RCV_EN | AMP_EN, BST_FET_OFF | AMP_EN)) ||
        (e = set(b, r, HVLV_CONFIG, HVLV_MASK, HVLV_FORCE_LV)) ||
        (e = set(b, r, BLOCK_ENABLES2, AMP_DRE_EN | SYNC_EN | ASP_EN, ASP_EN)) ||
        (e = set(b, r, AMP_GAIN, GAIN_MASK, GAIN_10DBV)) || (e = set(b, r, AMP_PCM_CONTROL, VOLUME_MASK, VOLUME_M20DB)))
        return e;
    /* The serial port as Samsung's board runs it (S: DSP_A, inverted bit clock, normal frame sync, clocks from the SoC), 32-bit slots with
     * 16-bit samples at 48 kHz; only the receive channel 1 is on, in this amplifier's own slot (the slot numbers are ours). */
    if ((e = set(b, r, ASP_CONTROL2, 0xff000000u | 0x700u | 1u << 6 | 1u << 4 | 1u << 2 | 1u, 32u << 24 | 1u << 6)) ||
        (e = set(b, r, ASP_DATA_CONTROL5, 0x3f, 16)) || (e = set(b, r, ASP_FRAME_CONTROL5, 0x3f, target)) ||
        (e = set(b, r, GLOBAL_SAMPLE_RATE, 0x1f, 3)) || (e = set(b, r, DACPCM1_INPUT, 0x7f, 0x08)) ||
        (e = set(b, r, ASP_ENABLES1, 1u << 17 | 1u << 16 | 0x1f, 1u << 16)))
        return e;
    /* The PLL's reference: the bit clock at 6.144 MHz (code 0x28), enabled, closed loop. It is the reset value (L): only checked. */
    if ((e = expect(b, r, REFCLK_INPUT, 1u << 16 | 1u << 11 | 0x7e0u | 0x10u | 0x7u, 0x28u << 5 | 0x10u, &r->refclk))) return e;
    return limits(b, r, BST_FET_OFF);
}

int cs45_prepare_set(const Cs45Bus *b, unsigned targets, Cs45Report *r)
{
    int e = Cs45Ok;
    *r = (Cs45Report){0};
    if (!targets || targets >> CS45_AMPS) return Cs45WrongChip;
    for (unsigned amp = 0; amp < CS45_AMPS; ++amp) {
        uint32_t id = 0, boot = 0;
        begin(r, amp);
        if ((e = rd(b, r, EINT_4, &boot))) return e;
        if (!(boot & 2u)) {r->got = boot; return Cs45NotReady;}
        if ((e = rd(b, r, DEVID, &id))) return e;
        if (id != 0x35a450 && id != 0x35a460) {r->got = id; return Cs45WrongChip;}
        if ((e = set(b, r, GLOBAL_ENABLES, 1, 0)) || (e = set(b, r, AMP_OUTPUT_MUTE, 1, 1))) return e;
        if (!(targets >> amp & 1) && ((e = set(b, r, BLOCK_ENABLES, BST_MASK | AMP_EN, 0)) || (e = set(b, r, DACPCM1_INPUT, 0x7f, 0)))) return e;
    }
    for (unsigned amp = 0; amp < CS45_AMPS; ++amp) if ((targets >> amp & 1) && (e = configure(b, amp, r))) return e;
    return Cs45Ok;
}
int cs45_prepare(const Cs45Bus *b, unsigned target, Cs45Report *r) {return cs45_prepare_set(b, target < CS45_AMPS ? 1u << target : 0, r);}

int cs45_enable(const Cs45Bus *b, unsigned target, Cs45Report *r)
{
    begin(r, target);
    int e = limits(b, r, BST_FET_OFF);
    if (!e) e = wr(b, r, EINT_1, FAULT_1);
    if (!e) e = wr(b, r, EINT_3, FAULT_3 | PLL_LOCK | PLL_UNLOCK);
    if (!e) e = wr(b, r, EINT_18, FAULT_18);
    if (!e) e = faults(b, r, FAULT_3);
    if (!e) e = wr(b, r, GLOBAL_ENABLES, 1);
    if (e) return e;
    b->sleep_ms(b->context, 6);                                  /* L, S: 5 ms after the global enable */
    /* S cs35l45_global_en_ev: with the boost off its FET is turned on after the global enable. */
    if ((e = set(b, r, BLOCK_ENABLES, BST_MASK, BST_FET_ON))) return e;
    for (unsigned i = 0;; ++i) {
        if ((e = faults(b, r, FAULT_3))) return e;
        if (r->eint3 & PLL_LOCK) break;
        if (i == 10) {r->reg = EINT_3; r->got = r->eint3; return Cs45NoLock;}
        b->sleep_ms(b->context, 5);
    }
    if ((e = wr(b, r, EINT_3, PLL_UNLOCK))) return e;            /* it may have risen while the PLL started */
    if ((e = limits(b, r, BST_FET_ON)) || (e = cs45_check(b, target, r))) return e;
    return set(b, r, AMP_OUTPUT_MUTE, 1, 0);
}

int cs45_check(const Cs45Bus *b, unsigned target, Cs45Report *r)
{
    begin(r, target);
    return faults(b, r, FAULT_3 | PLL_UNLOCK);
}

int cs45_settle(const Cs45Bus *b, unsigned target, Cs45Report *r)
{
    begin(r, target);
    int e = wr(b, r, EINT_1, ~FAULT_1);
    if (!e) e = wr(b, r, EINT_3, ~(FAULT_3 | PLL_UNLOCK));
    if (!e) e = wr(b, r, EINT_18, ~FAULT_18);
    return e;
}

int cs45_disable(const Cs45Bus *b, unsigned target, Cs45Report *r)
{
    begin(r, target);
    int first = set(b, r, AMP_OUTPUT_MUTE, 1, 1);
    int e = set(b, r, BLOCK_ENABLES, BST_MASK | AMP_EN, BST_FET_OFF);
    if (!first) first = e;
    b->sleep_ms(b->context, 3);                                  /* L, S: 3 ms before the global disable */
    e = set(b, r, GLOBAL_ENABLES, 1, 0);
    return first ? first : e;
}

/* round(3276 sin(2 pi n / 48)), n = 0..12 */
static const int16_t kQuarter[13] = {0, 428, 848, 1254, 1638, 1994, 2316, 2599, 2837, 3027, 3164, 3248, 3276};

int16_t cs45_tone_sample(uint32_t n)
{
    if (n >= CS45_TONE_FRAMES) return 0;
    const uint32_t p = n % 48, half = p % 24;
    int32_t v = kQuarter[half <= 12 ? half : 24 - half];
    const uint32_t left = CS45_TONE_FRAMES - 1 - n, edge = n < left ? n : left;
    if (edge < CS45_TONE_RAMP) v = v * (int32_t)edge / (int32_t)CS45_TONE_RAMP;
    return (int16_t)(p < 24 ? v : -v);
}
void cs45_fill(int16_t *out, uint32_t frames, uint32_t first, unsigned slot)
{
    for (uint32_t i = 0; i < frames; ++i)
        for (unsigned c = 0; c < CS45_AMPS; ++c) out[CS45_AMPS * i + c] = c == slot ? cs45_tone_sample(first + i) : 0;
}
int cs45_within_limits(const volatile int16_t *in, uint32_t frames, unsigned slot)
{
    for (uint32_t i = 0; i < frames; ++i)
        for (unsigned c = 0; c < CS45_AMPS; ++c) {
            const int32_t v = in[CS45_AMPS * i + c], limit = c == slot ? CS45_TONE_PEAK : 0;
            if (v > limit || v < -limit) return 0;
        }
    return 1;
}
