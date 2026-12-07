// SPDX-License-Identifier: BSD-2-Clause-Patent
// Galaxy Tab S8 (SM-X700) speakers as a macOS output device (gts8-aud bit 256): an IOAudioDevice with one IOAudioEngine of the original
// IOAudioFamily, the way AppleUSBAudio gives macOS its devices on this tablet. Apple's published headers (IOAudioFamily-740.1) give the shipped
// family's sizes and, slot for slot, its vtables; scripts/build-gts8-audio.py checks both against the collection (io-audio-<build>.json).
//
// macOS mixes float samples into the family's buffer; clipOutputSamples turns them into 24-bit samples in the ring the service takes from
// (Gts8AudioGraph.cpp). Volume and mute are the device's own controls, so the slider and the volume keys move them. What is done to the samples, and
// how loud they can get, is Gts8SpeakerDsp.h's business and the same for every program.
#include <IOKit/IOLib.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSMetaClass.h>
#include <kern/thread.h>
#ifndef TARGET_OS_OSX
#define TARGET_OS_OSX 1
#endif
#ifndef TARGET_CPU_ARM64
#define TARGET_CPU_ARM64 1                  // the family's last virtual method exists on ARM Macs only
#endif
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#pragma clang diagnostic ignored "-Wextra"
#pragma clang diagnostic ignored "-W#warnings"          // the family is marked deprecated; the system still ships and uses it
#pragma clang diagnostic ignored "-Winconsistent-missing-override"
#include <IOKit/audio/IOAudioDevice.h>
#include <IOKit/audio/IOAudioEngine.h>
#include <IOKit/audio/IOAudioStream.h>
#include <IOKit/audio/IOAudioLevelControl.h>
#include <IOKit/audio/IOAudioToggleControl.h>
#include <IOKit/audio/IOAudioDefines.h>
#include "Gts8SpeakerDsp.h"
#include "Gts8Speakers.h"

static_assert(sizeof(IOAudioDevice) == GTS8_IOAUDIO_DEVICE_SIZE && sizeof(IOAudioEngine) == GTS8_IOAUDIO_ENGINE_SIZE &&
              sizeof(IOAudioStream) == GTS8_IOAUDIO_STREAM_SIZE && sizeof(IOAudioLevelControl) == GTS8_IOAUDIO_LEVEL_SIZE &&
              sizeof(IOAudioToggleControl) == GTS8_IOAUDIO_TOGGLE_SIZE, "IOAudioFamily as the collection has it");

extern kmod_info_t g_kernel_kmod_info;
extern "C" void gts8_speaker_static_init(void) __asm__("__GLOBAL__sub_I_Gts8SpeakerDevice.cpp");
extern "C" void thread_set_thread_name(thread_t, const char *);

#define LOG(fmt, ...) printf("gts8-audio: device: " fmt "\n", ##__VA_ARGS__)

namespace {
// How far ahead of the ring's read position macOS must have written: 100 ms, for an audio server that comes late on four busy small cores.
constexpr UInt32 kSafetyFrames = 4800;
// From the ring to the speakers: six periods at the DSP and about two in it.
constexpr UInt32 kLatencyFrames = 8 * SPK_PERIOD;
// The slider: 48 dB in half decibels. 100 % is 0 dB, which the cap makes -20 dBFS. A new installation starts at -16 dB; macOS keeps the last value.
constexpr SInt32 kFirstVolume = 64;
constexpr IOFixed kMinDb = -48 * 65536, kMaxDb = 0;
constexpr UInt32 kTerminalSpeaker = 0x0301;     // USB terminal types, which the family uses
}  // namespace

