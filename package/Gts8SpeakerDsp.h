/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* What happens to every sample between macOS and the speakers: conversion, low cut, volume, the level cap, and which speaker gets which side.
 * Integer arithmetic only (the kernel's drivers are compiled without floating point), no allocation, host-tested
 * (tests/gts8_speakers_host.c). */
#ifndef GTS8_SPEAKER_DSP_H
#define GTS8_SPEAKER_DSP_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* THE LEVEL CAP. The largest sample (of 32768) ever sent to the amplifiers: 26022 is -2 dBFS, 18 dB above the test tone (3276), which the
 * user found far too quiet and asked to raise by a lot (v153a). A full-scale input at 100 % volume is scaled to this, and whatever still
 * exceeds it is clipped. With the amplifiers' settings (Gts8Cs35l45.c: 10 dBV, -20 dB, boost off; unchanged) it is 0.36 V peak: a sine of about
 * 8 mW into 8 ohms (assumed) per speaker. No speaker protection runs: raise it, or those settings, only with the user's approval. */
#define SPK_PEAK 26022
/* Low cut: Butterworth, fourth order, 200 Hz at -3 dB (about -24 dB at 100 Hz, -48 dB at 50 Hz). */
#define SPK_LOW_CUT_HZ 200u
/* 1 swaps left and right, if the two sides ever turn out the other way round (spk_left_slots). */
#define SPK_SWAP_SIDES 0u

#define SPK_RATE 48000u
#define SPK_PERIOD 480u              /* 10 ms */
#define SPK_RING 24000u              /* frames in the ring macOS writes: 500 ms, 50 periods */
#define SPK_SPEAKERS 4u              /* TDM slots: 0 rear-left, 1 front-left, 2 rear-right, 3 front-right */
#define SPK_VOLUME_MAX 96            /* half a dB each; 0 is silence */

typedef struct {int32_t x1, x2, y1, y2, rest;} SpkBiquad;
typedef struct {
    SpkBiquad cut[2][2];             /* channel, section */
    uint32_t gain;                   /* 16.16 of 65536, moving towards the target */
    int32_t peak;                    /* the largest output since the last spk_reset */
    uint32_t clipped;                /* samples the cap had to clip */
} SpkState;

void spk_reset(SpkState *s);         /* silence behind it, gain 0: the next sound fades in */
/* A 32-bit float sample by its bits, as 24-bit fixed point; not-a-number is 0. */
int32_t spk_from_float(uint32_t bits);
/* Volume 0..SPK_VOLUME_MAX as a factor of 65536. */
uint32_t spk_volume(int value);
/* Bit per TDM slot that plays the left channel (the others play the right one), for a display turned by gts8-rotate (0, 1, 3). */
unsigned spk_left_slots(unsigned rotate);
/* frames stereo 24-bit samples in, SPK_SPEAKERS interleaved 16-bit samples out, never above SPK_PEAK. volume: from spk_volume. */
void spk_process(SpkState *s, const int32_t *in, int16_t *out, uint32_t frames, uint32_t volume, unsigned left_slots);
/* Nonzero when no sample exceeds SPK_PEAK. */
int spk_within_cap(const volatile int16_t *p, uint32_t frames);

#ifdef __cplusplus
}
#endif
#endif
