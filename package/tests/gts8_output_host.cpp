// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of the speaker output (gts8-aud bit 256) on threads: the real Gts8AudioGraph.cpp and Gts8SpeakerAmps.cpp with a simulated DSP that takes
// periods at 10 ms, simulated amplifiers and pins, and a player that writes a ring as macOS's audio server does. argv[1]: play (start, sound, stop,
// idle, start again), pcm-stall (the DSP stops returning), bus-hang, timer-dead, fault, hot, late (a player 60 ms late now and then),
// silent (not the output: the silent PCM run of bit 64, which shares the code).
#include <atomic>
#include <chrono>
#include <cmath>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>
#include <stdio.h>
#include <unistd.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include "gts8_fake_amps.h"
#include "../Gts8Adsp.h"
#include "../Gts8AmpTone.h"
extern "C" {
#include "../Gts8AudioReach.h"
#include "../ShengGpr.h"
}
#include "../Gts8SpeakerDsp.h"
#include "../Gts8Speakers.h"

using Clock = std::chrono::steady_clock;
static const Clock::time_point t0 = Clock::now();
static uint64_t ns() {return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0).count() + 1;}
static uint64_t ms() {return ns() / 1000000;}
static const char *mode = "";
static bool is(const char *m) {return !strcmp(mode, m);}