class Gts8SpeakerEngine : public IOAudioEngine {
    OSDeclareDefaultStructors(Gts8SpeakerEngine)
    static void stamp(void *self, int wrap, uint64_t when) {
        AbsoluteTime t = when;
        static_cast<Gts8SpeakerEngine *>(self)->takeTimeStamp(wrap != 0, &t);
    }
    static IOReturn volumeChanged(OSObject *, IOAudioControl *, SInt32, SInt32 value) {gts8_spk_volume(value); return kIOReturnSuccess;}
    static IOReturn muteChanged(OSObject *, IOAudioControl *, SInt32, SInt32 value) {gts8_spk_mute(value); return kIOReturnSuccess;}
    bool addControl(IOAudioControl *control, IOAudioControl::IntValueChangeHandler handler) {
        if (!control) return false;
        control->setValueChangeHandler(handler, this);
        const bool ok = addDefaultAudioControl(control) == kIOReturnSuccess;
        control->release();
        return ok;
    }
public:
    bool initHardware(IOService *provider) override;
    IOReturn performAudioEngineStart() override {
        const int e = gts8_spk_start(stamp, this);
        LOG("macOS starts playing%s", e ? ": FAILED" : "");
        return e ? kIOReturnTimeout : kIOReturnSuccess;
    }
    IOReturn performAudioEngineStop() override {
        gts8_spk_stop();
        LOG("macOS stops playing");
        return kIOReturnSuccess;
    }
    UInt32 getCurrentSampleFrame() override {return gts8_spk_position();}
    bool driverDesiresHiResSampleIntervals() override {return false;}   // 500 ticks of the 24 MHz host clock per frame: exact
    IOReturn performFormatChange(IOAudioStream *, const IOAudioStreamFormat *, const IOAudioSampleRate *rate) override {
        return !rate || (rate->whole == SPK_RATE && !rate->fraction) ? kIOReturnSuccess : kIOReturnUnsupported;
    }
    IOReturn clipOutputSamples(const void *mix, void *samples, UInt32 first, UInt32 frames, const IOAudioStreamFormat *format, IOAudioStream *) override {
        if (!mix || !samples || format->fNumChannels != 2 || first > SPK_RING || frames > SPK_RING - first) return kIOReturnBadArgument;
        const uint32_t *from = static_cast<const uint32_t *>(mix) + 2 * first;   // the floats' bits
        int32_t *to = static_cast<int32_t *>(samples) + 2 * first;
        for (UInt32 i = 0; i < 2 * frames; ++i) to[i] = spk_from_float(from[i]);
        return kIOReturnSuccess;
    }
    OSString *getGlobalUniqueID() override {return OSString::withCString("Gts8Speakers");}   // the name macOS keeps the volume under
};
OSDefineMetaClassAndStructors(Gts8SpeakerEngine, IOAudioEngine)

bool Gts8SpeakerEngine::initHardware(IOService *provider) {
    if (!IOAudioEngine::initHardware(provider)) return false;
    IOAudioSampleRate rate = {SPK_RATE, 0};
    setDescription("Built-in Speakers");
    setSampleRate(&rate);
    setNumSampleFramesPerBuffer(SPK_RING);
    setSampleOffset(kSafetyFrames);
    setOutputSampleLatency(kLatencyFrames);
    setClockIsStable(true);
    // By name: the class is the collection's, and this way none of its data is linked against.
    IOAudioStream *stream = static_cast<IOAudioStream *>(OSMetaClass::allocClassWithName("IOAudioStream"));
    if (!stream || !stream->initWithAudioEngine(this, kIOAudioStreamDirectionOutput, 1)) {OSSafeReleaseNULL(stream); return false;}
    IOAudioStreamFormat format = {};
    format.fNumChannels = 2;
    format.fSampleFormat = kIOAudioStreamSampleFormatLinearPCM;
    format.fNumericRepresentation = kIOAudioStreamNumericRepresentationSignedInt;
    format.fBitDepth = 24;
    format.fBitWidth = 32;
    format.fAlignment = kIOAudioStreamAlignmentLowByte;
    format.fByteOrder = kIOAudioStreamByteOrderLittleEndian;
    format.fIsMixable = true;
    stream->setSampleBuffer(gts8_spk_ring(), SPK_RING * 2 * sizeof(int32_t));
    stream->addAvailableFormat(&format, &rate, &rate);
    stream->setTerminalType(kTerminalSpeaker);
    bool ok = stream->setFormat(&format) == kIOReturnSuccess && addAudioStream(stream) == kIOReturnSuccess;
    stream->release();
    ok = ok && addControl(IOAudioLevelControl::createVolumeControl(kFirstVolume, 0, SPK_VOLUME_MAX, kMinDb, kMaxDb, kIOAudioControlChannelIDAll,
                                                                  kIOAudioControlChannelNameAll, 0, kIOAudioControlUsageOutput), volumeChanged) &&
         addControl(IOAudioToggleControl::createMuteControl(false, kIOAudioControlChannelIDAll, kIOAudioControlChannelNameAll, 0,
                                                           kIOAudioControlUsageOutput), muteChanged);
    gts8_spk_volume(kFirstVolume);
    return ok;
}

