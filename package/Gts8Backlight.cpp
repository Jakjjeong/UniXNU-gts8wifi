// SPDX-License-Identifier: BSD-2-Clause-Patent
// Galaxy Tab S8 (SM-X700) panel brightness on macOS: DCS 0x51 to the NT36523 over DSI, a default level at boot, and an
// AppleARMBacklight-conforming service for CoreBrightness (the slider and the brightness keys), plus sysctl kern.gts8_bright.
//
// How the brightness works on this tablet (vendor tree gts8wifi-rev8.dts, the stock XBL DisplayDxe):
//   * The panel node GTS8_NT36523_TL109BVMS2 (and its second source PPA957DB1) declares qcom,mdss-dsi-bl-pmic-control-type
//     "bl_ctrl_dcs", bl-min-level 4, bl-max-level 0x100, samsung,brightness_tx_cmds = [39 01 00 00 00 00 03 51 00 00]: a DCS long
//     write of 0x51 with two bytes. samsung,panel-backlight-tft-gpio1 is TLMM GPIO 123, only the backlight's enable line.
//   * The stock XBL's panel sequence for TL109BVMS2 (DisplayDxe.efi) sets 0x53 = 0x2C (BCTRL, DD, BL on), 0x55 = 0 (no CABC) and
//     ends with "39 51 00 FF": the level the panel shows when macOS starts is 0x00FF. The tree's PMIC LPG (pm8350c pwms@eb00) and
//     its lcd_backlight_ctrl pin are referenced by nothing, and the one I2C part the XBL touches (isl98608) is the panel's bias
//     supply, so there is no WLED or backlight IC to program: the panel's own PWM, set by DCS 0x51, is the brightness.
//   * The panel is a split-DSI video-mode panel on DSI0 and DSI1 (qcom,dsi-ctrl-num <0 1>, XBL DSIControllerMapping "00 01",
//     qcom,dsi-ctrl-hw-v2.6 at 0xae94000 and 0xae96000). As the Linux msm driver does for a bonded pair, the same command goes to
//     both links, DSI0 first.
//   * samsung,candela_map_table_revA gives the luminance per level (0 -> 2 cd/m2 ... 246-256 -> 360 cd/m2); it is the nits scale
//     published to CoreBrightness below.
//
// Safety: every level written is clamped to [kFloorLevel, kMaxLevel], and kMaxLevel is 0xFF, the level the XBL itself leaves, so
// this file never makes the panel brighter than the boot loader did, and never writes 0 (dark). If the panel read 0x51 as a
// 12-bit value, every level here would still be at or below the boot level. Nothing is written unless both of the controller's
// registers say it is a live 6G DSI controller in video mode (HW_VERSION major 2, CTRL enable and video bits set).
//
// How a command reaches the panel: the controller's TPG command FIFO in embedded mode (the vendor's
// dsi_ctrl_hw_cmn_kickoff_fifo_command and reset_cmd_fifo), so no DMA buffer and no display SMMU mapping. As msm_dsi_host_xfer_prepare
// does for a video-mode panel, the command engine is switched on in DSI_CTRL for the transfer and the register is restored after.
// The command-DMA-done and video-done interrupts are never unmasked (UniXNU-alioth: an unmasked DSI line with no handler held the
// CPUs); their status bits are polled, and only status bits are written back (write-1-to-clear), with the mask bits as they were.
//
// Boot arguments (none needed; the defaults are the normal setting):
//   gts8-bl=<n>       0 off (no register access at all); 1 (default) default level at boot, the service and the sysctl;
//                     2 registers logged only (no write, no service); 3 the service and the sysctl without any DSI write (dry run).
//   gts8-bright=<p>   the level at boot in percent of the range, 0..100 (default 60); 0 is the floor, never dark.
//   gts8-bl-path=<b>  bit 0 DSI0, bit 1 DSI1 (default 3, both), bit 2 send in low power mode instead of high speed.
//   gts8-bl-sleep=<b> display sleep (default 15, 0 off): the panel goes dark (0x51 = gts8-bl-dark, default 0) on 1 a blank frame held
//                     2 s, 2 CoreBrightness zero nits, 4 the framebuffer's power state 0, and lights again with the picture, positive nits,
//                     power state 1, a touch, a button, or (bit 8) HIDIdleTime going down. The power key (Gts8Keys.cpp) toggles it too.
//   gts8-bl-dark=<n>  the level written while dark, 0..10 (default 0, backlight off).
// Log lines start with "gts8-bright:".
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <libkern/c++/OSCollectionIterator.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSBoolean.h>
#include <sys/proc.h>

// [0] stage (1 mapped, 2 boot level written, 3 service published, 4 published as AppleARMBacklight; negative: the failed step),
// [1] requests taken, [2] level on the panel, [3] packets sent, [4] packets whose DMA-done never came, [5] video-done waits that
// latched, [6] the last packet's time in microseconds, [7] DSI0 HW_VERSION, [8] DSI0 CTRL, [9] DSI0 COMMAND_MODE_DMA_CTRL,
// [10] DSI0 TRIG_CTRL, [11] DSI1 HW_VERSION, [12] DSI1 CTRL, [13] links usable (bit 0 DSI0, bit 1 DSI1), [14] DSI0 STATUS,
// [15] DSI0 INT_CTRL at start.
extern "C" {volatile int32_t gts8_bright_stats[16];}
extern "C" kmod_info_t g_kernel_kmod_info;
extern "C" void gts8_backlight_static_init(void) __asm__("__GLOBAL__sub_I_Gts8Backlight.cpp");
// Gts8BacklightSysctl.c: kern.gts8_bright. Referenced here so the archive member that holds the sysctl is linked.
extern "C" int gts8_backlight_sysctl_anchor(void);

