// SPDX-License-Identifier: BSD-2-Clause-Patent
// Galaxy Tab S8 (SM-X700) Wi-Fi for macOS 27.3: the WLAN side of the QCA6490 (WCN6855 hw2.1, ath11k family) on SM8450 PCIe0, brought up
// in stages by the boot argument gts8-wifi=<n>, every step in the kernel log ("gts8-wifi: ...") and a summary every 10 s (gts8_wifi_report,
// called by the log thread of LegacyDisplayProbe27.cpp).
//
//   gts8-wifi=1  look only: GDSC, clocks, pins and the WCN6855 / PHY rails as the boot firmware left them; the controller is read only
//                when its GDSC and bus clocks are on (a read of an unclocked block stalls the bus).
//   gts8-wifi=2  M1: power and link. WLAN_EN (XO request around the edge), PCIe0 GDSC, clocks, block resets, the controller's PARF setup
//                (pcie-qcom.c 2_7_0), the QMP PHY (the vendor's qcom,phy-sequence, Gts8WifiPcie.h), the requester-ID-to-stream table
//                (1_9_0), PERST# released, LTSSM, the link in L0, and a configuration read of the endpoint (expected 17cb:1103).
//   gts8-wifi=3  M1 complete: BAR0 sized and placed in the MEM window, the MHI registers and the boot interface's execution environment.
//   gts8-wifi=4  M2: the chip's own reset (ath11k_pci_sw_reset), DMA memory below 4 GiB behind a pass-through mapping of the endpoint's
//                SMMU stream 0x1c01, the PCIe NoC vote (BCM SN7), the secondary boot loader through BHI, the MHI contexts, the full image
//                through BHIe (MhiBoot.c, from UniXNU-sheng) and the wait for mission mode (EE AMSS).
//   gts8-wifi=5  M3: M1, then the driver (Gts8WifiStack.cpp, drivers/Ath11kWifi), which boots the chip itself and scans.
//
// Firmware (M2): amss.bin (or the vendor name amss20.bin) from the boot payload's addon, entries gts8-firmware/wifi/<name>
// (scripts/addon-add-firmware.py --wifi on the build host), copied in bsd_init before boot-payload-release frees the addon; otherwise
// from /private/var/db/gts8-wifi/<name> (Gts8WifiFile.c). Vendor images stay off this repository.
//
// Other boot arguments: gts8-wifi-delay=<s> (wait after the touch start before touching the SMMU or the WCN6855 pins, default 20; the
// Bluetooth start powers the same chip), gts8-wifi-gen=<1|2|3> (target link speed, default 2 as the vendor's qcom,target-link-speed),
// gts8-wifi-retry=<n> (link attempts, default 2; a failed attempt cycles WLAN_EN and PERST#), gts8-wifi-wlan-low=<ms> (how long
// WLAN_EN is held low before it rises, default 150; 0: raised without a low phase when it already reads low), gts8-wifi-xo=1 (the
// XO request GPIO 204 stays high after the WLAN_EN edge instead of dropping 5 ms later).
//
// Rails are only read. The WCN6855 bucks (smpe2, smpb10/11/12, smpc1) also feed other SoC blocks: voting them hung the whole
// system on the device (v70), so nothing here votes them. Only the PCIe PHY LDOs (ldob5 0.88 V, ldob6 1.2 V) are voted, and only
// when the PMIC answers and says they are off; a rail that cannot be read is left alone. One opt-in exception: gts8-wifi-aon=1
// votes smpe2 (pmr735a S2, the vendor DT's vdd-wlan-aon, which no other consumer in that DT uses) on, and nothing else (aonVote).
//
// Not here yet: M3 (QRTR over MHI channels 20/21, QMI, M3 and board data, WMI, the interface, scans) and M4 (association, DHCP): the
// mainline ath11k + mac80211 + cfg80211 stack would come in through the same shim as UniXNU-sheng's Ath12kWifi.
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <pexpert/pexpert.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include "Gts8WifiPcie.h"
#include "MhiBoot.h"
#include "QcomRpmh.h"
#include "SmmuBypass.h"
#include "Gts8Spmi.h"

extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
// NativeRamBlock.cpp: the boot payload's GPU addon (NGPUADD2) while it is still mapped.
extern "C" int native_ram_block_gpu_addon(const uint8_t **data, uint64_t *bytes);
// LegacyDisplayProbe27.cpp: set when the touch start (which configures the apps SMMU for wrapper 1) has returned.
extern "C" volatile uint32_t gts8_input_done;
extern "C" void thread_set_thread_name(thread_t, const char *);
extern "C" int pmap_valid_address(uint64_t physical);   // osfmk/arm/pmap.h: the kernel manages this page
// Gts8WifiFile.c
extern "C" int gts8_wifi_file_read(const char *name, uint8_t **data, size_t *size);

extern "C" void gts8_wifi_stack_run(vm_offset_t bar, uint32_t barBytes, vm_offset_t cfg, uint8_t *window, uint64_t windowPa, uint32_t windowBytes);

#define LOG(fmt, ...) printf("gts8-wifi: " fmt "\n", ##__VA_ARGS__)

// [0] step (see Step; negative: the step that failed), [1] GDSC at the look, [2] branch-off bits at the look (bit i: kBranches[i] off),
// [3] pins at the look (byte per pin WLAN_EN, PERST#, CLKREQ#, WAKE#: bit 0 input level, bit 1 output level), [4] rails: bit i on, bit 8+i
// off, bit 16+i voted, [5] link training ms, [6] port debug 0 (LTSSM state in 5:0, 0x11 = L0), [7] port debug 1, [8] the root port's
// link control/status, [9] endpoint vendor | device << 16, [10] BAR0 as assigned, [11] BAR0 size, [12] MHI version, [13] MHISTATUS,
// [14] BHI execution environment, [15] BHI status, [16] firmware source (1 addon, 2 file, 0 none), [17] firmware bytes, [18] MhiBoot
// phase | error << 8 | failed phase << 16, [19] execution environment at the end, [20] MHI state at the end, [21] SMMU slot | bank << 16
// | 1 << 31 when mapped, [22] PCS_STATUS1 | PHY polls << 16, [23] GDSC | branch-off bits << 8 after the clocks, [24] the chip's TCSR SoC
// version, [25] BHI error code, [26] ms from the BHI doorbell to the end, [27] SN7 vote (bit 31 sent), [28] MSI writes seen in the sink,
// [29] global reset word before | after << 16 (low halves), [30] events acknowledged, [31] link speed | width << 4 (from link status),
// [32] interface state (0: none, M3), [33] scan results, [34] association state (0: none, M4).
extern "C" {
volatile uint32_t gts8_wifi_stats[40];
}

