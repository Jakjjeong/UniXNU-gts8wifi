// SPDX-License-Identifier: BSD-2-Clause-Patent
// Galaxy Tab S8 (SM-X700) speaker output (gts8-aud bit 256): the four amplifiers, on only while something plays, and what turns them off.
// Their settings and what bounds them are Gts8Cs35l45.c's (10 dBV, -20 dB, boost off, read back before any output is on); the samples' cap
// is Gts8SpeakerDsp.h's. No speaker protection runs.
//
// The watchdog. From the moment the shared reset (GPIO18) is released a kernel timer looks every kWatchMs, in its interrupt: has the DSP
// returned a period within kPcmStallMs, has this file's thread finished an I2C transfer within kAmpStallMs? If not, it pulls the reset low:
// two register writes, no lock, no thread, no I2C, no DSP. This thread in turn looks at the timer's own heartbeat and pulls the reset low if
// the timer has stopped. Neither works if the whole kernel stops; then no samples reach the DSP any more either.
// After a stall the amplifiers may start again kAgainMs later, kStalls times in all; an amplifier fault is final until the restart.
//
// Idle: off means the reset is low, no timer runs and the thread sleeps without a deadline.
#include <stdint.h>
#include <IOKit/IOLib.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include "Gts8AmpTone.h"
#include "Gts8Cs35l45.h"
#include "Gts8Speakers.h"

extern "C" {
vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
void thread_set_thread_name(thread_t, const char *);
extern volatile int gts8_ap_therm_x10;   // Gts8UsbHost.cpp: the board sensor in 0.1 C, every 0.5 s; -10000 not read
// osfmk/kern/timer_call.h (kernel private): runs func in the timer interrupt.
typedef struct timer_call *timer_call_t;
timer_call_t timer_call_alloc(void (*func)(void *, void *), void *param0);
int timer_call_enter(timer_call_t call, uint64_t deadline, uint32_t flags);
int timer_call_cancel(timer_call_t call);
}

#define LOG(fmt, ...) printf("gts8-audio: amps: " fmt "\n", ##__VA_ARGS__)

