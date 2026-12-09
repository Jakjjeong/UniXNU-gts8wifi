// SPDX-License-Identifier: BSD-2-Clause-Patent
// Galaxy Tab S8 (SM-X700) Bluetooth for macOS 27.3: the Bluetooth side of the QCA6490 (WCN6855 family) brought up on the GENI UART
// (milestone M0: power, firmware, HCI Reset), given a stable address, and handed to macOS's own bluetoothd through the serial device
// /dev/cu.BLTH (milestone M1: QcaBluetooth's qbt_tty.c), with every step and the HCI traffic in the kernel log ("gts8-bt: ...").
//
// Hardware (vendor DTS gts8wifi-rev8.dts): bt_qca6490 (qcom,qca6490): BT_EN GPIO81, WL_EN GPIO80 (left alone), SW_CTRL GPIO82,
// XO clock request GPIO204; supplies pm8350 s11 (aon/dig), pm8350c s1 (rfa1), pm8350 s12 (rfa2), pmr735a l7 (asd), all RPMh.
// UART: qcom,qup_uart@894000 (msm-geni-serial-hs, QUP wrapper 2 SE5, wrapper qupv3_2_geni_se@8c0000, apps SMMU stream 0x483),
// SPI 0x24b (GIC INTID 619, used with bt-irq=1; polled otherwise), pins GPIO76-79 CTS/RTS/TX/RX function qup20 (function 1, pinctrl-sm8450.c).
//
// Power: the RPMh rails are only read (PMIC registers through the SPMI observer channel); nothing here votes RPMh. A required rail
// that reads off stops the bring-up unless bluetooth=2. The sequence of BT_EN/XO follows Samsung's btpower.c (sm8450 kernel):
// BT_EN low 50 ms, 100 ms for AON to discharge (WLAN off), XO high 100-200 us before BT_EN, kept 4-6 ms after, SW_CTRL checked 50 ms
// later. The UART pins stay GPIOs (the "default" state) until the controller is out of reset, then take qup20 ("active" state).
//
// Protocol: UniXNU/QcaBluetooth (qbt_core.c H4 framing, qbt_geni.c GENI SE DMA, qbt_linux.c + Linux btqca.c) through
// Gts8QbtBoot.c (the WCN6855 start). The firmware (qca/hpbtfw<rom>.tlv, qca/hpnv<rom>[g].bin) comes from the boot payload's GPU
// addon, entries gts8-firmware/bt/<name> (scripts/addon-add-firmware.py --bt on the build host), copied before
// boot-payload-release frees the addon.
//
// Host (M1): the address is derived from /chosen/unique-chip-id and written with btqca's qca_set_bdaddr after the HCI Reset. An
// IOService named "bluetooth" (transport-encoding 1 = H4, transport-speed, local-mac-address) is published before launchd, which is
// how 26C5035r's bluetoothd picks its UART transport, /dev/cu.BLTH. qbt_tty.c makes that device; after the start the worker moves
// bytes between it and the protocol (qbt_transmit / the protocol's receive callback), keeps in-band sleep, and restarts a failed
// controller when the device is opened again. The UART clock stays on (no RX wake interrupt for in-band sleep).
//
// Boot arguments: bluetooth=1 (on), bluetooth=2 (also with a required rail reading off), bt-baud=<3200000|3000000|115200>,
// bt-irq=1 (the serial engine's interrupt instead of polling), bt-hci-log=<n> (the first n HCI commands and completions one per
// line, default 64; 0 for counts only), bt-publish=0 (no radio IOService).
#include <stdint.h>
#include <stddef.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>
#include <pexpert/pexpert.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include <sys/errno.h>
#include "SmmuBypass.h"
#include "qbt.h"
#include "qbt_geni.h"
#include "qbt_transport.h"
#include "Gts8QbtBoot.h"
#include "Gts8Spmi.h"

extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
// NativeRamBlock.cpp: the boot payload's GPU addon (NGPUADD2) while it is still mapped.
extern "C" int native_ram_block_gpu_addon(const uint8_t **data, uint64_t *bytes);
// LegacyDisplayProbe27.cpp: set when the touch start (which configures the apps SMMU for wrapper 1) has returned.
extern "C" volatile uint32_t gts8_input_done;
// ArmCpu: the GIC SPI route (bt-irq=1).
extern "C" int armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *) __attribute__((weak_import));
extern "C" int armcpu_spi_mask(uint32_t, bool) __attribute__((weak_import));
// Scheduler entries outside the exported kernel headers (this object is linked into the kernel).
extern "C" kern_return_t clear_wait(thread_t, wait_result_t);
extern "C" void thread_yield_to_preemption(void);
extern "C" void thread_set_thread_name(thread_t, const char *);

#define LOG(fmt, ...) printf("gts8-bt: " fmt "\n", ##__VA_ARGS__)