class Gts8SpeakerDevice : public IOAudioDevice {
    OSDeclareDefaultStructors(Gts8SpeakerDevice)
public:
    bool initHardware(IOService *provider) override {
        if (!IOAudioDevice::initHardware(provider)) return false;
        setFamilyManagePower(false);            // the tablet does not sleep, and the service turns the amplifiers off by itself
        setDeviceName("Built-in Speakers");
        setDeviceShortName("Speakers");
        setManufacturerName("Samsung");
        setDeviceModelName("Galaxy Tab S8");
        setDeviceTransportType(kIOAudioDeviceTransportTypeBuiltIn);
        setDeviceCanBeDefault(kIOAudioDeviceCanBeDefaultOutput | kIOAudioDeviceCanBeSystemOutput);
        Gts8SpeakerEngine *engine = OSTypeAlloc(Gts8SpeakerEngine);
        const bool ok = engine && engine->init(nullptr) && activateAudioEngine(engine) == kIOReturnSuccess;
        OSSafeReleaseNULL(engine);              // the device keeps it
        return ok;
    }
};
OSDefineMetaClassAndStructors(Gts8SpeakerDevice, IOAudioDevice)

namespace {
void publishThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "gts8-spkdev");
    int step = 1;
    // The family is in the collection for AppleUSBAudio; loading it runs its constructors before these classes register.
    const OSReturn loaded = OSKextLoadKextWithIdentifier("com.apple.iokit.IOAudioFamily");
    void *handle = loaded == kOSReturnSuccess || loaded == kOSKextReturnStartStopError ? OSMetaClass::preModLoad(g_kernel_kmod_info.name) : nullptr;
    if (handle) {
        step = 2;
        gts8_speaker_static_init();
        if (OSMetaClass::postModLoad(handle) == kOSReturnSuccess) {
            step = 3;
            Gts8SpeakerDevice *device = OSTypeAlloc(Gts8SpeakerDevice);
            IOService *parent = IOService::getResourceService();
            if (device && parent && device->init(nullptr) && device->attach(parent)) {
                step = 4;
                if (device->start(parent)) step = 0;   // start registers it; the reference is kept for the life of the system
                else device->detach(parent);
            }
            if (step) OSSafeReleaseNULL(device);
        }
    }
    if (step) LOG("NOT published: step %d (1 family %x, 2 classes, 3 attach, 4 start)", step, loaded);
    else LOG("published: Built-in Speakers, 48 kHz stereo, ring %u frames, safety %u, latency %u", SPK_RING, kSafetyFrames, kLatencyFrames);
    thread_terminate(current_thread());
}
}  // namespace

extern "C" void gts8_spk_publish(void) {
    thread_t thread = THREAD_NULL;
    if (kernel_thread_start(publishThread, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
    else LOG("no thread");
}
#pragma clang diagnostic pop
