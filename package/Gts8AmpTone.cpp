// SPDX-License-Identifier: BSD-2-Clause-Patent
// Galaxy Tab S8 (SM-X700) speakers, step 4: one 0.3 s tone per speaker, one speaker at a time (gts8-aud bit 128, off by default; needs bits
// 1, 16, 32 and 64, refuses 8). It runs without Samsung's speaker protection, so everything that bounds the sound is fixed in the code
// (Gts8Cs35l45.h): analogue gain 10 dBV, digital volume -20 dB, boost off, 1 kHz at -20 dBFS with 20 ms ramps. There is no argument that
// raises a level, lengthens the tone or repeats it.
//
// For each speaker: the cutoff is armed, the amplifiers' shared reset (GPIO18) goes high, all four are muted and off, one is configured and
// read back, powered up muted, checked, unmuted, the tone plays in that amplifier's own TDM slot (the other slots carry zeros), then it is
// muted, powered down and the reset goes low for the pause. Any error ends the whole test with the reset low; nothing is retried.
//
// The cutoff: kCutoffMs after the reset was released, a kernel timer pulls the reset low from its interrupt. It is two register writes: no
// lock, no thread, no I2C, no DSP, no PCM loop. A thread of its own does the same kBackupMs later, should the timer not have run. Once
// either has fired the reset cannot be released again until the restart. Neither works if the whole kernel has stopped.
#include <stdint.h>
#include <IOKit/IOLib.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include "Gts8AmpTone.h"
#include "Gts8Cs35l45.h"

extern "C" {
vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
void gts8_audio_announce(const char *what);
void thread_set_thread_name(thread_t, const char *);
extern volatile int gts8_ap_therm_x10;   // Gts8UsbHost.cpp: the board sensor in 0.1 C, -10000 not read
// osfmk/kern/timer_call.h (kernel private): runs func in the timer interrupt.
typedef struct timer_call *timer_call_t;
timer_call_t timer_call_alloc(void (*func)(void *, void *), void *param0);
int timer_call_enter(timer_call_t call, uint64_t deadline, uint32_t flags);
int timer_call_cancel(timer_call_t call);
}

#define LOG(fmt, ...) printf("gts8-audio: tone: " fmt "\n", ##__VA_ARGS__)

namespace {
constexpr uint64_t kTlmm = 0x0f100000;
constexpr uint32_t kCutoffMs = 1000, kBackupMs = 50, kPauseMs = 3000, kTimerCritical = 1;   // TIMER_CALL_SYS_CRITICAL
constexpr int kHotX10 = 500;                // the board sensor's limit for this test only, 50.0 C (it reads 45 to 50 C in normal use)
constexpr unsigned kSilence = CS45_AMPS;
// Front left, front right, rear left, rear right (the devicetree's node names and Samsung's name prefixes).
constexpr struct {uint8_t amp; const char *name;} kOrder[CS45_AMPS] = {{1, "front-left"}, {3, "front-right"}, {0, "rear-left"}, {2, "rear-right"}};

vm_offset_t gReset, gTdm;                   // GPIO18; GPIO126..129
timer_call_t gTimer;
uint32_t gTdmWas[4];
volatile uint32_t gCut;                     // 1 the timer, 2 the backup thread, 3 the PCM loop: final
volatile uint64_t gBackupAt;                // mach time, 0 not armed
volatile int gState;
const char *volatile gWhy;
// The tone asked of the PCM loop: the channel, and the samples handed out so far.
volatile uint32_t gSlot = kSilence, gSample;

uint64_t nowMs() {uint64_t ns; absolutetime_to_nanoseconds(mach_absolute_time(), &ns); return ns / 1000000;}
uint32_t rd(vm_offset_t at) {return *reinterpret_cast<volatile uint32_t *>(at);}
void wr(vm_offset_t at, uint32_t v) {*reinterpret_cast<volatile uint32_t *>(at) = v; __asm__ volatile("dsb sy" ::: "memory");}

// GPIO18 driven low (CTL: output enable bit 9, function gpio; IO: bit 1 out, bit 0 the pin). Any context.
void resetLow() {wr(gReset + 4, 0); wr(gReset, 1u << 9);}
bool resetIsLow() {return !(rd(gReset + 4) & 1u);}

void cut(uint32_t who) {
    uint32_t none = 0;
    __atomic_compare_exchange_n(&gCut, &none, who, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    resetLow();
}
void cutoffTimer(void *, void *) {cut(1);}
void backupThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "gts8-ampcut");
    while (!gState) {
        const uint64_t at = __atomic_load_n(&gBackupAt, __ATOMIC_ACQUIRE);
        if (at && mach_absolute_time() >= at) cut(2);
        IOSleep(5);
    }
}
// Arms the cutoff, then releases the reset. False when a cutoff has fired.
bool releaseReset() {
    uint64_t deadline, backup;
    clock_interval_to_deadline(kCutoffMs, kMillisecondScale, &deadline);
    clock_interval_to_deadline(kCutoffMs + kBackupMs, kMillisecondScale, &backup);
    if (gCut) return false;
    __atomic_store_n(&gBackupAt, backup, __ATOMIC_RELEASE);
    timer_call_enter(gTimer, deadline, kTimerCritical);
    wr(gReset + 4, 2u);
    wr(gReset, 1u << 9);
    if (__atomic_load_n(&gCut, __ATOMIC_ACQUIRE)) {resetLow(); return false;}   // it fired in between
    return true;
}
// The reset low first, then the cutoff disarmed.
void holdReset() {
    resetLow();
    timer_call_cancel(gTimer);
    __atomic_store_n(&gBackupAt, 0, __ATOMIC_RELEASE);
    IODelay(50);                              // the pin follows before it is read
}

