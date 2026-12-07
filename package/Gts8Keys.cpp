// SPDX-License-Identifier: BSD-2-Clause-Patent
// Galaxy Tab S8 (SM-X700) hardware buttons on macOS: volume up/down as the HID consumer Volume Increment/Decrement keys, and the power
// key's short press as "screen off" (the panel backlight dark, Gts8Backlight.cpp), optionally locking the screen first.
//
// Where the buttons are (vendor tree gts8wifi-rev8.dts):
//   * volume up: gpio_keys/vol_up, linux,code 0x73, gpios = PM8350 (SPMI SID 1) GPIO 6, active low, pulled up (key_vol_up_default:
//     bias-pull-up, input-enable). PMIC GPIO n is peripheral 0x88 + (n - 1), so GPIO 6 is 0x8d; its input level is RT_STS (0x10) bit 0
//     (pinctrl-spmi-gpio pmic_gpio_get).
//   * volume down and power: PMK8350 (SID 0) pon_hlos@1300, resin (linux,code 0x72) and pwrkey (0x74), "qcom,pmk8350-*": the PON gen3
//     layout, where PON_RT_STS (0x10) bit 7 is KPDPWR_N_SET (power) and bit 6 RESIN_N_SET (volume down), set while pressed
//     (pm8941-pwrkey.c PON_GEN3_KPDPWR_N_SET / PON_GEN3_RESIN_N_SET). Bits 0 and 1 are the older PMICs' layout (v139: the power key
//     never moved bit 0; RT_STS read 0x10 at idle). gts8-keys-pwr=<bit> and gts8-keys-resin=<bit> override the two bits.
//     v140 read 0x90 for the power key and 0x50 for volume down.
// The registers are only read, through the SPMI arbiter v7's observer channel (as Gts8BluetoothProbe.cpp reads the rails), every 20 ms
// on this file's thread; a state counts after two equal reads. Nothing is written to a PMIC.
//
// The keys reach macOS through the buttons HID device (NativeHidInput's buttons-only mode, started by HidInputProbe27.cpp), whose
// report 2 is the consumer page (bit 2 Volume Increment, bit 3 Volume Decrement) and report 1 a boot keyboard.
// The power key never sends HID Power or asks for system sleep (this port cannot wake from it): a short press (< 1.5 s) darkens the
// panel and sends Control-Command-Q (Lock Screen; gts8-keys-lock=0 turns that off). When the screen is already dark or asleep for any
// reason it only wakes: the panel lights and Left Shift tells macOS the user is there. A long press does nothing.
//
// Boot arguments: gts8-keys=0 turns all of this off (no thread, no HID device); gts8-keys-lock=0 only darkens on the short press (the
// lock shortcut is on by default since the account has a known password and no auto-login). Log lines start with "gts8-keys:".
#include <IOKit/IOLib.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include "Gts8Spmi.h"

extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern "C" bool gts8_backlight_power_key(void);
extern "C" void gts8_backlight_input(void);
extern "C" bool gts8_backlight_asleep(void);
extern "C" void gts8_backlight_ignore_input_ms(unsigned ms);
// [0] stage (1 mapped, 2 polling; negative: the failed step), [1] PON RT_STS at start, [2] GPIO 6 RT_STS at start, [3] reads that failed,
// [4] volume up presses, [5] volume down presses, [6] power short presses, [7] power long presses, [8] PON APID, [9] GPIO 6 APID.
extern "C" {volatile int32_t gts8_keys_stats[10];}