namespace {
using namespace gts8_wifi_soc;
namespace chip = gts8_wifi_chip;

enum Step : int {
  kLooked = 1, kWlanEnHigh = 10, kGdscOn = 11, kClocksOn = 12, kParfReady = 13, kPhyReady = 14, kPerstReleased = 15, kLinkUp = 16,
  kEndpointId = 17, kBarAssigned = 18, kFirmwareFound = 20, kDmaReady = 21, kChipReset = 22, kSblStarted = 23, kContexts = 24,
  kMission = 25,
};

unsigned gMode, gDelay = 20, gGen = 2, gRetry = 2, gWlanLow = 150, gXoHold, gAonVote, gAonOnly;
vm_offset_t gcc, parf, phy, dbi, atu, cfg, smmu, spmiCore, spmiObs, bar, tlmmPin[7];
uint32_t gBarBytes;
void stage(int s) { gts8_wifi_stats[0] = uint32_t(s); }
void barrier() { __asm__ volatile("dsb sy" ::: "memory"); }
inline uint32_t rd(vm_offset_t base, uint32_t off) { return *reinterpret_cast<volatile uint32_t *>(base + off); }
inline void wr(vm_offset_t base, uint32_t off, uint32_t value) {
  *reinterpret_cast<volatile uint32_t *>(base + off) = value;
  barrier();
}
inline void setClr(vm_offset_t base, uint32_t off, uint32_t set, uint32_t clear) { wr(base, off, (rd(base, off) & ~clear) | set); }
bool waitBits(vm_offset_t base, uint32_t off, uint32_t mask, uint32_t value, unsigned us, unsigned *used = nullptr) {
  unsigned i = 0;
  for (; i < us / 10 && (rd(base, off) & mask) != value; ++i) IODelay(10);
  if (used) *used = i * 10;
  return (rd(base, off) & mask) == value;
}
uint64_t nowMs() {
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000000;
}

// ---- TLMM (pinctrl-sm8450.c: 0x1000 per GPIO; CTL: pull 1:0, function 5:2, drive 8:6 (mA / 2 - 1), OE 9; IO: in 0, out 1) ----
constexpr unsigned kPins[7] = {kWlanEn, kPerst, kClkReq, kWake, kXo, kBtEn, kSwCtrl};   // BT_EN and SW_CTRL are only read
vm_offset_t pinBase(unsigned gpio) {
  for (unsigned i = 0; i < 7; ++i)
    if (kPins[i] == gpio) return tlmmPin[i];
  return 0;
}
void setPin(unsigned gpio, uint32_t config, int level) {
  const vm_offset_t p = pinBase(gpio);
  if (level >= 0) wr(p, 4, level ? 2u : 0u);
  wr(p, 0, config);
  if (level >= 0) wr(p, 4, level ? 2u : 0u);
}
uint32_t pinIo(unsigned gpio) { return rd(pinBase(gpio), 4) & 3u; }
uint32_t pinWord() { return pinIo(kWlanEn) | pinIo(kPerst) << 8 | pinIo(kClkReq) << 16 | pinIo(kWake) << 24; }

// ---- PMIC rails, read through the SPMI arbiter v7 observer channel of EE 0 (Gts8BluetoothProbe.cpp's reader) ----
int spmiApid(uint8_t sid, uint8_t periph) {
  const uint32_t count = rd(spmiCore, 4) & 0x7ff;
  for (uint32_t apid = 0; apid < count && 0x2000 + 4 * apid < 0x3000; ++apid)
    if (((rd(spmiCore, 0x2000 + 4 * apid) >> 8) & 0xfff) == ((uint32_t(sid) << 8) | periph)) return int(apid);
  return -1;
}
int spmiRead(int apid, uint8_t reg) {
  if (apid < 0 || 0x20u * unsigned(apid) >= 0x8000u) return -1;
  const Gts8SpmiGuard guard;
  const vm_offset_t ch = spmiObs + 0x20u * unsigned(apid);
  wr(ch, 0x00, (1u << 27) | (uint32_t(reg) << 4));
  uint32_t st = 0;
  for (unsigned i = 0; i < 1000; ++i) {
    st = rd(ch, 0x08);
    if (st & 1u) break;
    IODelay(1);
  }
  if (!(st & 1u) || (st & 0xeu)) return -1;
  return int(rd(ch, 0x18) & 0xff);
}
// The vendor DTS supplies: cnss-qca6490 (vdd-wlan-aon/dig/io/rfa1/rfa2, wlan-ant-switch) and the PCIe0 PHY (vreg-0p9, vreg-1p8).
struct Rail { const char *name, *rpmh; uint8_t sid; uint16_t base; uint32_t mv; bool phy; };
const Rail kRails[] = {
    {"pmr735a s2 (vdd-wlan-aon)", "smpe2", 4, 0x1700, 1012, false},  {"pm8350 s11 (vdd-wlan-dig)", "smpb11", 1, 0x3200, 966, false},
    {"pm8350 s10 (vdd-wlan-io)", "smpb10", 1, 0x2f00, 1800, false},  {"pm8350c s1 (vdd-wlan-rfa1)", "smpc1", 2, 0x1400, 1900, false},
    {"pm8350 s12 (vdd-wlan-rfa2)", "smpb12", 1, 0x3500, 1350, false}, {"pmr735a l7 (wlan-ant-switch)", "ldoe7", 4, 0x4600, 2800, false},
    {"pm8350 l5 (PCIe PHY 0.88 V)", "ldob5", 1, 0x4400, 880, true},  {"pm8350 l6 (PCIe PHY 1.2 V)", "ldob6", 1, 0x4500, 1200, true},
};
constexpr unsigned kRailCount = sizeof kRails / sizeof kRails[0];
// What the APID map (core + 0x2000 + 4n, PPID in bits 19:8, as spmi-pmic-arb.c v7 reads it) holds: the number of non-zero entries,
// the peripherals per SID 0-5 and the first raw words, so that a failed lookup can be told from an empty or filtered map.
void spmiCensus() {
  static bool done;
  if (done) return;
  done = true;
  unsigned nonzero = 0, perSid[8] = {};
  uint32_t first[6] = {};
  unsigned firstCount = 0;
  char line[6][160];
  unsigned at[6] = {};
  for (unsigned s = 0; s < 6; ++s) line[s][0] = 0;
  for (uint32_t apid = 0; apid < 1024; ++apid) {
    const uint32_t v = rd(spmiCore, 0x2000 + 4 * apid);
    if (!v) continue;
    ++nonzero;
    if (firstCount < 6) first[firstCount++] = apid << 20 | (v & 0xfffff);
    const unsigned sid = (v >> 16) & 0xf, periph = (v >> 8) & 0xff;
    if (sid < 8) ++perSid[sid];
    if (sid < 6 && at[sid] + 4 < sizeof line[0]) {
      static const char hex[] = "0123456789abcdef";
      line[sid][at[sid]++] = hex[periph >> 4]; line[sid][at[sid]++] = hex[periph & 15]; line[sid][at[sid]++] = ' ';
      line[sid][at[sid]] = 0;
    }
  }
  LOG("spmi: APID map %u non-zero entries; per SID 0-7: %u %u %u %u %u %u %u %u; first (apid<<20|word): %08x %08x %08x %08x %08x %08x",
      nonzero, perSid[0], perSid[1], perSid[2], perSid[3], perSid[4], perSid[5], perSid[6], perSid[7], first[0], first[1], first[2],
      first[3], first[4], first[5]);
  for (unsigned s = 0; s < 6; ++s)
    if (at[s]) LOG("spmi: SID %u peripherals: %s", s, line[s]);
}
// Returns bit i set for rail i that the PMIC says is off. A rail that cannot be read is not counted as off.
unsigned readRails() {
  if (!spmiCore || !spmiObs || rd(spmiCore, 0) < 0x70000000u) { LOG("rails: SPMI arbiter not v7, rails not read"); return 0; }
  LOG("rails: SPMI arbiter version %08x features %08x (APIDs %u) features1 %08x", rd(spmiCore, 0), rd(spmiCore, 4), rd(spmiCore, 4) & 0x7ff,
      rd(spmiCore, 8));
  spmiCensus();
  unsigned off = 0;
  for (unsigned i = 0; i < kRailCount; ++i) {
    const Rail &r = kRails[i];
    const int apid = spmiApid(r.sid, uint8_t(r.base >> 8));
    const int type = spmiRead(apid, 0x04), status = spmiRead(apid, 0x08), en = spmiRead(apid, 0x46), lsb = spmiRead(apid, 0x40),
              msb = spmiRead(apid, 0x41);
    const bool known = type == 0x03 || type == 0x04 || type == 0x1c || type == 0x21 || type == 0x22;
    const bool on = known && status >= 0 && en >= 0 && ((en & 0x80) || (status & 0x80));
    gts8_wifi_stats[4] = (gts8_wifi_stats[4] & ~(0x101u << i)) | (on ? 1u << i : known ? 1u << (8 + i) : 0);
    if (known && !on) off |= 1u << i;
    LOG("rails: %s: SID %u %04x apid %d type %02x status %02x en %02x %u mV: %s", r.name, r.sid, r.base, apid, type & 0xff, status & 0xff,
        en & 0xff, unsigned(lsb & 0xff) | unsigned(msb & 0xff) << 8, !known ? "unknown" : on ? "on" : "OFF");
  }
  return off;
}

// ---- RPMh: active votes on the apps RSC (the USB host's recipe), TCS 1 (USB uses 2; apps_rsc tcs-config: active TCSs 0-2) ----
constexpr unsigned kTcs = 1;
constexpr uint32_t kCmdDbSize = 0x20000;
bool rpmhSend(const uint32_t *addresses, const uint32_t *values, unsigned count) {
  const vm_offset_t rsc = ml_io_map(kRsc, 0x10000);
  if (!rsc) return false;
  const QcomRscLayout layout = qcom_rsc_layout(rd(rsc, 0));
  for (unsigned c = 0; c < count; ++c) {
    QcomRpmhWrite writes[16];
    const unsigned n = qcom_rpmh_active_request(&layout, kTcs, &addresses[c], &values[c], 1, writes, 16);
    for (unsigned i = 0; i < n; ++i) wr(rsc, 0xd00 + writes[i].offset, writes[i].value);
    IOSleep(2);
    const unsigned m = qcom_rpmh_finish(&layout, kTcs, writes, 16);
    for (unsigned i = 0; i < m; ++i) wr(rsc, 0xd00 + writes[i].offset, writes[i].value);
  }
  return true;
}
// mask: rails to vote (mode HPM, voltage, enable); bcm: also the PCIe NoC (SN7) for the endpoint's DMA.
bool rpmhVote(unsigned mask, bool bcm) {
  uint8_t *db = static_cast<uint8_t *>(IOMallocData(kCmdDbSize));
  const vm_offset_t dbw = ml_io_map(kCmdDb, kCmdDbSize);
  bool ok = db && dbw;
  if (ok) {
    for (uint32_t i = 0; i < kCmdDbSize; i += 4) { const uint32_t w = rd(dbw, i); memcpy(db + i, &w, 4); }
    for (unsigned i = 0; i < kRailCount; ++i) {
      if (!(mask & (1u << i))) continue;
      if (!kRails[i].phy) { LOG("rails: %s is a shared buck/LDO of the WCN6855: never voted", kRails[i].rpmh); continue; }
      QcomRpmhResource res;
      const int found = qcom_cmd_db_find(db, kCmdDbSize, kRails[i].rpmh, &res);
      if (found) { LOG("rails: %s not in the command DB (%d)", kRails[i].rpmh, found); ok = false; continue; }
      const uint32_t a[3] = {res.address + 8, res.address, res.address + 4}, v[3] = {7, kRails[i].mv, 1};
      ok = rpmhSend(a, v, 3) && ok;
      gts8_wifi_stats[4] = gts8_wifi_stats[4] | (1u << (16 + i));
      LOG("rails: voted %s %u mV at %05x", kRails[i].rpmh, kRails[i].mv, res.address);
    }
    if (bcm) {
      // The PCIe NoC's bus clock manager (sm8450 interconnect: SN7 = qns_pcie_mem_noc). vote = ceil(ceil(kBps * width / 16) * 1000 /
      // unit), the unit and width from the BCM's aux data; commit and valid bits as the interconnect driver sends them.
      QcomRpmhResource res;
      if (!qcom_cmd_db_find(db, kCmdDbSize, "SN7", &res)) {
        uint32_t vote = 0x400;
        if (res.level_count >= 3 && (res.levels[0] | uint32_t(res.levels[1]) << 16) && res.levels[2]) {
          const uint64_t unit = res.levels[0] | uint32_t(res.levels[1]) << 16, kBps = 2000000;
          const uint64_t x = (((kBps * res.levels[2] + 15) / 16) * 1000 + unit - 1) / unit;
          vote = x < 1 ? 1 : x > 0x3fff ? 0x3fff : uint32_t(x);
        }
        const uint32_t a = res.address, v = 1u << 30 | 1u << 29 | vote << 14 | vote;
        rpmhSend(&a, &v, 1);
        gts8_wifi_stats[27] = vote | 0x80000000u;
        LOG("noc: SN7 voted %u at %05x", vote, res.address);
      } else {
        LOG("noc: SN7 not in the command DB");
      }
    }
  }
  if (db) IOFreeData(db, kCmdDbSize);
  return ok;
}

// gts8-wifi=<n> with gts8-wifi-aon=1 only: smpe2 (pmr735a S2) on at 1.012 V through the apps RSC, before WLAN_EN rises. In the vendor
// DT its one consumer is cnss vdd-wlan-aon (qcom,vdd-wlan-aon-config 1012000 uV); Bluetooth's supplies do not include it, so with
// Android's cnss absent nothing turns it on. It is the only rail this probe ever votes besides the PCIe PHY LDOs. The regulator
// peripherals are not in the apps SPMI APID map (v75), so its state cannot be read back; cmd-db's entry and the TCS registers are
// logged before the vote and the TCS once it is sent.
void aonVote() {
  constexpr uint32_t kAonMv = 1012;
  uint8_t *db = static_cast<uint8_t *>(IOMallocData(kCmdDbSize));
  const vm_offset_t dbw = ml_io_map(kCmdDb, kCmdDbSize), rsc = ml_io_map(kRsc, 0x10000);
  if (!db || !dbw || !rsc) { LOG("aon: cmd-db or RSC not mapped, smpe2 NOT voted"); if (db) IOFreeData(db, kCmdDbSize); return; }
  for (uint32_t i = 0; i < kCmdDbSize; i += 4) { const uint32_t w = rd(dbw, i); memcpy(db + i, &w, 4); }
  QcomRpmhResource res;
  const int found = qcom_cmd_db_find(db, kCmdDbSize, "smpe2", &res);
  IOFreeData(db, kCmdDbSize);
  if (found) { LOG("aon: smpe2 not in cmd-db (%d), NOT voted", found); return; }
  LOG("aon: cmd-db smpe2 at %05x, %u aux words: %04x %04x %04x %04x", res.address, res.level_count, res.levels[0], res.levels[1],
      res.levels[2], res.levels[3]);
  const QcomRscLayout l = qcom_rsc_layout(rd(rsc, 0));
  const uint32_t base = 0xd00 + l.tcs_stride * kTcs;
  auto tcsLog = [&](const char *when) {
    LOG("aon: TCS %u %s: drv id %08x control %08x status %08x enable %08x cmd0 addr %05x data %08x, irq status %08x", kTcs, when,
        rd(rsc, 0), rd(rsc, base + l.control), rd(rsc, base + l.status), rd(rsc, base + l.cmd_enable), rd(rsc, base + l.cmd_addr),
        rd(rsc, base + l.cmd_data), rd(rsc, 0xd00 + l.irq_status));
  };
  tcsLog("before");
  // mode (HPM), voltage, enable, as the RPMh regulator driver sends them; one request each
  const uint32_t a[3] = {res.address + 8, res.address, res.address + 4}, v[3] = {7, kAonMv, 1};
  LOG("aon: voting smpe2 mode 7 at %05x, %u mV at %05x, enable at %05x", a[0], kAonMv, a[1], a[2]);
  rpmhSend(a, v, 3);
  tcsLog("after");
  IOSleep(10);
  LOG("aon: smpe2 voted on (%u mV)", kAonMv);
}

// gts8-wifi=1 gts8-wifi-aon=2: the same vote and nothing else. v70 and v77 stopped within the 2 s between two log writes, in which smpe2 had been
// voted and WLAN_EN had risen, so it is not known which of the two stopped them. Here WLAN_EN is not touched: the three requests (mode,
// voltage, enable) go out one by one, each written to the log first and followed until the RSC reports it done, then 10 s of lines.
extern "C" volatile uint64_t gts8_log_sequence;   // LegacyDisplayProbe27.cpp: one per log round (2 s) once it is on disk
void aonFlush() {   // what was printed so far is on the disk: three log rounds, at most 20 s
  if (gMode >= 5) return;   // the driver (gts8-wifi=5): these steps are known to work
  const uint64_t want = gts8_log_sequence + 3;
  for (unsigned i = 0; i < 100 && gts8_log_sequence < want; ++i) IOSleep(200);
}
void aonOnly() {
  constexpr uint32_t kAonMv = 1012;
  uint8_t *db = static_cast<uint8_t *>(IOMallocData(kCmdDbSize));
  const vm_offset_t dbw = ml_io_map(kCmdDb, kCmdDbSize), rsc = ml_io_map(kRsc, 0x10000);
  QcomRpmhResource res;
  int found = -1;
  if (db && dbw) {
    for (uint32_t i = 0; i < kCmdDbSize; i += 4) { const uint32_t w = rd(dbw, i); memcpy(db + i, &w, 4); }
    found = qcom_cmd_db_find(db, kCmdDbSize, "smpe2", &res);
  }
  if (db) IOFreeData(db, kCmdDbSize);
  if (found || !rsc) { LOG("aon step: smpe2 not in cmd-db (%d) or RSC not mapped: nothing sent", found); return; }
  const QcomRscLayout l = qcom_rsc_layout(rd(rsc, 0));
  const uint32_t base = 0xd00 + l.tcs_stride * kTcs;
  const struct { const char *what; uint32_t address, value; } steps[3] = {
      {"mode 7 (high power)", res.address + 8, 7}, {"1012 mV", res.address, kAonMv}, {"enable", res.address + 4, 1}};
  LOG("aon step: smpe2 at %05x, WLAN_EN %u and stays so", res.address, rd(tlmmPin[0], 4) & 1u);
  for (const auto &step : steps) {
    LOG("aon step: next: %s (%05x = %u); if the log ends here, this request stopped the board", step.what, step.address, step.value);
    aonFlush();
    QcomRpmhWrite writes[16];
    const unsigned n = qcom_rpmh_active_request(&l, kTcs, &step.address, &step.value, 1, writes, 16);
    for (unsigned i = 0; i < n; ++i) wr(rsc, 0xd00 + writes[i].offset, writes[i].value);
    unsigned ms = 0;
    bool done = false;
    for (; ms < 100 && !done; ++ms) { IOSleep(1); done = rd(rsc, 0xd00 + l.irq_status) & (1u << kTcs); }
    const uint32_t status = rd(rsc, base + l.status), control = rd(rsc, base + l.control);
    const unsigned m = qcom_rpmh_finish(&l, kTcs, writes, 16);
    for (unsigned i = 0; i < m; ++i) wr(rsc, 0xd00 + writes[i].offset, writes[i].value);
    LOG("aon step: %s: %s after %u ms, TCS status %08x control %08x", step.what, done ? "DONE" : "no done seen", ms, status, control);
    aonFlush();
  }
  for (unsigned i = 1; i <= 10; ++i) { IOSleep(1000); LOG("aon step: %u s after the vote, still running", i); }
  LOG("aon step: PASS: smpe2 voted on, WLAN_EN %u; nothing more is done", rd(tlmmPin[0], 4) & 1u);
}

// ---- Firmware: gts8-firmware/wifi/<name> entries of the addon (NGPUADD2, as Gts8BluetoothProbe.cpp reads them), else a file ----
struct FirmwareFile { char name[40]; uint8_t *data; uint32_t size; };
FirmwareFile gFiles[8];
unsigned gFileCount;
constexpr char kPrefix[] = "gts8-firmware/wifi/";
void preloadFirmware() {
  const uint8_t *a = nullptr;
  uint64_t n = 0;
  if (!native_ram_block_gpu_addon(&a, &n) || !a || n < 24 || memcmp(a, "NGPUADD2", 8)) { LOG("firmware: no addon"); return; }
  uint32_t count;
  memcpy(&count, a + 8, 4);
  uint64_t at = 24;
  for (uint32_t i = 0; i < count && at + 24 <= n; ++i) {
    uint32_t plen, mode;
    uint64_t bytes, packed;
    memcpy(&plen, a + at, 4); memcpy(&mode, a + at + 4, 4); memcpy(&bytes, a + at + 8, 8); memcpy(&packed, a + at + 16, 8);
    at += 24;
    if (!plen || plen > 160 || at + plen > n) { LOG("firmware: malformed addon"); return; }
    const char *path = reinterpret_cast<const char *>(a + at);
    at += (plen + 7) & ~7u;
    if (packed > n - at) { LOG("firmware: malformed addon"); return; }
    const uint8_t *z = a + at;
    at += (packed + 7) & ~7ull;
    const size_t prefix = sizeof(kPrefix) - 1;
    if (plen <= prefix + 1 || strncmp(path, kPrefix, prefix) || path[plen - 1] || plen - 1 - prefix >= sizeof(gFiles[0].name)) continue;
    if (!bytes || bytes > (16u << 20) || packed < 2 || gFileCount == sizeof(gFiles) / sizeof(gFiles[0])) continue;
    uint8_t *out = static_cast<uint8_t *>(IOMallocData(bytes));
    if (!out) continue;
    uint64_t zAt = 2, done = 0;
    bool last = false;
    while (!last && zAt + 5 <= packed) {
      const uint8_t h = z[zAt];
      last = h & 1;
      if (h & 6) break;   // not a stored block
      uint16_t len, nlen;
      memcpy(&len, z + zAt + 1, 2); memcpy(&nlen, z + zAt + 3, 2);
      zAt += 5;
      if (uint16_t(~nlen) != len || zAt + len > packed || done + len > bytes) break;
      memcpy(out + done, z + zAt, len);
      zAt += len; done += len;
    }
    if (done != bytes) { IOFreeData(out, bytes); continue; }
    FirmwareFile &f = gFiles[gFileCount++];
    memcpy(f.name, path + prefix, plen - 1 - prefix + 1);
    f.data = out; f.size = uint32_t(bytes);
    LOG("firmware: addon file %s, %u bytes", f.name, f.size);
  }
}
// 1 from the addon, 2 from a file, 0 not found.
int firmwareGet(const char *name, const uint8_t **data, uint32_t *size) {
  for (unsigned i = 0; i < gFileCount; ++i)
    if (!strcmp(gFiles[i].name, name)) { *data = gFiles[i].data; *size = gFiles[i].size; return 1; }
  uint8_t *buffer = nullptr;
  size_t bytes = 0;
  const int e = gts8_wifi_file_read(name, &buffer, &bytes);
  if (!e) { *data = buffer; *size = uint32_t(bytes); return 2; }
  return 0;
}

// ---- The look (gts8-wifi=1, and the start of every stage) ----
uint32_t branchesOff() {
  uint32_t off = 0;
  for (unsigned i = 0; i < sizeof kBranches / sizeof kBranches[0]; ++i)
    if (rd(gcc, kBranches[i]) & 0x80000000u) off |= 1u << i;
  return off;
}
void look() {
  const uint32_t gdsc = rd(gcc, kGdsc), off = branchesOff();
  gts8_wifi_stats[1] = gdsc;
  gts8_wifi_stats[2] = off;
  gts8_wifi_stats[3] = pinWord();
  LOG("look: GDSC %08x votes %08x/%08x branches off %03x clkref %08x pipe mux %08x; pins WLAN_EN %u PERST# %u CLKREQ# %u WAKE# %u "
      "(ctl %03x %03x %03x %03x), BT_EN/SW_CTRL not read", gdsc, rd(gcc, kVote8), rd(gcc, kVote0), off, rd(gcc, kClkref), rd(gcc, kPipeMux),
      pinIo(kWlanEn), pinIo(kPerst), pinIo(kClkReq), pinIo(kWake), rd(pinBase(kWlanEn), 0) & 0x3ff, rd(pinBase(kPerst), 0) & 0x3ff,
      rd(pinBase(kClkReq), 0) & 0x3ff, rd(pinBase(kWake), 0) & 0x3ff);
  // slv_axi, mstr_axi, cfg_ahb, aux running and the GDSC on: the controller can be read
  if ((gdsc & 0x80000000u) && !(off & 0xf)) {
    LOG("look: PARF LTSSM %08x PHY_CTRL %08x DBI id %08x link %08x debug %08x/%08x", rd(parf, kParfLtssm), rd(parf, kParfPhyCtrl),
        rd(dbi, 0), rd(dbi, kLinkStatus), rd(dbi, kPortDebug0), rd(dbi, kPortDebug1));
  } else {
    LOG("look: controller not read (GDSC %s, bus clocks %s)", gdsc & 0x80000000u ? "on" : "off", off & 0xf ? "off" : "on");
  }
}

// gts8-wifi=1 gts8-wifi-aon=3: what Android's cnss has ready before it raises WLAN_EN, then WLAN_EN, and nothing of PCIe. v174a voted smpe2 alone with
// WLAN_EN low and ran on, so v70 and v77 stopped when the chip's WLAN part came up with only that rail asked for. The other five are shared
// with the SoC: they are asked for at the vendor DT's voltages (cnss-qca6490 vdd-wlan-*-config, inside each regulator's own limits) and in
// high-power mode. RPMh takes the highest vote of all, so this can only raise them. One rail at a time, written to the log first.
// With gts8-wifi-aon=3: what comes next is on the disk before it is done (v176a reset the board somewhere between WLAN_EN and the first PCIe line).
void mark(const char *next) {
  if (gAonOnly != 2) return;
  LOG("mark: next: %s; if the log ends here, that stopped the board", next);
  aonFlush();
}
bool voteSixRails() {
  uint8_t *db = static_cast<uint8_t *>(IOMallocData(kCmdDbSize));
  const vm_offset_t dbw = ml_io_map(kCmdDb, kCmdDbSize), rsc = ml_io_map(kRsc, 0x10000);
  QcomRpmhResource res[6];
  bool ok = db && dbw && rsc;
  if (ok) {
    for (uint32_t i = 0; i < kCmdDbSize; i += 4) { const uint32_t w = rd(dbw, i); memcpy(db + i, &w, 4); }
    for (unsigned i = 0; i < 6; ++i) {
      const int found = qcom_cmd_db_find(db, kCmdDbSize, kRails[i].rpmh, &res[i]);
      if (found) { LOG("rails step: %s not in cmd-db (%d)", kRails[i].rpmh, found); ok = false; }
    }
  }
  if (db) IOFreeData(db, kCmdDbSize);
  if (!ok) { LOG("rails step: nothing sent"); return false; }
  const QcomRscLayout l = qcom_rsc_layout(rd(rsc, 0));
  const uint32_t base = 0xd00 + l.tcs_stride * kTcs;
  for (unsigned i = 0; i < 6; ++i) {
    const uint32_t a[3] = {res[i].address, res[i].address + 8, res[i].address + 4}, v[3] = {kRails[i].mv, 7, 1};   // voltage, mode, enable
    LOG("rails step: next: %s %s at %05x: %u mV, high power, on; if the log ends here, this rail stopped the board", kRails[i].rpmh, kRails[i].name,
        res[i].address, kRails[i].mv);
    aonFlush();
    unsigned idle = 0;
    for (unsigned c = 0; c < 3; ++c) {
      QcomRpmhWrite writes[16];
      const unsigned n = qcom_rpmh_active_request(&l, kTcs, &a[c], &v[c], 1, writes, 16);
      for (unsigned k = 0; k < n; ++k) wr(rsc, 0xd00 + writes[k].offset, writes[k].value);
      for (unsigned ms = 0; ms < 20; ++ms) { IOSleep(1); if (rd(rsc, base + l.status) & 1u) { ++idle; break; } }
      const unsigned m = qcom_rpmh_finish(&l, kTcs, writes, 16);
      for (unsigned k = 0; k < m; ++k) wr(rsc, 0xd00 + writes[k].offset, writes[k].value);
    }
    LOG("rails step: %s: %u of 3 requests left the TCS idle", kRails[i].rpmh, idle);
    ok = ok && idle == 3;
  }
  return ok;
}
void railsAndEnable() {
  if (!voteSixRails()) { LOG("enable step: not all rails were taken: WLAN_EN stays low"); return; }
  setPin(kPerst, 1u | 1u << 9, 0);
  setPin(kClkReq, 3u | 1u << 2, -1);
  setPin(kWake, 3u, -1);
  LOG("enable step: all six rails asked for; WLAN_EN %u BT_EN %u SW_CTRL %u CLKREQ# %u WAKE# %u", pinIo(kWlanEn), pinIo(kBtEn), pinIo(kSwCtrl),
      pinIo(kClkReq), pinIo(kWake));
  LOG("enable step: next: WLAN_EN up; if the log ends here, switching the chip on stopped the board");
  aonFlush();
  const uint32_t xoCtl = 1u | 7u << 6;
  setPin(kXo, xoCtl | 1u << 9, 1);
  IODelay(200);
  setPin(kWlanEn, 3u | 7u << 6 | 1u << 9, 1);
  IOSleep(5);
  setPin(kXo, xoCtl | 1u << 9, 0);
  for (unsigned i = 0; i <= 10; ++i) {
    LOG("enable step: %u s after WLAN_EN, running: WLAN_EN %u SW_CTRL %u CLKREQ# %u WAKE# %u BT_EN %u", i, pinIo(kWlanEn), pinIo(kSwCtrl), pinIo(kClkReq),
        pinIo(kWake), pinIo(kBtEn));
    IOSleep(1000);
  }
  LOG("enable step: PASS: the chip's WLAN part is on and the board runs; PCIe is not touched");
}

// ---- M1: power and link ----
void pulseReset(uint32_t bcr) {
  setClr(gcc, bcr, 1u, 0);
  IODelay(1000);
  setClr(gcc, bcr, 0, 1u);
  IODelay(1000);
}
uint8_t findCap(vm_offset_t space, uint8_t id) {
  uint8_t cap = uint8_t(rd(space, 0x34) & 0xfc);
  for (unsigned guard = 0; cap >= 0x40 && guard < 48; ++guard) {
    const uint32_t w = rd(space, cap);
    if ((w & 0xff) == id) return cap;
    cap = uint8_t((w >> 8) & 0xfc);
  }
  return 0;
}
bool powerAndLink() {
  // 1. Rails, read only; the PCIe PHY LDOs (shared with the UFS and USB PHYs) are voted only when the PMIC says they are off.
  const unsigned off = readRails();
  unsigned vote = 0;
  for (unsigned i = 0; i < kRailCount; ++i)
    if ((off & (1u << i)) && kRails[i].phy) vote |= 1u << i;
  if (off & ~vote) LOG("rails: %x read off; WCN6855 rails are never voted here (Bluetooth runs on them)", off & ~vote);
  if (vote) { rpmhVote(vote, false); IOSleep(5); readRails(); }
  if (gAonVote) aonVote();
  // gts8-wifi=2..4 gts8-wifi-aon=3: all six rails first (v175a: with them WLAN_EN no longer stops the board), then the link and the firmware.
  if (gAonOnly == 2) {
    if (!voteSixRails()) { LOG("stop: not all WLAN rails were taken"); stage(-kWlanEnHigh); return false; }
    LOG("power: next: WLAN_EN, then the PCIe link, with all six rails; if the log ends here, one of them stopped the board");
    aonFlush();
  }

  // 2. WLAN_EN: PERST# held low, CLKREQ# to its PCIe function, WAKE# an input; WLAN_EN low 150 ms (the chip may still run what an earlier
  // start left), then high with the XO request raised around the edge (cnss: xo-clk-gpio), and the power-up delay.
  setPin(kPerst, 1u | 1u << 9, 0);
  setPin(kClkReq, 3u | 1u << 2, -1);
  setPin(kWake, 3u, -1);
  LOG("power: before: WLAN_EN %u BT_EN %u SW_CTRL %u CLKREQ# %u WAKE# %u", pinIo(kWlanEn), pinIo(kBtEn), pinIo(kSwCtrl), pinIo(kClkReq),
      pinIo(kWake));
  if (gWlanLow || (pinIo(kWlanEn) & 1u)) {
    setPin(kWlanEn, 1u | 7u << 6 | 1u << 9, 0);
    IOSleep(gWlanLow ? gWlanLow : 150);
  }
  // XO request GPIO 204 as mainline's sm8450-hdk xo-clk-state: GPIO function, 16 mA, pull-down, output.
  const uint32_t xoCtl = 1u | 7u << 6;
  setPin(kXo, xoCtl | 1u << 9, 1);
  IODelay(200);
  setPin(kWlanEn, 3u | 7u << 6 | 1u << 9, 1);
  IOSleep(5);
  if (!gXoHold) setPin(kXo, xoCtl | 1u << 9, 0);
  IOSleep(60);
  if (gAonOnly == 2) { LOG("power: WLAN_EN is up, next: the PCIe controller and the link"); aonFlush(); }
  LOG("power: WLAN_EN %u (ctl %03x) PERST# %u CLKREQ# %u (ctl %03x) WAKE# %u SW_CTRL %u BT_EN %u XO %u (ctl %03x)", pinIo(kWlanEn),
      rd(pinBase(kWlanEn), 0) & 0x3ff, pinIo(kPerst), pinIo(kClkReq), rd(pinBase(kClkReq), 0) & 0x3ff, pinIo(kWake), pinIo(kSwCtrl),
      pinIo(kBtEn), pinIo(kXo), rd(pinBase(kXo), 0) & 0x3ff);
  if (!(pinIo(kWlanEn) & 2u)) { LOG("stop: WLAN_EN does not read back high (pin write dropped?)"); stage(-kWlanEnHigh); return false; }
  stage(kWlanEnHigh);

  // 3. The PCIe0 GDSC (RETAIN_FF on, SW_COLLAPSE off).
  mark("1 of 8: the PCIe power domain, its clocks and resets");
  setClr(gcc, kGdsc, 1u << 11, 1u);
  if (!waitBits(gcc, kGdsc, 0x80000000u, 0x80000000u, 10000)) { LOG("stop: PCIe0 GDSC stays off (%08x)", rd(gcc, kGdsc)); stage(-kGdscOn); return false; }
  stage(kGdscOn);

  // 4. Sources (an RCG takes a new CFG on CMD bit 0), the pipe mux parked on TCXO until the PHY runs, the branch votes, clkref.
  setClr(gcc, kAuxRcg + 4, 0, 0x371fu);
  setClr(gcc, kAuxRcg, 1u, 0);
  setClr(gcc, kRchngRcg + 4, 1u << 8 | 11u, 0x371fu);
  setClr(gcc, kRchngRcg, 1u, 0);
  waitBits(gcc, kAuxRcg, 1u, 0, 1000);
  waitBits(gcc, kRchngRcg, 1u, 0, 1000);
  setClr(gcc, kPipeMux, 2u, 3u);
  setClr(gcc, kVote8, kVote8Bits, 0);
  setClr(gcc, kVote0, kVote0Bits, 0);
  setClr(gcc, kClkref, 1u, 0);
  IODelay(200);
  const uint32_t offAfter = branchesOff();
  gts8_wifi_stats[23] = rd(gcc, kGdsc) >> 24 | offAfter << 8;
  LOG("clocks: votes %08x/%08x branches off %03x (pipe expected until the PHY runs) clkref %08x aux rcg %08x/%08x rchng %08x/%08x",
      rd(gcc, kVote8), rd(gcc, kVote0), offAfter, rd(gcc, kClkref), rd(gcc, kAuxRcg), rd(gcc, kAuxRcg + 4), rd(gcc, kRchngRcg),
      rd(gcc, kRchngRcg + 4));
  // aggre_noc_pcie_0 (6) and ddrss_pcie_sf_tbu (7) have no reliable halt status (BRANCH_HALT_SKIP)
  if (offAfter & ~((1u << kPipeBranch) | (1u << 6) | (1u << 7))) { LOG("stop: PCIe0 clocks stay off"); stage(-kClocksOn); return false; }
  pulseReset(kPcieBcr);
  pulseReset(kPhyBcr);
  IODelay(1000);   // "Wait for reset to complete, required on SM8450" (pcie-qcom.c)
  stage(kClocksOn);

  // 5. qcom_pcie_init_2_7_0 after its resets, before the PHY powers on.
  wr(parf, kParfDeviceType, 4u);                      // root complex
  setClr(parf, kParfPhyCtrl, 0, 1u);                  // PHY_TEST_PWR_DOWN off
  wr(parf, kParfDbiBase, uint32_t(kDbi));             // qcom_pcie_configure_dbi_atu_base
  wr(parf, kParfDbiBaseHi, uint32_t(kDbi >> 32));
  wr(parf, kParfAtuBase, uint32_t(kAtu));
  wr(parf, kParfAtuBaseHi, uint32_t(kAtu >> 32));
  wr(parf, kParfSlvSpace, 0);
  wr(parf, kParfSlvSpaceHi, 0x80000000u);
  setClr(parf, kParfSysCtrl, 0, 1u << 29);            // MAC_PHY_POWERDOWN_IN_P2_D_MUX_EN off
  setClr(parf, kParfMhiClockReset, 1u << 4, 0);       // BYPASS
  setClr(parf, kParfPmCtrl, 0, 1u << 5);              // REQ_NOT_ENTR_L1 off
  setClr(parf, kParfAxiHalt, 1u << 31, 0);            // AXI master write address halt enable
  stage(kParfReady);

  mark("2 of 8: the PCIe PHY");
  // 6. qmp_pcie_power_on: the vendor sequence, the pipe clock from the PHY, out of reset, start, PHYSTATUS low.
  using namespace gts8_wifi_phy;
  for (const Init &e : kSequence) wr(phy, e.offset, e.value);
  setClr(gcc, kPipeMux, 0, 3u);
  wr(phy, kSwReset, 0);
  wr(phy, kStartControl, 3u);
  IODelay(1000);
  unsigned polls = 0;
  const bool ready = waitBits(phy, kPcsStatus1, 1u << 6, 0, 10000, &polls);
  gts8_wifi_stats[22] = (rd(phy, kPcsStatus1) & 0xffffu) | polls << 16;
  LOG("phy: %u writes, PCS_STATUS1 %08x after %u us, pipe branch %08x", unsigned(sizeof kSequence / sizeof kSequence[0]) + 2,
      rd(phy, kPcsStatus1), polls, rd(gcc, kBranches[kPipeBranch]));
  if (!ready) { LOG("stop: PHY not ready (PHYSTATUS stays high)"); stage(-kPhyReady); return false; }

  // 7. qcom_pcie_config_sid_1_9_0: requester 0x100 (bus 1, the endpoint) -> stream offset 1 (0x1c01); requester 0 -> offset 0. The table
  // is hashed by a CRC-8 (polynomial 7, MSB first) of the requester ID's two bytes, high one first.
  for (unsigned i = 0; i < 256; ++i) wr(parf, kParfBdfToSid + 4 * i, 0);
  setClr(parf, kParfBdfToSidCfg, 0, 1u);
  {
    uint8_t crc = 0;
    const uint8_t bytes[2] = {0x01, 0x00};
    for (uint8_t byte : bytes) {
      crc ^= byte;
      for (int bit = 0; bit < 8; ++bit) crc = (crc & 0x80) ? uint8_t((crc << 1) ^ 7) : uint8_t(crc << 1);
    }
    wr(parf, kParfBdfToSid + 4u * crc, 0x100u << 16 | 1u << 8);
  }

  mark("3 of 8: the root port's registers");
  // 8. The root port: bus numbers, memory and bus master, the target speed (dw_pcie_link_set_max_speed, the vendor's Gen2).
  wr(dbi, kBusNumbers, 0x00010100);
  setClr(dbi, kCommand, 0x6u, 0);
  if (const uint8_t pcie = findCap(dbi, 0x10)) {
    setClr(dbi, 0x8bc, 1u, 0);   // DBI_RO_WR_EN
    setClr(dbi, pcie + 0x0c, gGen, 0xfu);
    setClr(dbi, pcie + 0x30, gGen, 0xfu);
    setClr(dbi, 0x8bc, 0, 1u);
  }
  stage(kPhyReady);

  // 9. qcom_ep_reset_deassert: PERST# low for at least 100 ms, then high; the LTSSM (qcom_pcie_2_3_2_ltssm_enable); L0. A failed
  // attempt (gts8-wifi-retry) turns the LTSSM off, holds PERST#, cycles WLAN_EN with the XO request, and tries again for longer.
  mark("4 of 8: PERST# up and link training with the chip");
  IOSleep(100);
  bool up = false;
  for (unsigned attempt = 1; attempt <= gRetry && !up; ++attempt) {
    if (attempt > 1) {
      setClr(parf, kParfLtssm, 0, 1u << 8);
      setPin(kPerst, 1u | 1u << 9, 0);
      setPin(kWlanEn, 1u | 7u << 6 | 1u << 9, 0);
      IOSleep(200);
      const uint32_t xo = 1u | 7u << 6;
      setPin(kXo, xo | 1u << 9, 1);
      IODelay(200);
      setPin(kWlanEn, 3u | 7u << 6 | 1u << 9, 1);
      IOSleep(5);
      if (!gXoHold) setPin(kXo, xo | 1u << 9, 0);
      IOSleep(200);
      LOG("link: attempt %u: WLAN_EN cycled (%u), SW_CTRL %u CLKREQ# %u", attempt, pinIo(kWlanEn), pinIo(kSwCtrl), pinIo(kClkReq));
    }
    const uint32_t clkreqBefore = pinIo(kClkReq);
    setPin(kPerst, 1u | 1u << 9, 1);
    IODelay(1000);
    stage(kPerstReleased);
    setClr(parf, kParfLtssm, 1u << 8, 0);
    // The LTSSM states the port passes through (DETECT_QUIET 0, DETECT_ACT 1, POLL_ACTIVE 2, POLL_COMPLIANCE 3, POLL_CONFIG 4,
    // CFG_* 6-0x10, L0 0x11, RCVRY_* 0x0d-0x10 ...): a port that never leaves 0/1 has seen no receiver on the lane.
    uint8_t states[24];
    uint16_t times[24];
    unsigned changes = 0;
    uint8_t lastState = 0xff;
    const unsigned limit = attempt == 1 ? 1000 : 2000;
    const uint64_t t0 = nowMs();
    unsigned ms = 0;
    for (; ms < limit; ++ms) {
      const uint32_t d0 = rd(dbi, kPortDebug0), d1 = rd(dbi, kPortDebug1);
      const uint8_t state = uint8_t(d0 & 0x3f);
      if (state != lastState && changes < 24) { states[changes] = state; times[changes] = uint16_t(nowMs() - t0); ++changes; lastState = state; }
      if ((d1 & (1u << 4)) && !(d1 & (1u << 29)) && state == 0x11) { up = true; break; }
      // the detect pass is short: look again a few times within this millisecond
      for (unsigned k = 0; k < 4 && changes < 24; ++k) {
        IODelay(200);
        const uint8_t again = uint8_t(rd(dbi, kPortDebug0) & 0x3f);
        if (again != lastState) { states[changes] = again; times[changes] = uint16_t(nowMs() - t0); ++changes; lastState = again; }
      }
    }
    gts8_wifi_stats[5] = uint32_t(nowMs() - t0);
    gts8_wifi_stats[6] = rd(dbi, kPortDebug0);
    gts8_wifi_stats[7] = rd(dbi, kPortDebug1);
    char trail[24 * 10 + 1];
    unsigned at = 0;
    for (unsigned i = 0; i < changes && at + 10 < sizeof trail; ++i) {
      static const char hex[] = "0123456789abcdef";
      trail[at++] = hex[states[i] >> 4]; trail[at++] = hex[states[i] & 15]; trail[at++] = '@';
      unsigned t = times[i], digits = 1;
      for (unsigned v = t; v >= 10; v /= 10) ++digits;
      for (unsigned d = digits; d--;) { trail[at + d] = char('0' + t % 10); t /= 10; }
      at += digits;
      trail[at++] = ' ';
    }
    trail[at] = 0;
    const uint8_t pcie = findCap(dbi, 0x10);
    const uint32_t link = pcie ? rd(dbi, pcie + 0x10) : 0;
    gts8_wifi_stats[8] = link;
    gts8_wifi_stats[31] = (link >> 16 & 0xf) | (link >> 20 & 0x3f) << 4;
    LOG("link: attempt %u %s after %u ms: debug %08x/%08x LTSSM %08x link control/status %08x (Gen%u x%u), PERST# %u, CLKREQ# %u -> %u, "
        "WAKE# %u SW_CTRL %u; states %s", attempt, up ? "up" : "DOWN", gts8_wifi_stats[5], gts8_wifi_stats[6], gts8_wifi_stats[7],
        rd(parf, kParfLtssm), link, link >> 16 & 0xf, link >> 20 & 0x3f, pinIo(kPerst), clkreqBefore, pinIo(kClkReq), pinIo(kWake),
        pinIo(kSwCtrl), trail);
  }
  if (!up) { stage(-kLinkUp); return false; }
  stage(kLinkUp);

  mark("5 of 8: the link is UP; the config window and the chip's ID");
  // 10. Outbound iATU region 0 (unrolled at the ATU base, 0x200 per region): the 1 MiB config window as type 0 accesses to bus 1 device 0.
  wr(atu, 0x08, uint32_t(kConfig));
  wr(atu, 0x0c, uint32_t(kConfig >> 32));
  wr(atu, 0x10, uint32_t(kConfig + 0xfffff));
  wr(atu, 0x20, uint32_t((kConfig + 0xfffff) >> 32));
  wr(atu, 0x14, 1u << 24);
  wr(atu, 0x18, 0);
  wr(atu, 0x00, 0x4);
  wr(atu, 0x04, 1u << 31);
  for (unsigned i = 0; i < 5 && !(rd(atu, 0x04) & (1u << 31)); ++i) IODelay(10);
  const uint32_t id = rd(cfg, 0);
  gts8_wifi_stats[9] = id;
  LOG("endpoint: %04x:%04x class %08x (expected 17cb:1103, WCN6855/QCA6490)", id & 0xffff, id >> 16, rd(cfg, 8));
  if ((id & 0xffff) != 0x17cb) { stage(-kEndpointId); return false; }
  stage(kEndpointId);
  return true;
}

// M1 complete: the MEM window forwarded to bus 1 (root port memory base/limit, outbound iATU region 1), BAR0 sized and placed in it,
// memory decoding and bus mastering on, the MHI registers read.
bool assignBar() {
  mark("6 of 8: the memory window and BAR0");
  const vm_offset_t r1 = atu + 0x200;
  wr(r1, 0x08, uint32_t(kMemBase));
  wr(r1, 0x0c, uint32_t(kMemBase >> 32));
  wr(r1, 0x10, uint32_t(kMemBase + kMemSize - 1));
  wr(r1, 0x20, uint32_t((kMemBase + kMemSize - 1) >> 32));
  wr(r1, 0x14, uint32_t(kMemBase));
  wr(r1, 0x18, uint32_t(kMemBase >> 32));
  wr(r1, 0x00, 0x0);
  wr(r1, 0x04, 1u << 31);
  for (unsigned i = 0; i < 5 && !(rd(r1, 0x04) & (1u << 31)); ++i) IODelay(10);
  wr(dbi, kMemWindow, uint32_t(((kMemBase + kMemSize - 1) & 0xfff00000u) | ((kMemBase >> 16) & 0xfff0u)));
  const uint32_t saved = rd(cfg, 0x10);
  wr(cfg, 0x10, 0xffffffffu);
  const uint32_t mask = rd(cfg, 0x10);
  wr(cfg, 0x10, saved);
  const uint32_t size = ~(mask & ~0xfu) + 1;
  gts8_wifi_stats[11] = size;
  if (!(mask & ~0xfu) || !size || size > kMemSize) { LOG("stop: BAR0 mask %08x", mask); stage(-kBarAssigned); return false; }
  const uint32_t address = uint32_t((kMemBase + size - 1) & ~uint64_t(size - 1));
  wr(cfg, 0x10, address | (mask & 0xfu));
  if ((mask & 6u) == 4u) wr(cfg, 0x14, 0);
  setClr(cfg, 0x04, 0x6u, 0);
  gts8_wifi_stats[10] = rd(cfg, 0x10);
  gBarBytes = size < 0x200000 ? size : 0x200000;
  mark("7 of 8: the chip's own registers through BAR0");
  bar = ml_io_map(address, gBarBytes);
  if (!bar) { LOG("stop: BAR0 not mapped"); stage(-kBarAssigned); return false; }
  const uint32_t bhi = rd(bar, chip::kBhiOff);
  gts8_wifi_stats[12] = rd(bar, chip::kMhiVer);
  gts8_wifi_stats[13] = rd(bar, chip::kMhiStatus);
  if (bhi && bhi + 0x40 < gBarBytes) {
    gts8_wifi_stats[14] = rd(bar, bhi + 0x28);
    gts8_wifi_stats[15] = rd(bar, bhi + 0x2c);
  }
  LOG("bar0: %08x size %x command %08x; MHI reglen %x version %08x cfg %08x bhi %x bhie %x ctrl %08x status %08x; BHI ee %u status %08x",
      gts8_wifi_stats[10], size, rd(cfg, 0x04), rd(bar, chip::kMhiRegLen), gts8_wifi_stats[12], rd(bar, chip::kMhiCfg), bhi,
      rd(bar, chip::kBhieOff), rd(bar, chip::kMhiCtrl), gts8_wifi_stats[13], gts8_wifi_stats[14], gts8_wifi_stats[15]);
  stage(kBarAssigned);
  return true;
}

// ---- M2: the chip's reset and the firmware download ----
uint32_t gWindow = 0xffffffffu;
uint32_t chipRead(uint32_t off) {
  if (off < chip::kWindowStart) return rd(bar, off);
  const uint32_t window = (off >> 19) & 0x3fu;
  if (window != gWindow) { wr(bar, chip::kWindowReg, chip::kWindowEnable | window); (void)rd(bar, chip::kWindowReg); gWindow = window; }
  return rd(bar, chip::kWindowStart + (off & chip::kWindowMask));
}
void chipWrite(uint32_t off, uint32_t value) {
  if (off < chip::kWindowStart) { wr(bar, off, value); return; }
  const uint32_t window = (off >> 19) & 0x3fu;
  if (window != gWindow) { wr(bar, chip::kWindowReg, chip::kWindowEnable | window); (void)rd(bar, chip::kWindowReg); gWindow = window; }
  wr(bar, chip::kWindowStart + (off & chip::kWindowMask), value);
}
// ath11k_pci_sw_reset(power_on = true) for WCN6855 (no fix_l1ss).
void chipReset() {
  gWindow = 0xffffffffu;
  IOSleep(100);
  uint32_t v = chipRead(chip::kLtssm);
  for (unsigned i = 0; v != chip::kLtssmValue && i < 5; ++i) {
    if (v == 0xffffffffu) IOSleep(5);
    chipWrite(chip::kLtssm, chip::kLtssmValue);
    v = chipRead(chip::kLtssm);
  }
  const uint32_t ltssm = v;
  chipWrite(chip::kHotReset, chipRead(chip::kHotReset) | chip::kHotResetValue);
  const uint32_t hot = chipRead(chip::kHotReset);
  IOSleep(5);
  chipWrite(chip::kIntClear, 0xffffffffu);
  chipWrite(chip::kQfpromPwrCtrl, chipRead(chip::kQfpromPwrCtrl) & ~0x4u);
  chipWrite(chip::kTxVecDb, 0); chipWrite(chip::kTxVecStatus, 0); chipWrite(chip::kRxVecDb, 0); chipWrite(chip::kRxVecStatus, 0);
  const uint32_t cookie = chipRead(chip::kQ6Cookie), warm = chipRead(chip::kWarmEntry);
  IOSleep(10);
  chipWrite(chip::kWarmEntry, 0);   // keeps the Q6 off the warm boot path
  IOSleep(10);
  const uint32_t cause = chipRead(chip::kResetCause);   // read-clear
  const uint32_t before = chipRead(chip::kGlobalReset);
  chipWrite(chip::kGlobalReset, before | 1u);
  IOSleep(10);
  chipWrite(chip::kGlobalReset, before & ~1u);
  IOSleep(10);
  const uint32_t after = chipRead(chip::kGlobalReset);
  gts8_wifi_stats[29] = (before & 0xffff) | after << 16;
  gWindow = 0xffffffffu;   // the reset clears the window register
  const uint32_t status = rd(bar, chip::kMhiStatus);
  wr(bar, chip::kMhiCtrl, 2u);   // MHICTRL reset: clears a SYSERR left by the global reset
  IOSleep(10);
  gts8_wifi_stats[24] = chipRead(chip::kTcsrSocHwVersion);
  LOG("chip: ltssm %x hot reset %x cookie %08x warm %08x cause %x global reset %08x -> %08x, MHISTATUS %08x -> %08x, SoC version %08x",
      ltssm, hot, cookie, warm, cause, before, after, status, rd(bar, chip::kMhiStatus), gts8_wifi_stats[24]);
}

// The chip's boot loader takes addresses below 4 GiB only (ath11k allocates the image, the table and the contexts with a 32-bit mask; the
// vendor's IOVA pool is a0000000 + 10000000), and every page macOS owns is above 0x840000000. v176a-v179a offered it 0x84f58f000 and higher,
// and TrustZone reset the board with TZBSP_ERR_FATAL_NOC_ERROR. As the audio buffer (Gts8AudioGraph.cpp, 0xd0000000 + 0xa000), the memory is
// a fixed piece of low DRAM: Android's System RAM b0200000-e05fffff, under no reservation there (the next one starts at d6000000), and not
// given to macOS. Refused when the kernel manages a page of it or when its contents change during a second. Never given back.
// The mapping is write-combined: only aligned words are written or read through it.
constexpr uint64_t kLowPa = 0xd1000000;
constexpr uint32_t kLowBytes = 80 * 1024 * 1024;
static_assert(kLowPa + kLowBytes <= 0xd6000000ull, "the low DRAM piece");
struct Dma { uint8_t *va; uint64_t pa; size_t bytes; };
uint8_t *gLow;
uint32_t gLowUsed;
uint32_t getWord(const uint8_t *at) { return *reinterpret_cast<const volatile uint32_t *>(at); }
void putWord(uint8_t *at, uint32_t v) { *reinterpret_cast<volatile uint32_t *>(at) = v; }
uint64_t getWord64(const uint8_t *at) { return getWord(at) | uint64_t(getWord(at + 4)) << 32; }
void putWord64(uint8_t *at, uint64_t v) { putWord(at, uint32_t(v)); putWord(at + 4, uint32_t(v >> 32)); }
bool lowOpen() {
  if (gLow) return true;
  for (uint32_t at = 0; at < kLowBytes; at += 4096)
    if (pmap_valid_address(kLowPa + at)) { LOG("dma: the kernel manages %llx: refused", (unsigned long long)(kLowPa + at)); return false; }
  IODeviceMemory *memory = IODeviceMemory::withRange(kLowPa, kLowBytes);
  IOMemoryMap *map = memory ? memory->map(kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;   // kept for good
  if (!map) { LOG("dma: the low DRAM is not mapped"); return false; }
  uint8_t *va = reinterpret_cast<uint8_t *>(map->getVirtualAddress());
  uint64_t digest[2];
  for (unsigned pass = 0; pass < 2; ++pass) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (uint32_t at = 0; at < kLowBytes; at += 64) h = (h ^ getWord(va + at)) * 0x100000001b3ull;
    digest[pass] = h;
    if (!pass) IOSleep(1000);
  }
  if (digest[0] != digest[1]) { LOG("dma: something writes to the low DRAM at %llx: refused", (unsigned long long)kLowPa); return false; }
  // lines the firmware may have left in the caches must not land on it later
  for (uint32_t at = 0; at < kLowBytes; at += 64) __asm__ volatile("dc civac, %0" ::"r"(va + at) : "memory");
  barrier();
  gLow = va;
  return true;
}
bool dmaAlloc(Dma &d, size_t bytes) {
  bytes = (bytes + 4095) & ~size_t(4095);
  if (!lowOpen() || bytes > kLowBytes - gLowUsed) return false;
  d.va = gLow + gLowUsed;
  d.pa = kLowPa + gLowUsed;
  d.bytes = bytes;
  gLowUsed += uint32_t(bytes);
  for (size_t at = 0; at < bytes; at += 4) putWord(d.va + at, 0);
  return true;
}
void flush(const Dma &) { barrier(); }   // write-combined: nothing is in the caches

uint32_t barRead(void *, uint32_t reg) { return rd(bar, reg); }
void barWrite(void *, uint32_t reg, uint32_t value) { wr(bar, reg, value); }
void put64(uint32_t low, uint64_t value) { wr(bar, low, uint32_t(value)); wr(bar, low + 4, uint32_t(value >> 32)); }

// The device context arrays and rings (mhi_init_dev_ctxt, ath11k's qca6390 configuration): 128 channel contexts left disabled (the IPCR
// channels 20/21 are M3), two event rings (control 32 elements, irq 1; data 256 elements, irq 2) and the primary command ring; then the
// registers that point the device at them (mhi_init_mmio).
constexpr uint32_t kCtxBytes = 44, kChannels = 128, kEvents = 2, kEl = 16;
constexpr uint32_t kEvOff = kChannels * kCtxBytes, kCmdOff = kEvOff + kEvents * kCtxBytes;
constexpr uint32_t kEvLen[kEvents] = {32 * kEl, 256 * kEl};
void programContexts(Dma &c) {
  uint8_t *va = c.va;
  const uint64_t pa = c.pa;
  auto w32 = [&](uint32_t at, uint32_t v) { putWord(va + at, v); };
  auto w64 = [&](uint32_t at, uint64_t v) { putWord64(va + at, v); };
  for (size_t at = 0; at < c.bytes; at += 4) putWord(va + at, 0);
  uint32_t cur = (kCmdOff + kCtxBytes + 4095) & ~4095u;
  uint64_t evBase[kEvents];
  for (uint32_t i = 0; i < kEvents; ++i) {
    evBase[i] = pa + cur;
    const uint32_t at = kEvOff + i * kCtxBytes;
    w32(at, i == 0 ? 0 : 1u << 16);   // interrupt moderation 0 / 1 ms
    w32(at + 4, 1);                   // MHI_ER_TYPE_VALID
    w32(at + 8, i + 1);               // MSI vector
    w64(at + 12, evBase[i]);
    w64(at + 20, kEvLen[i]);
    w64(at + 28, evBase[i]);                       // read pointer
    w64(at + 36, evBase[i] + kEvLen[i] - kEl);     // write pointer: the whole ring is free for the device
    cur += kEvLen[i];
  }
  const uint64_t cmdBase = pa + cur;
  w64(kCmdOff + 12, cmdBase);
  w64(kCmdOff + 20, 8 * kEl);
  w64(kCmdOff + 28, cmdBase);
  w64(kCmdOff + 36, cmdBase);
  flush(c);
  put64(0x58, pa);              // CCABAP
  put64(0x60, pa + kEvOff);     // ECABAP
  put64(0x68, pa + kCmdOff);    // CRCBAP
  put64(0x80, 0); put64(0x88, 0xffffffffull);   // control base and limit
  put64(0x98, 0); put64(0xa0, 0xffffffffull);   // data base and limit
  wr(bar, chip::kMhiCfg, (rd(bar, chip::kMhiCfg) & ~0xffff0000u) | (kEvents << 16));   // NER = 2, NHWER = 0
  const uint32_t erdb = rd(bar, chip::kErdbOff);
  if (erdb + 8 * kEvents <= gBarBytes)
    for (uint32_t i = 0; i < kEvents; ++i) put64(erdb + 8 * i, evBase[i] + kEvLen[i] - kEl);
}
// The device's events (state and execution environment changes) are consumed by moving each ring's write pointer behind its read pointer.
unsigned eventAck(Dma &c) {
  const uint32_t erdb = rd(bar, chip::kErdbOff);
  static uint64_t acked[kEvents];
  unsigned moved = 0;
  for (unsigned r = 0; r < kEvents; ++r) {
    uint8_t *ctx = c.va + kEvOff + r * kCtxBytes;
    const uint64_t base = getWord64(ctx + 12), len = getWord64(ctx + 20), rp = getWord64(ctx + 28);
    if (rp == acked[r] || rp < base || rp >= base + len) continue;
    acked[r] = rp;
    const uint64_t wp = rp == base ? base + len - kEl : rp - kEl;
    putWord64(ctx + 36, wp);
    barrier();
    if (erdb + 8 * kEvents <= gBarBytes) put64(erdb + 8 * r, wp);
    ++moved;
  }
  return moved;
}

// Without ASPM during the download (ath11k_pci_aspm_disable), and MSI pointed at a sink page (polled: no interrupt route yet).
void endpointLinkSetup(uint64_t sink) {
  if (const uint8_t pcie = findCap(cfg, 0x10)) setClr(cfg, pcie + 0x10, 0, 3u);
  if (const uint8_t msi = findCap(cfg, 0x05)) {
    const uint32_t w = rd(cfg, msi);
    const bool is64 = (w >> 16) & 0x80;
    wr(cfg, msi + 4, uint32_t(sink));
    if (is64) { wr(cfg, msi + 8, uint32_t(sink >> 32)); wr(cfg, msi + 0xc, 0); }
    else wr(cfg, msi + 8, 0);
    wr(cfg, msi, (w & 0xffffu) | ((((w >> 16) & ~0x70u) | 0x20u | 1u) << 16));   // 4 vectors, enabled
  }
}

// The chip's way to the memory [lowest, highest): its streams through the apps SMMU and the PCIe NoC's vote.
bool dmaPath(uint64_t lowest, uint64_t highest, unsigned segments) {
  mark("8a: the SMMU stream of the chip (0x1c01)");
  // 3. The endpoint's stream (0x1c01) passes through the apps SMMU to physical memory.
  {
    struct smmu_io io = {reinterpret_cast<void *>(smmu), [](void *c, unsigned o) { return rd(reinterpret_cast<vm_offset_t>(c), o); },
                         [](void *c, unsigned o, uint32_t v) { wr(reinterpret_cast<vm_offset_t>(c), o, v); }};
    struct smmu_plan plan = smmu_plan_bypass(&io, kEndpointStream, lowest, highest - lowest);
    const char *error = smmu_configure_bypass(&io, &plan, kEndpointStream);
    LOG("dma: %u segments, memory %llx-%llx, SMMU stream %x slot %u bank %u%s%s: %s", segments, (unsigned long long)lowest,
        (unsigned long long)highest, kEndpointStream, plan.slot, plan.bank, plan.reuse ? " (reused)" : "", plan.bank_ready ? " (bank ready)" : "",
        error ? error : "ok");
    if (error) return false;
    gts8_wifi_stats[21] = plan.slot | plan.bank << 16 | 0x80000000u;
    // The vendor's iommu-map has two streams for this controller: 0x1c00 (requester 0, the root port, and what the PARF table does not know) and
    // 0x1c01 (bus 1, the chip). v178a reset the board at the chip's first read with only the second one mapped; an unmatched stream resets it.
    struct smmu_plan root = smmu_plan_bypass(&io, kEndpointStream - 1, lowest, highest - lowest);
    const char *rootError = smmu_configure_bypass(&io, &root, kEndpointStream - 1);
    uint32_t table = 0;
    unsigned at = 256;
    for (unsigned i = 0; i < 256; ++i) if (const uint32_t v = rd(parf, kParfBdfToSid + 4 * i)) { table = v; at = i; }
    LOG("dma: SMMU stream %x slot %u bank %u: %s; requester table entry %u = %08x, config %08x; SMMU GFSR %08x", kEndpointStream - 1, root.slot, root.bank,
        rootError ? rootError : "ok", at, table, rd(parf, kParfBdfToSidCfg), rd(smmu, 0x48));
    if (rootError) return false;
  }
  mark("8b: the PCIe NoC vote (SN7)");
  rpmhVote(0, true);
  return true;
}

constexpr uint32_t kSegment = 512 * 1024, kSbl = 512 * 1024, kMaxSegments = 32;
bool firmwareBoot() {
  // 1. The image.
  const uint8_t *image = nullptr;
  uint32_t size = 0;
  int source = 0;
  const char *name = nullptr;
  for (unsigned tries = 0; tries < 120 && !source; ++tries) {
    static const char *const kNames[2] = {"amss.bin", "amss20.bin"};
    for (const char *candidate : kNames) {
      source = firmwareGet(candidate, &image, &size);
      if (source) { name = candidate; break; }
    }
    if (!source) IOSleep(500);   // a file needs the Data volume
  }
  gts8_wifi_stats[16] = uint32_t(source);
  gts8_wifi_stats[17] = size;
  if (!source || size < 4096 || size > kMaxSegments * kSegment) {
    LOG("stop: no amss.bin / amss20.bin (addon gts8-firmware/wifi/ or /private/var/db/gts8-wifi/), size %u", size);
    stage(-kFirmwareFound);
    return false;
  }
  LOG("firmware: %s, %u bytes, from the %s", name, size, source == 1 ? "addon" : "Data volume");
  stage(kFirmwareFound);

  // 2. DMA memory: the image in 512 KiB segments (the first is the secondary boot loader), the BHIe table, the contexts, the MSI sink.
  static Dma seg[kMaxSegments], table, ctx, sink;
  const uint32_t segments = (size + kSegment - 1) / kSegment;
  for (uint32_t i = 0; i < segments; ++i)
    if (!seg[i].va && !dmaAlloc(seg[i], kSegment)) { LOG("stop: no DMA memory for segment %u", i); stage(-kDmaReady); return false; }
  if ((!table.va && !dmaAlloc(table, 4096)) || (!ctx.va && !dmaAlloc(ctx, 32 * 1024)) || (!sink.va && !dmaAlloc(sink, 4096))) {
    LOG("stop: no DMA memory for the table, contexts or sink");
    stage(-kDmaReady);
    return false;
  }
  uint64_t lowest = UINT64_MAX, highest = 0, addresses[kMaxSegments];
  for (uint32_t i = 0; i < segments; ++i) {
    const uint32_t bytes = size - i * kSegment < kSegment ? size - i * kSegment : kSegment;
    const uint8_t *from = image + uint64_t(i) * kSegment;
    uint32_t wrong = 0;
    for (uint32_t at = 0; at < bytes; at += 4) {
      uint32_t w = 0;
      memcpy(&w, from + at, bytes - at < 4 ? bytes - at : 4);
      putWord(seg[i].va + at, w);
    }
    flush(seg[i]);
    for (uint32_t at = 0; at < bytes; at += 4) {
      uint32_t w = 0;
      memcpy(&w, from + at, bytes - at < 4 ? bytes - at : 4);
      wrong += getWord(seg[i].va + at) != w;
    }
    if (wrong) { LOG("stop: segment %u: %u words do not read back", i, wrong); stage(-kDmaReady); return false; }
    addresses[i] = seg[i].pa;
  }
  const Dma *all[] = {&table, &ctx, &sink};
  for (uint32_t i = 0; i < segments; ++i) { if (seg[i].pa < lowest) lowest = seg[i].pa; if (seg[i].pa + kSegment > highest) highest = seg[i].pa + kSegment; }
  for (const Dma *d : all) { if (d->pa < lowest) lowest = d->pa; if (d->pa + d->bytes > highest) highest = d->pa + d->bytes; }
  static MhiBhieEntry list[kMaxSegments];
  const uint32_t entries = mhi_bhie_table(list, kMaxSegments, addresses, size, kSegment);
  static_assert(sizeof list <= 4096 && sizeof(MhiBhieEntry) % 4 == 0, "the BHIe table");
  for (uint32_t at = 0; at < entries * sizeof(MhiBhieEntry); at += 4) {
    uint32_t w;
    memcpy(&w, reinterpret_cast<const uint8_t *>(list) + at, 4);
    putWord(table.va + at, w);
  }
  flush(table);
  if (!entries) { LOG("stop: BHIe table"); stage(-kDmaReady); return false; }

  if (!dmaPath(lowest, highest, segments)) { stage(-kDmaReady); return false; }
  stage(kDmaReady);

  // 4. The chip's reset, then ASPM off and MSI to the sink.
  mark("8c: the chip's own reset through BAR0");
  chipReset();
  mark("8d: ASPM off, interrupts to a spare page, the MHI contexts");
  endpointLinkSetup(sink.pa);
  stage(kChipReset);

  // 5. BHI (secondary boot loader), READY, contexts, M0, BHIe (full image), mission mode. Each phase has 20 s (MHI_TIMEOUT_DEFAULT_MS).
  MhiBoot boot = {};
  const MhiIo mio = {barRead, barWrite, nullptr, gBarBytes < 0x100000 ? gBarBytes : 0x100000u};   // MhiBoot takes at most 1 MiB
  if (mhi_boot_open(&boot, &mio)) { LOG("stop: MHI register layout (bhi %x bhie %x)", boot.bhi, boot.bhie); stage(-kSblStarted); return false; }
  programContexts(ctx);
  mark("8e: the boot loader's address to the chip: it reads our memory for the first time");
  uint32_t phase = mhi_boot_begin(&boot, 0, seg[0].pa, kSbl < size ? kSbl : size, table.pa, entries * uint32_t(sizeof(MhiBhieEntry)), 0x5eed);
  const uint64_t t0 = nowMs();
  LOG("mhi: boot loader offered (%u bytes at %llx), phase %u ee %u state %u", kSbl < size ? kSbl : size, (unsigned long long)seg[0].pa,
      phase, boot.ee, boot.state);
  stage(kSblStarted);
  uint32_t last = phase;
  uint64_t since = nowMs();
  unsigned acked = 0;
  unsigned linkAway = 0;
  while (phase != MhiDone && phase != MhiFailed) {
    // The boot loader may take the link down while it starts. The root port's own register says so; a read of the chip is then an error on
    // the NoC, so the chip is left alone until the link is in L0, L0s or L1 (0x11-0x14) again.
    const uint32_t ltssm = rd(dbi, kPortDebug0) & 0x3f;
    if (ltssm < 0x11 || ltssm > 0x14) {
      if (!linkAway++) LOG("mhi: the link left L0 (LTSSM %02x) in phase %u after %llu ms", ltssm, phase, (unsigned long long)(nowMs() - t0));
      if (nowMs() - since > 20000) { LOG("stop: the link did not come back (LTSSM %02x)", ltssm); stage(-kMission); return false; }
      IOSleep(2);
      continue;
    }
    if (phase == MhiNeedContexts) {
      programContexts(ctx);   // the boot loader resets the MHI registers when it starts: the contexts go in again at READY
      stage(kContexts);
      phase = mhi_boot_contexts_done(&boot);
    } else {
      phase = mhi_boot_step(&boot);
    }
    if (phase != MhiNeedContexts && phase != MhiDone && phase != MhiFailed) acked += eventAck(ctx);
    gts8_wifi_stats[18] = boot.phase | boot.error << 8 | boot.failed_phase << 16;
    gts8_wifi_stats[19] = boot.ee;
    gts8_wifi_stats[20] = boot.state;
    gts8_wifi_stats[30] = acked;
    if (phase != last) {
      LOG("mhi: phase %u -> %u (ee %u state %u, %llu ms)", last, phase, boot.ee, boot.state, (unsigned long long)(nowMs() - t0));
      last = phase;
      if (gAonOnly == 2) aonFlush();   // the chip waits for us at each of these points: what it passed is on the disk
      since = nowMs();
    } else if (nowMs() - since > 20000) {
      phase = mhi_boot_timeout(&boot);
      last = phase;
    }
    IOSleep(2);
  }
  {
    gts8_wifi_stats[28] = getWord(sink.va);
  }
  gts8_wifi_stats[26] = uint32_t(nowMs() - t0);
  gts8_wifi_stats[19] = mhi_boot_ee(&boot);
  gts8_wifi_stats[20] = mhi_boot_state(&boot);
  gts8_wifi_stats[25] = boot.errcode ? boot.errcode : rd(bar, boot.bhi + MHI_BHI_ERRCODE);
  LOG("mhi: %s after %u ms: phase %u error %u (in phase %u) ee %u state %u, BHI status %08x error %08x, BHIe status %08x, MHISTATUS %08x, "
      "%u events, MSI sink %08x", phase == MhiDone ? "MISSION MODE" : "FAILED", gts8_wifi_stats[26], boot.phase, boot.error, boot.failed_phase,
      gts8_wifi_stats[19], gts8_wifi_stats[20], rd(bar, boot.bhi + MHI_BHI_STATUS), gts8_wifi_stats[25], rd(bar, boot.bhie + MHI_BHIE_TXVECSTATUS),
      rd(bar, chip::kMhiStatus), acked, gts8_wifi_stats[28]);
  if (phase != MhiDone) { stage(-kMission); return false; }
  stage(kMission);
  return true;
}

void wifiThread(void *, wait_result_t) {
  thread_set_thread_name(current_thread(), "gts8-wifi");
  // After the touch start (it maps wrapper 1 in the same apps SMMU stream table), and after the Bluetooth start has powered the chip.
  for (unsigned t = 0; t < 300 && !gts8_input_done; ++t) IOSleep(100);
  IOSleep(gDelay * 1000);
  gcc = ml_io_map(kGcc, 0xa0000);
  parf = ml_io_map(kParf, 0x3000);
  phy = ml_io_map(kPhy, 0x2000);
  dbi = ml_io_map(kDbi, 0x1000);
  atu = ml_io_map(kAtu, 0x1000);
  cfg = ml_io_map(kConfig, 0x1000);
  smmu = ml_io_map(kSmmu, 0xd0000);
  spmiCore = ml_io_map(kSpmiCore, 0x3000);
  spmiObs = ml_io_map(kSpmiObs, 0x8000);
  for (unsigned i = 0; i < 7; ++i) tlmmPin[i] = ml_io_map(kTlmm + kPins[i] * 0x1000ull, 0x1000);
  bool mapped = gcc && parf && phy && dbi && atu && cfg && smmu && spmiCore && spmiObs;
  for (unsigned i = 0; i < 7; ++i) mapped = mapped && tlmmPin[i];
  if (!mapped) { LOG("stop: registers not mapped"); stage(-kLooked); thread_terminate(current_thread()); return; }
  LOG("start (gts8-wifi=%u, delay %u s, Gen%u target, %u link attempts, WLAN_EN low %u ms, XO hold %u, smpe2 vote %u)", gMode, gDelay, gGen,
      gRetry, gWlanLow, gXoHold, gAonVote);
  look();
  if (gMode == 1) readRails();
  if (gMode == 1 && gAonOnly == 1) aonOnly();
  if (gMode == 1 && gAonOnly == 2) railsAndEnable();
  stage(kLooked);
  if (gMode >= 2 && powerAndLink() && gMode >= 3 && assignBar() && gMode >= 4) {
    if (gMode == 4) { mark("8 of 8: the firmware, with the chip reading our memory"); firmwareBoot(); }
    else if (lowOpen() && dmaPath(kLowPa, kLowPa + kLowBytes, 0)) gts8_wifi_stack_run(bar, gBarBytes, cfg, gLow, kLowPa, kLowBytes);   // the driver
  }
  LOG("done at step %d", int(gts8_wifi_stats[0]));
  thread_terminate(current_thread());
}

const char *mhiStateName(uint32_t s) {
  switch (s) {
  case 0: return "RESET";
  case 1: return "READY";
  case 2: return "M0";
  case 3: return "M1";
  case 4: return "M2";
  case 5: return "M3";
  case 6: return "M3_FAST";
  case 7: return "BHI";
  case 0xff: return "SYSERR";
  default: return "?";
  }
}
const char *eeName(uint32_t ee) {
  static const char *const names[] = {"PBL", "SBL", "AMSS", "RDDM", "WFW", "PTHRU", "EDL", "FP"};
  return ee < 8 ? names[ee] : "?";
}
}  // namespace

