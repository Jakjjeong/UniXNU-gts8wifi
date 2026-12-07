/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Between the PCM loop (Gts8AudioGraph.cpp), the amplifiers' I2C bus (Gts8Audio.cpp) and the speaker test (Gts8AmpTone.cpp). */
#ifndef GTS8_AMP_TONE_H
#define GTS8_AMP_TONE_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Gts8Audio.cpp: one register of an amplifier over I2C; 0 on success. Only the speaker test's thread calls them, after the ID probe. */
int gts8_amp_read(uint8_t address, uint32_t reg, uint32_t *value);
int gts8_amp_write(uint8_t address, uint32_t reg, uint32_t value);
/* 400 kHz instead of the ID probe's 100 kHz (the vendor runs this bus at 1 MHz). 0 on success. */
int gts8_amp_bus_fast(void);
/* While waiting for a transfer: 1 sleep a millisecond at a time, 0 spin (shorter, for the power-up). */
void gts8_amp_bus_yield(int yield);

/* The board sensor is readable and not above the limit. */
int gts8_tone_cool(int *tenths);
/* Starts the test on its own thread once silent PCM runs. 0 on success. */
int gts8_tone_start(void);
/* 0 running, 1 every speaker played and all is off, -1 it ended early. Set only after the reset was put low. */
int gts8_tone_state(void);
/* The PCM loop asks before each period: the channel (0..3) and first sample of the tone it carries; channel 4: silence. */
void gts8_tone_next(uint32_t frames, unsigned *slot, uint32_t *first);
/* The PCM loop failed or ends: the reset goes low now. */
void gts8_tone_abort(const char *why);

#ifdef __cplusplus
}
#endif
#endif
