/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The Galaxy Tab S8's CS35L45/CS35L46 amplifiers for the speaker test and the speaker output, and the test's tone. Pure logic over register callbacks: no
 * hardware, no allocation, the same code in the kernel (Gts8AmpTone.cpp) and in the host test (tests/gts8_tone_host.c).
 *
 * The limits are constants here, not parameters: analogue gain 10 dBV (the lowest step), digital volume -20 dB, boost off, and a tone of at
 * most CS45_TONE_PEAK (-20 dBFS). With that gain and volume a full-scale sine at the serial port gives -10 dBV (0.32 V rms), whatever the
 * samples are; the tone gives -30 dBV (0.03 V rms).
 *
 * Register facts: L = Linux sound/soc/codecs/cs35l45*.c/.h, S = Samsung's Tab S8 kernel source (sound/soc/codecs/cs35l45.c,
 * techpack/audio/asoc/waipio.c), DT = this tablet's devicetree. What is inferred says so in Gts8Cs35l45.c. */
#ifndef GTS8_CS35L45_H
#define GTS8_CS35L45_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define CS45_AMPS 4u
#define CS45_FIRST_ADDRESS 0x30u
#define CS45_TONE_RATE 48000u
#define CS45_TONE_FRAMES 14400u   /* 0.3 s, ramps included */
#define CS45_TONE_RAMP 960u       /* 20 ms up, 20 ms down */
#define CS45_TONE_PEAK 3276       /* -20 dBFS */

typedef struct {
    void *context;
    int (*read)(void *context, uint8_t address, uint32_t reg, uint32_t *value);   /* 0 on success */
    int (*write)(void *context, uint8_t address, uint32_t reg, uint32_t value);
    void (*sleep_ms)(void *context, uint32_t ms);
    int (*stopped)(void *context);   /* nonzero: the cutoff fired or the sound path failed; give up at once */
} Cs45Bus;

enum {
    Cs45Ok = 0,
    Cs45BusError = -1,    /* a transfer failed */
    Cs45Stopped = -2,
    Cs45WrongChip = -3,
    Cs45NotReady = -4,    /* the OTP boot did not finish */
    Cs45Mismatch = -5,    /* a register does not hold what was written: reg, want, got */
    Cs45NoLock = -6,      /* the PLL did not lock to the bit clock */
    Cs45Fault = -7,       /* a fault bit is set: reg, got */
};
typedef struct {
    uint8_t address;
    uint32_t reg, want, got;                      /* of the last error */
    uint32_t gain, volume, block, hvlv, refclk;   /* as read back */
    uint32_t eint1, eint3, eint18;                /* as last read */
} Cs45Report;

/* With every amplifier just out of reset: all four are muted with their global enable off and the three others' output stages disabled;
 * the target (0..3) is configured for its own TDM slot (the same number) and every setting is read back. Still muted and off. */
int cs45_prepare(const Cs45Bus *bus, unsigned target, Cs45Report *r);
/* The same for several amplifiers at once (a bit each): every one in its own slot, with the same limits. */
int cs45_prepare_set(const Cs45Bus *bus, unsigned targets, Cs45Report *r);
/* Powers the target up muted, waits for its PLL, checks gain, volume, boost and faults again, then unmutes. */
int cs45_enable(const Cs45Bus *bus, unsigned target, Cs45Report *r);
/* Reads the latched fault bits; Cs45Fault when one is set. */
int cs45_check(const Cs45Bus *bus, unsigned target, Cs45Report *r);
/* Clears the latched status bits that are not faults (the power-up leaves several), so that one set later is news. */
int cs45_settle(const Cs45Bus *bus, unsigned target, Cs45Report *r);
/* Mutes and powers down; carries on over errors and returns the first. The caller puts the reset low whatever it returns. */
int cs45_disable(const Cs45Bus *bus, unsigned target, Cs45Report *r);

/* Sample n (0 .. CS45_TONE_FRAMES - 1) of the tone: 1 kHz with linear ramps; 0 outside. */
int16_t cs45_tone_sample(uint32_t n);
/* Fills interleaved 4-channel frames: the tone from sample first on in channel slot, zero in the others; slot > 3: all zero. */
void cs45_fill(int16_t *out, uint32_t frames, uint32_t first, unsigned slot);
/* Nonzero when the frames stay within the limit and only channel slot carries anything. */
int cs45_within_limits(const volatile int16_t *in, uint32_t frames, unsigned slot);

#ifdef __cplusplus
}
#endif
#endif
