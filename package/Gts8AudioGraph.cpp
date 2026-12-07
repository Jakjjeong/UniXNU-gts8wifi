// SPDX-License-Identifier: BSD-2-Clause-Patent
// Galaxy Tab S8 (SM-X700) speakers, step 3: the AudioReach graph for the primary TDM interface (gts8-aud bit 32, off by default, needs
// bit 16). One pass on its own thread, then everything is taken down again:
//   1  serve the DSP's "adsp_apps" GLINK channel (GPR) and ask its graph manager whether the audio framework is ready
//   2  PRM: the primary TDM bit clock, 48 kHz x 4 slots x 32 bits = 6144000 Hz
//   3  open and configure the device graph (TDM sink) and the stream graph (shared memory endpoint, PCM decoder, converter)
//   4  prepare and start both, hold them kHoldMs, stop, close, release the clock
// Silent by construction: no buffer is mapped or sent (the sink has nothing to play), the TDM pins (GPIO126-129) are not switched to the
// interface, no amplifier register is written, and the graphs start only while the amplifiers' shared reset (GPIO18) reads low; bit 8
// (reset kept released) refuses the whole step. This file reads TLMM and writes no register at all: it only sends messages to the DSP.
//
// Every wait has a deadline. A refused command (status not 0) takes down what was opened; a command without an answer, or a DSP that
// failed, ends the step at once and nothing more is sent. Nothing is retried, except the readiness question (at most kReadyMs).
#include <stdint.h>
#include <string.h>
#include <IOKit/IOLib.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
extern "C" {
#include "Gts8Adsp.h"
#include "Gts8AudioReach.h"
#include "ShengGpr.h"
vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
void gts8_audio_announce(const char *what);
void thread_set_thread_name(thread_t, const char *);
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
constexpr uint64_t kTlmm = 0x0f100000;

IOLock *gLock;
struct {uint32_t length; uint8_t data[kMessage];} gRing[kRing];
uint32_t gHead, gCount, gDropped, gToken;
volatile uint32_t gUp, gWasUp;
Gts8AdspChannel *gChannel;
bool gDead;                                           // no answer or no DSP: send nothing more
bool gClock, gDevice, gStream, gDeviceOn, gStreamOn;  // what has to be taken down

uint64_t nowMs() {uint64_t ns; absolutetime_to_nanoseconds(mach_absolute_time(), &ns); return ns / 1000000;}

// DSP thread: copy, nothing else.
void dspState(void *, int up) {
    if (up) __atomic_store_n(&gWasUp, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&gUp, up ? 1u : 0u, __ATOMIC_RELEASE);
}
void dspReceive(void *, const uint8_t *data, uint32_t length) {
    IOLockLock(gLock);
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
        if (dspGone() || nowMs() >= end) return false;
        IOSleep(5);
    }
}
void unexpected(const ArAnswer &a) {
    gts8_graph_stats[4] = gts8_graph_stats[4] + 1;
    if (gts8_graph_stats[4] > 20) return;   // counted, no longer printed
    LOG("unexpected message: opcode %08x from port %x token %u result %08x status %x", a.opcode, a.src_port, a.token, a.result_opcode,
        a.status);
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

// The amplifiers' reset and the TDM pins as they are (reads only). True while the reset line reads low.
bool ampsHeld(const char *when) {
    static vm_offset_t reset, tdm;
    if (!reset) reset = ml_io_map(kTlmm + 18 * 0x1000, 0x1000);
    if (!tdm) tdm = ml_io_map(kTlmm + 126 * 0x1000, 4 * 0x1000);
    if (!reset || !tdm) return false;
    auto rd = [](vm_offset_t at) {return *reinterpret_cast<volatile uint32_t *>(at);};
    const uint32_t ctl = rd(reset), io = rd(reset + 4);
    LOG("pins %s: reset GPIO18 ctl %x io %x (%s), GPIO126-129 ctl %x %x %x %x", when, ctl, io, io & 1 ? "HIGH" : "low: amplifiers held",
        rd(tdm), rd(tdm + 0x1000), rd(tdm + 0x2000), rd(tdm + 0x3000));
    return !(io & 1u) && !((ctl & (1u << 9)) && (io & 2u));
}

void takeDown() {
    uint8_t b[GPR_MAX_PACKET];
    if (gStreamOn) graph("stop stream", AR_OP_GRAPH_STOP, AR_SG_PLAY);
    if (gDeviceOn) graph("stop TDM device", AR_OP_GRAPH_STOP, AR_SG_SPEAKER);
    if (gStream) graph("close stream", AR_OP_GRAPH_CLOSE, AR_SG_PLAY);
    if (gDevice) graph("close TDM device", AR_OP_GRAPH_CLOSE, AR_SG_SPEAKER);
    if (gClock) command("release the TDM bit clock", AR_OP_PRM_RELEASE, b,
                        ar_prm_clock_attr(b, sizeof b, kPort, ++gToken, AR_CLK_PRI_TDM_IBIT, 0, kClockAttribute));
    gStreamOn = gDeviceOn = gStream = gDevice = gClock = false;
}
void step(int n) {gts8_graph_stats[0] = n;}

bool bringUp() {
    uint8_t b[GPR_MAX_PACKET];
    const ArFormat f = {kRate, 16, AR_TDM_SLOTS};
    step(3);
    if (!ampsHeld("before")) {LOG("the amplifier reset is not low: refused"); return false;}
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
    gts8_audio_announce("the LPASS TDM interface (the DSP prepares and starts the graphs)");
    if (!ampsHeld("at start")) {LOG("the amplifier reset is not low: not started"); return false;}
    if (!graph("prepare TDM device", AR_OP_GRAPH_PREPARE, AR_SG_SPEAKER) || !graph("prepare stream", AR_OP_GRAPH_PREPARE, AR_SG_PLAY)) return false;
    step(7);
    if (!(gDeviceOn = graph("start TDM device", AR_OP_GRAPH_START, AR_SG_SPEAKER))) return false;
    if (!(gStreamOn = graph("start stream", AR_OP_GRAPH_START, AR_SG_PLAY))) return false;
    step(8);
    LOG("RUNNING: primary TDM, 4 slots of 32 bits, 48 kHz, no data; held %u ms", kHoldMs);
    ArAnswer a;
    const uint64_t end = nowMs() + kHoldMs;
    while (nextAnswer(a, end)) unexpected(a);
    if (dspGone()) {gDead = true; LOG("the DSP went away while the graphs ran"); return false;}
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
    const bool ok = bringUp();
    const int reached = gts8_graph_stats[0];
    takeDown();
    if (ok && !gDead) step(9); else step(-reached);
    LOG("%s: step %d, %d answers, %d unexpected, %u dropped%s", ok && !gDead ? "PASS, all taken down" : ok ? "ran, but the take-down FAILED" :
        "FAILED", reached, gts8_graph_stats[2], gts8_graph_stats[4], gDropped, gDead ? "; the DSP stopped answering, state unknown" : "");
}
}  // namespace

// Gts8Audio.cpp calls this right after gts8_adsp_start: the channel has to be registered before the DSP opens it.
extern "C" void gts8_graph_start(void) {
    static bool started;
    if (started) return;
    started = true;
    gLock = IOLockAlloc();
    static const Gts8AdspClient client = {dspState, dspReceive};
    gChannel = gLock ? gts8_adsp_channel("adsp_apps", kIntentSize, kIntentCount, 0, &client, nullptr) : nullptr;
    thread_t thread = THREAD_NULL;
    if (!gChannel || kernel_thread_start(graphThread, nullptr, &thread) != KERN_SUCCESS) {step(-1); LOG("no channel or thread"); return;}
    thread_deallocate(thread);
}
