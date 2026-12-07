// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests of package/Gts8SpeakerDsp.c: the conversion, the low cut's response, the volume, the cap under the worst inputs, the sides.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../Gts8SpeakerDsp.h"
static unsigned checks;
#define CHECK(x) do {if (!(x)) {fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1);} ++checks;} while (0)
static uint32_t bits(float f) {uint32_t b; memcpy(&b, &f, 4); return b;}
static int32_t in[2 * 48000];
static int16_t out[4 * 48000];
/* The peak of the second half second of a sine on the left channel, in dB below the cap. */
static double level(double hz, double amplitude, uint32_t volume)
{
    SpkState s; spk_reset(&s);
    for (int i = 0; i < 48000; ++i) {in[2 * i] = (int32_t)(amplitude * 8388607 * sin(2 * M_PI * hz * i / 48000)); in[2 * i + 1] = 0;}
    for (int at = 0; at < 48000; at += 480) spk_process(&s, in + 2 * at, out + 4 * at, 480, volume, 0xa);
    int peak = 0;
    for (int i = 24000; i < 48000; ++i) {if (abs(out[4 * i + 1]) > peak) peak = abs(out[4 * i + 1]); CHECK(!out[4 * i] && !out[4 * i + 2] && out[4 * i + 1] == out[4 * i + 3]);}
    CHECK(spk_within_cap(out, 48000));
    return 20 * log10((peak ? peak : 0.5) / (double)SPK_PEAK);
}
int main(void)
{
    CHECK(SPK_PEAK == 26022 && SPK_RING % SPK_PERIOD == 0);
    CHECK(spk_from_float(bits(0.f)) == 0 && spk_from_float(bits(-0.f)) == 0 && spk_from_float(bits(1.f)) == 8388607 && spk_from_float(bits(-1.f)) == -8388607);
    CHECK(spk_from_float(bits(1e30f)) == 8388607 && spk_from_float(bits(-INFINITY)) == -8388607 && spk_from_float(bits(NAN)) == 0 && spk_from_float(bits(1e-30f)) == 0);
    for (int i = 0; i < 200000; ++i) {const float f = (float)(rand() / (double)RAND_MAX * 2 - 1); CHECK(fabs(spk_from_float(bits(f)) - f * 8388608.) <= 1.01);}
    CHECK(spk_volume(0) == 0 && spk_volume(-5) == 0 && spk_volume(96) == 65536 && spk_volume(500) == 65536);
    for (int v = 2; v <= 96; ++v) CHECK(spk_volume(v) > spk_volume(v - 1) && fabs(20 * log10(spk_volume(v) / 65536.) + (96 - v) * 0.5) < 0.02);

    /* Full scale at 100 % is the cap in the pass band; the low cut; the volume. */
    CHECK(fabs(level(1000, 1, 65536)) < 0.05 && fabs(level(10000, 1, 65536)) < 0.1);
    CHECK(fabs(level(200, 1, 65536) + 3.01) < 0.1 && fabs(level(100, 1, 65536) + 24.1) < 0.5 && level(50, 1, 65536) < -47 && level(20, 1, 65536) < -70);
    CHECK(fabs(level(1000, 1, spk_volume(72)) + 12) < 0.1 && fabs(level(1000, 0.5, 65536) + 6.02) < 0.1 && level(1000, 1, 0) < -70);

    /* The cap under the worst: random full-scale squares, steps, a square at the corner, and full-scale input straight into every state. */
    SpkState s; spk_reset(&s);
    for (int round = 0; round < 400; ++round) {
        int32_t v = 0;
        for (int i = 0; i < 2 * 480; ++i) {if (rand() % (round % 97 + 1) == 0) v = rand() & 1 ? 8388607 : -8388607; in[i] = v;}
        spk_process(&s, in, out, 480, 65536, (unsigned)rand() & 15);
        CHECK(spk_within_cap(out, 480) && s.peak <= SPK_PEAK);
    }
    CHECK(s.clipped);   /* it did have something to clip */
    out[77] = SPK_PEAK + 1; CHECK(!spk_within_cap(out, 480)); out[77] = -SPK_PEAK - 1; CHECK(!spk_within_cap(out, 480));

    /* A constant input dies out completely; after a reset the sound fades in. */
    spk_reset(&s);
    for (int i = 0; i < 2 * 480; ++i) in[i] = 8388607;
    for (int i = 0; i < 100; ++i) spk_process(&s, in, out, 480, 65536, 0xa);
    for (int i = 0; i < 4 * 480; ++i) CHECK(abs(out[i]) <= 1);
    spk_reset(&s);
    for (int i = 0; i < 480; ++i) in[2 * i] = in[2 * i + 1] = i & 16 ? 8388607 : -8388607;
    spk_process(&s, in, out, 480, 65536, 0xa);
    for (int i = 0; i < 20; ++i) CHECK(abs(out[4 * i]) < SPK_PEAK / 10);

    /* Sides: every rotation has two speakers a side, and 1 and 3 are opposites. */
    CHECK(spk_left_slots(1) == 0x3 && spk_left_slots(3) == 0xc && spk_left_slots(0) == 0x5);
    printf("PASS gts8 speakers: %u checks\n", checks);
    return 0;
}