// ---- pins, SMMU, buffer, timer ----
static volatile uint32_t pinReset[1024], pinTdm[4096];
static std::vector<uint32_t> smmu(0xd0000 / 4);
static std::vector<uint8_t> dram(0xa000);
static std::atomic<bool> timerArmed{false}, timerDead{false}, busHang{false}, dspStall{false}, faultNow{false};
static std::atomic<uint64_t> timerAt{0};
static void (*timerFunc)(void *, void *);
struct IOLock {std::mutex m; std::condition_variable_any c;};
struct timer_call {int unused;};
static struct timer_call theTimer;
IODeviceMemory *IODeviceMemory::withRange(uint64_t at, uint64_t size) {CHECK(at == 0xd0000000 && size == dram.size()); static IODeviceMemory m; return &m;}
IOMemoryMap *IODeviceMemory::map(unsigned) {static IOMemoryMap m; return &m;}
uint64_t IOMemoryMap::getVirtualAddress() {return (uint64_t)dram.data();}
extern "C" {
volatile int gts8_ap_therm_x10 = 480;
vm_offset_t ml_io_map(vm_offset_t at, vm_size_t) {
    return (vm_offset_t)(at == 0x0f100000 + 18 * 0x1000 ? (void *)pinReset : at == 0x0f100000 + 126 * 0x1000 ? (void *)pinTdm : at == 0x15000000 ? (void *)smmu.data() : nullptr);
}
int pmap_valid_address(uint64_t) {return 0;}
bool PE_parse_boot_argn(const char *n, void *v, int) {if (strcmp(n, "gts8-rotate")) return false; *(unsigned *)v = 1; return true;}
void gts8_audio_announce(const char *) {}
void thread_set_thread_name(thread_t, const char *) {}
void thread_deallocate(thread_t) {}
thread_t current_thread(void) {return nullptr;}
kern_return_t kernel_thread_start(void (*f)(void *, wait_result_t), void *c, thread_t *) {std::thread(f, c, 0).detach(); return 0;}
void IOSleep(unsigned n) {std::this_thread::sleep_for(std::chrono::milliseconds(n));}
void IODelay(unsigned us) {std::this_thread::sleep_for(std::chrono::microseconds(us + 300));}
void *IOMallocData(size_t n) {return calloc(1, n);}
IOLock *IOLockAlloc(void) {return new IOLock;}
void IOLockLock(IOLock *l) {l->m.lock();}
void IOLockUnlock(IOLock *l) {l->m.unlock();}
void IOLockWakeup(IOLock *l, void *, bool) {l->c.notify_all();}
int IOLockSleep(IOLock *l, void *, int) {l->c.wait(l->m); return THREAD_AWAKENED;}
int IOLockSleepDeadline(IOLock *l, void *, uint64_t d, int) {
    return l->c.wait_until(l->m, t0 + std::chrono::nanoseconds(d)) == std::cv_status::timeout ? THREAD_TIMED_OUT : THREAD_AWAKENED;
}
uint64_t mach_absolute_time(void) {return ns();}
void absolutetime_to_nanoseconds(uint64_t a, uint64_t *n) {*n = a;}
void nanoseconds_to_absolutetime(uint64_t n, uint64_t *a) {*a = n;}
void clock_interval_to_deadline(uint32_t n, uint32_t scale, uint64_t *d) {*d = ns() + (uint64_t)n * scale;}
struct timer_call *timer_call_alloc(void (*f)(void *, void *), void *) {timerFunc = f; return &theTimer;}
int timer_call_enter(struct timer_call *, uint64_t d, uint32_t) {timerAt = d; timerArmed = true; return 0;}
int timer_call_cancel(struct timer_call *) {timerArmed = false; return 1;}
int gts8_amp_read(uint8_t a, uint32_t r, uint32_t *v) {
    while (busHang) usleep(500);
    usleep(280);
    if (!(pinReset[1] & 2)) return -1;
    if (faultNow && r == 0xe010 && a == 0x32) {*v = 1u << 17; return 0;}
    return fakeRead(nullptr, a, r, v);
}
int gts8_amp_write(uint8_t a, uint32_t r, uint32_t v) {usleep(230); return pinReset[1] & 2 ? fakeWrite(nullptr, a, r, v) : -1;}
int gts8_amp_bus_fast(void) {return 0;}
void gts8_amp_bus_yield(int) {}
// the speaker test is not part of this
int gts8_tone_cool(int *) {return 0;}
int gts8_tone_start(void) {return -1;}
int gts8_tone_state(void) {return 0;}
void gts8_tone_next(uint32_t, unsigned *, uint32_t *) {}
void gts8_tone_abort(const char *) {}
}
static uint64_t resetHigh, highFor, highs;
static std::atomic<bool> ampsHigh{false};
static void world() {
    bool was = false;
    for (;;) {
        const bool now = (pinReset[0] & 512) && (pinReset[1] & 2);
        pinReset[1] = now ? (pinReset[1] | 1) : (pinReset[1] & ~1u);
        if (now && !was) {fakeReset(); resetHigh = ns(); ++highs; ampsHigh = true;}
        if (was && !now) {highFor = ns() - resetHigh; ampsHigh = false;}
        was = now;
        if (timerArmed && !timerDead && ns() >= timerAt) {timerArmed = false; timerFunc(nullptr, nullptr);}
        usleep(20);
    }
}

