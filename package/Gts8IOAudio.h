/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Apple's published IOAudioFamily headers as the macOS collection was built with them. The kernel is compiled for an iOS target triple, for
 * which clang predefines TARGET_OS_OSX 0; IOAudioEngine's last virtual method (driverDesiresHiResSampleIntervals, slot 389) is declared only
 * with TARGET_OS_OSX and TARGET_CPU_ARM64, so without this the class is one slot short. The kernel's own headers go by XNU_TARGET_OS_OSX and
 * are included first, with the macros as they are. Used by Gts8SpeakerDevice.cpp and by the layout probe of scripts/build-gts8-audio.py. */
#ifndef GTS8_IOAUDIO_H
#define GTS8_IOAUDIO_H
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOUserClient.h>
#include <mach/message.h>
#pragma push_macro("TARGET_OS_OSX")
#pragma push_macro("TARGET_CPU_ARM64")
#undef TARGET_OS_OSX
#undef TARGET_CPU_ARM64
#define TARGET_OS_OSX 1
#define TARGET_CPU_ARM64 1
#include <IOKit/audio/IOAudioDevice.h>
#include <IOKit/audio/IOAudioEngine.h>
#include <IOKit/audio/IOAudioStream.h>
#include <IOKit/audio/IOAudioLevelControl.h>
#include <IOKit/audio/IOAudioToggleControl.h>
#include <IOKit/audio/IOAudioDefines.h>
#pragma pop_macro("TARGET_CPU_ARM64")
#pragma pop_macro("TARGET_OS_OSX")

static_assert(sizeof(IOAudioDevice) == GTS8_IOAUDIO_DEVICE_SIZE && sizeof(IOAudioEngine) == GTS8_IOAUDIO_ENGINE_SIZE &&
              sizeof(IOAudioStream) == GTS8_IOAUDIO_STREAM_SIZE && sizeof(IOAudioLevelControl) == GTS8_IOAUDIO_LEVEL_SIZE &&
              sizeof(IOAudioToggleControl) == GTS8_IOAUDIO_TOGGLE_SIZE, "IOAudioFamily as the collection has it");
#endif