// The late display probe (LegacyDisplayProbe27.cpp) calls this in bsd_init, before the Data mount releases the addon: the firmware is
// copied (gts8-wifi=4), the bring-up runs on its own thread.
extern "C" void gts8_wifi_start(void) {
  unsigned mode = 0;
  if (!PE_parse_boot_argn("gts8-wifi", &mode, sizeof(mode)) || !mode) return;
  static bool started;
  if (started) return;
  started = true;
  gMode = mode;
  unsigned value = 0;
  if (PE_parse_boot_argn("gts8-wifi-delay", &value, sizeof(value)) && value <= 600) gDelay = value;
  if (PE_parse_boot_argn("gts8-wifi-gen", &value, sizeof(value)) && value >= 1 && value <= 3) gGen = value;
  if (PE_parse_boot_argn("gts8-wifi-xo", &value, sizeof(value))) gXoHold = value == 1;
  if (PE_parse_boot_argn("gts8-wifi-aon", &value, sizeof(value))) { gAonVote = value == 1; gAonOnly = value == 2 ? 1 : value == 3 ? 2 : 0; }
  else if (gMode == 5) gAonOnly = 2;   // the driver always needs the six rails
  if (PE_parse_boot_argn("gts8-wifi-retry", &value, sizeof(value)) && value >= 1 && value <= 5) gRetry = value;
  if (PE_parse_boot_argn("gts8-wifi-wlan-low", &value, sizeof(value)) && value <= 2000) gWlanLow = value;
  if (gMode == 4) preloadFirmware();
  thread_t thread = THREAD_NULL;
  if (kernel_thread_start(wifiThread, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
  else LOG("no thread");
}

// Every 10 s from the log thread: one line with the link, MHI, firmware, interface, scan and association state.
extern "C" void gts8_wifi_report(void) {
  const volatile uint32_t *s = gts8_wifi_stats;
  if (!gMode) return;
  const int st = int(s[0]);
  const int reached = st < 0 ? -st - 1 : st;
  const char *pcie = st == -kLinkUp ? "down" : reached >= kLinkUp ? "up" : st < 0 && -st < kLinkUp ? "fail" : "off";
  const char *fw = st == -kFirmwareFound ? "missing" : s[16] == 1 ? "addon" : s[16] == 2 ? "file" : "-";
  const char *boot = st == kMission ? "mission" : st == -kMission ? "failed" : reached >= kSblStarted ? "loading" : "-";
  printf("gts8-wifi: st=%d pcie=%s gen%u x%u ltssm=%02x id=%04x:%04x bar=%08x mhi=%s ee=%s fw=%s/%u boot=%s phase=%x err=%x smmu=%x "
         "rails=%x if=%s scan=%u assoc=%s\n",
         st, pcie, s[31] & 0xf, s[31] >> 4, s[6] & 0x3f, s[9] & 0xffff, s[9] >> 16, s[10], s[20] || s[19] || reached >= kSblStarted ?
         mhiStateName(s[20]) : s[13] ? mhiStateName(s[13] >> 8 & 0xff) : "-", reached >= kBarAssigned ? eeName(reached >= kSblStarted ? s[19] : s[14]) : "-",
         fw, s[17], boot, s[18], s[25], s[21], s[4], s[32] ? "up" : "none", s[33], s[34] ? "associated" : "none");
}
