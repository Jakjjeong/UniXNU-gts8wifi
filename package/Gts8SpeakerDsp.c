/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "Gts8SpeakerDsp.h"

/* b0, b1, b2, a1, a2 of the two sections (Q 0.5412 and 1.3066) at 48 kHz, 29 fraction bits. */
static const int32_t kCut[2][5] = {
    {524103817, -1048207635, 524103817, -1048028007, 511516351},
    {531455083, -1062910166, 531455083, -1062728018, 526221401},
};
/* 10^(-(96 - v) / 40) x 65536; 0 is silence. */
static const uint32_t kVolume[SPK_VOLUME_MAX + 1] = {
    0, 276, 293, 310, 328, 348, 369, 390, 414, 438, 464, 491, 521, 551, 584, 619,
    655, 694, 735, 779, 825, 874, 926, 981, 1039, 1100, 1165, 1234, 1308, 1385, 1467, 1554,
    1646, 1744, 1847, 1957, 2072, 2195, 2325, 2463, 2609, 2764, 2927, 3101, 3285, 3479, 3685, 3904,
    4135, 4380, 4640, 4915, 5206, 5514, 5841, 6187, 6554, 6942, 7353, 7789, 8250, 8739, 9257, 9806,
    10387, 11002, 11654, 12345, 13076, 13851, 14672, 15541, 16462, 17437, 18471, 19565, 20724, 21952, 23253, 24631,
    26090, 27636, 29274, 31008, 32846, 34792, 36854, 39037, 41350, 43801, 46396, 49145, 52057, 55142, 58409, 61870,
    65536};

void spk_reset(SpkState *s) {*s = (SpkState){0};}

int32_t spk_from_float(uint32_t bits)
{
    const uint32_t exponent = bits >> 23 & 0xff, mantissa = (bits & 0x7fffff) | 0x800000;
    if (exponent == 0xff && (bits & 0x7fffff)) return 0;
    if (exponent < 127 - 24) return 0;                                                   /* below one step */
    /* 1.0 is exponent 127 and 0x800000 (2^23) here: the mantissa itself. */
    const int32_t v = exponent >= 127 ? 0x7fffff : (int32_t)(mantissa >> (127 - exponent));
    return bits >> 31 ? -v : v;
}

uint32_t spk_volume(int value) {return kVolume[value < 0 ? 0 : value > SPK_VOLUME_MAX ? SPK_VOLUME_MAX : value];}

unsigned spk_left_slots(unsigned rotate)
{
    /* The names are those of the tablet held wide (v153a: with front-left and front-right as one channel it came from both sides). Slots 1
     * (front-left) and 0 (rear-left) share one short edge, 3 and 2 the other. With gts8-rotate=1 the first pair is taken to be on the
     * display's left (v152a: the user heard front-left, front-right, rear-left, rear-right in that order); 3 is the other way up. Upright
     * (0) is derived from that: the rear pair is on the left. */
    const unsigned left = rotate == 1 ? 1u << 1 | 1u << 0 : rotate == 3 ? 1u << 3 | 1u << 2 : 1u << 0 | 1u << 2;
    return SPK_SWAP_SIDES ? ~left & 0xfu : left;
}

/* Direct form 1 in 64 bits; what the shift drops is carried to the next sample, so nothing is left hanging at low frequencies. */
static int32_t biquad(SpkBiquad *q, const int32_t *c, int32_t x)
{
    const int64_t sum = (int64_t)c[0] * x + (int64_t)c[1] * q->x1 + (int64_t)c[2] * q->x2 - (int64_t)c[3] * q->y1 - (int64_t)c[4] * q->y2 + q->rest;
    int64_t y = sum >> 29;
    q->rest = (int32_t)(sum - y * ((int64_t)1 << 29));
    if (y > 0x3ffffff) y = 0x3ffffff;                                                     /* 18 dB above full scale */
    if (y < -0x3ffffff) y = -0x3ffffff;
    q->x2 = q->x1; q->x1 = x; q->y2 = q->y1; q->y1 = (int32_t)y;
    return (int32_t)y;
}

void spk_process(SpkState *s, const int32_t *in, int16_t *out, uint32_t frames, uint32_t volume, unsigned left_slots)
{
    const uint32_t target = volume << 15;                                                 /* 65536 becomes 2^31 */
    for (uint32_t i = 0; i < frames; ++i) {
        int16_t side[2];
        /* About 10 ms towards the volume asked for: no step, no click. */
        if (s->gain < target) {const uint32_t d = (target - s->gain) >> 9; s->gain += d ? d : target - s->gain;}
        else {const uint32_t d = (s->gain - target) >> 9; s->gain -= d ? d : s->gain - target;}
        for (unsigned c = 0; c < 2; ++c) {
            const int32_t y = biquad(&s->cut[c][1], kCut[1], biquad(&s->cut[c][0], kCut[0], in[2 * i + c]));
            /* 24-bit sample x gain of 2^31 x SPK_PEAK / 2^23 */
            const int64_t scaled = ((int64_t)y * (int32_t)(s->gain >> 8)) >> 7;           /* 16 more fraction bits */
            int64_t v = (scaled * SPK_PEAK + ((int64_t)1 << 38)) >> 39;
            if (v > SPK_PEAK) {v = SPK_PEAK; s->clipped++;}
            if (v < -SPK_PEAK) {v = -SPK_PEAK; s->clipped++;}
            side[c] = (int16_t)v;
            if (v < 0) v = -v;
            if (v > s->peak) s->peak = (int32_t)v;
        }
        for (unsigned n = 0; n < SPK_SPEAKERS; ++n) out[SPK_SPEAKERS * i + n] = side[left_slots >> n & 1 ? 0 : 1];
    }
}

int spk_within_cap(const volatile int16_t *p, uint32_t frames)
{
    for (uint32_t i = 0; i < frames * SPK_SPEAKERS; ++i) {const int32_t v = p[i]; if (v > SPK_PEAK || v < -SPK_PEAK) return 0;}
    return 1;
}