namespace {
constexpr uint64_t kGcc = 0x00100000, kTlmm = 0x0f100000, kSe = 0x00894000, kWrapper = 0x008c0000, kSmmu = 0x15000000,
                   kSpmiCore = 0x0c400000, kSpmiObs = 0x0c440000;
constexpr uint16_t kStream = 0x483;   // qupv3_2_geni_se@8c0000: iommus = <&apps_smmu 0x483 0x0>
constexpr unsigned kCts = 76, kRts = 77, kTx = 78, kRx = 79, kWlEn = 80, kBtEn = 81, kSwCtrl = 82, kXo = 204;
// GCC (gcc-sm8450.c): wrapper 2 votes in 0x62010 (core 0, s_ahb 1, m_ahb 2, core_2x 3, s5 9), their halt registers, the SE5 RCG
// (cmd_rcgr 0x2e618, 16-bit M/N, parent map 0: TCXO 0, GPLL0 1, GPLL0 even 6) and the GPLL0 vote (0x62018 bit 0, mode at 0).
constexpr uint32_t kVote2 = 0x62010, kVoteCore = 1u << 0, kVoteSAhb = 1u << 1, kVoteMAhb = 1u << 2, kVoteCore2x = 1u << 3,
                   kVoteS5 = 1u << 9, kCbcrS5 = 0x2e610, kCbcrMAhb = 0x2e004, kCbcrSAhb = 0x2e008, kCbcrCore = 0x33280,
                   kCbcrCore2x = 0x3328c, kRcg = 0x2e618, kGpll0Vote = 0x62018;
constexpr size_t kDmaBytes = 16384;

vm_offset_t gcc, se, wrapper, tlmmUart, tlmmXo, smmuBase, spmiCore, spmiObs;
inline uint32_t rd(vm_offset_t base, uint32_t off) { return *reinterpret_cast<volatile uint32_t *>(base + off); }
inline void wr(vm_offset_t base, uint32_t off, uint32_t value) {
  *reinterpret_cast<volatile uint32_t *>(base + off) = value;
  __asm__ volatile("dsb sy" ::: "memory");
}
uint64_t nowNs(void *) { uint64_t ns; absolutetime_to_nanoseconds(mach_absolute_time(), &ns); return ns; }

// ---- PMIC rails, read only: the SPMI arbiter v7 observer channel of EE 0 (spmi-pmic-arb.c: APID map at core 0x2000 + 4n, PPID in
// bits 19:8; observer at 0x20 * apid; EXT_READL = opcode 1; STATUS 0x08 bit 0 done, bits 3:1 errors; RDATA0 0x18). PMIC5
// regulator peripherals (qcom_spmi-regulator.c, pm6125/pm8150 layout): S<n> at 0x1400 + 0x300 (n - 1), L<n> at 0x4000 + 0x100 (n - 1);
// TYPE 0x04 (3 buck, 4 LDO, 0x1c FTS), SUBTYPE 0x05, STATUS1 0x08, VOLTAGE 0x40/0x41 (mV), MODE 0x45, EN_CTL 0x46 (bit 7).
int spmiApid(uint8_t sid, uint8_t periph) {
  const uint32_t count = rd(spmiCore, 4) & 0x7ff;
  for (uint32_t apid = 0; apid < count && 0x2000 + 4 * apid < 0x3000; ++apid)
    if (((rd(spmiCore, 0x2000 + 4 * apid) >> 8) & 0xfff) == ((uint32_t(sid) << 8) | periph)) return int(apid);
  return -1;
}
int spmiRead(int apid, uint8_t reg) {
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
struct Rail { const char *name; uint8_t sid; uint16_t base; bool required; };
const Rail kRails[] = {
    {"pm8350 s11 (vdd-aon/dig, 0.966 V)", 1, 0x3200, true},
    {"pm8350c s1 (vdd-rfa1, 1.9-2.1 V)", 2, 0x1400, true},
    {"pm8350 s12 (vdd-rfa2, 1.35 V)", 1, 0x3500, true},
    {"pmr735a l7 (vdd-asd, 2.8 V)", 4, 0x4600, false},
};
// Returns the number of required rails that read off.
unsigned readRails() {
  spmiCore = ml_io_map(kSpmiCore, 0x3000);
  spmiObs = ml_io_map(kSpmiObs, 0x8000);
  if (!spmiCore || !spmiObs) { LOG("rails: SPMI arbiter not mapped, rails not read"); return 0; }
  const uint32_t version = rd(spmiCore, 0);
  if (version < 0x70000000u) { LOG("rails: SPMI arbiter version %08x is not v7, rails not read", version); return 0; }
  unsigned off = 0;
  for (const Rail &rail : kRails) {
    const int apid = spmiApid(rail.sid, uint8_t(rail.base >> 8));
    if (apid < 0) { LOG("rails: %s: SID %u peripheral %04x not in the APID map (unknown)", rail.name, rail.sid, rail.base); continue; }
    const int type = spmiRead(apid, 0x04), subtype = spmiRead(apid, 0x05), status = spmiRead(apid, 0x08),
              lsb = spmiRead(apid, 0x40), msb = spmiRead(apid, 0x41), mode = spmiRead(apid, 0x45), en = spmiRead(apid, 0x46);
    const bool known = type == 0x03 || type == 0x04 || type == 0x1c;
    const bool on = known && en >= 0 && status >= 0 && ((en & 0x80) || (status & 0x80));
    const unsigned mv = lsb >= 0 && msb >= 0 ? unsigned(lsb) | (unsigned(msb) << 8) : 0;
    LOG("rails: %s: SID %u %04x apid %d type %02x/%02x status %02x en %02x mode %02x %u mV: %s", rail.name, rail.sid, rail.base,
        apid, type & 0xff, subtype & 0xff, status & 0xff, en & 0xff, mode & 0xff, mv,
        !known ? "unknown (not a regulator peripheral)" : on ? "on" : "OFF");
    if (known && !on && rail.required) ++off;
  }
  return off;
}

// ---- TLMM (pinctrl-sm8450.c: 0x1000 per GPIO; CTL: pull 1:0, function 5:2, drive 8:6, OE 9, egpio present 11 / enable 12;
// IO: in 0, out 1).
vm_offset_t pinBase(unsigned gpio) { return gpio == kXo ? tlmmXo : tlmmUart + (gpio - kCts) * 0x1000u; }
void logPin(unsigned gpio, const char *name) {
  const uint32_t ctl = rd(pinBase(gpio), 0), io = rd(pinBase(gpio), 4);
  LOG("gpio %u (%s): ctl %08x (function %u pull %u %u mA oe %u) in %u out %u", gpio, name, ctl, (ctl >> 2) & 15, ctl & 3,
      ((ctl >> 6) & 7) * 2 + 2, (ctl >> 9) & 1, io & 1, (io >> 1) & 1);
}
void pinCtl(unsigned gpio, uint32_t ctl) {
  uint32_t keep = 0;
  if (gpio == kXo) {
    // An eGPIO (PINGROUP 204 ... egpio): with the eGPIO present, a TLMM function also sets EGPIO_ENABLE (msm_pinmux_set_mux).
    const uint32_t old = rd(pinBase(gpio), 0);
    if (old & (1u << 11)) keep = (1u << 11) | (1u << 12);
  }
  wr(pinBase(gpio), 0, ctl | keep);
}
void pinOut(unsigned gpio, bool high) { wr(pinBase(gpio), 4, high ? 2u : 0u); }
bool pinIn(unsigned gpio) { return rd(pinBase(gpio), 4) & 1u; }

// ---- The SE5 serial clock: GPLL0 even (300 MHz) through M/N. 115200 x 16: 7.3728 MHz = 300 x 384/15625 (ftbl_gcc_qupv3_wrap0_s0);
// 3.2 M x 16: 51.2 MHz = 300 x 64/375; 3 M x 16: 48 MHz = 300 x 4/25 (the table's entry).
bool rcgSet(uint32_t m, uint32_t n, uint32_t *hz) {
  const uint32_t mask = 0xffff;
  wr(gcc, kRcg + 8, (rd(gcc, kRcg + 8) & ~mask) | m);
  wr(gcc, kRcg + 12, (rd(gcc, kRcg + 12) & ~mask) | (~(n - m) & mask));
  uint32_t d = n;
  if (d < m) d = m;
  if (d > 2 * (n - m)) d = 2 * (n - m);
  wr(gcc, kRcg + 16, (rd(gcc, kRcg + 16) & ~mask) | (~d & mask));
  // clk-rcg2.c: SRC_DIV 4:0 (1 = divide by 1), SRC_SEL 10:8 (6 = GPLL0 even), MODE 13:12 (2 = dual edge), HW_CLK_CTRL 20.
  uint32_t cfg = rd(gcc, kRcg + 4) & ~(0x1fu | (7u << 8) | (3u << 12) | (1u << 20));
  cfg |= 1u | (6u << 8) | (m != n ? 2u << 12 : 0) | (1u << 20);
  wr(gcc, kRcg + 4, cfg);
  wr(gcc, kRcg, rd(gcc, kRcg) | 1u);
  unsigned i = 0;
  for (; i < 1000 && (rd(gcc, kRcg) & 1u); ++i) IODelay(1);
  if (rd(gcc, kRcg) & 1u) {
    // The update latches only with the root on: force it on for the update (clk_rcg2_shared's force_on), then release it.
    wr(gcc, kRcg, rd(gcc, kRcg) | 2u | 1u);
    for (i = 0; i < 1000 && (rd(gcc, kRcg) & 1u); ++i) IODelay(1);
    wr(gcc, kRcg, rd(gcc, kRcg) & ~2u);
  }
  const bool ok = !(rd(gcc, kRcg) & 1u);
  *hz = uint32_t(300000000ull * m / n);
  LOG("clock: SE5 source %u Hz (GPLL0 even x %u/%u): cmd %08x cfg %08x m %08x n %08x d %08x %s", *hz, m, n, rd(gcc, kRcg),
      rd(gcc, kRcg + 4), rd(gcc, kRcg + 8), rd(gcc, kRcg + 12), rd(gcc, kRcg + 16), ok ? "updated" : "UPDATE PENDING");
  return ok;
}
int sourceFor(uint32_t baud, uint32_t *hz) {
  switch (baud) {
  case 115200: return rcgSet(384, 15625, hz) ? 0 : -EIO;
  case 3000000: return rcgSet(4, 25, hz) ? 0 : -EIO;
  case 3200000: return rcgSet(64, 375, hz) ? 0 : -EIO;
  default: return -EINVAL;
  }
}

// ---- The executor: one worker thread. The UART is polled (1 ms while bluetoothd has /dev/cu.BLTH open, 10 ms otherwise), or with
// bt-irq=1 the serial engine's interrupt (QUP2 SE5, GIC INTID 619, level) wakes it, with a 20 ms poll kept as a safety net.
struct qbt_geni geni;
struct qbt *core;
IOBufferMemoryDescriptor *dmaMemory;
uint8_t *dmaVirt;
uint64_t dmaPhys;
uint32_t pending;
constexpr uint32_t kIntid = 32 + 587;   // qcom,qup_uart@894000: interrupts = <GIC_SPI 0x24b IRQ_TYPE_LEVEL_HIGH>
bool gIrqWanted, gIrqAttached, gBooting, gServiceActive;
uint64_t gPollNs = 10000000ull;
void wake(void *) {
  __atomic_store_n(&pending, 1u, __ATOMIC_RELEASE);
  thread_wakeup(reinterpret_cast<event_t>(&pending));
}
void waitUntil(void *, uint64_t deadline) {
  if (__atomic_exchange_n(&pending, 0u, __ATOMIC_ACQ_REL)) return;
  const uint64_t t = nowNs(nullptr);
  if (deadline <= t) return;
  // While the controller starts, commands and the firmware download are paced as at M0: spin for short waits.
  // The poll while bluetoothd has the device open and no interrupt is attached: 1 ms while bytes move and for 250 ms after, else 8 ms
  // (v144: 2 to 4 events a second against 1000 polls). A host write wakes the worker at once; received bytes wait in the armed
  // 2 KiB DMA buffer, and past it the serial engine's RTS holds the controller. btpoll=<ms> (1..20) is that interval always.
  static uint64_t fixedNs = UINT64_MAX, lastMoved, movedAt;
  if (fixedNs == UINT64_MAX) {
    unsigned v = 0;
    fixedNs = PE_parse_boot_argn("btpoll", &v, sizeof v) && v ? uint64_t(v > 20 ? 20 : v) * 1000000ull : 0;
  }
  const uint64_t moved = geni.stats.rx_bytes + geni.stats.tx_bytes;
  if (moved != lastMoved || geni.tx_busy) {lastMoved = moved; movedAt = t;}
  const uint64_t activeNs = fixedNs ? fixedNs : t - movedAt < 250000000ull ? 1000000ull : 8000000ull;
  const uint64_t poll = gBooting ? 1000000ull : gServiceActive && !gIrqAttached ? activeNs : gIrqAttached ? 20000000ull : gPollNs;
  if (deadline - t < 1000000ull) {
    IODelay(unsigned(deadline - t > 100000 ? 100 : (deadline - t) / 1000 + 1));
    return;
  }
  if (deadline > t + poll) deadline = t + poll;
  uint64_t absolute;
  nanoseconds_to_absolutetime(deadline, &absolute);
  assert_wait_deadline(reinterpret_cast<event_t>(&pending), THREAD_UNINT, absolute);
  if (__atomic_exchange_n(&pending, 0u, __ATOMIC_ACQ_REL)) clear_wait(current_thread(), THREAD_AWAKENED);
  else thread_block(THREAD_CONTINUE_NULL);
}
uint32_t seRead(void *, uint32_t reg) { return rd(se, reg); }
void seWrite(void *, uint32_t reg, uint32_t value) { wr(se, reg, value); }
void barrier(void *) { __asm__ volatile("dsb sy" ::: "memory"); }
void dmaSync(void *, const struct qbt_dma_buffer *buffer, size_t bytes, bool device, bool tx) {
  if (bytes && (device || !tx)) {
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const size_t line = 4u << ((ctr >> 16) & 15);
    uintptr_t at = reinterpret_cast<uintptr_t>(buffer->bytes) & ~(line - 1);
    const uintptr_t end = reinterpret_cast<uintptr_t>(buffer->bytes) + bytes;
    for (; at < end; at += line) {
      if (tx) __asm__ volatile("dc cvac, %0" ::"r"(at) : "memory");
      else if (device) __asm__ volatile("dc civac, %0" ::"r"(at) : "memory");
      else __asm__ volatile("dc ivac, %0" ::"r"(at) : "memory");
    }
  }
  __asm__ volatile("dsb sy" ::: "memory");
}
void irqMask(void *, bool masked) {
  if (gIrqAttached && armcpu_spi_mask) (void)armcpu_spi_mask(kIntid, masked);
}
void serialIrq(void *) { qbt_geni_irq(&geni); }
uint64_t rxBytes = 0;
volatile uint64_t gLastRxNs, gLastCommandNs;   // when the controller last sent anything, and when the host last sent it a command
size_t receive(void *, const uint8_t *bytes, size_t n) {
  rxBytes += n;
  gLastRxNs = nowNs(nullptr);
  return core ? qbt_receive(core, bytes, n) : n;
}

// ---- HCI traffic between bluetoothd and the controller, for the kernel log: an H4 reader on each direction (commands and ACL from
// the host; events and ACL from the controller), counts, the last command opcode and the last command completion.
struct H4Reader {
  uint8_t type, header[4], body[4];
  unsigned have, need, kept;
  uint32_t left;
};
struct HciWatch {
  uint64_t commands, aclOut, otherOut, events, aclIn, otherIn, completions, failures, resyncOut, resyncIn;
  uint16_t lastCommand, lastCompleted;
  uint8_t lastEvent, lastStatus;
  unsigned logged, failuresLogged;
} hci, hciLogged;
unsigned gHciVerbose = 64;   // bt-hci-log=<n>: the first n commands and completions one per line (0: counts only)
void hostFrame(const H4Reader &r) {
  if (r.type == 1) {
    hci.commands++;
    gLastCommandNs = nowNs(nullptr);
    hci.lastCommand = uint16_t(r.header[0] | r.header[1] << 8);
    if (hci.logged < gHciVerbose) {
      hci.logged++;
      LOG("hci: host command %04x (ogf %02x ocf %03x), %u parameter bytes", hci.lastCommand, hci.lastCommand >> 10,
          hci.lastCommand & 0x3ff, r.header[2]);
    }
  } else if (r.type == 2) hci.aclOut++;
  else hci.otherOut++;
}
void controllerFrame(const H4Reader &r) {
  if (r.type != 4) {
    if (r.type == 2) hci.aclIn++;
    else hci.otherIn++;
    return;
  }
  hci.events++;
  hci.lastEvent = r.header[0];
  uint16_t opcode = 0;
  int status = -1;
  if (r.header[0] == 0x0e && r.kept >= 3) {   // Command Complete: commands, opcode, return parameters (status first)
    opcode = uint16_t(r.body[1] | r.body[2] << 8);
    if (r.kept >= 4) status = r.body[3];
  } else if (r.header[0] == 0x0f && r.kept >= 4) {   // Command Status: status, commands, opcode
    opcode = uint16_t(r.body[2] | r.body[3] << 8);
    status = r.body[0];
  } else if (r.header[0] == 0x10) {
    LOG("hci: controller hardware error %02x", r.kept ? r.body[0] : 0xff);
    return;
  } else return;
  if (!opcode) return;
  hci.completions++;
  hci.lastCompleted = opcode;
  hci.lastStatus = uint8_t(status < 0 ? 0 : status);
  if (status > 0) hci.failures++;
  if ((hci.logged < gHciVerbose && hci.completions <= gHciVerbose) || (status > 0 && hci.failuresLogged++ < 64))
    LOG("hci: %s %04x status %02x%s", r.header[0] == 0x0e ? "command complete" : "command status", opcode, status < 0 ? 0 : status,
        status > 0 ? " (FAILED: bluetoothd's initialization may stop here)" : "");
}
// Feeds n bytes of one direction; malformed type bytes resynchronize at the next byte.
void watch(H4Reader &r, const uint8_t *p, size_t n, bool host) {
  for (size_t i = 0; i < n; ++i) {
    const uint8_t b = p[i];
    if (!r.type) {
      if (b < 1 || b > 5) { (host ? hci.resyncOut : hci.resyncIn)++; continue; }
      r.type = b; r.have = 0; r.kept = 0;
      r.need = b == 4 ? 2 : b == 1 || b == 3 ? 3 : 4;
      continue;
    }
    if (r.need) {
      r.header[r.have++] = b;
      if (--r.need) continue;
      r.left = r.type == 4 ? r.header[1] : r.type == 1 || r.type == 3 ? r.header[2]
                                                                       : (r.header[2] | uint32_t(r.header[3]) << 8) & (r.type == 5 ? 0x3fff : 0xffff);
    } else {
      if (r.kept < sizeof(r.body)) r.body[r.kept++] = b;
      r.left--;
    }
    if (!r.need && !r.left) {
      if (host) hostFrame(r);
      else controllerFrame(r);
      r.type = 0;
    }
  }
}
H4Reader gFromHost, gFromController;
// Call audio (SCO, H4 packet type 3) does not go to the controller over the UART: v190a's stopped answering for good when macOS opened a Bluetooth
// audio device and sent 436 packets that were neither commands nor ACL data. Music (A2DP) is ACL data and stays. Takes the host's bytes and
// leaves them without such packets; the packet under way is kept from one call to the next.
struct AudioFilter { uint8_t type; unsigned need; uint32_t left; uint8_t header[4]; unsigned have; uint64_t dropped, iso; } gFilter;
size_t withoutCallAudio(uint8_t *p, size_t n) {
  size_t out = 0;
  for (size_t i = 0; i < n; ++i) {
    const uint8_t b = p[i];
    AudioFilter &f = gFilter;
    if (!f.type) {
      if (b >= 1 && b <= 5) {
        f.type = b; f.have = 0; f.left = 0;
        f.need = b == 4 ? 2 : b == 1 || b == 3 ? 3 : 4;
        if (b == 3 && !f.dropped++) LOG("hci: call audio from the host is not sent to the controller");
        if (b == 5 && !f.iso++) LOG("hci: the host sends isochronous data");
      }
      if (b != 3) p[out++] = b;
      continue;
    }
    if (f.type != 3) p[out++] = b;
    if (f.need) {
      f.header[f.have++] = b;
      if (--f.need) continue;
      f.left = f.type == 4 ? f.header[1] : f.type == 1 || f.type == 3 ? f.header[2]
                                                                       : (f.header[2] | uint32_t(f.header[3]) << 8) & (f.type == 5 ? 0x3fff : 0xffff);
    } else f.left--;
    if (!f.need && !f.left) f.type = 0;
  }
  return out;
}
// Controller to bluetoothd: what /dev/cu.BLTH took (the rest stays with the protocol and is offered again).
size_t hostReceive(void *, const uint8_t *bytes, size_t n) {
  const size_t taken = qbt_transport_receive(bytes, uint32_t(n));
  watch(gFromController, bytes, taken, false);
  return taken;
}
void logHci(const char *why, bool always = true) {
  if (!always && !memcmp(&hci, &hciLogged, sizeof(hci))) return;
  hciLogged = hci;
  LOG("hci (%s): host commands %llu (last %04x), acl out %llu; events %llu (last %02x), completions %llu (last %04x status %02x), "
      "failed %llu, acl in %llu; other %llu/%llu, resync %llu/%llu; tty activity power %u boot %u open %u speed %u", why,
      (unsigned long long)hci.commands, hci.lastCommand, (unsigned long long)hci.aclOut, (unsigned long long)hci.events, hci.lastEvent,
      (unsigned long long)hci.completions, hci.lastCompleted, hci.lastStatus, (unsigned long long)hci.failures,
      (unsigned long long)hci.aclIn, (unsigned long long)hci.otherOut, (unsigned long long)hci.otherIn, (unsigned long long)hci.resyncOut,
      (unsigned long long)hci.resyncIn, qbt_transport_activity[0], qbt_transport_activity[1], qbt_transport_activity[2],
      qbt_transport_activity[3]);
}

void pump(void *) {
  if (qbt_geni_service(&geni)) wake(nullptr);
  if (geni.state == QBT_GENI_FAILED && core) qbt_fail(core, geni.error);
}
int quiesce() {
  const uint64_t end = nowNs(nullptr) + 40000000ull;
  for (;;) {
    const int e = qbt_geni_quiesce(&geni);
    if (!e) return 0;
    if (e != -EINPROGRESS && e != -EBUSY) return e;
    pump(nullptr);
    if (geni.state == QBT_GENI_STOPPED) return 0;
    if (nowNs(nullptr) >= end) return -ETIMEDOUT;
    uint64_t next = qbt_geni_deadline(&geni);
    if (next > end) next = end;
    waitUntil(nullptr, next);
  }
}
size_t uartWrite(void *, const uint8_t *p, size_t n) { return qbt_geni_write(&geni, p, n); }
bool uartDrained(void *) { return qbt_geni_drained(&geni); }
int uartFlow(void *, bool enabled) { qbt_geni_set_flow(&geni, enabled); return 0; }
uint32_t gLineBaud = 115200;
int uartSpeed(void *, uint32_t baud) {
  int e = quiesce();
  uint32_t hz = 0;
  if (!e) e = sourceFor(baud, &hz);
  if (!e) e = qbt_geni_set_rate(&geni, baud, hz, 16);
  if (!e) e = qbt_geni_resume(&geni);
  if (!e) gLineBaud = baud;
  LOG("UART %s at %u baud (source %u Hz, divider %u) (%d)", e ? "NOT restarted" : "restarted", baud, hz,
      hz && baud ? (hz + baud * 8) / (baud * 16) : 0, e);
  return e;
}
// In-band sleep would gate the UART clock; with no RX wake interrupt this board keeps it on.
int uartClock(void *, bool on) { return on ? 0 : -EBUSY; }
void *allocate(void *, size_t n) { return IOMallocData(n); }
void release(void *, void *p, size_t n) { IOFreeData(p, n); }
void logLine(void *, int level, const char *line) { LOG("%s%s", level <= 3 ? "error: " : "", line); }

// ---- Firmware: gts8-firmware/bt/<name> entries of the addon (NGPUADD2: 24-byte header; per entry path length, mode, size,
// packed size, the NUL-terminated path and a zlib stream of stored blocks, each padded to 8 bytes), copied into wired memory.
struct FirmwareFile { char name[40]; uint8_t *data; uint32_t size; };
FirmwareFile gFiles[12];
unsigned gFileCount, gFirmwareState;   // state: 0 not read, 1 read, 2 no addon, 3 malformed addon
constexpr char kPrefix[] = "gts8-firmware/bt/";
void preloadFirmware() {
  if (gFirmwareState) return;
  const uint8_t *a = nullptr; uint64_t n = 0;
  if (!native_ram_block_gpu_addon(&a, &n) || !a || n < 24 || memcmp(a, "NGPUADD2", 8)) { gFirmwareState = 2; return; }
  uint32_t count; memcpy(&count, a + 8, 4);
  uint64_t at = 24;
  gFirmwareState = 1;
  for (uint32_t i = 0; i < count && at + 24 <= n; ++i) {
    uint32_t plen, mode; uint64_t bytes, packed;
    memcpy(&plen, a + at, 4); memcpy(&mode, a + at + 4, 4); memcpy(&bytes, a + at + 8, 8); memcpy(&packed, a + at + 16, 8);
    at += 24;
    if (!plen || plen > 160 || at + plen > n) { gFirmwareState = 3; return; }
    const char *path = reinterpret_cast<const char *>(a + at);
    at += (plen + 7) & ~7u;
    if (packed > n - at) { gFirmwareState = 3; return; }
    const uint8_t *z = a + at;
    at += (packed + 7) & ~7ull;
    const size_t prefix = sizeof(kPrefix) - 1;
    if (plen <= prefix + 1 || strncmp(path, kPrefix, prefix) || path[plen - 1] || plen - 1 - prefix >= sizeof(gFiles[0].name)) continue;
    if (!bytes || bytes > (1u << 22) || packed < 2 || gFileCount == sizeof(gFiles) / sizeof(gFiles[0])) continue;
    uint8_t *out = static_cast<uint8_t *>(IOMallocAligned(bytes, 4096));
    if (!out) continue;
    uint64_t zAt = 2, done = 0;
    bool last = false;
    while (!last && zAt + 5 <= packed) {
      const uint8_t h = z[zAt];
      last = h & 1;
      if (h & 6) break;   // not a stored block
      uint16_t len, nlen; memcpy(&len, z + zAt + 1, 2); memcpy(&nlen, z + zAt + 3, 2);
      zAt += 5;
      if (uint16_t(~nlen) != len || zAt + len > packed || done + len > bytes) break;
      memcpy(out + done, z + zAt, len);
      zAt += len; done += len;
    }
    if (done != bytes) { IOFreeAligned(out, bytes); continue; }
    FirmwareFile &f = gFiles[gFileCount++];
    memcpy(f.name, path + prefix, plen - 1 - prefix + 1);
    f.data = out; f.size = uint32_t(bytes);
  }
}
int firmwareGet(void *, const char *name, const uint8_t **data, size_t *size) {
  if (!name || strncmp(name, "qca/", 4)) return -ENOENT;
  for (unsigned i = 0; i < gFileCount; ++i) {
    if (!strcmp(gFiles[i].name, name + 4)) {
      *data = gFiles[i].data; *size = gFiles[i].size;
      LOG("firmware %s: %u bytes from the addon (gts8-firmware/bt/%s)", name, gFiles[i].size, gFiles[i].name);
      return 0;
    }
  }
  LOG("firmware %s: not in the addon", name);
  return -ENOENT;
}
void firmwarePut(void *, const uint8_t *, size_t) {}   // the copies stay for a later start

// GENI: stop whatever the boot firmware (or an earlier start) left running (sheng's stopEngine; geni-se.h: M_CMD_CTRL 0x604 /
// S_CMD_CTRL 0x634 abort, DMA FSM resets 0xc58 / 0xd58, SE_DMA_DEBUG_REG0 0xe40).
int stopEngine() {
  irqMask(nullptr, true);
  wr(se, 0xe1c, 0);
  if ((rd(se, 0x40) & 0x1001) || (rd(se, 0xe40) & 3)) {
    wr(se, 0x604, 2); wr(se, 0x634, 2);
    unsigned i = 0;
    for (; i < 1000 && (rd(se, 0x40) & 0x1001); ++i) IODelay(1);
    if (i == 1000) return -ETIMEDOUT;
    wr(se, 0xc58, 1); wr(se, 0xd58, 1);
    for (i = 0; i < 1000 && (rd(se, 0xe40) & 3); ++i) IODelay(1);
    if (i == 1000) return -ETIMEDOUT;
  }
  wr(se, 0x618, 0xffffffff); wr(se, 0x648, 0xffffffff); wr(se, 0xc44, 0xffffffff); wr(se, 0xd44, 0xffffffff);
  geni.state = QBT_GENI_OFF; geni.rx_busy = geni.tx_busy = false;
  return 0;
}

unsigned gMode;
uint32_t gBaud = 3200000;
uint8_t gAddress[6];
bool gAddressOk, gResources, gPowered, gReady;
uint32_t gPowerRequest;   // 1 on, 2 off (qbt_tty: a client on a stopped controller, or kern.qbt_power_on)
IOService *gRadio;

// The UART pins back to their default (GPIO) state, BT_EN and the XO request low.
void powerDown(const char *why) {
  if (core) qbt_set_service(core, false);
  gServiceActive = false;
  if (geni.state == QBT_GENI_RUN) (void)quiesce();
  (void)stopEngine();
  pinOut(kBtEn, false);
  pinOut(kXo, false);
  pinCtl(kCts, 0); pinCtl(kRts, 1); pinCtl(kTx, 3); pinCtl(kRx, 1);
  gPowered = gReady = false;
  LOG("BT_EN low again: %s", why);
}

// ---- The address: a stable, locally administered BD_ADDR from /chosen/unique-chip-id (sheng's derivation: FNV-1a 64 over
// "unixnu-bluetooth" and the identifier, first octet with the multicast bit clear and the local bit set).
bool deriveAddress() {
  IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
  OSData *id = chosen ? OSDynamicCast(OSData, chosen->getProperty("unique-chip-id")) : nullptr;
  bool ok = false;
  if (id && id->getLength() >= 8) {
    uint64_t hash = 0xcbf29ce484222325ull;
    static const char domain[] = "unixnu-bluetooth";
    for (unsigned i = 0; i < sizeof(domain) - 1; ++i) hash = (hash ^ uint8_t(domain[i])) * 0x100000001b3ull;
    const uint8_t *seed = static_cast<const uint8_t *>(id->getBytesNoCopy());
    bool nonzero = false;
    for (unsigned i = 0; i < id->getLength(); ++i) { nonzero |= seed[i] != 0; hash = (hash ^ seed[i]) * 0x100000001b3ull; }
    if (nonzero) {
      for (unsigned i = 0; i < 6; ++i) gAddress[i] = uint8_t(hash >> (i * 8));
      gAddress[0] = uint8_t((gAddress[0] & 0xfe) | 2);
      ok = true;
    }
  }
  if (ok) LOG("address %02x:%02x:%02x:%02x:%02x:%02x (from /chosen/unique-chip-id, locally administered)", gAddress[0], gAddress[1],
              gAddress[2], gAddress[3], gAddress[4], gAddress[5]);
  else LOG("no /chosen/unique-chip-id: the controller keeps its own address");
  if (chosen) chosen->release();
  return ok;
}

// ---- The radio as bluetoothd finds it (26C5035r FindTransportType, 0x10016e338): IOServiceNameMatching("bluetooth") (after
// "marconi-bt"), its transport-encoding (searched in the IODeviceTree plane from that entry) selects the HCI transport, 1 being H4
// (the daemon's table 0x100ba5598), whose UART is /dev/cu.BLTH; local-mac-address is the "DeviceTree address". This board's ADT
// has no bluetooth node, so the service carries the properties itself (as sheng's).
void publishRadio() {
  unsigned publish = 1;
  PE_parse_boot_argn("bt-publish", &publish, sizeof(publish));
  if (!publish || gRadio) return;
  IOService *radio = new IOService;
  if (!radio || !radio->init()) { if (radio) radio->release(); LOG("radio: no IOService"); return; }
  uint32_t encoding = 1, speed = gBaud;
  radio->setName("bluetooth");
  bool ok = radio->setProperty("device_type", "bluetooth") && radio->setProperty("compatible", "qcom,qca6490-bt") &&
            radio->setProperty("transport-encoding", &encoding, 4) &&
            radio->setProperty("transport-speed", &speed, 4);
  if (ok && gAddressOk) ok = radio->setProperty("local-mac-address", gAddress, 6);
  IOService *platform = IOService::getPlatform();
  if (ok && platform && radio->attach(platform)) {
    gRadio = radio;
    radio->registerService();
    if (gAddressOk) {
      IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
      if (chosen) { chosen->setProperty("mac-address-bluetooth0", gAddress, 6); chosen->release(); }
    }
    LOG("radio: IOService \"bluetooth\" published (transport-encoding 1 = H4 on /dev/cu.BLTH, transport-speed %u)", speed);
  } else {
    radio->release();
    LOG("radio: IOService \"bluetooth\" NOT published (properties %d, platform %p)", ok, platform);
  }
}

// One-time setup: registers, rails and pins as found, wrapper 2 clocks, the serial engine check and the DMA memory behind the SMMU.
bool resources() {
  if (gResources) return true;
  gcc = ml_io_map(kGcc, 0x80000);
  se = ml_io_map(kSe, 0x4000);
  wrapper = ml_io_map(kWrapper, 0x2000);
  tlmmUart = ml_io_map(kTlmm + kCts * 0x1000ull, 7 * 0x1000);
  tlmmXo = ml_io_map(kTlmm + kXo * 0x1000ull, 0x1000);
  smmuBase = ml_io_map(kSmmu, 0xd0000);
  if (!gcc || !se || !wrapper || !tlmmUart || !tlmmXo || !smmuBase) { LOG("stop: registers not mapped"); return false; }

  // 1. Rails and pins as the boot firmware left them.
  const unsigned railsOff = readRails();
  static const char *const names[] = {"CTS", "RTS", "TX", "RX", "WL_EN", "BT_EN", "SW_CTRL"};
  for (unsigned g = kCts; g <= kSwCtrl; ++g) logPin(g, names[g - kCts]);
  logPin(kXo, "XO_CLK");
  if (railsOff && gMode < 2) { LOG("stop: %u required rail(s) read off; not voting RPMh (bluetooth=2 tries anyway)", railsOff); return false; }
  if (pinIn(kWlEn)) LOG("note: WL_EN is high (WLAN powered by someone else); left as it is");

  // 2. Wrapper 2 clocks (shared votes: setting a bit never turns another master's clock off).
  const uint32_t vote = rd(gcc, kVote2), gpll0 = rd(gcc, 0);
  LOG("clock: vote %08x gpll0 mode %08x (vote %08x) cbcr s5 %08x m-ahb %08x s-ahb %08x core %08x core2x %08x rcg %08x/%08x", vote,
      gpll0, rd(gcc, kGpll0Vote), rd(gcc, kCbcrS5), rd(gcc, kCbcrMAhb), rd(gcc, kCbcrSAhb), rd(gcc, kCbcrCore), rd(gcc, kCbcrCore2x),
      rd(gcc, kRcg), rd(gcc, kRcg + 4));
  wr(gcc, kGpll0Vote, rd(gcc, kGpll0Vote) | 1u);
  wr(gcc, kVote2, vote | kVoteCore | kVoteSAhb | kVoteMAhb | kVoteCore2x | kVoteS5);
  unsigned i = 0;
  for (; i < 1000 && (rd(gcc, kCbcrS5) & 0x80000000u); ++i) IODelay(1);
  LOG("clock: voted %08x after %u us: cbcr s5 %08x core %08x core2x %08x gpll0 %08x", rd(gcc, kVote2), i, rd(gcc, kCbcrS5),
      rd(gcc, kCbcrCore), rd(gcc, kCbcrCore2x), rd(gcc, 0));
  if (rd(gcc, kCbcrS5) & 0x80000000u) { LOG("stop: the SE5 serial clock stays off"); return false; }

  // 3. The serial engine: UART microcode (protocol 2), wrapper version.
  const uint32_t fw = rd(se, 0x68), status = rd(se, 0x40), ifd = rd(se, 0x64), hw = rd(se, 0xe24), hw1 = rd(se, 0xe28);
  LOG("uart: SE5 fw %08x (protocol %u, version %u.%u) status %08x if-disable %x hw %08x/%08x, wrapper version %08x", fw, (fw >> 8) & 0xff,
      (fw >> 4) & 15, fw & 15, status, ifd, hw, hw1, rd(wrapper, 4));
  if (((fw >> 8) & 0xff) != 2) { LOG("stop: SE5 does not run the UART protocol"); return false; }

  // 4. DMA memory behind a pass-through stream mapping of the wrapper (stream 0x483).
  dmaMemory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous, kDmaBytes,
                                                               0xfffffff000ULL);
  if (dmaMemory && dmaMemory->prepare() == kIOReturnSuccess) {
    dmaVirt = static_cast<uint8_t *>(dmaMemory->getBytesNoCopy());
    dmaPhys = dmaMemory->getPhysicalSegment(0, nullptr);
  }
  if (!dmaVirt || !dmaPhys) { LOG("stop: no DMA memory"); return false; }
  {
    struct smmu_io io = {reinterpret_cast<void *>(smmuBase), [](void *c, unsigned o) { return rd(reinterpret_cast<vm_offset_t>(c), o); },
                         [](void *c, unsigned o, uint32_t v) { wr(reinterpret_cast<vm_offset_t>(c), o, v); }};
    struct smmu_plan plan = smmu_plan_bypass(&io, kStream, dmaPhys, kDmaBytes);
    const char *error = smmu_configure_bypass(&io, &plan, kStream);
    LOG("dma: %u bytes at %llx, SMMU stream %x slot %u bank %u%s%s: %s", unsigned(kDmaBytes), (unsigned long long)dmaPhys, kStream, plan.slot,
        plan.bank, plan.reuse ? " (reused)" : "", plan.bank_ready ? " (bank ready)" : "", error ? error : "ok");
    if (error) return false;
  }
  struct qbt_platform platform = {nullptr, allocate, release, nowNs, uartWrite, uartDrained, uartSpeed, uartFlow, uartClock, pump,
                                  waitUntil, hostReceive, firmwareGet, firmwarePut, logLine, nullptr};
  core = qbt_create(&platform);
  if (!core) { LOG("stop: no memory for the protocol state"); return false; }
  gResources = true;
  return true;
}

// Power, firmware and start (milestone M0's sequence); returns 0 with the controller ready for the host, or a negative errno with
// it powered down again.
int powerOn() {
  const uint64_t started = nowNs(nullptr);
  gBooting = true;
  // 5. The UART engine, prepared at 115200 but not started.
  uint32_t hz = 0;
  int e = sourceFor(115200, &hz);
  if (!e) e = stopEngine();
  struct qbt_dma_buffer tx = {dmaVirt, dmaPhys, QBT_GENI_TX_SIZE}, rx[QBT_GENI_RX_COUNT];
  for (unsigned b = 0; b < QBT_GENI_RX_COUNT; ++b)
    rx[b] = {dmaVirt + 4096 + b * QBT_GENI_RX_SIZE, dmaPhys + 4096 + b * QBT_GENI_RX_SIZE, QBT_GENI_RX_SIZE};
  struct qbt_geni_ops ops = {nullptr, seRead, seWrite, barrier, dmaSync, nowNs, irqMask, wake, receive};
  if (!e) e = qbt_geni_prepare(&geni, &ops, &tx, rx);
  if (!e) e = qbt_geni_set_rate(&geni, 115200, hz, 16);
  if (e) { LOG("stop: UART engine not prepared (%d), status %08x", e, rd(se, 0x40)); gBooting = false; return e; }
  gLineBaud = 115200;
  if (gIrqWanted && !gIrqAttached) {
    // The engine's IRQ enables are off until qbt_geni_start, which also unmasks the line.
    const int a = armcpu_spi_attach ? armcpu_spi_attach(kIntid, false, serialIrq, nullptr, nullptr, nullptr) : -1;
    gIrqAttached = a == 0 && armcpu_spi_mask;
    irqMask(nullptr, true);
    LOG("irq: INTID %u %s (%d); %s", kIntid, gIrqAttached ? "attached" : "NOT attached", a,
        gIrqAttached ? "the worker sleeps until the engine interrupts (20 ms safety poll)" : "polling instead");
  }

  // 6. Power: Samsung btpower.c bt_configure_gpios(on), WLAN off. UART pins in their default (GPIO) state first.
  pinCtl(kCts, 0); pinCtl(kRts, 1); pinCtl(kTx, 3); pinCtl(kRx, 1);
  if (!((rd(pinBase(kSwCtrl), 0) >> 2) & 15)) pinCtl(kSwCtrl, rd(pinBase(kSwCtrl), 0) & ~(1u << 9));
  pinOut(kBtEn, false); pinCtl(kBtEn, (1u << 9) | 1u);   // bt_en: GPIO, 2 mA, output low, pull-down
  LOG("BT_EN low, SW_CTRL %u", pinIn(kSwCtrl));
  IOSleep(50);
  if (!pinIn(kWlEn)) IOSleep(100);   // WLAN off: BT_EN_DEFAULT_DELAY for the AON output to discharge
  pinOut(kXo, true); pinCtl(kXo, 1u << 9);
  IODelay(150);
  pinOut(kBtEn, true);
  gPowered = true;
  LOG("BT_EN high (XO_CLK high %u, BT_EN reads %u)", pinIn(kXo), pinIn(kBtEn));
  IODelay(5000);
  pinOut(kXo, false);
  IOSleep(50);
  const bool swCtrl = pinIn(kSwCtrl);
  LOG("SW_CTRL %s 55 ms after BT_EN", swCtrl ? "seen high: the controller is out of reset" : "still LOW (continuing)");
  logPin(kBtEn, "BT_EN");
  logPin(kSwCtrl, "SW_CTRL");
  // Active state: CTS no pull, RTS pull-down, TX pull-up, RX no pull, all qup20, 2 mA.
  pinCtl(kCts, 1u << 2); pinCtl(kRts, (1u << 2) | 1u); pinCtl(kTx, (1u << 2) | 3u); pinCtl(kRx, 1u << 2);
  e = qbt_geni_start(&geni);
  LOG("UART %s at 115200 (source %u Hz, divider %u, M_CLK %08x) (%d)", e ? "NOT up" : "up", hz, (hz + 921600) / 1843200, rd(se, 0x48), e);
  if (e) { gBooting = false; powerDown("UART not started"); return e; }
  {
    // Bytes before the first command are the controller's own (none expected).
    const uint64_t before = rxBytes, end = nowNs(nullptr) + 20000000ull;
    while (nowNs(nullptr) < end) { pump(nullptr); IOSleep(1); }
    if (rxBytes != before) LOG("uart: %llu bytes from the controller before the first command", (unsigned long long)(rxBytes - before));
  }

  // 7. ROM version, baud, rampatch and NVM, HCI Reset, the board's address, Read BD_ADDR (Gts8QbtBoot.c logs each).
  struct gts8_qbt_report report;
  e = gts8_qbt_boot(core, gBaud, gAddressOk ? gAddress : nullptr, &report);
  gBooting = false;
  struct qbt_stats stats;
  qbt_get_stats(core, &stats);
  LOG("M0 %s at step %u (%d) in %llu ms: rom %04x patch %04x soc %08x, address %s, tx %llu rx %llu bytes, commands %llu, timeouts %llu, "
      "hardware errors %llu (last %llx), uart dma tx %llu rx %llu, line errors %llu, dma errors %llu, fault %x/%x/%x/%x",
      e ? "FAILED" : "done", report.step, e, (unsigned long long)((nowNs(nullptr) - started) / 1000000), report.rom, report.patch,
      report.soc, report.bdaddr_set ? "set" : "NOT set", (unsigned long long)stats.tx_bytes, (unsigned long long)stats.rx_bytes,
      (unsigned long long)stats.commands, (unsigned long long)stats.timeouts, (unsigned long long)stats.hardware_errors,
      (unsigned long long)stats.last_hardware_error, (unsigned long long)geni.stats.tx_dma, (unsigned long long)geni.stats.rx_dma,
      (unsigned long long)geni.stats.line_errors, (unsigned long long)geni.stats.dma_errors, geni.fault_irq[0], geni.fault_irq[1],
      geni.fault_irq[2], geni.fault_irq[3]);
  if (e) { powerDown("start failed"); return e; }
  gReady = true;
  gFromHost = H4Reader{}; gFromController = H4Reader{};
  gFilter.type = 0;
  gLastRxNs = nowNs(nullptr);
  hci.completions = hci.commands;   // a command the old session left open does not count against this one
  return 0;
}

// The result for /dev/cu.BLTH (qbt_tty.c): positive errno, the firmware label and the line rate.
void powerResult(bool enabled, int error) {
  struct qbt_info info;
  qbt_get_info(core, &info);
  qbt_transport_power_result(enabled, error < 0 ? -error : error, info.firmware, gLineBaud);
}

int requestPower(void *, bool enabled) {
  uint32_t expected = 0;
  if (!__atomic_compare_exchange_n(&gPowerRequest, &expected, enabled ? 1u : 2u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return EBUSY;
  wake(nullptr);
  return 0;
}

void worker() {
  if (!resources()) { qbt_transport_boot_result(ENXIO, nullptr, 0); return; }
  int e = powerOn();
  powerResult(true, e);
  LOG("controller %s /dev/cu.BLTH (bluetoothd's H4 transport)%s", e ? "NOT handed to" : "handed to",
      e ? "; an open of the device restarts it" : "");
  uint8_t chunk[2048];
  uint64_t statsAt = nowNs(nullptr) + 10000000000ull;
  for (;;) {
    const uint32_t command = __atomic_exchange_n(&gPowerRequest, 0u, __ATOMIC_ACQ_REL);
    if (command == 1) {
      // A controller that left the host's last command without an answer for 5 s is restarted, as bluetoothd expects from opening the device.
      if (gReady && hci.commands > hci.completions && gLastCommandNs > gLastRxNs && nowNs(nullptr) - gLastCommandNs > 5000000000ull) {
        LOG("the controller has not answered command %04x: restarting it", hci.lastCommand);
        logHci("silent");
        powerDown("no answer");
      }
      LOG("power on requested (tty open or kern.qbt_power_on): controller %s", gReady ? "already running" : "restarting");
      e = gReady ? 0 : (gPowered ? (powerDown("restart"), powerOn()) : powerOn());
      powerResult(true, e);
    } else if (command == 2) {
      logHci("power off");
      if (gPowered) powerDown("power off requested");
      powerResult(false, 0);
    }
    if (gReady) {
      pump(nullptr);
      const bool active = qbt_transport_active();
      if (active != gServiceActive) {
        qbt_set_service(core, active);
        gServiceActive = active;
        LOG("host %s", active ? "attached: bluetoothd has /dev/cu.BLTH open, frames flow" : "detached (device closed); controller kept on");
        logHci(active ? "attach" : "detach");
      }
      size_t room = qbt_transmit_capacity(core);
      if (room > sizeof(chunk)) room = sizeof(chunk);
      if (room) {
        const uint32_t n = qbt_transport_tx_take(chunk, uint32_t(room));
        if (n) {
          watch(gFromHost, chunk, n, true);
          const size_t kept = withoutCallAudio(chunk, n);
          if (kept && qbt_transmit(core, chunk, kept)) LOG("hci: %u host bytes refused by the protocol", unsigned(kept));
        }
      }
      qbt_step(core);
      struct qbt_info info;
      qbt_get_info(core, &info);
      if (info.state == 3 || geni.state == QBT_GENI_FAILED) {
        const int error = info.state == 3 ? info.error : geni.error;
        struct qbt_stats stats;
        qbt_get_stats(core, &stats);
        LOG("controller FAILED (%d): timeouts %llu, wake retries %llu, hardware errors %llu, line errors %llu, dma errors %llu, "
            "fault %x/%x/%x/%x", error, (unsigned long long)stats.timeouts, (unsigned long long)stats.wake_retries,
            (unsigned long long)stats.hardware_errors, (unsigned long long)geni.stats.line_errors,
            (unsigned long long)geni.stats.dma_errors, geni.fault_irq[0], geni.fault_irq[1], geni.fault_irq[2], geni.fault_irq[3]);
        logHci("failure");
        powerDown("controller failed; the next open restarts it");
        powerResult(false, error ? error : -EIO);
      }
    }
    const uint64_t t = nowNs(nullptr);
    if (t >= statsAt) {
      logHci("periodic", false);
      statsAt = t + 10000000000ull;
    }
    uint64_t deadline = gReady ? qbt_deadline(core) : UINT64_MAX;
    const uint64_t g = gReady ? qbt_geni_deadline(&geni) : UINT64_MAX;
    if (g < deadline) deadline = g;
    if (statsAt < deadline) deadline = statsAt;
    if (!deadline) { thread_yield_to_preemption(); continue; }
    waitUntil(nullptr, deadline);
  }
}

void btThread(void *, wait_result_t) {
  thread_set_thread_name(current_thread(), "gts8-bluetooth");
  // After the touch start: it maps wrapper 1 in the same apps SMMU stream table (no lock between the two).
  for (unsigned t = 0; t < 300 && !gts8_input_done; ++t) IOSleep(100);
  LOG("M1 start (bluetooth=%u, target baud %u, %s, firmware: %u files from the addon, state %u)", gMode, gBaud,
      gIrqWanted ? "bt-irq=1" : "polled", gFileCount, gFirmwareState);
  for (unsigned i = 0; i < gFileCount; ++i) LOG("addon file gts8-firmware/bt/%s: %u bytes", gFiles[i].name, gFiles[i].size);
  worker();
  thread_terminate(current_thread());
}
}  // namespace

// The late display probe (LegacyDisplayProbe27.cpp) calls this in bsd_init, before the Data mount releases the addon and before
// launchd: the firmware is copied, the radio IOService is published and /dev/cu.BLTH is registered (devfs makes the node when ready);
// the bring-up itself runs on the worker.
extern "C" void gts8_bluetooth_start(void) {
  unsigned mode = 0;
  if (!PE_parse_boot_argn("bluetooth", &mode, sizeof(mode)) || !mode) return;
  static bool started;
  if (started) return;
  started = true;
  gMode = mode;
  unsigned baud = 0, irq = 0, verbose = 0;
  if (PE_parse_boot_argn("bt-baud", &baud, sizeof(baud)) && (baud == 115200 || baud == 3000000 || baud == 3200000)) gBaud = baud;
  if (PE_parse_boot_argn("bt-irq", &irq, sizeof(irq))) gIrqWanted = irq == 1;
  if (PE_parse_boot_argn("bt-hci-log", &verbose, sizeof(verbose))) gHciVerbose = verbose;
  preloadFirmware();
  gAddressOk = deriveAddress();
  publishRadio();
  struct qbt_transport_ops transport = {nullptr, wake, requestPower};
  const int e = qbt_transport_init(&transport);
  if (e) LOG("tty: /dev/cu.BLTH not registered (%d)", e);
  thread_t thread = THREAD_NULL;
  if (kernel_thread_start(btThread, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
  else { LOG("no thread"); qbt_transport_boot_result(ENOMEM, nullptr, 0); }
}