// ---- the DSP ----
struct Gts8AdspChannel {int unused;};
static Gts8AdspChannel channel;
static Gts8AdspClient client;
static std::mutex dspLock;
struct Work {uint64_t address; uint32_t token, handle;};
static std::deque<std::vector<uint8_t>> commands;
static std::deque<Work> writes;
static std::vector<int16_t> played;                   // all four channels, as the TDM carried them
static std::atomic<bool> clockOn{false}, deviceOn{false}, streamOn{false};
static std::atomic<unsigned> starved{0};
static uint32_t le(const uint8_t *p) {return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;}
static void answer(uint32_t opcode, uint32_t token, const uint32_t *words, uint32_t n) {
    uint8_t b[512];
    GprPacket p = {};
    p.dst_domain = GPR_DOMAIN_APPS; p.src_domain = GPR_DOMAIN_ADSP; p.src_port = 1; p.dst_port = 0x2001; p.token = token; p.opcode = opcode;
    client.receive(nullptr, b, gpr_encode(b, sizeof b, &p, words, n * 4));
}
extern "C" {
Gts8AdspChannel *gts8_adsp_channel(const char *, uint32_t, uint32_t, int, const Gts8AdspClient *c, void *) {client = *c; return &channel;}
int gts8_adsp_alive(void) {return 1;}
int gts8_adsp_send(Gts8AdspChannel *, const void *d, uint32_t n) {
    std::lock_guard<std::mutex> g(dspLock);
    const uint8_t *p = (const uint8_t *)d;
    if (le(p + 20) == AR_OP_WRITE) {CHECK(writes.size() < 8); writes.push_back({le(p + 24) | (uint64_t)le(p + 28) << 32, le(p + 16), le(p + 32)});}
    else commands.emplace_back(p, p + n);
    return 0;
}
}
static void dsp() {
    uint64_t next = 0;
    std::deque<Work> held;                             // taken into the DSP's own queue, two periods deep
    for (;;) {
        std::vector<uint8_t> c;
        {std::lock_guard<std::mutex> g(dspLock); if (!commands.empty()) {c = commands.front(); commands.pop_front();}}
        if (!c.empty()) {
            const uint32_t op = le(c.data() + 20), token = le(c.data() + 16);
            usleep(3000);
            if (op == GPR_OP_APM_GET_SPF_STATE) {const uint32_t w[1] = {1}; answer(GPR_OP_APM_SPF_STATE, token, w, 1);}
            else if (op == AR_OP_MEM_MAP) {const uint32_t w[1] = {0x77}; answer(AR_OP_MEM_MAP_DONE, token, w, 1);}
            else if (op == AR_OP_PRM_REQUEST || op == AR_OP_PRM_RELEASE) {
                clockOn = op == AR_OP_PRM_REQUEST;
                const uint32_t w[2] = {op, 0}; answer(op == AR_OP_PRM_REQUEST ? AR_OP_PRM_REQUEST_DONE : AR_OP_PRM_RELEASE_DONE, token, w, 2);
            } else {
                const uint32_t sg = c.size() >= 64 ? le(c.data() + 24 + 16 + 16 + 4) : 0;
                if (op == AR_OP_GRAPH_START) {CHECK(clockOn); (sg == AR_SG_PLAY ? streamOn : deviceOn) = true; next = 0;}
                if (op == AR_OP_GRAPH_STOP) {CHECK(!ampsHigh); (sg == AR_SG_PLAY ? streamOn : deviceOn) = false;}   // the amplifiers are off first
                const uint32_t w[2] = {op, 0}; answer(GPR_OP_BASIC_RESULT, token, w, 2);
            }
        }
        if (deviceOn && streamOn && !dspStall) {
            auto take = [&] {
                Work w; {std::lock_guard<std::mutex> g(dspLock); if (writes.empty()) return false; w = writes.front(); writes.pop_front();}
                const uint64_t at = w.address - 0x1d0000000ull;
                CHECK(at >= 4096 && at + 3840 <= 4096 + 8 * 4096 && w.handle == 0x77);
                const int16_t *s = (const int16_t *)(dram.data() + at);
                CHECK(spk_within_cap(s, 480));
                played.insert(played.end(), s, s + 480 * 4);
                const uint32_t done[8] = {(uint32_t)w.address, (uint32_t)(w.address >> 32), w.handle, 0};
                held.push_back(w);
                answer(AR_OP_WRITE_DONE, w.token, done, 8);
                return true;
            };
            while (held.size() < 2 && take()) {}
            if (!next && !held.empty()) next = ns() + 10000000;
            if (next && ns() >= next) {next += 10000000; if (held.empty()) ++starved; else held.pop_front();}
        } else if (!streamOn) {held.clear(); std::lock_guard<std::mutex> g(dspLock); writes.clear();}
        usleep(100);
    }
}