namespace {
constexpr uint64_t kDsiBase[2] = {0xae94000, 0xae96000};
constexpr uint64_t kDsiBytes = 0x400;
// dsi_ctrl_reg.h offsets (the 6G layout; Linux dsi.xml + DSI_6G_REG_SHIFT gives the same).
constexpr uint32_t kHwVersion = 0x000, kCtrl = 0x004, kStatus = 0x008, kDmaCtrl = 0x03c, kDmaLength = 0x04c, kTrigCtrl = 0x084,
                   kSwTrigger = 0x090, kIntCtrl = 0x110, kTpgCtrl = 0x15c, kTpgInit = 0x17c, kTpgFifoReset = 0x1ec;
constexpr uint32_t kCtrlEnable = 1u << 0, kCtrlVideo = 1u << 1, kCtrlCmd = 1u << 2;
constexpr uint32_t kStatusDmaBusy = 1u << 1;
// INT_CTRL: status bits (write 1 to clear) and their masks one above. Only the masks are kept on a write.
constexpr uint32_t kIntDmaDone = 1u << 0, kIntVideoDone = 1u << 16;
constexpr uint32_t kIntMasks = (1u << 1) | (1u << 9) | (1u << 17) | (1u << 21) | (1u << 25);
// COMMAND_MODE_DMA_CTRL: broadcast enable and master (31, 30), low power (26), embedded mode (28).
constexpr uint32_t kDmaBroadcast = (1u << 31) | (1u << 30), kDmaLowPower = 1u << 26, kDmaEmbedded = 1u << 28;
// TEST_PATTERN_GEN_CTRL: CMD_DMA_TPG_EN (1), TPG_DMA_FIFO_MODE (2), CMD_DMA_PATTERN_SEL custom (17:16 = 3).
constexpr uint32_t kTpgFifo = (1u << 1) | (1u << 2) | (3u << 16);
constexpr uint32_t kTrigSoftware = 0x4;

// Levels: the XBL leaves 0x00FF; the tree's maximum is 0x100. Nothing above the boot level, nothing below a visible floor.
constexpr uint32_t kMaxLevel = 0xff, kFloorLevel = 10, kDefaultPercent = 60;
// samsung,candela_map_table_revA: the last level of each row and its luminance in cd/m2.
constexpr uint16_t kRowEnd[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 23, 25, 27, 29, 31, 33, 35,
                                37, 39, 41, 43, 45, 48, 51, 54, 57, 60, 63, 66, 69, 72, 76, 80, 86, 91, 97, 104, 110, 118, 125, 133,
                                142, 150, 160, 170, 181, 192, 203, 214, 225, 235, 245, 256};
constexpr uint16_t kRowNits[] = {2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 19, 20, 21, 22, 24, 25, 27, 29, 30, 32, 34, 37, 39,
                                 41, 44, 47, 50, 53, 56, 60, 64, 68, 72, 77, 82, 87, 93, 98, 105, 111, 119, 126, 134, 143, 152, 162,
                                 172, 183, 195, 207, 220, 234, 249, 265, 282, 300, 316, 333, 360};
constexpr unsigned kRows = sizeof kRowEnd / sizeof kRowEnd[0];
static_assert(kRows == sizeof kRowNits / sizeof kRowNits[0], "one luminance per row");
constexpr uint32_t kMidNits = 140, kTimeoutUs = 20000, kVideoWaitUs = 17000;

struct Link {IOMemoryMap *map; volatile uint32_t *va;};
Link gLink[2];
IOLock *gLock;
unsigned gMode = 1, gPath = 3, gPercent = kDefaultPercent;
// -1 not known yet, 0 the status never latched in three tries (stop waiting for it), 1 it latches.
int gDoneLatches = -1, gVideoLatches = -1;
unsigned gDoneTries, gVideoTries;
volatile uint32_t gLevel = kMaxLevel;      // the user's level (shown unless dark); the XBL's until the first write
uint32_t gWrites;                          // under gLock
// Every setProperties call on the service, by kind, for the log and the heartbeat line.
volatile uint32_t gCalls, gCallsNits, gCallsLevel, gCallsPercent, gCallsIgnored, gCallsRejected;
volatile uint64_t gLastCallAt;
char gLastCaller[20];
uint32_t secondsSinceBoot(uint64_t at) {uint64_t ns = 0; absolutetime_to_nanoseconds(at, &ns); return (uint32_t)(ns / NSEC_PER_SEC);}
// "key=value ..." of a property dictionary, for the log: numbers in decimal (and 16.16 nits as such), the rest by type.
void describe(OSDictionary *dictionary, char *out, size_t cap) {
    size_t used = 0;
    out[0] = 0;
    OSCollectionIterator *keys = OSCollectionIterator::withCollection(dictionary);
    if (!keys) return;
    while (OSSymbol *key = OSDynamicCast(OSSymbol, keys->getNextObject())) {
        if (used + 8 >= cap) break;
        OSObject *value = dictionary->getObject(key);
        int n;
        if (OSNumber *number = OSDynamicCast(OSNumber, value))
            n = snprintf(out + used, cap - used, "%s%s=%lld", used ? " " : "", key->getCStringNoCopy(), (long long)(int64_t)number->unsigned64BitValue());
        else if (OSBoolean *flag = OSDynamicCast(OSBoolean, value))
            n = snprintf(out + used, cap - used, "%s%s=%s", used ? " " : "", key->getCStringNoCopy(), flag->isTrue() ? "true" : "false");
        else if (OSString *text = OSDynamicCast(OSString, value))
            n = snprintf(out + used, cap - used, "%s%s=\"%.24s\"", used ? " " : "", key->getCStringNoCopy(), text->getCStringNoCopy());
        else if (OSData *data = OSDynamicCast(OSData, value))
            n = snprintf(out + used, cap - used, "%s%s=<%u bytes>", used ? " " : "", key->getCStringNoCopy(), data->getLength());
        else if (OSDictionary *inner = OSDynamicCast(OSDictionary, value))
            n = snprintf(out + used, cap - used, "%s%s={%u keys}", used ? " " : "", key->getCStringNoCopy(), inner->getCount());
        else
            n = snprintf(out + used, cap - used, "%s%s=(%s)", used ? " " : "", key->getCStringNoCopy(),
                         value ? value->getMetaClass()->getClassName() : "null");
        if (n < 0) break;
        used += (size_t)n < cap - used ? (size_t)n : cap - used - 1;
    }
    keys->release();
}

constexpr uint32_t clampLevel(uint32_t level) {return level < kFloorLevel ? kFloorLevel : level > kMaxLevel ? kMaxLevel : level;}
constexpr uint32_t levelForPercent(uint32_t percent) {
    if (percent > 100) percent = 100;
    return kFloorLevel + ((kMaxLevel - kFloorLevel) * percent + 50) / 100;
}
constexpr uint32_t percentForLevel(uint32_t level) {
    level = clampLevel(level);
    return ((level - kFloorLevel) * 100 + (kMaxLevel - kFloorLevel) / 2) / (kMaxLevel - kFloorLevel);
}
// Luminance of a level in thousandths of a cd/m2, interpolated between the table's rows.
constexpr uint32_t milliNitsForLevel(uint32_t level) {
    if (level <= kRowEnd[0]) return kRowNits[0] * 1000u;
    for (unsigned i = 1; i < kRows; ++i) {
        if (level > kRowEnd[i]) continue;
        const uint32_t span = kRowEnd[i] - kRowEnd[i - 1];
        return kRowNits[i - 1] * 1000u + (kRowNits[i] - kRowNits[i - 1]) * 1000u * (level - kRowEnd[i - 1]) / span;
    }
    return kRowNits[kRows - 1] * 1000u;
}
// The level for a luminance in thousandths of a cd/m2: the inverse of the above, clamped to the safe range.
constexpr uint32_t levelForMilliNits(uint64_t milli) {
    if (milli <= kRowNits[0] * 1000ull) return kFloorLevel;
    for (unsigned i = 1; i < kRows; ++i) {
        const uint64_t high = kRowNits[i] * 1000ull;
        if (milli > high) continue;
        const uint64_t low = kRowNits[i - 1] * 1000ull;
        const uint64_t level = kRowEnd[i - 1] + ((kRowEnd[i] - kRowEnd[i - 1]) * (milli - low) + (high - low) / 2) / (high - low);
        return clampLevel((uint32_t)level);
    }
    return kMaxLevel;
}
constexpr uint32_t kMinMilliNits = milliNitsForLevel(kFloorLevel), kMaxMilliNits = milliNitsForLevel(kMaxLevel);

uint32_t rd(const Link &l, uint32_t reg) {return l.va[reg / 4];}
void wr(const Link &l, uint32_t reg, uint32_t value) {l.va[reg / 4] = value; __asm__ volatile("dsb sy" ::: "memory");}
uint64_t now() {return mach_absolute_time();}
uint32_t usSince(uint64_t start) {uint64_t ns = 0; absolutetime_to_nanoseconds(now() - start, &ns); return (uint32_t)(ns / 1000);}

// Polls an INT_CTRL status bit for at most limitUs; returns whether it set. Never unmasks it.
bool pollStatus(const Link &l, uint32_t bit, uint32_t limitUs) {
    for (uint32_t waited = 0; waited < limitUs; waited += 20) {
        if (rd(l, kIntCtrl) & bit) return true;
        IODelay(20);
    }
    return (rd(l, kIntCtrl) & bit) != 0;
}
void clearStatus(const Link &l, uint32_t bit) {wr(l, kIntCtrl, (rd(l, kIntCtrl) & kIntMasks) | bit);}

// One packet through one controller's TPG command FIFO. Returns 0 when the DMA-done status latched, 1 when it did not (the packet
// was still triggered; whether the panel took it is what the screen shows), -1 when the link is not usable.
int sendPacket(const Link &l, const uint32_t *words, unsigned count, bool lowPower) {
    if (!l.va) return -1;
    const uint64_t began = now();
    const uint32_t ctrl = rd(l, kCtrl), dma = rd(l, kDmaCtrl), trig = rd(l, kTrigCtrl), tpg = rd(l, kTpgCtrl);
    // An earlier packet still in flight: wait for it (5 ms at most).
    for (uint32_t waited = 0; waited < 5000 && (rd(l, kStatus) & kStatusDmaBusy); waited += 20) IODelay(20);
    // As Linux's dsi_wait4video_eng_busy: start the command after a frame's active region has been sent. Only waited for while the
    // status is known to latch (it is not unmasked); a link where it never latched in three tries sends without waiting.
    if (gVideoLatches != 0) {
        clearStatus(l, kIntVideoDone);
        const bool seen = pollStatus(l, kIntVideoDone, kVideoWaitUs);
        if (seen) {gVideoLatches = 1; gts8_bright_stats[5] = gts8_bright_stats[5] + 1;}
        else if (gVideoLatches < 0 && ++gVideoTries >= 3) gVideoLatches = 0;
    }
    if (!(ctrl & kCtrlCmd)) wr(l, kCtrl, ctrl | kCtrlCmd | kCtrlEnable);
    clearStatus(l, kIntDmaDone);
    wr(l, kTpgCtrl, (tpg & ~(3u << 16)) | kTpgFifo);
    for (unsigned i = 0; i < count; ++i) wr(l, kTpgInit, words[i]);
    if (count & 1) wr(l, kTpgInit, 0);
    uint32_t mode = (dma & ~kDmaBroadcast) | kDmaEmbedded;
    mode = lowPower ? (mode | kDmaLowPower) : (mode & ~kDmaLowPower);
    wr(l, kDmaCtrl, mode);
    wr(l, kDmaLength, count * 4);
    if ((trig & 0xf) != kTrigSoftware) wr(l, kTrigCtrl, (trig & ~0xfu) | kTrigSoftware);
    wr(l, kSwTrigger, 1);
    bool done = pollStatus(l, kIntDmaDone, gDoneLatches == 0 ? 2000 : kTimeoutUs);
    if (done) gDoneLatches = 1;
    else if (gDoneLatches < 0 && ++gDoneTries >= 3) gDoneLatches = 0;
    // Without a done status, the engine's busy bit going low is the other sign the packet left.
    if (!done) for (uint32_t waited = 0; waited < 2000 && (rd(l, kStatus) & kStatusDmaBusy); waited += 20) IODelay(20);
    clearStatus(l, kIntDmaDone);
    wr(l, kTpgCtrl, tpg);
    wr(l, kTpgFifoReset, 1);
    IODelay(1);
    wr(l, kTpgFifoReset, 0);
    if ((trig & 0xf) != kTrigSoftware) wr(l, kTrigCtrl, trig);
    wr(l, kDmaCtrl, dma);
    if (!(ctrl & kCtrlCmd)) wr(l, kCtrl, ctrl);
    gts8_bright_stats[3] = gts8_bright_stats[3] + 1;
    if (!done) gts8_bright_stats[4] = gts8_bright_stats[4] + 1;
    gts8_bright_stats[6] = (int32_t)usSince(began);
    return done ? 0 : 1;
}

// Why the panel is dark (0x51 = gDarkLevel instead of the user's level), one bit per reason; any input clears them all.
enum : uint32_t {kDarkBlank = 1, kDarkNits = 2, kDarkPower = 4, kDarkKey = 8};
volatile uint32_t gDark;
uint32_t gShown = kMaxLevel;             // what the panel shows now (the XBL's 0xFF until the first write), under gLock
uint32_t gDarkLevel = 0;                 // gts8-bl-dark=<n>: the level written while dark (0 = backlight off)
const char *darkNames(uint32_t mask) {
    static const char *const names[16] = {"lit", "blank frame", "zero nits", "blank frame+zero nits", "display power off",
        "blank+power", "nits+power", "blank+nits+power", "power key", "blank+key", "nits+key", "blank+nits+key", "power+key",
        "blank+power+key", "nits+power+key", "all"};
    return names[mask & 15];
}

// DCS 0x51 with the level as two bytes, high byte first (the XBL's "39 51 00 FF"). Header: word count 3, data type 0x39, flags
// payload (bit 6) and last command (bit 7) in the top byte; the payload's fourth byte is the pad.
// Brings the panel to the user's level, or to gDarkLevel while a dark reason holds. Called with gLock held (or before the service
// exists); logs what each link did.
void applyPanel(const char *why) {
    const uint32_t dark = gDark;
    const uint32_t target = dark ? gDarkLevel : gLevel;
    if (target == gShown) return;
    const uint32_t words[2] = {0xC0000000u | (0x39u << 16) | 3u, 0x51u | ((target >> 8) & 0xffu) << 8 | (target & 0xffu) << 16 | 0xffu << 24};
    int rc[2] = {-2, -2};
    const uint64_t began = now();
    if (gMode != 3)
        for (unsigned i = 0; i < 2; ++i) if (gPath & (1u << i)) rc[i] = sendPacket(gLink[i], words, 2, (gPath & 4) != 0);
    const uint32_t us = usSince(began);
    const uint32_t previous = gShown;
    gShown = target;
    gts8_bright_stats[2] = (int32_t)target;
    const uint32_t n = ++gWrites;
    // Every write for the first 40, then one in 25 (a slider drag sends many); every dark/lit change.
    const bool change = (previous == gDarkLevel) != (target == gDarkLevel);
    if (n <= 40 || n % 25 == 0 || change) {
        static const char *const what[] = {"skipped", "not usable", "done", "sent (no done status)"};
        IOLog("gts8-bright: level %u -> %u (%s%u%%, %u.%u cd/m2) by %s, dsi0 %s, dsi1 %s, %u us, write %u%s\n", previous, target,
              dark ? "DARK: " : "", dark ? 0 : percentForLevel(target), dark ? 0 : milliNitsForLevel(target) / 1000,
              dark ? 0 : milliNitsForLevel(target) / 100 % 10, dark ? darkNames(dark) : why, what[rc[0] + 2], what[rc[1] + 2], us, n,
              gMode == 3 ? " (dry run, nothing sent)" : "");
    }
}
// The user's level (CoreBrightness, the sysctl, the boot default): shown at once unless the panel is dark.
void writeLevel(uint32_t level, const char *why) {
    gLevel = clampLevel(level);
    applyPanel(why);
}

// Reads only: what the boot loader left in both controllers. A link is usable only as a live 6G controller in video mode.
unsigned snapshot() {
    unsigned usable = 0;
    for (unsigned i = 0; i < 2; ++i) {
        const Link &l = gLink[i];
        if (!l.va) continue;
        const uint32_t version = rd(l, kHwVersion), ctrl = rd(l, kCtrl), status = rd(l, kStatus), dma = rd(l, kDmaCtrl),
                       trig = rd(l, kTrigCtrl), intr = rd(l, kIntCtrl), tpg = rd(l, kTpgCtrl);
        const bool ok = (version >> 28) == 0x2 && (ctrl & (kCtrlEnable | kCtrlVideo)) == (kCtrlEnable | kCtrlVideo) && !(tpg & 1u);
        if (ok) usable |= 1u << i;
        if (i == 0) {
            gts8_bright_stats[7] = (int32_t)version; gts8_bright_stats[8] = (int32_t)ctrl; gts8_bright_stats[9] = (int32_t)dma;
            gts8_bright_stats[10] = (int32_t)trig; gts8_bright_stats[14] = (int32_t)status; gts8_bright_stats[15] = (int32_t)intr;
        } else {
            gts8_bright_stats[11] = (int32_t)version; gts8_bright_stats[12] = (int32_t)ctrl;
        }
        IOLog("gts8-bright: dsi%u hw %08x ctrl %08x status %08x dma_ctrl %08x trig %08x int %08x tpg %08x -> %s\n", i, version, ctrl,
              status, dma, trig, intr, tpg, ok ? "usable" : "NOT usable (not a live video-mode 6G controller)");
    }
    gts8_bright_stats[13] = (int32_t)usable;
    return usable;
}
}  // namespace

