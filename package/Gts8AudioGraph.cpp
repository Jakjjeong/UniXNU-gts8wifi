// SPDX-License-Identifier: BSD-2-Clause-Patent
// Galaxy Tab S8 (SM-X700) speakers, step 3: the AudioReach graph for the primary TDM interface (gts8-aud bit 32, off by default, needs
// bit 16). One pass on its own thread, then everything is taken down again:
//   1  serve the DSP's "adsp_apps" GLINK channel (GPR) and ask its graph manager whether the audio framework is ready
//   2  PRM: the primary TDM bit clock, 48 kHz x 4 slots x 32 bits = 6144000 Hz
//   3  open and configure the device graph (TDM sink) and the stream graph (shared memory endpoint, PCM decoder, converter)
//   4  prepare and start both, hold them kHoldMs, stop, close, release the clock
// With gts8-aud bit 64 (step 3b, off by default) the hold is replaced by 5 s of silent PCM, so that the DSP's buffer path is seen working:
//   buffer  the DSP takes addresses below 4 GiB (| stream index 1 << 32, as sheng and Android send them) and every page macOS owns is above
//           0x840000000. The buffer is a fixed piece of low DRAM, kBufferPa: inside Android's System RAM run a7000000-dfffffff, under no
//           reserved-memory node of the vendor DT, marked reserved in the UEFI map, so neither the loader nor macOS uses it. It is refused
//           if the kernel manages any of its pages or if its contents change during one second. It is never unmapped, reused or given back,
//           whatever happens; only its middle 32 KiB are given to the DSP, between two guard pages.
//   SMMU    the audio stream 0x1801 (vendor DT qcom,msm-audio-ion) in pass-through, through the bypass bank storage, touch and USB share. No
//           translation is ever set up for it (that reset the sheng board).
//   proof   every period must come back once, in order, with its own token and address, and at the pace of the interface: 10 ms each.
//           A DSP that only acknowledged buffers would return them at once.
// With bit 128 (step 4, off by default) the same PCM loop carries the speaker test's tone instead of zeros only: Gts8AmpTone.cpp owns the
// amplifiers, the TDM pins, the reset and the cutoff; this file only asks it what each period carries and checks the result against the
// limit before it is sent. When the loop fails or ends it puts the reset low before anything else.
// With bit 256 (the speaker output, off by default) the graphs are opened once and serve the macOS device: serveOutput() below.
// Without bits 128 and 256, silent by construction: every sample is zero (looked at again before each period is sent), the TDM pins (GPIO126-129) are not switched to the
// interface, no amplifier register is written, and the graphs start only while the amplifiers' shared reset (GPIO18) reads low; bit 8
// (reset kept released) refuses the whole step. TLMM is only read; the
// one register block written is the apps SMMU (bit 64).
//
// Every wait has a deadline. A refused command (status not 0) takes down what was opened; a command without an answer, or a DSP that
// failed, ends the step at once and nothing more is sent. Nothing is retried, except the readiness question (at most kReadyMs).
#include <stdint.h>
#include <string.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include "SmmuBypass.h"
#include <kern/thread.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
extern "C" {
#include "Gts8Adsp.h"
#include "Gts8AmpTone.h"
#include "Gts8AudioReach.h"
#include "Gts8Cs35l45.h"
#include "Gts8SpeakerDsp.h"
#include "Gts8Speakers.h"
#include "ShengGpr.h"
vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
void gts8_audio_announce(const char *what);
void thread_set_thread_name(thread_t, const char *);
int pmap_valid_address(uint64_t physical);   // osfmk/arm/pmap.h: the kernel manages this page
// [0] the step reached (negative: failed or refused there), [1] last status, [2] answers, [3] last opcode, [4] unexpected messages
volatile int32_t gts8_graph_stats[5];
}

#define LOG(fmt, ...) printf("gts8-audio: graph: " fmt "\n", ##__VA_ARGS__)

