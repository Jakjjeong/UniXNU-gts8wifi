// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of package/Gts8AmpTone.cpp itself, on threads: simulated pins and amplifiers, a PCM loop that takes 10 ms per period, and the
// kernel calls it uses. argv[1]: ok, bus-hang (an I2C transfer that does not return), no-timer (the same, and the timer never runs), pcm-hang, pcm-abort,
// fault, hot. What is checked: which amplifier was audible and how long the reset was high.
#include <atomic>
#include <chrono>
#include <thread>
#include <stdio.h>
#include <unistd.h>
#include <IOKit/IOLib.h>
#include "gts8_fake_amps.h"

using Clock = std::chrono::steady_clock;
static const Clock::time_point t0 = Clock::now();
static uint64_t nowNs() {return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0).count() + 1;}
static std::atomic<bool> noTimer{false}, busHang{false}, pcmHang{false}, faultNow{false}, timerArmed{false}, quit{false};
static std::atomic<uint64_t> timerAt{0};
static void (*timerFunc)(void *, void *);
static volatile uint32_t pinReset[1024], pinTdm[4096];
extern "C" {
volatile int gts8_ap_therm_x10 = 420;
vm_offset_t ml_io_map(vm_offset_t at, vm_size_t) {return (vm_offset_t)(at == 0x0f100000 + 18 * 0x1000 ? (void *)pinReset : (void *)pinTdm);}
void gts8_audio_announce(const char *) {}
void thread_set_thread_name(thread_t, const char *) {}
thread_t current_thread(void) {return nullptr;}
void thread_deallocate(thread_t) {}
kern_return_t kernel_thread_start(void (*f)(void *, wait_result_t), void *c, thread_t *) {std::thread(f, c, 0).detach(); return 0;}
void IOSleep(unsigned ms) {std::this_thread::sleep_for(std::chrono::milliseconds(ms));}
void IODelay(unsigned us) {std::this_thread::sleep_for(std::chrono::microseconds(us + 300));}
uint64_t mach_absolute_time(void) {return nowNs();}
void absolutetime_to_nanoseconds(uint64_t a, uint64_t *n) {*n = a;}
void clock_interval_to_deadline(uint32_t n, uint32_t scale, uint64_t *d) {*d = nowNs() + (uint64_t)n * scale;}
struct timer_call {int unused;};
static struct timer_call theTimer;
struct timer_call *timer_call_alloc(void (*f)(void *, void *), void *) {timerFunc = f; return &theTimer;}
int timer_call_enter(struct timer_call *, uint64_t deadline, uint32_t) {timerAt = deadline; timerArmed = true; return 0;}
int timer_call_cancel(struct timer_call *) {timerArmed = false; return 1;}
int gts8_amp_read(uint8_t a, uint32_t r, uint32_t *v) {
    while (busHang && !quit) usleep(1000);
    usleep(1000);
    if (!(pinReset[1] & 2)) return -1;                 // in reset nothing answers
    if (faultNow && r == 0xe010) {*v = 1u << 17; return 0;}
    return fakeRead(nullptr, a, r, v);
}
int gts8_amp_write(uint8_t a, uint32_t r, uint32_t v) {usleep(900); return pinReset[1] & 2 ? fakeWrite(nullptr, a, r, v) : -1;}
}
#include "Gts8AmpTone.host.cpp"   // ../Gts8AmpTone.cpp without its barrier instruction (scripts/check-gts8-tone.py)

int main(int, char **argv) {
    const char *mode = argv[1];
    auto is = [&](const char *m) {return !strcmp(mode, m);};
    noTimer = is("no-timer");
    pinReset[0] = 1; for (int i = 0; i < 4; ++i) pinTdm[i * 1024] = 1;
    uint64_t high = 0, longest = 0;
    unsigned ups = 0, order = 0;
    std::atomic<unsigned> heard{0};
    std::thread world([&] {                            // the pin, the chips' reset, the timer interrupt
        bool was = false;
        while (!quit) {
            uint32_t io = pinReset[1];
            const bool now = (pinReset[0] & 512) && (io & 2);
            // Only the input bit follows; a write of the controller in between is kept, as the real register keeps it.
            if (!__atomic_compare_exchange_n(&pinReset[1], &io, (io & 2u) | (now ? 1u : 0u), false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) continue;
            if (now && !was) {fakeReset(); high = nowNs(); ++ups;}
            if (was && !now && nowNs() - high > longest) longest = nowNs() - high;
            was = now;
            if (timerArmed && !noTimer && nowNs() >= timerAt) {timerArmed = false; timerFunc(nullptr, nullptr);}
            usleep(20);
        }
    });
    CHECK(gts8_tone_start() == 0);
    unsigned tones = 0, toneFrames = 0;
    const uint64_t begin = nowNs();
    while (!gts8_tone_state() && nowNs() - begin < 40000000000ull) {   // the PCM loop
        unsigned slot; uint32_t first;
        if (!(pcmHang && tones)) {
            gts8_tone_next(480, &slot, &first);
            if (slot < 4) {
                if (!first) {++tones; order = order << 4 | slot; toneFrames = 0;}
                toneFrames += 480;
                CHECK(fakeOn(slot) || is("pcm-abort"));
                heard |= 1u << slot;
                if ((is("bus-hang") || is("no-timer")) && first > 4800) busHang = true;
                if (is("pcm-hang") && first > 4800) pcmHang = true;
                if (is("fault") && first > 4800) faultNow = true;
                if (is("hot") && first > 4800) gts8_ap_therm_x10 = 501;
                if (is("pcm-abort") && first > 4800) gts8_tone_abort("test");
            }
        }
        usleep(9900);
        if (busHang && !(pinReset[1] & 2)) busHang = false;   // only once the cutoff has acted
    }
    usleep(20000);
    printf("%s: state %d, tones %u order %x, reset high %u times, at most %llu ms\n", mode, gts8_tone_state(), tones, order, ups, (unsigned long long)(longest / 1000000));
    CHECK(gts8_tone_state() == (is("ok") ? 1 : -1));
    CHECK((pinReset[0] & 512) && !(pinReset[1] & 3));      // driven low
    for (int i = 0; i < 4; ++i) CHECK(pinTdm[i * 1024] == 1);
    if (is("ok")) CHECK(tones == 4 && order == 0x1302 && toneFrames == 14400 && ups == 4 && longest < 1000000000ull && heard == 0xf);
    else CHECK(tones == 1 && ups == 1 && heard == 2);      // the first speaker only, and never again
    if (is("bus-hang") || is("pcm-hang")) CHECK(gCut == 1 && longest >= 950000000ull && longest < 1040000000ull);
    if (is("no-timer")) CHECK(gCut == 2 && longest >= 1000000000ull && longest < 1090000000ull);
    if (is("fault") || is("hot") || is("pcm-abort")) CHECK(longest < 600000000ull);
    quit = true;
    world.join();
    printf("PASS %s\n", mode);
    fflush(stdout);
    _exit(0);
}