// ---- the player: macOS's audio server ----
extern "C" void gts8_graph_start(bool pcm, bool tone, bool out);
extern "C" volatile int32_t gts8_graph_stats[5];
static std::atomic<bool> published{false};
extern "C" void gts8_spk_publish(void) {published = true;}
static std::atomic<uint64_t> stampAt{0}, stampLoop{0}, stamps{0};
static std::vector<uint64_t> stampTimes;
static void stamp(void *, int wrap, uint64_t when) {if (wrap) ++stampLoop; else stampLoop = 0; stampAt = when; ++stamps; stampTimes.push_back(when);}
// Plays a 1 kHz sine on the left side for duration ms in 512-frame cycles, 100 ms ahead. The sound's frames, for the check.
static void play(uint64_t duration) {
    CHECK(gts8_spk_start(stamp, nullptr) == 0);
    const uint64_t began = stampAt, end = ms() + duration;
    uint64_t frame = 4800 + 512;
    unsigned cycle = 0;
    while (ms() < end) {
        // frame may be written until the ring's read position is 4800 frames before it
        const uint64_t due = began + (frame - 4800 - 512) * 1000000000ull / 48000;
        while (ns() < due) usleep(200);
        if (is("late") && ++cycle % 40 == 0) usleep(60000);
        int32_t *ring = gts8_spk_ring();
        for (unsigned i = 0; i < 512; ++i) {
            const uint64_t f = (frame + i) % SPK_RING;
            ring[2 * f] = (int32_t)(8000000 * sin(2 * M_PI * (double)(frame + i) / 48));
            ring[2 * f + 1] = 0;
        }
        frame += 512;
    }
    gts8_spk_stop();
}
// Samples in which the left side (slots 0 and 1 with gts8-rotate=1) is not the sine it should be, once it has begun.
static unsigned broken(size_t from, size_t to, size_t *length) {
    unsigned bad = 0; size_t begin = 0, last = 0;
    for (size_t i = from; i + 4 <= to; i += 4) {CHECK(!played[i + 2] && !played[i + 3] && played[i] == played[i + 1]); if (abs(played[i + 1]) > 100) {if (!begin) begin = i; last = i;}}
    for (size_t i = begin + 4 * 4800; i + 4 * 48 < last; i += 4) if (abs(played[i + 1] - played[i + 1 + 4 * 48]) > 60) ++bad;   // one period later it is the same
    *length = begin ? (last - begin) / 4 : 0;
    return bad;
}