namespace {
constexpr uint32_t kPort = 0x2001, kIntentSize = 512, kIntentCount = 20, kRing = 16, kMessage = 128;
constexpr uint32_t kAnswerMs = 2000, kReadyMs = 20000, kChannelMs = 300000, kHoldMs = 3000;
constexpr uint32_t kRate = 48000, kBitClock = kRate * AR_TDM_SLOTS * AR_TDM_SLOT_BITS;
// The sound node's qcom,tdm-clk-attribute is 1 (couple no). Other SM8450/SM8475 sound drivers send 4 (inverted) whatever the devicetree
// says: which edge the CS35L45s need is settled when they first listen, not here.
constexpr uint32_t kClockAttribute = 1;
constexpr uint64_t kTlmm = 0x0f100000, kSmmu = 0x15000000;
constexpr uint16_t kStream = 0x1801;
// Guard page, 8 periods of one page each (only these are mapped for the DSP), guard page.
constexpr uint64_t kBufferPa = 0xd0000000;
constexpr uint32_t kPage = 4096, kSlots = 8, kDataBytes = kSlots * kPage, kBufferBytes = kDataBytes + 2 * kPage;
constexpr uint32_t kPeriodFrames = 480, kPeriodBytes = kPeriodFrames * AR_TDM_SLOTS * 2, kPeriodUs = 10000;
constexpr uint32_t kPeriods = 500, kInFlight = 4, kSettle = 20, kTokenBase = 0x10000, kGuard = 0x47545338;
constexpr uint64_t kDataPa = kBufferPa + kPage, kDspData = kDataPa | 1ull << 32;
static_assert(kBufferPa + kBufferBytes <= 0x100000000ull && kPeriodBytes <= kPage && kInFlight < kSlots, "the DSP buffer");

IOLock *gLock;
struct {uint32_t length; uint8_t data[kMessage];} gRing[kRing];
uint32_t gHead, gCount, gDropped, gToken;
volatile uint32_t gUp, gWasUp;
Gts8AdspChannel *gChannel;
bool gDead;                                           // no answer or no DSP: send nothing more
bool gClock, gDevice, gStream, gDeviceOn, gStreamOn;  // what has to be taken down

// The silent PCM run (bit 64).
constexpr uint32_t kTonePeriods = 6000, kToneAfter = 50, kCoolMs = 240000;   // at most 60 s of PCM; the test starts after 0.5 s of it
static_assert(AR_TDM_SLOTS == CS45_AMPS && kRate == CS45_TONE_RATE, "the tone's format");
bool gOut, gTone, gPcm, gFilled, gMapped, gDownOk = true;
volatile uint8_t *gBuffer;      // kBufferPa, normal non-cacheable; set once, never unmapped
vm_offset_t gSmmu;
uint32_t gHandle, gSent, gDone, gBad;
uint64_t gFirstUs, gSettledUs, gLastUs, gMaxGapUs;

uint64_t nowUs() {uint64_t ns; absolutetime_to_nanoseconds(mach_absolute_time(), &ns); return ns / 1000;}
uint64_t nowMs() {uint64_t ns; absolutetime_to_nanoseconds(mach_absolute_time(), &ns); return ns / 1000000;}

// DSP thread: copy, nothing else.
void dspState(void *, int up) {
    if (up) __atomic_store_n(&gWasUp, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&gUp, up ? 1u : 0u, __ATOMIC_RELEASE);
}
void dspReceive(void *, const uint8_t *data, uint32_t length) {
    IOLockLock(gLock);
    IOLockWakeup(gLock, &gCount, true);
    if (gCount < kRing) {
        auto &slot = gRing[(gHead + gCount) % kRing];
        slot.length = length < kMessage ? length : kMessage;
        memcpy(slot.data, data, slot.length);
        ++gCount;
    } else {
        ++gDropped;
    }
    IOLockUnlock(gLock);
}
bool dspGone() {return gts8_adsp_alive() < 0 || (gWasUp && !gUp);}

// The next parsed message before the deadline; false on timeout or when the DSP is gone.
bool nextAnswer(ArAnswer &a, uint64_t end) {
    for (;;) {
        uint8_t data[kMessage];
        uint32_t length = 0;
        IOLockLock(gLock);
        if (gCount) {
            length = gRing[gHead].length;
            memcpy(data, gRing[gHead].data, length);
            gHead = (gHead + 1) % kRing;
            --gCount;
        }
        IOLockUnlock(gLock);
        if (length) {
            if (ar_parse(data, length, &a) == ArBad) {LOG("a malformed packet of %u bytes was ignored", length); continue;}
            gts8_graph_stats[2] = gts8_graph_stats[2] + 1;
            gts8_graph_stats[3] = int32_t(a.opcode);
            return true;
        }
        const uint64_t now = nowMs();
        if (dspGone() || now >= end) return false;
        // Until the next message; at most 100 ms, to look at the DSP's state.
        uint64_t deadline;
        clock_interval_to_deadline((uint32_t)(end - now < 100 ? end - now : 100), kMillisecondScale, &deadline);
        IOLockLock(gLock);
        if (!gCount) IOLockSleepDeadline(gLock, &gCount, deadline, THREAD_UNINT);
        IOLockUnlock(gLock);
    }
}
void unexpected(const ArAnswer &a) {
    gts8_graph_stats[4] = gts8_graph_stats[4] + 1;
    if (gts8_graph_stats[4] > 20) return;   // counted, no longer printed
    LOG("unexpected message: opcode %08x from port %x token %u result %08x status %x", a.opcode, a.src_port, a.token, a.result_opcode,
        a.status);
}

// A period came back: it has to be the oldest one sent, whole and without an error.
void returned(const ArAnswer &a) {
    const uint64_t now = nowUs();
    const uint64_t want = kDspData + (gDone % kSlots) * kPage;
    if (gDone >= gSent || a.status || a.token != kTokenBase + gDone || a.address != want || a.handle != gHandle) {
        if (++gBad <= 5) LOG("pcm: BAD return %u: status %x token %x address %llx handle %x (sent %u, expected address %llx)", gDone, a.status,
                             a.token, (unsigned long long)a.address, a.handle, gSent, (unsigned long long)want);
        if (gDone >= gSent) return;
    }
    if (!gDone) gFirstUs = now;
    if (gDone == kSettle) gSettledUs = now;
    if (gDone > kSettle && now - gLastUs > gMaxGapUs) gMaxGapUs = now - gLastUs;
    gLastUs = now;
    ++gDone;
}

// Sends one command and waits for its result. False: refused (gDead clear) or no answer (gDead set).
bool command(const char *what, uint32_t opcode, const uint8_t *packet, uint32_t length) {
    if (gDead) return false;
    if (!length || dspGone() || gts8_adsp_send(gChannel, packet, length)) {
        gDead = true;
        LOG("%s: not sent (%u bytes, %s)", what, length, dspGone() ? "the DSP is gone" : "queue or size");
        return false;
    }
    const uint64_t start = nowMs(), end = start + kAnswerMs;
    ArAnswer a;
    while (nextAnswer(a, end)) {
        if (a.opcode == AR_OP_WRITE_DONE) {returned(a); continue;}
        if (opcode == AR_OP_MEM_MAP && a.opcode == AR_OP_MEM_MAP_DONE) {
            gHandle = a.handle;
            LOG("%s: handle %x after %llu ms", what, a.handle, (unsigned long long)(nowMs() - start));
            return a.handle != 0;
        }
        const bool prm = (opcode == AR_OP_PRM_REQUEST && a.opcode == AR_OP_PRM_REQUEST_DONE) ||
                         (opcode == AR_OP_PRM_RELEASE && a.opcode == AR_OP_PRM_RELEASE_DONE);
        if (!prm && !(a.opcode == GPR_OP_BASIC_RESULT && a.result_opcode == opcode)) {unexpected(a); continue;}
        gts8_graph_stats[1] = int32_t(a.status);
        LOG("%s: status %x after %llu ms%s", what, a.status, (unsigned long long)(nowMs() - start), a.status ? " (REFUSED)" : "");
        return a.status == 0;
    }
    gDead = true;
    gts8_graph_stats[1] = -60;
    LOG("%s: NO ANSWER in %u ms%s; nothing more is sent", what, kAnswerMs, dspGone() ? " (the DSP is gone)" : "");
    return false;
}
bool graph(const char *what, uint32_t opcode, uint32_t sg) {
    uint8_t b[GPR_MAX_PACKET];
    return command(what, opcode, b, ar_graph_command(b, sizeof b, kPort, ++gToken, opcode, sg));
}

bool ready() {
    const uint64_t end = nowMs() + kReadyMs;
    uint32_t last = 0xffffffff, asked = 0;
    while (nowMs() < end && !dspGone()) {
        uint8_t b[GPR_MAX_PACKET];
        GprPacket q = {};
        q.dst_domain = GPR_DOMAIN_ADSP; q.src_domain = GPR_DOMAIN_APPS; q.src_port = kPort; q.dst_port = GPR_PORT_APM;
        q.token = ++gToken; q.opcode = GPR_OP_APM_GET_SPF_STATE;
        if (gts8_adsp_send(gChannel, b, gpr_encode(b, sizeof b, &q, nullptr, 0))) break;
        ++asked;
        ArAnswer a;
        const uint64_t wait = nowMs() + 1000;
        while (nextAnswer(a, wait)) {
            if (a.opcode == GPR_OP_APM_SPF_STATE) {
                last = a.status;
                if (a.status == 1) {LOG("the audio framework is ready (question %u)", asked); return true;}
                break;
            }
            if (a.opcode == GPR_OP_BASIC_RESULT && a.result_opcode == GPR_OP_APM_GET_SPF_STATE) {
                LOG("the readiness question was refused: status %x", a.status);
                return false;
            }
            unexpected(a);
        }
        IOSleep(500);
    }
    LOG("the audio framework is NOT ready after %u questions (last state %x, ffffffff = no answer); the audio domain may wait for the "
        "service locator on IPCRTR, which is not served", asked, last);
    return false;
}

// The amplifiers' reset and the TDM pins as they are (reads only). True while the reset line reads low. No line without when.
bool ampsHeld(const char *when) {
    static vm_offset_t reset, tdm;
    if (!reset) reset = ml_io_map(kTlmm + 18 * 0x1000, 0x1000);
    if (!tdm) tdm = ml_io_map(kTlmm + 126 * 0x1000, 4 * 0x1000);
    if (!reset || !tdm) return false;
    auto rd = [](vm_offset_t at) {return *reinterpret_cast<volatile uint32_t *>(at);};
    const uint32_t ctl = rd(reset), io = rd(reset + 4);
    if (when) LOG("pins %s: reset GPIO18 ctl %x io %x (%s), GPIO126-129 ctl %x %x %x %x", when, ctl, io, io & 1 ? "HIGH" : "low: amplifiers held",
        rd(tdm), rd(tdm + 0x1000), rd(tdm + 0x2000), rd(tdm + 0x3000));
    return !(io & 1u) && !((ctl & (1u << 9)) && (io & 2u));
}

uint32_t readWord(uint32_t at) {return *reinterpret_cast<volatile uint32_t *>(gBuffer + at);}
void writeWord(uint32_t at, uint32_t v) {*reinterpret_cast<volatile uint32_t *>(gBuffer + at) = v;}
bool allWords(uint32_t from, uint32_t bytes, uint32_t v) {
    for (uint32_t i = 0; i < bytes; i += 4) if (readWord(from + i) != v) return false;
    return true;
}
uint64_t digest() {
    uint64_t h = 0xcbf29ce484222325ull;
    for (uint32_t i = 0; i < kBufferBytes; i += 4) h = (h ^ readWord(i)) * 0x100000001b3ull;
    return h;
}
bool setupBuffer() {
    for (uint32_t at = 0; at < kBufferBytes; at += kPage)
        if (pmap_valid_address(kBufferPa + at)) {LOG("pcm: the kernel manages %llx: refused", (unsigned long long)(kBufferPa + at)); return false;}
    gts8_audio_announce("low DRAM 0xd0000000 + 0xa000 (the DSP's PCM buffer: reads, then writes)");
    IODeviceMemory *memory = IODeviceMemory::withRange(kBufferPa, kBufferBytes);
    IOMemoryMap *map = memory ? memory->map(kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
    if (!map) {LOG("pcm: the buffer is not mapped"); return false;}
    gBuffer = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());   // the map and its memory are kept for good
    const uint64_t before = digest();
    IOSleep(1000);
    const uint64_t after = digest();
    if (before != after) {LOG("pcm: something writes to %llx (%llx, %llx): refused", (unsigned long long)kBufferPa, (unsigned long long)before,
                              (unsigned long long)after); return false;}
    // Lines the firmware may have left in the caches must not land on the buffer later.
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t line = uintptr_t(4) << ((ctr >> 16) & 15), start = reinterpret_cast<uintptr_t>(gBuffer);
    for (uintptr_t a = start; a < start + kBufferBytes; a += line) __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
    gFilled = true;
    for (uint32_t i = 0; i < kBufferBytes; i += 4) writeWord(i, i < kPage || i >= kPage + kDataBytes ? kGuard : 0);
    __asm__ volatile("dsb sy" ::: "memory");
    const bool ok = allWords(0, kPage, kGuard) && allWords(kPage, kDataBytes, 0) && allWords(kPage + kDataBytes, kPage, kGuard);
    LOG("pcm: buffer %llx + %x, data %llx + %x, zeroed, guards %s", (unsigned long long)kBufferPa, kBufferBytes, (unsigned long long)kDataPa,
        kDataBytes, ok ? "set" : "NOT READ BACK");
    return ok;
}

uint32_t smmuRd(void *ctx, unsigned o) {return *reinterpret_cast<volatile uint32_t *>(reinterpret_cast<vm_offset_t>(ctx) + o);}
void smmuWr(void *ctx, unsigned o, uint32_t v) {
    *reinterpret_cast<volatile uint32_t *>(reinterpret_cast<vm_offset_t>(ctx) + o) = v;
    __asm__ volatile("dsb sy" ::: "memory");
}
bool setupSmmu() {
    if (!(gSmmu = ml_io_map(kSmmu, 0xd0000))) {LOG("pcm: the SMMU is not mapped"); return false;}
    const struct smmu_io io = {reinterpret_cast<void *>(gSmmu), smmuRd, smmuWr};
    const struct smmu_plan look = smmu_plan_bypass(&io, kStream, kDataPa, kDataBytes);
    LOG("pcm: SMMU stream %x: %s, slot %u bank %u, %s, bank %s", kStream, look.error ? look.error : "pass-through possible", look.slot, look.bank,
        look.reuse ? "already there" : "new", look.bank_ready ? "ready" : "NOT ready");
    // Only join the bypass bank the other drivers already run on; never set a bank up for this stream.
    if (look.error || !look.bank_ready) return false;
    gts8_audio_announce("an SMMU stream match for the audio DSP (0x1801, pass-through only)");
    const struct smmu_plan plan = smmu_plan_bypass(&io, kStream, kDataPa, kDataBytes);   // again: another driver may have taken the slot
    const char *e = plan.error ? plan.error : !plan.bank_ready ? "the bypass bank changed" : smmu_configure_bypass(&io, &plan, kStream);
    LOG("pcm: SMMU stream %x slot %u bank %u: %s", kStream, plan.slot, plan.bank, e ? e : "pass-through");
    return !e;
}
bool smmuStill() {
    const struct smmu_io io = {reinterpret_cast<void *>(gSmmu), smmuRd, smmuWr};
    const struct smmu_plan p = smmu_plan_bypass(&io, kStream, kDataPa, kDataBytes);
    return !p.error && p.reuse && p.bank_ready;
}

bool submit() {
    const uint32_t slot = gSent % kSlots;
    if (gTone) {
        static int16_t period[kPeriodFrames * CS45_AMPS];   // only this thread
        unsigned channel = CS45_AMPS;
        uint32_t first = 0;
        gts8_tone_next(kPeriodFrames, &channel, &first);
        cs45_fill(period, kPeriodFrames, first, channel);
        volatile int16_t *to = reinterpret_cast<volatile int16_t *>(gBuffer + kPage + slot * kPage);
        for (uint32_t i = 0; i < kPeriodFrames * CS45_AMPS; ++i) to[i] = period[i];
        __asm__ volatile("dsb sy" ::: "memory");
        if (!cs45_within_limits(to, kPeriodFrames, channel)) {LOG("pcm: period %u is above the limit: not sent", gSent); return false;}
    } else if (!allWords(kPage + slot * kPage, kPeriodBytes, 0)) {
        LOG("pcm: period %u is not silent: not sent", gSent);
        return false;
    }
    uint8_t b[GPR_MAX_PACKET];
    const uint32_t n = ar_write(b, sizeof b, kPort, kTokenBase + gSent, kDspData + slot * kPage, gHandle, kPeriodBytes);
    if (!n || gts8_adsp_send(gChannel, b, n)) {LOG("pcm: period %u not sent (queue)", gSent); return false;}
    ++gSent;
    return true;
}
// Plays kPeriods silent periods, or keeps the PCM going until the speaker test has ended. True when all came back in order at the interface's pace.
bool play() {
    const uint32_t limit = gTone ? kTonePeriods : kPeriods;
    const uint64_t start = nowMs(), end = start + limit * 10 + 3000;
    bool toneOn = false;
    uint64_t moved = start;
    const char *why = nullptr;
    while (gDone < limit && !why && !(toneOn && gts8_tone_state())) {
        while (gSent < limit && gSent - gDone < kInFlight) if (!submit()) {why = "a period could not be sent"; break;}
        if (why) break;
        ArAnswer a;
        const uint32_t before = gDone;
        if (nextAnswer(a, nowMs() + 100)) {if (a.opcode == AR_OP_WRITE_DONE) returned(a); else unexpected(a);}
        if (gDone != before) moved = nowMs();
        if (dspGone()) {gDead = true; why = "the DSP went away";}
        else if (gBad) why = "a bad return";
        else if (nowMs() - moved > 1000) why = "no period came back for 1 s";
        else if (nowMs() >= end) why = "too slow";
        else if (gDone != before && gDone % 50 == 0 && !toneOn && !ampsHeld(nullptr)) why = "the amplifier reset went high";
        else if (gTone && !toneOn && gDone >= kToneAfter) {if (gts8_tone_start()) why = "the speaker test did not start"; else toneOn = true;}
    }
    if (toneOn && !gts8_tone_state()) {
        // The test still runs: the reset goes low here and now, then its thread is given time to finish.
        gts8_tone_abort(why ? why : "the PCM limit");
        for (unsigned i = 0; i < 300 && !gts8_tone_state(); ++i) IOSleep(10);
    }
    // Periods still out: give the running graph 500 ms to return them before it is stopped.
    for (const uint64_t drain = nowMs() + 500; !gDead && gDone < gSent && nowMs() < drain;) {
        ArAnswer a;
        if (nextAnswer(a, drain)) {if (a.opcode == AR_OP_WRITE_DONE) returned(a); else unexpected(a);}
    }
    const uint32_t counted = gDone > kSettle + 1 ? gDone - 1 - kSettle : 0;
    const uint64_t each = counted ? (gLastUs - gSettledUs) / counted : 0;
    const bool pace = each > kPeriodUs * 98 / 100 && each < kPeriodUs * 102 / 100;
    LOG("pcm: %u sent, %u returned, %u bad; %llu us per period over %u periods (expected %u: %s), longest gap %llu us, first %u in %llu us%s%s",
        gSent, gDone, gBad, (unsigned long long)each, counted, kPeriodUs, pace ? "PACED by the interface" : "WRONG PACE",
        (unsigned long long)gMaxGapUs, kSettle, (unsigned long long)(gDone > kSettle ? gSettledUs - gFirstUs : 0), why ? "; ended: " : "", why ? why : "");
    return !why && (gTone ? toneOn && gts8_tone_state() == 1 && gDone == gSent : gDone == kPeriods) && !gBad && pace;
}

volatile bool gHoldStart;
// ---- the speaker output (bit 256): the graphs stay open, and run only while macOS plays ----
constexpr uint32_t kOutFlight = 6, kIdleMs = 8000, kStartMs = 4000, kAmpsMs = 2500;
static_assert(SPK_PERIOD == kPeriodFrames && SPK_RATE == kRate && SPK_SPEAKERS == AR_TDM_SLOTS && kOutFlight < kSlots && kOutFlight < 8, "the output's format");
int32_t *gRingOut;
IOLock *gSpkLock;
// gEngine: 0 stopped, 1 asked to start, 2 running. Changed under gSpkLock; the device's calls wait on it.
volatile int gEngine;
volatile uint32_t gRingPos, gVolume = 65536, gMuted;
Gts8SpkStamp gStamp;
void *gStampContext;
SpkState gSpk;
unsigned gLeft;
uint64_t gLine, gPeriodTicks;                     // the time line of the periods: smooth, where the DSP's answers are not
uint32_t gUnderruns, gResyncs, gBroken;

void engineState(int s) {IOLockLock(gSpkLock); gEngine = s; IOLockWakeup(gSpkLock, (void *)&gEngine, false); IOLockUnlock(gSpkLock);}
// A start that still waits is answered; one that gave up in the meantime stays stopped.
void engineStarted() {IOLockLock(gSpkLock); if (gEngine == 1) gEngine = 2; IOLockWakeup(gSpkLock, (void *)&gEngine, false); IOLockUnlock(gSpkLock);}

// Takes one period out of the ring (or silence) at time now, and gives macOS the time stamps of frame 0.
void takePeriod(int32_t *to, uint64_t now) {
    const int64_t late = (int64_t)(now - gLine);
    const int64_t far = (int64_t)(6 * gPeriodTicks);
    if (late > far || late < -far) {gLine = now; ++gResyncs;}   // the sound stopped for a while: a new line
    else gLine += (uint64_t)(late / 64);                                    // a slow follow: the interface's clock against the host's
    if (gEngine == 1 && !gHoldStart) {
        gRingPos = 0;
        bzero(gRingOut, SPK_RING * 2 * sizeof(int32_t));
        gStamp(gStampContext, 0, gLine);
        engineStarted();
    }
    if (gEngine == 2) {
        int32_t *from = gRingOut + 2 * gRingPos;
        memcpy(to, from, SPK_PERIOD * 2 * sizeof(int32_t));
        bzero(from, SPK_PERIOD * 2 * sizeof(int32_t));          // what is not written again is silence, never the old sound
        const uint32_t next = gRingPos + SPK_PERIOD;
        gRingPos = next == SPK_RING ? 0 : next;
        if (next == SPK_RING) gStamp(gStampContext, 1, gLine + gPeriodTicks);
    } else {
        bzero(to, SPK_PERIOD * 2 * sizeof(int32_t));
    }
    gLine += gPeriodTicks;
}

bool sendPeriod(uint64_t now) {
    static int32_t in[SPK_PERIOD * 2];             // only this thread
    static int16_t period[SPK_PERIOD * SPK_SPEAKERS];
    takePeriod(in, now);
    // Until the amplifiers have settled nothing but silence goes out.
    spk_process(&gSpk, in, period, SPK_PERIOD, gMuted || gts8_spk_amps_state() != Gts8AmpsOn ? 0 : gVolume, gLeft);
    const uint32_t slot = gSent % kSlots;
    volatile int16_t *to = reinterpret_cast<volatile int16_t *>(gBuffer + kPage + slot * kPage);
    for (uint32_t i = 0; i < SPK_PERIOD * SPK_SPEAKERS; ++i) to[i] = period[i];
    __asm__ volatile("dsb sy" ::: "memory");
    if (!spk_within_cap(to, SPK_PERIOD)) {LOG("out: period %u is above the cap: not sent", gSent); return false;}
    uint8_t b[GPR_MAX_PACKET];
    const uint32_t n = ar_write(b, sizeof b, kPort, kTokenBase + gSent, kDspData + slot * kPage, gHandle, kPeriodBytes);
    if (!n || gts8_adsp_send(gChannel, b, n)) {LOG("out: period %u not sent (queue)", gSent); return false;}
    ++gSent;
    return true;
}

// Clock, graphs and amplifiers up; periods until macOS has been silent for kIdleMs; all down again. False: the DSP cannot be used any more.
bool playOutput() {
    uint8_t b[GPR_MAX_PACKET];
    if (!smmuStill()) {LOG("out: the SMMU pass-through is gone"); return false;}
    if (!(gClock = command("out: TDM bit clock", AR_OP_PRM_REQUEST, b, ar_prm_clock_attr(b, sizeof b, kPort, ++gToken, AR_CLK_PRI_TDM_IBIT, kBitClock, kClockAttribute))) ||
        !graph("out: prepare TDM device", AR_OP_GRAPH_PREPARE, AR_SG_SPEAKER) || !graph("out: prepare stream", AR_OP_GRAPH_PREPARE, AR_SG_PLAY) ||
        !(gDeviceOn = graph("out: start TDM device", AR_OP_GRAPH_START, AR_SG_SPEAKER)) || !(gStreamOn = graph("out: start stream", AR_OP_GRAPH_START, AR_SG_PLAY)))
        return false;
    gSent = gDone = gBad = gUnderruns = gResyncs = 0;
    gMaxGapUs = 0;
    spk_reset(&gSpk);
    const uint64_t start = nowMs();
    uint64_t moved = start, lastUse = start;
    const char *why = nullptr;
    gts8_spk_beat();
    bool asked = false;
    gLine = mach_absolute_time();
    while (!why) {
        // A start request waits here until the amplifiers have settled, so that the first sound is heard whole.
        const int amps = gts8_spk_amps_state();
        if (gDone < kSettle) gLine = mach_absolute_time();       // the DSP fills its own queue first: the pace comes after that
        const bool settled = gDone >= kSettle && (amps == Gts8AmpsOn || amps == Gts8AmpsFault || amps == Gts8AmpsHot || nowMs() - start > kAmpsMs);
        gHoldStart = !settled;
        if (gSent && gSent == gDone) ++gUnderruns;
        while (gSent - gDone < kOutFlight && !why) if (!sendPeriod(mach_absolute_time())) why = "a period could not be sent";
        if (why) break;
        if (!asked && gDone >= 10) {asked = true; gts8_spk_amps_want(1);}   // 100 ms of periods have come back: the clock runs
        ArAnswer a;
        const uint32_t before = gDone;
        if (nextAnswer(a, nowMs() + 100)) {if (a.opcode == AR_OP_WRITE_DONE) returned(a); else unexpected(a);}
        if (gDone != before) {moved = nowMs(); gts8_spk_beat();}
        if (gEngine > 0) lastUse = nowMs();
        if (dspGone()) {gDead = true; why = "the DSP went away";}
        else if (gBad) why = "a bad return";
        else if (nowMs() - moved > 1000) why = "no period came back for 1 s";
        else if (nowMs() - lastUse > kIdleMs) break;
    }
    gHoldStart = true;                                // a start that comes now is taken up by the next run
    // The amplifiers first; the watchdog has them off if this takes too long, because no more periods come back.
    gts8_spk_amps_want(0);
    for (const uint64_t end = nowMs() + 1500; nowMs() < end;) {
        const int s = gts8_spk_amps_state();
        if (s != Gts8AmpsOn && s != Gts8AmpsStarting) break;
        if (why) {IOSleep(10); continue;}
        while (gSent - gDone < kOutFlight) if (!sendPeriod(mach_absolute_time())) {why = "a period could not be sent"; break;}
        ArAnswer a;
        if (nextAnswer(a, nowMs() + 20) && a.opcode == AR_OP_WRITE_DONE) {returned(a); gts8_spk_beat();}
    }
    for (const uint64_t drain = nowMs() + 500; !gDead && gDone < gSent && nowMs() < drain;) {
        ArAnswer a;
        if (nextAnswer(a, drain)) {if (a.opcode == AR_OP_WRITE_DONE) returned(a); else unexpected(a);}
    }
    LOG("out: %llu ms, %u periods, %u returned, %u bad, %u underruns, %u resyncs, longest gap %llu us, peak %d of %d, %u clipped%s%s",
        (unsigned long long)(nowMs() - start), gSent, gDone, gBad, gUnderruns, gResyncs, (unsigned long long)gMaxGapUs, gSpk.peak, SPK_PEAK, gSpk.clipped,
        why ? "; ended: " : "", why ? why : "");
    bool ok = !why && !gDead;
    if (gStreamOn) ok &= graph("out: stop stream", AR_OP_GRAPH_STOP, AR_SG_PLAY);
    if (gDeviceOn) ok &= graph("out: stop TDM device", AR_OP_GRAPH_STOP, AR_SG_SPEAKER);
    ok &= command("out: release the TDM bit clock", AR_OP_PRM_RELEASE, b, ar_prm_clock_attr(b, sizeof b, kPort, ++gToken, AR_CLK_PRI_TDM_IBIT, 0, kClockAttribute));
    gStreamOn = gDeviceOn = gClock = false;
    return ok;
}

// The DSP is gone: macOS keeps a device that takes its samples in time and plays nothing, so that no program waits for it for ever.
void playNothing() {
    static int32_t in[SPK_PERIOD * 2];
    gHoldStart = false;
    gLine = mach_absolute_time();
    while (gEngine > 0) {
        while ((int64_t)(mach_absolute_time() - gLine) >= 0) takePeriod(in, gLine);
        IOSleep(10);
    }
}

// The path has been opened and tried (bringUp): the device goes to macOS, and this thread serves it. Idle, it sleeps without a deadline.
void serveOutput() {
    gts8_spk_publish();
    for (;;) {
        IOLockLock(gSpkLock);
        while (gEngine <= 0) IOLockSleep(gSpkLock, (void *)&gEngine, THREAD_UNINT);
        IOLockUnlock(gSpkLock);
        if (!gBroken && !playOutput()) {
            gBroken = 1;
            gts8_spk_amps_want(0);
            LOG("out: the sound path is broken until the restart; the device stays, silent");
        }
        if (gBroken) playNothing();
    }
}

void takeDown() {
    uint8_t b[GPR_MAX_PACKET];
    if (gStreamOn) gDownOk &= graph("stop stream", AR_OP_GRAPH_STOP, AR_SG_PLAY);
    if (gDeviceOn) gDownOk &= graph("stop TDM device", AR_OP_GRAPH_STOP, AR_SG_SPEAKER);
    const bool closed = !gStream || graph("close stream", AR_OP_GRAPH_CLOSE, AR_SG_PLAY);
    gDownOk &= closed;
    if (gDevice) gDownOk &= graph("close TDM device", AR_OP_GRAPH_CLOSE, AR_SG_SPEAKER);
    if (gMapped && closed) gDownOk &= command("unmap the PCM buffer", AR_OP_MEM_UNMAP, b, ar_unmap(b, sizeof b, kPort, ++gToken, gHandle));
    if (gClock) gDownOk &= command("release the TDM bit clock", AR_OP_PRM_RELEASE, b,
                                   ar_prm_clock_attr(b, sizeof b, kPort, ++gToken, AR_CLK_PRI_TDM_IBIT, 0, kClockAttribute));
    if (gFilled && gTone) {
        // The DSP gave the buffer back (or is dead): leave zeros behind.
        if (closed && !gDead) for (uint32_t i = kPage; i < kPage + kDataBytes; i += 4) writeWord(i, 0);
        const bool guards = allWords(0, kPage, kGuard) && allWords(kPage + kDataBytes, kPage, kGuard);
        LOG("pcm: buffer after the run: guards %s; it stays reserved until the restart", guards ? "intact" : "CHANGED");
        gDownOk &= guards;
    } else if (gFilled) {
        const bool clean = allWords(0, kPage, kGuard) && allWords(kPage, kDataBytes, 0) && allWords(kPage + kDataBytes, kPage, kGuard);
        LOG("pcm: buffer after the run: %s; it stays reserved until the restart", clean ? "still zero, guards intact" : "CHANGED");
        gDownOk &= clean;
    }
    gStreamOn = gDeviceOn = gStream = gDevice = gClock = false;
}
void step(int n) {gts8_graph_stats[0] = n;}

bool bringUp() {
    uint8_t b[GPR_MAX_PACKET];
    const ArFormat f = {kRate, 16, AR_TDM_SLOTS};
    step(3);
    if (!ampsHeld("before")) {LOG("the amplifier reset is not low: refused"); return false;}
    if (gTone) {
        int t = 0;
        const uint64_t end = nowMs() + kCoolMs;
        if (!gts8_tone_cool(&t)) LOG("the speaker test waits up to %u s for the board to cool (%d.%d C)", kCoolMs / 1000, t / 10, (t < 0 ? -t : t) % 10);
        while (!gts8_tone_cool(&t) && nowMs() < end && !dspGone()) IOSleep(500);
        if (!gts8_tone_cool(&t)) {LOG("the board is too warm for the speaker test (%d.%d C): refused", t / 10, (t < 0 ? -t : t) % 10); return false;}
        LOG("board at %d.%d C", t / 10, t % 10);
    }
    if (gPcm && (!setupBuffer() || !setupSmmu())) return false;
    gts8_audio_announce("the DSP's LPASS clocks (PRM: primary TDM bit clock 6144000 Hz) and its graph manager");
    if (!(gClock = command("TDM bit clock 6144000 Hz", AR_OP_PRM_REQUEST, b,
                           ar_prm_clock_attr(b, sizeof b, kPort, ++gToken, AR_CLK_PRI_TDM_IBIT, kBitClock, kClockAttribute)))) return false;
    step(4);
    if (!(gDevice = command("open TDM device", AR_OP_GRAPH_OPEN, b, ar_open_speaker_device(b, sizeof b, kPort, ++gToken)))) return false;
    if (!command("configure TDM device", AR_OP_SET_CFG, b, ar_config_speaker_device(b, sizeof b, kPort, ++gToken, &f))) return false;
    step(5);
    if (!(gStream = command("open stream", AR_OP_GRAPH_OPEN, b, ar_open_playback_stream(b, sizeof b, kPort, ++gToken)))) return false;
    if (!command("configure stream", AR_OP_SET_CFG, b, ar_config_playback_stream(b, sizeof b, kPort, ++gToken, &f))) return false;
    if (!command("configure shared memory endpoint", AR_OP_SET_CFG, b, ar_config_playback_shmem(b, sizeof b, kPort, ++gToken, &f))) return false;
    step(6);
    gts8_audio_announce(gPcm ? "the LPASS TDM interface and the DSP's DMA from the PCM buffer (map, prepare, start, 5 s of zeros)" :
                               "the LPASS TDM interface (the DSP prepares and starts the graphs)");
    if (gPcm) {
        if (!smmuStill()) {LOG("pcm: the SMMU pass-through is gone: not mapped"); return false;}
        if (!(gMapped = command("map the PCM buffer", AR_OP_MEM_MAP, b, ar_map(b, sizeof b, kPort, ++gToken, kDspData, kDataBytes)))) return false;
    }
    if (!ampsHeld("at start")) {LOG("the amplifier reset is not low: not started"); return false;}
    if (!graph("prepare TDM device", AR_OP_GRAPH_PREPARE, AR_SG_SPEAKER) || !graph("prepare stream", AR_OP_GRAPH_PREPARE, AR_SG_PLAY)) return false;
    step(7);
    if (!(gDeviceOn = graph("start TDM device", AR_OP_GRAPH_START, AR_SG_SPEAKER))) return false;
    if (!(gStreamOn = graph("start stream", AR_OP_GRAPH_START, AR_SG_PLAY))) return false;
    step(8);
    if (gPcm) {
        LOG("RUNNING: primary TDM, 4 slots of 32 bits, 48 kHz, %s", gTone ? "zeros until the speaker test asks for a tone" : "500 periods of 10 ms of zeros");
        return play();
    }
    LOG("RUNNING: primary TDM, 4 slots of 32 bits, 48 kHz, no data; held %u ms", kHoldMs);
    ArAnswer a;
    const uint64_t end = nowMs() + kHoldMs;
    while (nextAnswer(a, end)) unexpected(a);
    if (dspGone()) {gDead = true; LOG("the DSP went away while the graphs ran"); return false;}
    return true;
}

// Everything the output needs, once: the buffer, the SMMU, the two graphs, the buffer's map, the amplifiers' thread. Nothing plays.
bool openOutput() {
    uint8_t b[GPR_MAX_PACKET];
    const ArFormat f = {kRate, 16, AR_TDM_SLOTS};
    step(3);
    unsigned rotate = 0;
    PE_parse_boot_argn("gts8-rotate", &rotate, sizeof rotate);
    gLeft = spk_left_slots(rotate);
    nanoseconds_to_absolutetime(kPeriodUs * 1000ull, &gPeriodTicks);
    gRingOut = static_cast<int32_t *>(IOMallocData(SPK_RING * 2 * sizeof(int32_t)));
    gSpkLock = IOLockAlloc();
    if (!gRingOut || !gSpkLock || !gPeriodTicks) return false;
    bzero(gRingOut, SPK_RING * 2 * sizeof(int32_t));
    if (gts8_spk_amps_init()) {LOG("out: the amplifiers' thread did not start"); return false;}
    if (!setupBuffer() || !setupSmmu()) return false;
    step(4);
    gts8_audio_announce("the speaker output's graphs (opened once; the amplifiers stay in reset until something plays)");
    if (!(gClock = command("out: TDM bit clock", AR_OP_PRM_REQUEST, b, ar_prm_clock_attr(b, sizeof b, kPort, ++gToken, AR_CLK_PRI_TDM_IBIT, kBitClock, kClockAttribute))) ||
        !(gDevice = command("out: open TDM device", AR_OP_GRAPH_OPEN, b, ar_open_speaker_device(b, sizeof b, kPort, ++gToken))) ||
        !command("out: configure TDM device", AR_OP_SET_CFG, b, ar_config_speaker_device(b, sizeof b, kPort, ++gToken, &f)) ||
        !(gStream = command("out: open stream", AR_OP_GRAPH_OPEN, b, ar_open_playback_stream(b, sizeof b, kPort, ++gToken))) ||
        !command("out: configure stream", AR_OP_SET_CFG, b, ar_config_playback_stream(b, sizeof b, kPort, ++gToken, &f)) ||
        !command("out: configure shared memory endpoint", AR_OP_SET_CFG, b, ar_config_playback_shmem(b, sizeof b, kPort, ++gToken, &f)) ||
        !(gMapped = command("out: map the PCM buffer", AR_OP_MEM_MAP, b, ar_map(b, sizeof b, kPort, ++gToken, kDspData, kDataBytes))) ||
        !command("out: release the TDM bit clock", AR_OP_PRM_RELEASE, b, ar_prm_clock_attr(b, sizeof b, kPort, ++gToken, AR_CLK_PRI_TDM_IBIT, 0, kClockAttribute)))
        return false;
    gClock = false;
    step(9);
    LOG("out: open; left plays in slots %x, cap %d of 32768, low cut %u Hz, %u periods in flight", gLeft, SPK_PEAK, SPK_LOW_CUT_HZ, kOutFlight);
    return true;
}

void graphThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "gts8-graph");
    step(1);
    // The DSP thread announces each of its steps and may wait two minutes for the firmware partition.
    const uint64_t end = nowMs() + kChannelMs;
    while (!gUp && gts8_adsp_alive() >= 0 && nowMs() < end) IOSleep(100);
    if (!gUp) {step(-1); LOG("adsp_apps did not come up (%s): not started", gts8_adsp_alive() < 0 ? "the DSP failed" : "timeout"); return;}
    LOG("adsp_apps is up");
    step(2);
    gts8_audio_announce("the DSP's packet router (GPR on adsp_apps: a readiness question)");
    if (!ready()) {step(-2); LOG("ended before any graph command"); return;}
    if (gOut) {
        if (openOutput()) {serveOutput();}
        LOG("out: the speaker output could not be opened: no device");
        takeDown();
        step(-gts8_graph_stats[0]);
        return;
    }
    const bool ok = bringUp();
    const int reached = gts8_graph_stats[0];
    takeDown();
    const bool down = !gDead && gDownOk;
    if (ok && down) step(9); else step(-reached);
    LOG("%s: step %d, %d answers, %d unexpected, %u dropped%s", ok && down ? gTone ? "PASS (speaker test), all taken down" : gPcm ? "PASS (silent PCM), all taken down" : "PASS, all taken down" : ok ? "ran, but the take-down FAILED" :
        "FAILED", reached, gts8_graph_stats[2], gts8_graph_stats[4], gDropped, gDead ? "; the DSP stopped answering, state unknown" : "");
}
}  // namespace