// ---- Display sleep: the backlight goes dark while the screen shows nothing, and comes back with the picture or any input.
// gts8-bl-sleep=<bits> (default 15; 0 off): 1 a blank frame (the compositor's all-layers-disabled swap) held for 2 s, 2 CoreBrightness
// asking for zero nits or less, 4 the framebuffer's power state 0, 8 HIDIdleTime (any HID input) wakes it. Touch frames always wake it.
extern "C" volatile uint64_t (*native_legacy_ring)[2] __attribute__((weak_import));
extern "C" volatile uint32_t native_legacy_ring_cap __attribute__((weak_import));
extern "C" volatile uint32_t native_legacy_ring_count __attribute__((weak_import));
extern "C" volatile uint32_t native_touch_seq __attribute__((weak_import));
namespace {
unsigned gSleepBits = 15;
volatile uint64_t gIgnoreInputUntil;     // our own key reports (Gts8Keys.cpp) do not count as input
IOTimerEventSource *volatile gMonitorTimer;
constexpr uint32_t kBlankHoldMs = 2000, kMonitorMs = 100, kWakeGraceMs = 10000;
// When the user last woke the panel: a screen that is still blank gets kWakeGraceMs from then before it goes dark again. Without this
// the old blank frame darkened the panel within one monitor round of a power press (v141c), before macOS had drawn anything.
volatile uint64_t gWakeAt;
// What macOS last said, kept after a wake has cleared the dark reasons: the display is still asleep on its side until it says otherwise.
volatile bool gNitsZero, gPowerOff;
uint64_t msToAbs(uint64_t ms) {uint64_t abs = 0; nanoseconds_to_absolutetime(ms * NSEC_PER_MSEC, &abs); return abs;}
// What the newest swap put on the screen: 2 a blank frame (event 8) with no swap validated after it, 1 a newer swap validated more
// than 100 ms ago (a picture), 0 not known (no ring, no blank frame in the window, or a swap still in flight).
unsigned screenKind() {
    if (!&native_legacy_ring || !native_legacy_ring || !native_legacy_ring_cap) return 0;
    const uint32_t n = native_legacy_ring_count, mask = native_legacy_ring_cap - 1;
    uint64_t newestValidated = 0;
    for (uint32_t i = 0; i < 256 && i < n && i <= mask; ++i) {
        volatile uint64_t *at = native_legacy_ring[(n - 1 - i) & mask];
        const unsigned event = (unsigned)(at[1] >> 56);
        if (event == 8) {
            if (!newestValidated) return 2;
            uint64_t ns = 0;
            absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
            return ns / 1000 > newestValidated + 100000 ? 1 : 0;
        }
        if (event == 1 && !newestValidated) newestValidated = at[0];
    }
    return newestValidated ? 1 : 0;
}
void darkChange(uint32_t set, uint32_t clear, const char *why) {
    uint32_t old = gDark, next;
    do {next = (old | set) & ~clear;} while (!__atomic_compare_exchange_n(&gDark, &old, next, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    if (old == next) return;
    IOLog("gts8-bright: dark %s -> %s (%s)\n", darkNames(old), darkNames(next), why);
    if (IOTimerEventSource *timer = gMonitorTimer) {timer->setTimeoutUS(1); return;}
    // No service: apply on the caller's thread.
    if (gts8_bright_stats[0] >= 2) {IOLockLock(gLock); applyPanel(why); IOLockUnlock(gLock);}
}

void wakePanel(const char *why) {gWakeAt = now(); darkChange(0, ~0u, why);}
}  // namespace

// The service CoreBrightness drives (corebrightnessd and WindowServer on macOS), shaped after UniXNU-sheng's AppleARMBacklight.cpp:
// IODisplayParameters with brightness (levels) and BrightnessMilliNits, the marketing table and calibration CoreBrightness needs,
// backlight-control and force-brightness-control, and the AppleARMBacklight conformance. setProperties takes brightness-nits
// (signed 16.16), brightness (a level, with FadePeriod in 16.16 seconds) or gts8-bright (percent); the work loop writes the level.
class Gts8Backlight : public IOService {
    OSDeclareDefaultStructors(Gts8Backlight)
    IOWorkLoop *loop = nullptr;
    IOTimerEventSource *fade = nullptr, *request = nullptr, *heartbeat = nullptr, *monitor = nullptr;
    uint64_t blankSince = 0, nextHidLookup = 0, lastIdleNs = 0;
    uint32_t lastTouchSeq = 0;
    bool touchKnown = false, idleKnown = false;
    IOService *hidSystem = nullptr;
    uint32_t from = 0, to = 0;
    uint64_t start = 0, period = 0;

    static void fadeStep(OSObject *owner, IOTimerEventSource *sender) {
        Gts8Backlight *self = static_cast<Gts8Backlight *>(owner);   // see impersonate()
        if (!self) return;
        const uint64_t elapsed = now() - self->start;
        uint32_t next = self->to;
        if (elapsed < self->period)
            next = (uint32_t)((int64_t)self->from + ((int64_t)self->to - (int64_t)self->from) * (int64_t)elapsed / (int64_t)self->period);
        if (next != gLevel) {IOLockLock(gLock); writeLevel(next, "CoreBrightness"); IOLockUnlock(gLock);}
        if (next != self->to) sender->setTimeoutMS(16);
    }
    static void requestFired(OSObject *owner, IOTimerEventSource *) {
        Gts8Backlight *self = static_cast<Gts8Backlight *>(owner);   // see impersonate()
        if (!self) return;
        const uint64_t taken = __atomic_exchange_n(&gRequest, 0ull, __ATOMIC_ACQUIRE);
        if (!(taken >> 63)) return;
        gts8_bright_stats[1] = gts8_bright_stats[1] + 1;
        self->fade->cancelTimeout();
        self->from = gLevel;
        self->to = clampLevel((uint32_t)(taken >> 16) & 0xffff);
        self->start = now();
        nanoseconds_to_absolutetime((taken & 0xffff) * NSEC_PER_MSEC, &self->period);
        fadeStep(self, self->fade);
    }
    // Every 30 s: whether the service is still registered and what reached it, so a silent slider can be told apart from a lost service.
    static void heartbeatFired(OSObject *owner, IOTimerEventSource *sender) {
        Gts8Backlight *self = static_cast<Gts8Backlight *>(owner);   // see impersonate()
        if (!self) return;
        const uint64_t last = gLastCallAt;
        IOLog("gts8-bright: alive: calls %u (nits %u, level %u, percent %u, ignored %u, rejected %u), last from %s at %u s, level %u, "
              "service %s%s as %s, retain %d\n", gCalls, gCallsNits, gCallsLevel, gCallsPercent, gCallsIgnored, gCallsRejected,
              last ? gLastCaller : "-", last ? secondsSinceBoot(last) : 0, gLevel, self->isInactive() ? "INACTIVE" : "active",
              self->getProperty("backlight-control") ? ", backlight-control" : ", NO backlight-control", self->getMetaClass()->getClassName(),
              self->getRetainCount());
        sender->setTimeoutMS(30000);
    }
    // Input since the last look: a touch frame, or HIDIdleTime going down (IOHIDSystem, any HID event; bit 8 of gts8-bl-sleep).
    bool inputSeen() {
        bool seen = false;
        if (&native_touch_seq) {
            const uint32_t seq = native_touch_seq;
            if (touchKnown && seq != lastTouchSeq) seen = true;
            lastTouchSeq = seq; touchKnown = true;
        }
        if (gSleepBits & 8) {
            const uint64_t t = now();
            if (!hidSystem && t >= nextHidLookup) {
                nextHidLookup = t + msToAbs(5000);
                if (OSDictionary *match = IOService::serviceMatching("IOHIDSystem")) {
                    hidSystem = IOService::copyMatchingService(match);
                    match->release();
                    if (hidSystem) IOLog("gts8-bright: IOHIDSystem found, HIDIdleTime wakes the panel\n");
                }
            }
            if (hidSystem) {
                OSObject *value = hidSystem->copyProperty("HIDIdleTime");
                if (OSNumber *idle = OSDynamicCast(OSNumber, value)) {
                    const uint64_t ns = idle->unsigned64BitValue();
                    if (idleKnown && ns + 50000000ull < lastIdleNs) seen = true;
                    lastIdleNs = ns; idleKnown = true;
                }
                OSSafeReleaseNULL(value);
            }
        }
        return seen && now() >= gIgnoreInputUntil;
    }
    static void monitorFired(OSObject *owner, IOTimerEventSource *sender) {
        Gts8Backlight *self = static_cast<Gts8Backlight *>(owner);   // see impersonate()
        if (!self) return;
        if (self->inputSeen() && gDark) wakePanel("input");
        if (gSleepBits & 1) {
            const unsigned kind = screenKind();
            if (kind == 2) {
                if (!self->blankSince) self->blankSince = now();
                else if (!(gDark & kDarkBlank) && now() - self->blankSince >= msToAbs(kBlankHoldMs) &&
                         (!gWakeAt || now() - gWakeAt >= msToAbs(kWakeGraceMs))) darkChange(kDarkBlank, 0, "blank frame held");
            } else if (kind == 1) {
                self->blankSince = 0;
                if (gDark & kDarkBlank) darkChange(0, kDarkBlank, "picture again");
            }
        }
        IOLockLock(gLock);
        applyPanel("lit again");
        IOLockUnlock(gLock);
        sender->setTimeoutMS(kMonitorMs);
    }
    void publish(uint32_t level) {
        OSDictionary *brightness = OSDictionary::withCapacity(3), *milliNits = OSDictionary::withCapacity(3), *parameters = OSDictionary::withCapacity(2);
        OSNumber *min = OSNumber::withNumber(0ULL, 32), *max = OSNumber::withNumber(kMaxLevel, 32), *current = OSNumber::withNumber(level, 32);
        OSNumber *minMilli = OSNumber::withNumber(kMinMilliNits, 32), *maxMilli = OSNumber::withNumber(kMaxMilliNits, 32);
        OSNumber *currentMilli = OSNumber::withNumber(milliNitsForLevel(level), 32);
        if (brightness && milliNits && parameters && min && max && current && minMilli && maxMilli && currentMilli) {
            brightness->setObject("min", min); brightness->setObject("max", max); brightness->setObject("value", current);
            milliNits->setObject("min", minMilli); milliNits->setObject("max", maxMilli); milliNits->setObject("value", currentMilli);
            parameters->setObject("brightness", brightness);
            parameters->setObject("BrightnessMilliNits", milliNits);
            setProperty("IODisplayParameters", parameters);
        }
        OSSafeReleaseNULL(min); OSSafeReleaseNULL(max); OSSafeReleaseNULL(current); OSSafeReleaseNULL(minMilli); OSSafeReleaseNULL(maxMilli);
        OSSafeReleaseNULL(currentMilli); OSSafeReleaseNULL(brightness); OSSafeReleaseNULL(milliNits); OSSafeReleaseNULL(parameters);
        if (OSNumber *percent = OSNumber::withNumber(percentForLevel(level), 32)) {setProperty("gts8-bright", percent); percent->release();}
    }
    // CoreBrightness's display needs a marketing table (signed 16.16 nits at equally spaced slider positions) and calibration
    // parameters; BrightnessControl reads LmaxProduct as 4 bytes of 16.16 and LminProduct/LmidProduct as numbers (sheng).
    void publishCalibration() {
        const uint32_t minNits = (kMinMilliNits + 999) / 1000, maxNits = kMaxMilliNits / 1000;
        const int32_t table[] = {(int32_t)(minNits << 16), (int32_t)(kMidNits << 16), (int32_t)(maxNits << 16)};
        if (OSData *marketing = OSData::withBytes(table, sizeof table)) {setProperty("backlight-marketing-table", marketing); marketing->release();}
        if (OSData *value = OSData::withBytes(&table[2], sizeof table[2])) {setProperty("LmaxProduct", value); value->release();}
        const struct {const char *key; uint32_t nits;} products[] = {{"LminProduct", minNits}, {"LmidProduct", kMidNits}};
        for (const auto &product : products)
            if (OSNumber *value = OSNumber::withNumber(product.nits, 32)) {setProperty(product.key, value); value->release();}
        OSDictionary *calibration = OSDictionary::withCapacity(6);
        if (!calibration) return;
        const struct {const char *key; uint32_t nits;} fields[] = {{"lMinProduct", minNits}, {"lMidProduct", kMidNits}, {"lMaxProduct", maxNits},
                                                                   {"lMinPanel", minNits}, {"lMidPanel", kMidNits}, {"lMaxPanel", maxNits}};
        for (const auto &field : fields)
            if (OSNumber *number = OSNumber::withNumber((uint64_t)field.nits << 16, 32)) {calibration->setObject(field.key, number); number->release();}
        setProperty("backlight-calibration-parameters", calibration);
        calibration->release();
    }
public:
    // The newest request: bit 63 pending, level << 16, fade milliseconds. A newer one replaces one not yet taken.
    static inline volatile uint64_t gRequest = 0;
    static inline IOTimerEventSource *volatile gRequestTimer = nullptr;
    static inline Gts8Backlight *volatile gService = nullptr;
    // Presents as AppleARMBacklight (AppleARMPlatform's class, which has no device here): getMetaClass answers that metaclass, so
    // IOObjectConformsTo and the sandbox's class walk see the name CoreBrightness looks for (sheng int-236/275). The event source
    // actions therefore cast statically.
    static inline const OSMetaClass *gAppleClass = nullptr;
    static inline bool gImpersonating = false;
    static const OSMetaClass *appleMetaClass(const OSMetaClassBase *) {return gAppleClass;}
    bool impersonate() {
        const OSSymbol *name = OSSymbol::withCString("AppleARMBacklight");
        gAppleClass = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
        OSSafeReleaseNULL(name);
        if (!gAppleClass) return false;
#if __has_feature(ptrauth_calls)
        __atomic_store_n(&gImpersonating, true, __ATOMIC_RELEASE);
        return true;
#else
        enum {kSlots = 320, kGetMetaClass = 7};
        uintptr_t *copy = static_cast<uintptr_t *>(IOMalloc(kSlots * sizeof(uintptr_t)));
        if (!copy) return false;
        memcpy(copy, *reinterpret_cast<uintptr_t **>(this), kSlots * sizeof(uintptr_t));
        copy[kGetMetaClass] = reinterpret_cast<uintptr_t>(&appleMetaClass);
        __asm__ volatile("dmb ish" ::: "memory");
        *reinterpret_cast<uintptr_t **>(this) = copy;
        return true;
#endif
    }
    bool startBacklight() {
        loop = IOWorkLoop::workLoop();
        fade = IOTimerEventSource::timerEventSource(this, &Gts8Backlight::fadeStep);
        request = IOTimerEventSource::timerEventSource(this, &Gts8Backlight::requestFired);
        heartbeat = IOTimerEventSource::timerEventSource(this, &Gts8Backlight::heartbeatFired);
        monitor = IOTimerEventSource::timerEventSource(this, &Gts8Backlight::monitorFired);
        if (!loop || !fade || !request || !heartbeat || !monitor || loop->addEventSource(fade) || loop->addEventSource(request) ||
            loop->addEventSource(heartbeat) || loop->addEventSource(monitor)) return false;
        // backlight-control without the AppleARMBacklight conformance stopped the libEDR server and froze the screen on sheng
        // (int-236): both or neither. backlight-control=0 (sheng's argument) leaves both out.
        uint32_t control = 1;
        PE_parse_boot_argn("backlight-control", &control, sizeof control);
        const bool impersonated = control == 1 && impersonate();
        if (impersonated) {
            // The grant (UniXNU zzwb-native-sandbox-grant-set-properties.patch) lets these processes set this service's properties.
            setProperty("NativeSandboxGrantProcess", "backboardd,WindowServer,corebrightnessd");
            setProperty("backlight-control", true);
            // macOS BrightnessControl refuses AppleARMBacklight writes without dfr- or force-brightness-control (1 byte, non-zero).
            const uint8_t force = 1;
            if (OSData *data = OSData::withBytes(&force, sizeof force)) {setProperty("force-brightness-control", data); data->release();}
        }
        publishCalibration();
        publish(gLevel);
        gRequestTimer = request;
        gService = this;
        registerService();
        heartbeat->setTimeoutMS(30000);
        gMonitorTimer = monitor;
        monitor->setTimeoutMS(kMonitorMs);
        IOLog("gts8-bright: display sleep follows%s%s%s%s (gts8-bl-sleep=%u), dark level %u, touch wakes it\n", (gSleepBits & 1) ? " blank frames" : "",
              (gSleepBits & 2) ? " zero nits" : "", (gSleepBits & 4) ? " framebuffer power" : "", (gSleepBits & 8) ? ", HID input wakes it" : "",
              gSleepBits, gDarkLevel);
        gts8_bright_stats[0] = impersonated ? 4 : 3;
        IOLog("gts8-bright: service published%s, %u..%u cd/m2 (levels %u..%u), level now %u\n",
              impersonated ? " as AppleARMBacklight (backlight-control)" : " WITHOUT AppleARMBacklight conformance (no slider)",
              kMinMilliNits / 1000, kMaxMilliNits / 1000, kFloorLevel, kMaxLevel, gLevel);
        return true;
    }
    // Hands a level to the work loop without waiting for it (a runAction here would block CoreBrightness on the gate, sheng int-277).
    static void post(uint32_t level, uint32_t milliseconds) {
        if (milliseconds > 5000) milliseconds = 5000;
        __atomic_store_n(&gRequest, 1ull << 63 | (uint64_t)clampLevel(level) << 16 | milliseconds, __ATOMIC_RELEASE);
        if (IOTimerEventSource *timer = gRequestTimer) timer->setTimeoutUS(1);
        if (Gts8Backlight *service = gService) service->publish(clampLevel(level));
    }
    // Every call is logged (the first 200, then one in 25; every ignored or rejected one up to 200 of each), with the caller and
    // the keys it sent, so a request in a form this file does not take shows up instead of vanishing.
    IOReturn setProperties(OSObject *properties) override {
        const uint32_t call = __atomic_add_fetch(&gCalls, 1u, __ATOMIC_RELAXED);
        char who[sizeof gLastCaller] = {};
        proc_selfname(who, (int)sizeof who);
        memcpy(gLastCaller, who, sizeof gLastCaller);
        gLastCallAt = now();
        OSDictionary *dictionary = OSDynamicCast(OSDictionary, properties);
        if (!dictionary) {
            const uint32_t n = __atomic_add_fetch(&gCallsRejected, 1u, __ATOMIC_RELAXED);
            if (n <= 200) IOLog("gts8-bright: call %u from %s REJECTED: not a dictionary (%s)\n", call, who,
                                properties ? properties->getMetaClass()->getClassName() : "null");
            return kIOReturnBadArgument;
        }
        char keys[160];
        describe(dictionary, keys, sizeof keys);
        const char *taken = "ignored (no brightness-nits, brightness or gts8-bright number)";
        uint32_t level = 0;
        if (OSNumber *nits = OSDynamicCast(OSNumber, dictionary->getObject("brightness-nits"))) {
            // Signed 16.16 nits; zero or less (the display going dark) stays at the floor.
            const int32_t fixed = (int32_t)nits->unsigned32BitValue();
            __atomic_add_fetch(&gCallsNits, 1u, __ATOMIC_RELAXED);
            gNitsZero = fixed <= 0;
            if (fixed <= 0) {
                // The display going dark: with gts8-bl-sleep bit 2 the backlight goes off and the user's level is kept.
                level = gLevel;
                taken = (gSleepBits & 2) ? "brightness-nits <= 0: dark" : "brightness-nits <= 0: kept at the user's level";
                if (gSleepBits & 2) darkChange(kDarkNits, 0, "zero nits");
            } else {
                level = levelForMilliNits(((uint64_t)fixed * 1000) >> 16);
                taken = "brightness-nits";
                if (gDark & kDarkNits) darkChange(0, kDarkNits, "nits again");
                post(level, 0);
            }
        } else if (OSNumber *brightness = OSDynamicCast(OSNumber, dictionary->getObject("brightness"))) {
            OSNumber *fadePeriod = OSDynamicCast(OSNumber, dictionary->getObject("FadePeriod"));
            const int32_t requested = (int32_t)brightness->unsigned32BitValue();
            level = clampLevel(requested <= 0 ? kFloorLevel : (uint32_t)requested);
            const uint32_t milliseconds = fadePeriod ? (uint32_t)(((uint64_t)fadePeriod->unsigned32BitValue() * 1000) >> 16) : 0;
            __atomic_add_fetch(&gCallsLevel, 1u, __ATOMIC_RELAXED);
            taken = "brightness";
            post(level, milliseconds);
        } else if (OSNumber *percent = OSDynamicCast(OSNumber, dictionary->getObject("gts8-bright"))) {
            level = levelForPercent(percent->unsigned32BitValue());
            __atomic_add_fetch(&gCallsPercent, 1u, __ATOMIC_RELAXED);
            taken = "gts8-bright";
            post(level, 0);
        }
        if (!level) {
            const uint32_t n = __atomic_add_fetch(&gCallsIgnored, 1u, __ATOMIC_RELAXED);
            if (n <= 200) IOLog("gts8-bright: call %u from %s %s: {%s}\n", call, who, taken, keys);
        } else if (call <= 200 || call % 25 == 0) {
            IOLog("gts8-bright: call %u from %s: {%s} -> %s, level %u\n", call, who, keys, taken, level);
        }
        return kIOReturnSuccess;
    }
};
#if __has_feature(ptrauth_calls)
// OSDefineMetaClassAndStructors(Gts8Backlight, IOService) with getMetaClass answering the AppleARMBacklight metaclass after
// impersonate(): on arm64e the vtable and its entries are signed, so a copied vtable would not authenticate (sheng).
Gts8Backlight::MetaClass Gts8Backlight::gMetaClass;
const OSMetaClass * const Gts8Backlight::metaClass = &Gts8Backlight::gMetaClass;
const OSMetaClass * const Gts8Backlight::superClass = &IOService::gMetaClass;
Gts8Backlight::Gts8Backlight(const OSMetaClass *meta) : IOService(meta) {}
Gts8Backlight::~Gts8Backlight() {}
const OSMetaClass *Gts8Backlight::getMetaClass() const
{
    return __atomic_load_n(&gImpersonating, __ATOMIC_ACQUIRE) && gAppleClass ? gAppleClass : &gMetaClass;
}
OSMetaClassConstructorInit(Gts8Backlight, IOService, )
OSDefineDefaultStructors(Gts8Backlight, IOService)
#else
OSDefineMetaClassAndStructors(Gts8Backlight, IOService)
#endif

// kern.gts8_bright (Gts8BacklightSysctl.c): the level on the panel in percent, and a new one from a root shell
// (sudo sysctl kern.gts8_bright=40). Returns -1 while the backlight is not running.
extern "C" int gts8_backlight_get_percent(void) {
    return gts8_bright_stats[0] >= 2 ? (int)percentForLevel(gLevel) : -1;
}
extern "C" int gts8_backlight_set_percent(int percent) {
    if (gts8_bright_stats[0] < 2) return -1;
    if (percent < 0) percent = 0;
    const uint32_t level = levelForPercent((uint32_t)percent);
    IOLog("gts8-bright: sysctl kern.gts8_bright=%d -> level %u\n", percent, level);
    if (Gts8Backlight::gRequestTimer) {Gts8Backlight::post(level, 0); return 0;}
    // No service (it failed to start): write directly.
    IOLockLock(gLock);
    writeLevel(level, "sysctl");
    IOLockUnlock(gLock);
    return 0;
}

// The framebuffer's power state (NativeLegacyDisplay::setPowerState): 0 dark, 1 lit again (gts8-bl-sleep bit 4).
extern "C" void gts8_backlight_display_power(unsigned long ordinal) {
    IOLog("gts8-bright: framebuffer power state %lu%s\n", ordinal, (gSleepBits & 4) ? "" : " (not followed, gts8-bl-sleep bit 4 off)");
    gPowerOff = ordinal == 0;
    if (!(gSleepBits & 4)) return;
    if (ordinal == 0) darkChange(kDarkPower, 0, "framebuffer power 0");
    else darkChange(0, kDarkPower, "framebuffer power on");
}
// Whether the user sees nothing: the panel is dark, or macOS's own display is asleep (blank frame, zero nits, framebuffer power 0)
// behind a lit panel.
extern "C" bool gts8_backlight_asleep(void) {return gDark || screenKind() == 2 || gNitsZero || gPowerOff;}
// The power key's short press (Gts8Keys.cpp): only a wake when the user sees nothing, else dark. Returns true when it made the panel dark.
extern "C" bool gts8_backlight_power_key(void) {
    if (gts8_backlight_asleep()) {
        IOLog("gts8-bright: power key wakes: dark %s, blank %d, zero nits %d, framebuffer off %d\n", darkNames(gDark), screenKind() == 2, gNitsZero, gPowerOff);
        wakePanel("power key");
        return false;
    }
    darkChange(kDarkKey, 0, "power key");
    return true;
}
// Any other button (Gts8Keys.cpp): input, so the panel lights again.
extern "C" void gts8_backlight_input(void) {
    if (gDark) wakePanel("button");
}
// Input the keys driver makes itself (the lock shortcut) is not taken as the user's for this long.
extern "C" void gts8_backlight_ignore_input_ms(unsigned ms) {
    gIgnoreInputUntil = now() + msToAbs(ms);
}

namespace {
void fail(int step, const char *what) {
    gts8_bright_stats[0] = -step;
    IOLog("gts8-bright: stopped at step %d: %s\n", step, what);
}

void backlightThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "gts8-bright");
    unsigned usable = 0;
    for (unsigned i = 0; i < 2; ++i) {
        IODeviceMemory *memory = IODeviceMemory::withRange(kDsiBase[i], kDsiBytes);
        gLink[i].map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        if (memory) memory->release();
        gLink[i].va = gLink[i].map ? reinterpret_cast<volatile uint32_t *>(gLink[i].map->getVirtualAddress()) : nullptr;
    }
    if (!gLink[0].va && !gLink[1].va) {fail(1, "DSI registers not mapped"); thread_terminate(current_thread()); return;}
    usable = snapshot();
    // A link that is not a live video-mode controller is never written.
    for (unsigned i = 0; i < 2; ++i) if (!(usable & (1u << i))) gLink[i].va = nullptr;
    gts8_bright_stats[0] = 1;
    if (gMode == 2) {IOLog("gts8-bright: gts8-bl=2, registers only, nothing written\n"); thread_terminate(current_thread()); return;}
    if (!(usable & gPath & 3)) {fail(2, "no usable DSI link on gts8-bl-path, nothing written"); thread_terminate(current_thread()); return;}
    IOLog("gts8-bright: boot level %u (gts8-bright=%u%%), links %s%s, %s mode; the XBL left %u, range %u..%u\n", levelForPercent(gPercent),
          gPercent, (gPath & usable & 1) ? "dsi0 " : "", (gPath & usable & 2) ? "dsi1" : "", (gPath & 4) ? "low power" : "high speed",
          kMaxLevel, kFloorLevel, kMaxLevel);
    IOLockLock(gLock);
    writeLevel(levelForPercent(gPercent), "boot default");
    IOLockUnlock(gLock);
    gts8_bright_stats[0] = 2;
    IOLog("gts8-bright: boot write: done status %s, video-done status %s, %u us\n",
          gDoneLatches == 1 ? "latched" : "not seen", gVideoLatches == 1 ? "latched" : "not seen", (unsigned)gts8_bright_stats[6]);
    // The service: this file's classes are registered now (the build moved its static initializer out of __mod_init_func).
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {fail(5, "preModLoad"); thread_terminate(current_thread()); return;}
    gts8_backlight_static_init();
    if (OSMetaClass::postModLoad(handle)) {fail(5, "postModLoad"); thread_terminate(current_thread()); return;}
    Gts8Backlight *service = OSTypeAlloc(Gts8Backlight);
    if (!service || !service->init() || !service->attach(IOService::getPlatform()) || !service->startBacklight()) {
        // Kept attached if it got that far: a partly started service is never freed while its timers may run.
        fail(6, "service not started (the sysctl still writes)");
        gts8_bright_stats[0] = 2;
        thread_terminate(current_thread());
        return;
    }
    service->release();
    thread_terminate(current_thread());
}
}  // namespace

