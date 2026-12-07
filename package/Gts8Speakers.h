/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The speaker output (gts8-aud bit 256): the macOS device (Gts8SpeakerDevice.cpp), the PCM service on the DSP (Gts8AudioGraph.cpp) and the
 * amplifiers with their watchdog (Gts8SpeakerAmps.cpp). */
#ifndef GTS8_SPEAKERS_H
#define GTS8_SPEAKERS_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* ---- the service (Gts8AudioGraph.cpp), for the device ---- */
/* The ring macOS's samples go to: SPK_RING stereo frames of 24-bit samples in 32 bits. The service clears what it has taken. */
int32_t *gts8_spk_ring(void);
/* stamp: the service takes ring frame 0 at host time when; wrap: not for the first time of this run. Called on the service's thread. */
typedef void (*Gts8SpkStamp)(void *context, int wrap, uint64_t when);
/* Starts taking samples from frame 0; returns once the first stamp was given (the amplifiers are then on, if they can be). Blocks at most
 * 4 s. 0 on success. */
int gts8_spk_start(Gts8SpkStamp stamp, void *context);
void gts8_spk_stop(void);
uint32_t gts8_spk_position(void);           /* the ring frame taken next */
void gts8_spk_volume(int value);            /* 0..SPK_VOLUME_MAX */
void gts8_spk_mute(int muted);

/* ---- the device (Gts8SpeakerDevice.cpp) ---- */
void gts8_spk_publish(void);                /* on its own thread, once the service has checked the path to the DSP */

/* ---- the amplifiers (Gts8SpeakerAmps.cpp) ---- */
enum {Gts8AmpsOff = 0, Gts8AmpsOn = 1, Gts8AmpsStarting = 2, Gts8AmpsHot = 3, Gts8AmpsStalled = 4, Gts8AmpsFault = 5 /* until the restart */};
int gts8_spk_amps_init(void);               /* 0 on success; the reset is driven low */
void gts8_spk_amps_want(int on);            /* returns at once */
int gts8_spk_amps_state(void);
/* The DSP has returned a period: the sound path moves. Without one for a while the watchdog puts the reset low. */
void gts8_spk_beat(void);

#ifdef __cplusplus
}
#endif
#endif