int busRead(void *, uint8_t address, uint32_t reg, uint32_t *value) {return gts8_amp_read(address, reg, value);}
int busWrite(void *, uint8_t address, uint32_t reg, uint32_t value) {return gts8_amp_write(address, reg, value);}
void busSleep(void *, uint32_t ms) {IOSleep(ms);}
int busStopped(void *) {return gCut != 0;}
const Cs45Bus kBus = {nullptr, busRead, busWrite, busSleep, busStopped};

const char *errorName(int e) {
    switch (e) {
    case Cs45Ok: return "ok"; case Cs45BusError: return "I2C error"; case Cs45Stopped: return "cut off"; case Cs45WrongChip: return "wrong chip";
    case Cs45NotReady: return "not booted"; case Cs45Mismatch: return "REGISTER DOES NOT HOLD WHAT WAS WRITTEN"; case Cs45NoLock: return "no PLL lock";
    case Cs45Fault: return "AMPLIFIER FAULT"; default: return "?";
    }
}
void registers(const char *when, const char *name, const Cs45Report &r) {
    LOG("%s @%02x %s: gain %08x volume %08x blocks %08x hvlv %08x refclk %08x, faults EINT_1 %08x EINT_3 %08x EINT_18 %08x", name, r.address, when,
        r.gain, r.volume, r.block, r.hvlv, r.refclk, r.eint1, r.eint3, r.eint18);
}

bool cool() {
    int t = 0;
    if (gts8_tone_cool(&t)) return true;
    LOG("the board sensor reads %d.%d C (limit %d.%d, -1000.0 not readable)", t / 10, (t < 0 ? -t : t) % 10, kHotX10 / 10, kHotX10 % 10);
    return false;
}

// One speaker. The caller puts the reset low whatever happens.
bool speaker(unsigned n) {
    const unsigned amp = kOrder[n].amp;
    const char *name = kOrder[n].name;
    if (gCut || !cool()) return false;
    Cs45Report r = {};
    LOG("speaker %u of %u: %s, amplifier @%02x, slot %u", n + 1, CS45_AMPS, name, CS45_FIRST_ADDRESS + amp, amp);
    const uint64_t released = nowMs();
    if (!releaseReset()) return false;
    IOSleep(10);                              // the OTP boot, about 2 ms
    int e = cs45_prepare(&kBus, amp, &r);
    if (!e) {registers("configured, off and muted", name, r); e = cs45_enable(&kBus, amp, &r);}
    if (e) {
        LOG("%s: %s at @%02x register %x (want %08x, got %08x): reset low, no tone", name, errorName(e), r.address, r.reg, r.want, r.got);
        return false;
    }
    registers("on", name, r);
    LOG("START %s @%02x (%llu ms after the reset)", name, CS45_FIRST_ADDRESS + amp, (unsigned long long)(nowMs() - released));
    __atomic_store_n(&gSample, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&gSlot, amp, __ATOMIC_RELEASE);
    // Until the last sample has been handed to the DSP, then 100 ms more for its queue; the faults are read all along.
    uint64_t handed = 0;
    unsigned polls = 0;
    while (!e && (!handed || nowMs() - handed < 100)) {
        e = cs45_check(&kBus, amp, &r);
        ++polls;
        if (!e && !cool()) {gWhy = "over-temperature"; e = Cs45Stopped;}
        if (!handed && gSample >= CS45_TONE_FRAMES) handed = nowMs();
        IOSleep(2);
    }
    __atomic_store_n(&gSlot, kSilence, __ATOMIC_RELEASE);
    if (e) {
        resetLow();                           // at once; no orderly power-down over I2C
        LOG("END %s @%02x EARLY: %s, register %x got %08x, reset low", name, CS45_FIRST_ADDRESS + amp, errorName(e), r.reg, r.got);
        registers("at the end", name, r);
        return false;
    }
    Cs45Report d = {};
    const int off = cs45_disable(&kBus, amp, &d);
    holdReset();
    LOG("END %s @%02x: %llu ms after the reset, %u fault checks clear, power-down %s, reset %s", name, CS45_FIRST_ADDRESS + amp,
        (unsigned long long)(nowMs() - released), polls, errorName(off), resetIsLow() ? "low" : "NOT LOW");
    return !off && resetIsLow() && !gCut;
}

void toneThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "gts8-amptone");
    gts8_audio_announce("the TDM pins (GPIO126, 128, 129) and then the amplifiers: the first sound");
    // Clock, frame sync and data out to the interface (function 1, 4 mA, no pull, as the DT's pri_tdm states); data in (GPIO127) is not used.
    for (unsigned i = 0; i < 4; ++i) gTdmWas[i] = rd(gTdm + i * 0x1000);
    for (unsigned i = 0; i < 4; ++i) if (i != 1) wr(gTdm + i * 0x1000, 1u << 2 | 1u << 6);
    LOG("TDM pins on (were %x %x %x %x), reset %s; order front-left, front-right, rear-left, rear-right, %u s apart", gTdmWas[0], gTdmWas[1],
        gTdmWas[2], gTdmWas[3], resetIsLow() ? "low" : "NOT LOW", kPauseMs / 1000);
    unsigned played = 0;
    bool ok = resetIsLow();
    while (ok && played < CS45_AMPS) {
        for (uint32_t t = 0; t < kPauseMs && !gCut; t += 50) IOSleep(50);
        ok = speaker(played);
        holdReset();
        if (ok) ++played;
    }
    holdReset();
    IOSleep(1);
    const bool low = resetIsLow();
    for (unsigned i = 0; i < 4; ++i) if (i != 1) wr(gTdm + i * 0x1000, gTdmWas[i]);
    LOG("%s: %u of %u speakers, cutoff %u (0 none, 1 timer, 2 backup, 3 PCM loop)%s%s; final: reset GPIO18 ctl %x io %x (%s), TDM pins back",
        ok && low ? "DONE" : "STOPPED", played, CS45_AMPS, gCut, gWhy ? ", " : "", gWhy ? gWhy : "", rd(gReset), rd(gReset + 4),
        low ? "low: all amplifiers in reset" : "NOT LOW");
    __atomic_store_n(&gState, ok && low ? 1 : -1, __ATOMIC_RELEASE);
}
}  // namespace

extern "C" int gts8_tone_cool(int *tenths) {
    const int t = gts8_ap_therm_x10;
    if (tenths) *tenths = t;
    return t > 0 && t <= kHotX10;
}
extern "C" int gts8_tone_state(void) {return __atomic_load_n(&gState, __ATOMIC_ACQUIRE);}
extern "C" void gts8_tone_next(uint32_t frames, unsigned *slot, uint32_t *first) {
    *slot = __atomic_load_n(&gSlot, __ATOMIC_ACQUIRE);
    *first = gSample;
    if (*slot >= CS45_AMPS || *first >= CS45_TONE_FRAMES) {*slot = kSilence; *first = 0; return;}
    __atomic_store_n(&gSample, *first + frames, __ATOMIC_RELEASE);
}
extern "C" void gts8_tone_abort(const char *why) {
    if (gState || !gReset) return;
    gWhy = why;
    cut(3);
}
extern "C" int gts8_tone_start(void) {
    static bool started;
    if (started) return -1;
    started = true;
    gReset = ml_io_map(kTlmm + 18 * 0x1000, 0x1000);
    gTdm = ml_io_map(kTlmm + 126 * 0x1000, 4 * 0x1000);
    gTimer = timer_call_alloc(cutoffTimer, nullptr);
    thread_t backup = THREAD_NULL, tone = THREAD_NULL;
    if (!gReset || !gTdm || !gTimer) return -1;
    resetLow();
    if (kernel_thread_start(backupThread, nullptr, &backup) != KERN_SUCCESS) return -1;
    thread_deallocate(backup);
    if (kernel_thread_start(toneThread, nullptr, &tone) != KERN_SUCCESS) {gState = -1; return -1;}
    thread_deallocate(tone);
    return 0;
}