namespace {
constexpr uint64_t kTlmm = 0x0f100000;
constexpr uint32_t kAll = (1u << CS45_AMPS) - 1, kTimerCritical = 1;   // TIMER_CALL_SYS_CRITICAL
constexpr uint32_t kWatchMs = 50, kPcmStallMs = 300, kAmpStallMs = 500, kTimerStallMs = 500, kPollMs = 50, kAgainMs = 2000, kStalls = 3;
// The board sensor. Not the speakers' temperature, and the amplifiers add nothing to it at this level: a limit for a board that is in
// trouble for another reason. Off above kHotX10 or when it cannot be read, on again at kCoolX10. Normal use reads 45 to 50 C, 52.7 C charging,
// and up to 53.5 C charging with the CPU busy (v237): at 55 / 53 the speakers stayed off while charging. The CPU governor already drops every
// domain to its lowest clock at 55 C, so the speakers now go off only at 57 C and come back at 55 C.
constexpr int kHotX10 = 570, kCoolX10 = 550;

enum Cut {CutNone = 0, CutPcm = 1, CutAmps = 2, CutTimer = 3};
const char *const kCutName[] = {"none", "no period came back from the DSP", "the amplifier thread or its I2C stopped", "the watchdog timer stopped"};

vm_offset_t gReset, gTdm;                   // GPIO18; GPIO126..129
timer_call_t gTimer;
IOLock *gLock;
uint32_t gTdmWas[4];
volatile uint32_t gWant, gState, gReleased, gCut;
volatile uint64_t gPcmBeat, gAmpBeat, gTimerBeat;   // mach time
uint32_t gStallCount;
uint64_t gMs;                                // mach ticks in a millisecond

uint32_t rd(vm_offset_t at) {return *reinterpret_cast<volatile uint32_t *>(at);}
void wr(vm_offset_t at, uint32_t v) {*reinterpret_cast<volatile uint32_t *>(at) = v; __asm__ volatile("dsb sy" ::: "memory");}
uint64_t since(volatile uint64_t &beat) {const uint64_t b = beat, now = mach_absolute_time(); return now > b ? (now - b) / gMs : 0;}

// GPIO18 driven low (CTL: output enable bit 9, function gpio; IO: bit 1 out, bit 0 the pin). Any context.
void resetLow() {wr(gReset + 4, 0); wr(gReset, 1u << 9);}
bool resetIsLow() {return !(rd(gReset + 4) & 1u);}
void cut(uint32_t why) {
    uint32_t none = CutNone;
    __atomic_compare_exchange_n(&gCut, &none, why, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    resetLow();
}

void armTimer() {
    uint64_t deadline;
    clock_interval_to_deadline(kWatchMs, kMillisecondScale, &deadline);
    timer_call_enter(gTimer, deadline, kTimerCritical);
}
void watch(void *, void *) {                 // the timer interrupt
    gTimerBeat = mach_absolute_time();
    if (!__atomic_load_n(&gReleased, __ATOMIC_ACQUIRE)) return;
    if (since(gPcmBeat) > kPcmStallMs) cut(CutPcm);
    else if (since(gAmpBeat) > kAmpStallMs) cut(CutAmps);
    else armTimer();
}

// The watchdog first, then the reset high. The TDM clock, frame sync and data pins follow the interface only while the amplifiers are up.
bool release() {
    if (gCut) return false;
    for (unsigned i = 0; i < 4; ++i) if (i != 1) wr(gTdm + i * 0x1000, 1u << 2 | 1u << 6);
    const uint64_t now = mach_absolute_time();
    gPcmBeat = now; gAmpBeat = now; gTimerBeat = now;
    __atomic_store_n(&gReleased, 1, __ATOMIC_RELEASE);
    armTimer();
    wr(gReset + 4, 2u);
    wr(gReset, 1u << 9);
    if (__atomic_load_n(&gCut, __ATOMIC_ACQUIRE)) {resetLow(); return false;}
    return true;
}
void hold() {
    resetLow();
    __atomic_store_n(&gReleased, 0, __ATOMIC_RELEASE);
    timer_call_cancel(gTimer);
    for (unsigned i = 0; i < 4; ++i) if (i != 1) wr(gTdm + i * 0x1000, gTdmWas[i]);
    IODelay(50);
}

int busRead(void *, uint8_t address, uint32_t reg, uint32_t *value) {
    const int e = gts8_amp_read(address, reg, value);
    if (!e) gAmpBeat = mach_absolute_time();
    return e;
}
int busWrite(void *, uint8_t address, uint32_t reg, uint32_t value) {
    const int e = gts8_amp_write(address, reg, value);
    if (!e) gAmpBeat = mach_absolute_time();
    return e;
}
void busSleep(void *, uint32_t ms) {IOSleep(ms);}
int busStopped(void *) {
    if (since(gTimerBeat) > kTimerStallMs) cut(CutTimer);
    return gCut != 0;
}
const Cs45Bus kBus = {nullptr, busRead, busWrite, busSleep, busStopped};

void setState(uint32_t s) {__atomic_store_n(&gState, s, __ATOMIC_RELEASE);}
bool cool(int limit) {const int t = gts8_ap_therm_x10; return t > 0 && t <= limit;}
void failed(const char *what, int e, const Cs45Report &r) {
    resetLow();
    LOG("%s: error %d at @%02x register %x (want %08x got %08x), EINT_1 %08x EINT_3 %08x EINT_18 %08x, cut %s: reset low", what, e, r.address, r.reg,
        r.want, r.got, r.eint1, r.eint3, r.eint18, kCutName[gCut]);
}

// On, until nobody wants them or something is wrong. What happens next: the state to go to.
uint32_t run() {
    Cs45Report r = {};
    setState(Gts8AmpsStarting);
    const uint64_t start = mach_absolute_time();
    gts8_amp_bus_yield(0);
    if (!release()) return Gts8AmpsStalled;
    IOSleep(10);                              // the OTP boot, about 2 ms
    int e = cs45_prepare_set(&kBus, kAll, &r);
    for (unsigned a = 0; !e && a < CS45_AMPS; ++a) {e = cs45_enable(&kBus, a, &r); if (!e) e = cs45_settle(&kBus, a, &r);}
    if (e) {failed("power-up", e, r); return e == Cs45BusError || e == Cs45Stopped ? Gts8AmpsStalled : Gts8AmpsFault;}
    setState(Gts8AmpsOn);
    LOG("on: all four in %llu ms, gain %08x volume %08x blocks %08x", (unsigned long long)((mach_absolute_time() - start) / gMs), r.gain, r.volume, r.block);
    gts8_amp_bus_yield(1);                    // from here on a transfer sleeps instead of spinning
    uint32_t seen[CS45_AMPS][3] = {}, rounds = 0;
    while (gWant && !e && cool(kHotX10)) {
        for (unsigned a = 0; a < CS45_AMPS && !e; ++a) {
            e = cs45_check(&kBus, a, &r);
            const uint32_t now[3] = {r.eint1, r.eint3, r.eint18};
            for (unsigned i = 0; !e && i < 3; ++i) {
                if (now[i] & ~seen[a][i]) LOG("@%02x: new status bits %08x in EINT_%u (not a fault bit)", r.address, now[i] & ~seen[a][i], i == 0 ? 1 : i == 1 ? 3 : 18);
                seen[a][i] |= now[i];
            }
        }
        ++rounds;
        if (!e) {if (busStopped(nullptr)) e = Cs45Stopped; else IOSleep(kPollMs);}
    }
    if (e) {
        failed("playing", e, r);
        return e == Cs45Fault ? Gts8AmpsFault : Gts8AmpsStalled;
    }
    for (unsigned a = 0; a < CS45_AMPS; ++a) {const int off = cs45_disable(&kBus, a, &r); if (off && !e) e = off;}
    LOG("off after %llu ms, %u fault rounds clear, power-down %s%s", (unsigned long long)((mach_absolute_time() - start) / gMs), rounds, e ? "with an error" : "ok",
        gWant ? ": the board is too warm or its sensor is gone" : "");
    return gWant ? Gts8AmpsHot : Gts8AmpsOff;
}

void ampsThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "gts8-spkamps");
    for (;;) {
        IOLockLock(gLock);
        while (!gWant || gState == Gts8AmpsFault) IOLockSleep(gLock, (void *)&gWant, THREAD_UNINT);
        IOLockUnlock(gLock);
        if (!cool(kCoolX10)) {
            if (gState != Gts8AmpsHot) LOG("not on: the board sensor reads %d (tenths of a degree, limit %d)", gts8_ap_therm_x10, kCoolX10);
            setState(Gts8AmpsHot);
            IOSleep(1000);
            continue;
        }
        uint32_t next = run();
        hold();
        if (!resetIsLow()) LOG("THE RESET DID NOT GO LOW (ctl %x io %x)", rd(gReset), rd(gReset + 4));
        if (next == Gts8AmpsStalled && ++gStallCount > kStalls) next = Gts8AmpsFault;
        if (next == Gts8AmpsFault) LOG("off until the restart: %s", gStallCount > kStalls ? "too many stalls" : "an amplifier fault or a refused setting");
        setState(next);
        gCut = CutNone;
        if (next == Gts8AmpsStalled) IOSleep(kAgainMs);
    }
}
}  // namespace