namespace {
constexpr uint64_t kSpmiCore = 0x0c400000, kSpmiObs = 0x0c440000;
constexpr uint8_t kPonSid = 0, kPonPeriph = 0x13, kGpioSid = 1, kGpioPeriph = 0x8d, kRtSts = 0x10;
unsigned gPowerBit = 7, gResinBit = 6;
constexpr uint32_t kPollMs = 20, kLongPressMs = 1500;
// The consumer report's bits (NativeHidInput report 2).
constexpr uint32_t kVolumeUp = 1u << 2, kVolumeDown = 1u << 3;
// A keyboard report through the sink: bit 31, modifiers in 15:8, one key in 23:16. Left Control (bit 0) + Left GUI (bit 3), Q (0x14).
constexpr uint32_t kKeyboard = 1u << 31, kLockModifiers = 0x09, kShift = 0x02, kKeyQ = 0x14;

vm_offset_t gCore, gObs;
void (*volatile gSink)(void *, uint32_t);
void *volatile gSinkContext;
IOLock *gSinkLock;

uint32_t rd(vm_offset_t base, uint32_t off) {return *reinterpret_cast<volatile uint32_t *>(base + off);}
void wr(vm_offset_t base, uint32_t off, uint32_t value) {
    *reinterpret_cast<volatile uint32_t *>(base + off) = value;
    __asm__ volatile("dsb sy" ::: "memory");
}
// SPMI arbiter v7 (spmi-pmic-arb.c): the APID map at core 0x2000 + 4n, PPID in bits 19:8; observer channel at 0x20 * apid, command
// 0x00 (opcode 1 EXT_READL << 27, register << 4, one byte), STATUS 0x08 (bit 0 done, bits 3:1 errors), RDATA0 0x18.
int apidFor(uint8_t sid, uint8_t periph) {
    const uint32_t count = rd(gCore, 4) & 0x7ff;
    for (uint32_t apid = 0; apid < count && 0x2000 + 4 * apid < 0x3000; ++apid)
        if (((rd(gCore, 0x2000 + 4 * apid) >> 8) & 0xfff) == ((uint32_t(sid) << 8) | periph)) return int(apid);
    return -1;
}
int readByte(int apid, uint8_t reg) {
    const Gts8SpmiGuard guard;
    const vm_offset_t ch = gObs + 0x20u * unsigned(apid);
    wr(ch, 0x00, (1u << 27) | (uint32_t(reg) << 4));
    uint32_t st = 0;
    for (unsigned i = 0; i < 200; ++i) {
        st = rd(ch, 0x08);
        if (st & 1u) break;
        IODelay(1);
    }
    if (!(st & 1u) || (st & 0xeu)) {gts8_keys_stats[3] = gts8_keys_stats[3] + 1; return -1;}
    return int(rd(ch, 0x18) & 0xff);
}
void send(uint32_t mask) {
    IOLockLock(gSinkLock);
    void (*sink)(void *, uint32_t) = gSink;
    void *context = gSinkContext;
    if (sink) sink(context, mask);
    IOLockUnlock(gSinkLock);
    if (!sink) IOLog("gts8-keys: no HID device for report %08x (buttons device not started)\n", mask);
}
uint64_t ms() {uint64_t ns = 0; absolutetime_to_nanoseconds(mach_absolute_time(), &ns); return ns / NSEC_PER_MSEC;}

bool gLock;   // gts8-keys-lock (default 1)
// Left Shift down and up: a key press macOS takes as user activity, so it wakes its display, and that types nothing.
void sendActivity() {
    send(kKeyboard | kShift << 8);
    IOSleep(30);
    send(kKeyboard);
}
// The display on macOS's side is woken with the panel: the key again every 1.5 s while the screen is still asleep, three times at most.
unsigned gWakeTries;
uint64_t gWakeNext;
void wakeMacos() {gWakeTries = 3; gWakeNext = 0;}

void keysThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "gts8-keys");
    gCore = ml_io_map(kSpmiCore, 0x3000);
    gObs = ml_io_map(kSpmiObs, 0x8000);
    if (!gCore || !gObs) {gts8_keys_stats[0] = -1; IOLog("gts8-keys: SPMI arbiter not mapped, no buttons\n"); thread_terminate(current_thread()); return;}
    const uint32_t version = rd(gCore, 0);
    const int pon = version >= 0x70000000u ? apidFor(kPonSid, kPonPeriph) : -1, gpio = version >= 0x70000000u ? apidFor(kGpioSid, kGpioPeriph) : -1;
    IOLog("gts8-keys: PON decoding: power = pon_hlos RT_STS bit %u, volume down = bit %u\n", gPowerBit, gResinBit);
    gts8_keys_stats[8] = pon; gts8_keys_stats[9] = gpio;
    const int ponStart = pon >= 0 ? readByte(pon, kRtSts) : -1, gpioStart = gpio >= 0 ? readByte(gpio, kRtSts) : -1;
    // The GPIO's mode and pull, for the log: MODE_CTL 0x40 (bits 5:4 = 0 input), DIG_PULL_CTL 0x42, EN_CTL 0x46 (bit 7).
    const int gpioMode = gpio >= 0 ? readByte(gpio, 0x40) : -1, gpioPull = gpio >= 0 ? readByte(gpio, 0x42) : -1, gpioEn = gpio >= 0 ? readByte(gpio, 0x46) : -1;
    gts8_keys_stats[1] = ponStart; gts8_keys_stats[2] = gpioStart;
    IOLog("gts8-keys: SPMI v%08x, PON (SID 0 0x13) apid %d RT_STS %02x, PM8350 GPIO 6 (SID 1 0x8d) apid %d RT_STS %02x mode %02x pull %02x en %02x; "
          "power short press %s%s\n", version, pon, ponStart & 0xff, gpio, gpioStart & 0xff, gpioMode & 0xff, gpioPull & 0xff, gpioEn & 0xff,
          gLock ? "locks the screen (Control-Command-Q), then " : "", "darkens the panel (again: lights it)");
    if (pon < 0 && gpio < 0) {gts8_keys_stats[0] = -2; IOLog("gts8-keys: no PON and no GPIO 6 peripheral, no buttons\n"); thread_terminate(current_thread()); return;}
    gts8_keys_stats[0] = 2;
    // Debounced state: bit 0 power, bit 1 volume down, bit 2 volume up.
    // The first debounced state is the baseline: a key that reads pressed at start is not reported until it has been released once
    // (a misread bit must not hold a key down). A volume key held 10 s is released and ignored until it lets go.
    uint32_t stable = 0, last = 0xff, ignored = 0;
    bool baseline = false;
    uint64_t powerDownAt = 0, volumeDownAt = 0;
    bool longLogged = false;
    for (;;) {
        IOSleep(kPollMs);
        if (gWakeTries && ms() >= gWakeNext) {
            // The first one always goes out; the next only while the screen is still asleep.
            if (gWakeTries == 3 || gts8_backlight_asleep()) {
                sendActivity();
                IOLog("gts8-keys: wake: Left Shift sent (try %u), screen %s\n", 4 - gWakeTries, gts8_backlight_asleep() ? "still asleep" : "on");
                --gWakeTries;
                gWakeNext = ms() + 1500;
            } else gWakeTries = 0;
        }
        const int p = pon >= 0 ? readByte(pon, kRtSts) : 0, g = gpio >= 0 ? readByte(gpio, kRtSts) : 1;
        if (p < 0 || g < 0) continue;
        // A byte that cannot be these registers (PON bits 0-3 and 5, a GPIO level above 1) is a misread: counted, not used.
        if ((p & 0x2f & ~(1 << gPowerBit | 1 << gResinBit)) || (g & 0xfe)) {
            gts8_keys_stats[3] = gts8_keys_stats[3] + 1;
            static unsigned lines;
            if (lines < 20) {++lines; IOLog("gts8-keys: misread skipped: PON %02x GPIO6 %02x (%d in all)\n", p, g, gts8_keys_stats[3]);}
            continue;
        }
        const uint32_t now = ((p >> gPowerBit) & 1 ? 1u : 0u) | ((p >> gResinBit) & 1 ? 2u : 0u) | (g & 1 ? 0u : 4u);
        if (now != last) {last = now; continue;}           // two equal reads
        if (!baseline) {
            baseline = true;
            stable = now;
            ignored = now;
            if (now) IOLog("gts8-keys: keys %x read pressed at start: ignored until released\n", now);
            continue;
        }
        if (ignored & ~now) {ignored &= now;}              // released: reported again from now on
        if ((stable & 6) && !(ignored & 6) && ms() - volumeDownAt >= 10000) {
            ignored |= stable & 6;
            IOLog("gts8-keys: volume key held 10 s: released and ignored until it lets go\n");
            send(0);
        }
        const uint32_t reported = now & ~ignored;
        if (reported == (stable & ~ignored)) {
            if ((stable & 1) && !longLogged && ms() - powerDownAt >= kLongPressMs) {
                longLogged = true;
                gts8_keys_stats[7] = gts8_keys_stats[7] + 1;
                IOLog("gts8-keys: power held %u ms: long press, nothing done\n", kLongPressMs);
            }
            continue;
        }
        const uint32_t changed = (now ^ stable) & ~ignored;
        stable = now;
        if (!changed) continue;
        if (changed & stable & 6) volumeDownAt = ms();
        if (changed & 6) {
            const uint32_t held = stable & ~ignored;
            const uint32_t mask = (held & 4 ? kVolumeUp : 0) | (held & 2 ? kVolumeDown : 0);
            if ((changed & 4) && (stable & 4)) gts8_keys_stats[4] = gts8_keys_stats[4] + 1;
            if ((changed & 2) && (stable & 2)) gts8_keys_stats[5] = gts8_keys_stats[5] + 1;
            IOLog("gts8-keys: volume %s %s (PON %02x GPIO6 %02x)\n", (changed & 4) ? "up" : "down", ((changed & 4) ? (stable & 4) : (stable & 2)) ? "pressed" : "released",
                  p & 0xff, g & 0xff);
            const bool asleep = gts8_backlight_asleep();
            send(mask);
            gts8_backlight_input();
            if (asleep && held) wakeMacos();
        }
        if (changed & 1) {
            if (stable & 1) {powerDownAt = ms(); longLogged = false; IOLog("gts8-keys: power pressed (PON %02x)\n", p & 0xff); continue;}
            const uint64_t held = ms() - powerDownAt;
            if (held >= kLongPressMs) {IOLog("gts8-keys: power released after %llu ms (long press, nothing done)\n", (unsigned long long)held); continue;}
            gts8_keys_stats[6] = gts8_keys_stats[6] + 1;
            const bool darkened = gts8_backlight_power_key();
            // Our own lock shortcut is not the user's input.
            if (darkened) {gts8_backlight_ignore_input_ms(1500); gWakeTries = 0;}
            else wakeMacos();
            if (darkened && gLock) {
                send(kKeyboard | kLockModifiers << 8 | kKeyQ << 16);
                IOSleep(60);
                send(kKeyboard);
            }
            IOLog("gts8-keys: power short press (%llu ms): panel %s%s\n", (unsigned long long)held, darkened ? "dark" : "lit again",
                  darkened && gLock ? ", Control-Command-Q sent (lock screen)" : "");
        }
    }
}
}  // namespace