// Gts8Audio.cpp calls this right after gts8_adsp_start: the channel has to be registered before the DSP opens it.
extern "C" void gts8_graph_start(bool pcm, bool tone, bool out) {
    static bool started;
    if (started) return;
    started = true;
    gOut = out;
    gTone = pcm && tone && !out;
    gPcm = pcm;
    gLock = IOLockAlloc();
    static const Gts8AdspClient client = {dspState, dspReceive};
    gChannel = gLock ? gts8_adsp_channel("adsp_apps", kIntentSize, kIntentCount, 0, &client, nullptr) : nullptr;
    thread_t thread = THREAD_NULL;
    if (!gChannel || kernel_thread_start(graphThread, nullptr, &thread) != KERN_SUCCESS) {step(-1); LOG("no channel or thread"); return;}
    thread_deallocate(thread);
}

// ---- the device's side of the speaker output (Gts8SpeakerDevice.cpp) ----
extern "C" int32_t *gts8_spk_ring(void) {return gRingOut;}
extern "C" uint32_t gts8_spk_position(void) {return gRingPos;}
extern "C" void gts8_spk_volume(int value) {gVolume = spk_volume(value);}
extern "C" void gts8_spk_mute(int muted) {gMuted = muted ? 1 : 0;}
extern "C" int gts8_spk_start(Gts8SpkStamp stamp, void *context) {
    uint64_t deadline;
    clock_interval_to_deadline(kStartMs, kMillisecondScale, &deadline);
    IOLockLock(gSpkLock);
    gStamp = stamp;
    gStampContext = context;
    gEngine = 1;
    IOLockWakeup(gSpkLock, (void *)&gEngine, false);
    while (gEngine == 1 && IOLockSleepDeadline(gSpkLock, (void *)&gEngine, deadline, THREAD_UNINT) == THREAD_AWAKENED) {}
    const bool ok = gEngine == 2;
    if (!ok) gEngine = 0;
    IOLockUnlock(gSpkLock);
    if (!ok) LOG("out: macOS's start was not answered in %u ms", kStartMs);
    return ok ? 0 : -1;
}
extern "C" void gts8_spk_stop(void) {engineState(0);}