extern "C" int gts8_spk_amps_state(void) {return (int)__atomic_load_n(&gState, __ATOMIC_ACQUIRE);}
extern "C" void gts8_spk_beat(void) {gPcmBeat = mach_absolute_time();}
extern "C" void gts8_spk_amps_want(int on) {
    IOLockLock(gLock);
    gWant = on ? 1 : 0;
    IOLockWakeup(gLock, (void *)&gWant, false);
    IOLockUnlock(gLock);
}
extern "C" int gts8_spk_amps_init(void) {
    static bool done;
    if (done) return -1;
    done = true;
    nanoseconds_to_absolutetime(1000000, &gMs);
    gReset = ml_io_map(kTlmm + 18 * 0x1000, 0x1000);
    gTdm = ml_io_map(kTlmm + 126 * 0x1000, 4 * 0x1000);
    gTimer = timer_call_alloc(watch, nullptr);
    gLock = IOLockAlloc();
    thread_t thread = THREAD_NULL;
    if (!gReset || !gTdm || !gTimer || !gLock || !gMs) return -1;
    for (unsigned i = 0; i < 4; ++i) gTdmWas[i] = rd(gTdm + i * 0x1000);
    resetLow();
    if (gts8_amp_bus_fast() || kernel_thread_start(ampsThread, nullptr, &thread) != KERN_SUCCESS) return -1;
    thread_deallocate(thread);
    return 0;
}