int main(int, char **argv) {
    mode = argv[1];
    setvbuf(stdout, nullptr, _IONBF, 0);
    fakeMany = 1;
    pinReset[0] = 1; for (int i = 0; i < 4; ++i) pinTdm[i * 1024] = 1;
    // the apps SMMU as the storage driver leaves it: 128 stream matches, 75 banks, the last one the bypass bank
    smmu[0x20 / 4] = 1u << 30 | 128; smmu[0x24 / 4] = 6u << 28 | 75; smmu[0x28 / 4] = 1u << 12 | 5u << 8 | 5u << 4 | 5; smmu[(0x1000 + 4 * 74) / 4] = 0x10000; smmu[(0x1800 + 4 * 74) / 4] = 1;
    played.reserve(48000 * 4 * 60);
    std::thread(world).detach();
    std::thread(dsp).detach();
    if (is("silent")) {
        gts8_graph_start(true, false, false);
        client.state(nullptr, 1);
        for (int i = 0; i < 1200 && gts8_graph_stats[0] != 9 && gts8_graph_stats[0] >= 0; ++i) usleep(10000);
        CHECK(gts8_graph_stats[0] == 9 && !highs && played.size() == 500 * 480 * 4 && !clockOn && !deviceOn && !streamOn);
        for (int16_t v : played) CHECK(!v);
        printf("PASS silent\n");
        _exit(0);
    }
    gts8_graph_start(true, false, true);
    client.state(nullptr, 1);
    for (int i = 0; i < 500 && !published; ++i) usleep(10000);
    CHECK(published && !ampsHigh && !clockOn && !deviceOn && !highs);      // published, and nothing runs
    gts8_spk_volume(SPK_VOLUME_MAX);
    const uint64_t asked = ms();
    size_t length = 0;
    if (is("play") || is("late")) {
        play(4000);
        const uint64_t stopped = ms();
        CHECK(highs == 1 && fakeAudible == 0xf && ampsHigh);
        printf("first sound %llu ms after the start\n", (unsigned long long)(stampTimes[0] / 1000000 - asked));
        unsigned bad = broken(0, played.size(), &length);
        printf("%zu frames of sound, %u samples out of line, DSP starved %u times\n", length, bad, starved.load());
        CHECK(length > 48000 * 3.5 && !starved && !bad);
        for (size_t i = 1; i < stampTimes.size(); ++i) {const double d = (double)(stampTimes[i] - stampTimes[i - 1]) / 1e6; CHECK(fabs(d - 500) < 3);}   // ring 500 ms
        CHECK(stampTimes.size() >= 7);
        // started again before the idle time: the amplifiers stayed on and the sound begins at once
        usleep(300000);                                                  // what the DSP still holds of the first sound
        const size_t mark = played.size(); stampTimes.clear();
        const uint64_t again = ms();
        play(1500);
        CHECK(stampTimes[0] / 1000000 - again < 100 && highs == 1);
        bad = broken(mark, played.size(), &length);
        CHECK(!bad && length > 48000 * 1.2);
        (void)stopped;
        // idle: after 8 s the reset is low, then the graphs and the clock stop
        const uint64_t idle = ms();
        while (ampsHigh && ms() - idle < 12000) usleep(10000);
        CHECK(!ampsHigh && ms() - idle > 7500 && ms() - idle < 10000);
        usleep(700000);
        CHECK(!clockOn && !deviceOn && !streamOn && !timerArmed && gts8_spk_amps_state() == Gts8AmpsOff && !(pinReset[1] & 3));
        for (int i = 0; i < 4; ++i) CHECK(pinTdm[i * 1024] == 1);
        if (is("play")) {stampTimes.clear(); play(1500); CHECK(highs == 2 && fakeAudible == 0xf);}   // and from cold
    } else {
        std::thread t([] {play(3000);});
        while (gts8_spk_amps_state() != Gts8AmpsOn && ms() - asked < 4000) usleep(1000);
        CHECK(gts8_spk_amps_state() == Gts8AmpsOn);
        usleep(1000000);
        const uint64_t at = ns();
        if (is("pcm-stall")) dspStall = true;
        if (is("bus-hang")) busHang = true;
        if (is("timer-dead")) timerDead = true;
        if (is("fault")) faultNow = true;
        if (is("hot")) gts8_ap_therm_x10 = 551;
        while (ampsHigh && ns() - at < 3000000000ull) usleep(500);
        const uint64_t took = (ns() - at) / 1000000;
        printf("reset low %llu ms after it went wrong\n", (unsigned long long)took);
        CHECK(!ampsHigh && took < (is("pcm-stall") ? 420u : is("bus-hang") ? 620u : is("timer-dead") ? 700u : is("fault") ? 150u : 200u));
        busHang = false;
        t.join();                                                        // the player is not held up
        usleep(is("pcm-stall") ? 1500000 : 300000);
        const int s = gts8_spk_amps_state();
        if (is("fault")) {CHECK(s == Gts8AmpsFault); usleep(2500000); CHECK(highs == 1);}    // final
        if (is("hot")) {CHECK(s == Gts8AmpsHot && highs == 1); gts8_ap_therm_x10 = 525; usleep(2000000); CHECK(highs == 2);}
        if (is("pcm-stall")) {                                             // the path is given up, and macOS still gets its time stamps
            dspStall = false; CHECK(!ampsHigh); const uint64_t n = stamps; play(1600); CHECK(stamps - n >= 3 && !ampsHigh && highs == 1);
        }
    }
    CHECK(fakeAudible == 0xf);
    printf("PASS %s\n", mode);
    fflush(stdout);
    _exit(0);
}