// NativeHidInput (buttons-only device) hands over its report entry here when it starts, and nullptr when it stops.
extern "C" void native_buttons_set_sink(void (*sink)(void *, uint32_t), void *context) {
    if (!gSinkLock) gSinkLock = IOLockAlloc();
    if (!gSinkLock) return;
    IOLockLock(gSinkLock);
    gSink = sink;
    gSinkContext = context;
    IOLockUnlock(gSinkLock);
    IOLog("gts8-keys: HID report sink %s\n", sink ? "attached" : "detached");
}

// Called once from gts8_backlight_start (the late display probe).
extern "C" void gts8_keys_start(void) {
    static bool started;
    if (started) return;
    started = true;
    unsigned enabled = 1, lock = 1;
    PE_parse_boot_argn("gts8-keys", &enabled, sizeof enabled);
    if (!enabled) {IOLog("gts8-keys: off (gts8-keys=0)\n"); return;}
    PE_parse_boot_argn("gts8-keys-lock", &lock, sizeof lock);
    PE_parse_boot_argn("gts8-keys-pwr", &gPowerBit, sizeof gPowerBit);
    PE_parse_boot_argn("gts8-keys-resin", &gResinBit, sizeof gResinBit);
    if (gPowerBit > 7) gPowerBit = 7;
    if (gResinBit > 7) gResinBit = 6;
    gLock = lock != 0;
    if (!gSinkLock) gSinkLock = IOLockAlloc();
    thread_t thread = THREAD_NULL;
    if (kernel_thread_start(keysThread, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
    else IOLog("gts8-keys: no thread\n");
}