// Called once from the late display probe (LegacyDisplayProbe27.cpp).
extern "C" void gts8_keys_start(void);
extern "C" void gts8_backlight_start(void) {
    static bool started;
    gts8_keys_start();
    gts8_bright_stats[0] = gts8_backlight_sysctl_anchor();
    if (started) return;
    started = true;
    PE_parse_boot_argn("gts8-bl", &gMode, sizeof gMode);
    if (!gMode || gMode > 3) {IOLog("gts8-bright: off (gts8-bl=%u)\n", gMode); return;}
    PE_parse_boot_argn("gts8-bright", &gPercent, sizeof gPercent);
    if (gPercent > 100) gPercent = 100;
    PE_parse_boot_argn("gts8-bl-path", &gPath, sizeof gPath);
    PE_parse_boot_argn("gts8-bl-sleep", &gSleepBits, sizeof gSleepBits);
    PE_parse_boot_argn("gts8-bl-dark", &gDarkLevel, sizeof gDarkLevel);
    if (gDarkLevel > kFloorLevel) gDarkLevel = kFloorLevel;
    gLock = IOLockAlloc();
    if (!gLock) {fail(1, "no lock"); return;}
    thread_t thread = THREAD_NULL;
    if (kernel_thread_start(backlightThread, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
    else fail(1, "no thread");
}
