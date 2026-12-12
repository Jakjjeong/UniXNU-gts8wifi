// SPDX-License-Identifier: BSD-2-Clause-Patent
// Galaxy Tab S8 (SM-X700) touch: Novatek NT36523 on I2C, QUPv3 wrapper 1 SE0 at 0x00a80000 (Linux i2c-43,
// address 0x62, pins GPIO28/29 function qup8, interrupt GPIO46). Entry point touchProbeStart(), called by
// LegacyDisplayProbe.cpp on native-touch=1 after the display is up.
//
// Stage 1 (this file, gts8-touch-diag=1): read the clock votes, the pin configuration and the serial engine,
// try one I2C transfer, and stop with everything on the panic screen. No finger reports yet.
#include <stdint.h>
#include <stddef.h>
#include <IOKit/IOLib.h>
#include <libkern/libkern.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include "SmmuBypass.h"
#include <pexpert/pexpert.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <mach/mach_time.h>

extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
// osfmk/kern/debug.c (gts8-panic-twrp.patch): the IMEM page whose restart_reason a panic sets before restarting into recovery.
extern "C" volatile uintptr_t gts8_panic_imem;
extern "C" volatile uint32_t gts8_panic_seconds;
extern "C" void gts8_gpu_probe(unsigned mode);   // Gts8GpuProbe.cpp
extern "C" volatile uint32_t armcpu_smp_running;   // ArmCpu.cpp
// HID side, for the touch diagnostic: LinkStubs (observed codes), HidInputProbe.cpp, NativeHidInput.cpp.
extern "C" volatile unsigned gts8_hid_obs_count[8];
extern "C" volatile int gts8_hid_obs_last[8];
extern "C" volatile uint32_t native_hid_stage, native_hid_touch_status, native_touch_edge_stats[4], native_touch_hid_multi[3];

// The finger state the HID publisher (ShengHidInput) reads, and the hooks LegacyDisplayProbe reports.
extern "C" void thread_set_thread_name(thread_t, const char *);
extern "C" {
volatile unsigned native_touch_app_id, native_touch_crc_expected, native_touch_crc_received, native_touch_data0,
    native_touch_data1, native_touch_data2, native_touch_hdr0, native_touch_hdr1, native_touch_hdr2, native_touch_hdr3,
    native_touch_ready, native_touch_ready_ms, native_touch_stage_total, native_touch_stage_value;
volatile unsigned native_touch_app_rc[3], native_touch_pin_cfg[3], native_touch_pin_want[3], native_touch_tlmm_probe[3];
volatile uint32_t native_touch_fail_step, native_touch_seq, native_touch_count, native_touch_hid_reports;
volatile int native_touch_stage_result;
volatile int native_touch_xs[12], native_touch_ys[12], native_touch_ids[12];
char native_touch_stage_name[32];
static void (*gSink)(void *);
static void *gSinkContext;
void native_touch_set_sink(void (*sink)(void *), void *context) { gSinkContext = context; gSink = sink; }
}

namespace {
constexpr uint64_t kGcc = 0x00100000, kTlmm = 0x0f100000, kSe = 0x00a80000;
// GCC (gcc-sm8450.c): wrapper 1 SE0 serial clock, wrapper 1 master and slave AHB, their votes, the SE0 RCG.
constexpr uint32_t kCbcrS0 = 0x2800c, kCbcrMAhb = 0x28004, kCbcrSAhb = 0x28008, kVote = 0x62008, kRcg = 0x28014;
// The wrapper core clocks (gcc_qupv3_wrap1_core_2x_clk / core_clk; halt 0x3314c / 0x33140, gcc-sm8450.c) run the DMA master and the
// FIFO side; firmware left them unvoted (vote 0x400283c0 has bits 18/19 clear).
constexpr uint32_t kCbcrCore2x = 0x3314c, kCbcrCore = 0x33140, kVoteCore2x = 1u << 18, kVoteCore = 1u << 19;
constexpr uint32_t kVoteS0 = 1u << 22, kVoteMAhb = 1u << 20, kVoteSAhb = 1u << 21;
// GENI serial engine (geni-se.h, i2c-qcom-geni.c).
constexpr uint32_t FW_REV = 0x68, IF_DISABLE = 0x64, STATUS = 0x40, M_CLK_CFG = 0x48, CLK_SEL = 0x7c, BYTE_GRAN = 0x254,
    DMA_MODE = 0x258, TX_PACK0 = 0x260, TX_PACK1 = 0x264, I2C_TX_LEN = 0x26c, I2C_RX_LEN = 0x270, SCL_CNT = 0x278,
    RX_PACK0 = 0x284, RX_PACK1 = 0x288, M_CMD0 = 0x600, M_IRQ_STATUS = 0x610, M_IRQ_EN = 0x614,
    M_IRQ_CLEAR = 0x618, S_IRQ_CLEAR = 0x648,
    SE_IRQ_EN = 0xe1c, HW_PARAM0 = 0xe24;
// SE DMA (geni-se.h). This board's firmware sets FIFO_IF_DISABLE (GSI mode), but the engine's own DMA master still works
// (sheng, SM8550, same situation): the engine reads and writes memory through the apps SMMU as the wrapper's stream 0x43.
constexpr uint32_t DMA_TX_PTR_L = 0xc30, DMA_TX_PTR_H = 0xc34, DMA_TX_ATTR = 0xc38, DMA_TX_LEN = 0xc3c, DMA_TX_STAT = 0xc40,
    DMA_TX_CLR = 0xc44, DMA_TX_EN_SET = 0xc4c, DMA_TX_FSM_RST = 0xc58, DMA_RX_PTR_L = 0xd30, DMA_RX_PTR_H = 0xd34,
    DMA_RX_ATTR = 0xd38, DMA_RX_LEN = 0xd3c, DMA_RX_STAT = 0xd40, DMA_RX_CLR = 0xd44, DMA_RX_EN_SET = 0xd4c,
    DMA_RX_FSM_RST = 0xd58, DMA_GENERAL_CFG = 0xe30;
constexpr uint64_t kSmmu = 0x15000000;
constexpr uint16_t kQupSid = 0x43;   // qupv3_1_geni_se@ac0000: iommus = <&apps_smmu 0x43 0x0>

vm_offset_t gcc, se, tlmm28, tlmm29, tlmm46;
inline uint32_t rd(vm_offset_t base, uint32_t off) { return *reinterpret_cast<volatile uint32_t *>(base + off); }
inline void wr(vm_offset_t base, uint32_t off, uint32_t value) {
  *reinterpret_cast<volatile uint32_t *>(base + off) = value;
  __asm__ volatile("dsb sy" ::: "memory");
}

uint8_t *dmaVirt;
uint64_t dmaPhys;
void cacheRange(void *p, size_t len, bool invalidate) {
  uint64_t ctr;
  __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
  size_t line = 4u << ((ctr >> 16) & 15);
  for (uintptr_t a = reinterpret_cast<uintptr_t>(p) & ~(line - 1); a < reinterpret_cast<uintptr_t>(p) + len; a += line) {
    if (invalidate) __asm__ volatile("dc civac, %0" ::"r"(a) : "memory");
    else __asm__ volatile("dc cvac, %0" ::"r"(a) : "memory");
  }
  __asm__ volatile("dsb sy" ::: "memory");
}
uint32_t smmuRd(void *ctx, unsigned o) { return rd(reinterpret_cast<vm_offset_t>(ctx), o); }
void smmuWr(void *ctx, unsigned o, uint32_t v) { wr(reinterpret_cast<vm_offset_t>(ctx), o, v); }

// Waits for the M command to finish (or fail) and, if `dmaStat` is set, the DMA direction's DONE. Returns
// M_IRQ status | (DMA status << 24) | timeout flag bit 23.
struct Bus { vm_offset_t se; uint8_t *virt; uint64_t phys; };
uint32_t waitXferOn(vm_offset_t se, uint32_t dmaStat, uint32_t dmaClr) {
  uint32_t m = 0, d = 0;
  for (unsigned i = 0; i < 20000; ++i) {
    m |= rd(se, M_IRQ_STATUS);
    if (dmaStat) d |= rd(se, dmaStat);
    bool err = m & ((1u << 1) | (1u << 2) | (1u << 3) | (1u << 5));
    if (err || ((m & 1u) && (!dmaStat || (d & 1u)))) break;
    if (i == 19999) m |= 1u << 23;
    IODelay(10);
  }
  wr(se, M_IRQ_CLEAR, 0xffffffff);
  if (dmaClr) wr(se, dmaClr, 0xffffffff);
  bool bad = (m & ((1u << 23) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 5))) || (d & (1u << 2));
  if (bad) {
    wr(se, DMA_TX_FSM_RST, 1); wr(se, DMA_RX_FSM_RST, 1); IODelay(100);
    wr(se, DMA_TX_CLR, 0xffffffff); wr(se, DMA_RX_CLR, 0xffffffff); wr(se, M_IRQ_CLEAR, 0xffffffff);
  }
  return (m & 0x00ffffff) | (d << 24);
}

// One I2C message pair: write `tx` (repeated start if a read follows), then read `rxLen` bytes into `rx`.
// Returns the write's status in `ws` and the read's in the result (0 when there is nothing to read).
uint32_t i2cXferOn(const Bus &bus, uint8_t addr, const uint8_t *tx, unsigned txLen, uint8_t *rx, unsigned rxLen, uint32_t *ws) {
  const vm_offset_t se = bus.se;
  uint8_t *dmaVirt = bus.virt;
  const uint64_t dmaPhys = bus.phys;
  *ws = 0;
  if (txLen) {
    for (unsigned i = 0; i < txLen; ++i) dmaVirt[i] = tx[i];
    cacheRange(dmaVirt, txLen, false);
    wr(se, M_IRQ_CLEAR, 0xffffffff); wr(se, DMA_TX_CLR, 0xffffffff);
    wr(se, I2C_TX_LEN, txLen);
    wr(se, M_CMD0, (1u << 27) | (uint32_t(addr) << 9) | (rxLen ? (1u << 2) : 0));
    wr(se, DMA_TX_EN_SET, 7);
    wr(se, DMA_TX_PTR_L, uint32_t(dmaPhys)); wr(se, DMA_TX_PTR_H, uint32_t(dmaPhys >> 32));
    wr(se, DMA_TX_ATTR, 1); wr(se, DMA_TX_LEN, txLen);
    *ws = waitXferOn(se, DMA_TX_STAT, DMA_TX_CLR);
    if ((*ws & 0x00fffffe) || !(*ws & 1u)) return 0;
  }
  if (!rxLen) return 0;
  uint8_t *buf = dmaVirt + 2048;
  for (unsigned i = 0; i < rxLen; ++i) buf[i] = 0xee;
  cacheRange(buf, rxLen, true);
  wr(se, M_IRQ_CLEAR, 0xffffffff); wr(se, DMA_RX_CLR, 0xffffffff);
  wr(se, I2C_RX_LEN, rxLen);
  wr(se, M_CMD0, (2u << 27) | (uint32_t(addr) << 9));
  wr(se, DMA_RX_EN_SET, 7);
  wr(se, DMA_RX_PTR_L, uint32_t(dmaPhys + 2048)); wr(se, DMA_RX_PTR_H, uint32_t((dmaPhys + 2048) >> 32));
  wr(se, DMA_RX_ATTR, 0); wr(se, DMA_RX_LEN, rxLen);
  uint32_t rs = waitXferOn(se, DMA_RX_STAT, DMA_RX_CLR);
  cacheRange(buf, rxLen, true);
  for (unsigned i = 0; i < rxLen; ++i) rx[i] = buf[i];
  return rs;
}

// The touch bus (wrapper 1 SE0).
uint32_t i2cXfer(uint8_t addr, const uint8_t *tx, unsigned txLen, uint8_t *rx, unsigned rxLen, uint32_t *ws) {
  return i2cXferOn(Bus{se, dmaVirt, dmaPhys}, addr, tx, txLen, rx, rxLen, ws);
}

// Finger reports (nt36xxx event map, firmware address 0x01 with the page at the event buffer 0x2FE00): 65 bytes from
// offset 0, ten 6-byte slots. Slot byte 0: id << 3 | status (Samsung: 0 finger, 3 glove, 5 palm); X = b1 << 4 | b3 >> 4; Y = b2 << 4 |
// b3 & 15, in panel pixels (novatek,resolution 1600 x 2560, the display's portrait orientation).
constexpr unsigned kSlots = 10, kPanelW = 1600, kPanelH = 2560;
// The HID side (NativeHidInput::touchSend) takes X in 0..30480 and Y in 0..20320 (the alioth contract).
constexpr long kHidW = 30480, kHidH = 20320;
void publish(unsigned count, const int *ids, const int *xs, const int *ys) {
  native_touch_seq = native_touch_seq + 1;
  __asm__ volatile("dmb ish" ::: "memory");
  native_touch_count = count;
  for (unsigned i = 0; i < count; ++i) {
    native_touch_xs[i] = xs[i]; native_touch_ys[i] = ys[i]; native_touch_ids[i] = ids[i];
  }
  __asm__ volatile("dmb ish" ::: "memory");
  native_touch_seq = native_touch_seq + 1;
  if (gSink) gSink(gSinkContext);
}

// Polled: the interrupt (GPIO46, falling edge) is not routed yet. About 120 reads a second while a finger is down,
// 30 while the panel is idle.
unsigned gDiag;
// gts8-rotate (the display's fixed rotation, NativeLegacyDisplay.cpp): the contacts are given in the turned display's frame. 1: frame
// x = panel y, frame y = 1599 - panel x (2560 x 1600); 3: frame x = 2559 - panel y, frame y = panel x; 0: the panel's own portrait frame.
unsigned gRotate;
// Under heavy load the QUPv3 serial engine can wedge and stop answering the panel; the thread keeps polling but every read fails, and
// it never recovered without a reboot. Re-run geni_se_init (the serial-engine half of touchProbeStart) to un-wedge it. Register writes
// only, on the touch thread itself, so no locking and no scheduler changes (a thread-priority attempt panicked earlier).
void seGeniInitOn(vm_offset_t se) {
  wr(se, 0xe18 /* SE_GSI_EVENT_EN */, 0);
  wr(se, M_IRQ_CLEAR, 0xffffffff); wr(se, S_IRQ_CLEAR, 0xffffffff);
  wr(se, DMA_TX_CLR, 0xffffffff); wr(se, DMA_RX_CLR, 0xffffffff);
  wr(se, 0x28 /* SE_GENI_CGC_CTRL */, rd(se, 0x28) | 0x7f);
  wr(se, 0x24 /* GENI_OUTPUT_CTRL */, 0x7f);
  wr(se, 0x20 /* GENI_FORCE_DEFAULT_REG */, 1);
  wr(se, DMA_GENERAL_CFG, rd(se, DMA_GENERAL_CFG) | 0xf);
  wr(se, SE_IRQ_EN, 0xf);
  wr(se, M_IRQ_EN, (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 5) | (1u << 10) | (1u << 11) | (1u << 12));
  wr(se, TX_PACK0, 0x0007F8FE); wr(se, TX_PACK1, 0x000FFEFE);
  wr(se, RX_PACK0, 0x0007F8FE); wr(se, RX_PACK1, 0x000FFEFE); wr(se, BYTE_GRAN, 0);
  wr(se, DMA_MODE, 1);
  wr(se, CLK_SEL, 0); wr(se, M_CLK_CFG, (2u << 4) | 1); wr(se, SCL_CNT, (5u << 20) | (11u << 10) | 22u);
}
void seGeniReinit() { seGeniInitOn(se); }
void touchThread(void *, wait_result_t) {
  thread_set_thread_name(current_thread(), "gts8-touch");
  static const uint8_t reg0[1] = {0x00};
  uint8_t ev[66];
  unsigned lastCount = 0, errors = 0, okReads = 0, fingerFrames = 0, changed = 0, consecFail = 0, recoveries = 0;
  uint8_t prev[12] = {}, seen0[8] = {}, seen6[4] = {};
  unsigned nSeen0 = 0, nSeen6 = 0, minX = 0xffff, maxX = 0, minY = 0xffff, maxY = 0;
  uint64_t start = mach_absolute_time(), limit;
  nanoseconds_to_absolutetime(150ull * 1000000000ull, &limit);
  for (;;) {
    if (gDiag == 2 && mach_absolute_time() - start > limit) {
      panic("gts8 touch run: ok %u err %u changed %u fingers %u sink %d hid %u last %08x | HID stage %u split %u obs2 %u/%x obs3 %u/%x obs4 %u/%x obs6 %u/%x edge %u %u %u %u multi %u %u %u | b0 %02x %02x %02x %02x %02x %02x %02x %02x (%u) | "
            "b6 %02x %02x %02x %02x (%u) | x %u-%u y %u-%u | now %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x "
            "%02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x",
            okReads, errors, changed, fingerFrames, gSink != nullptr, native_touch_hid_reports, native_touch_data2,
            native_hid_stage, native_hid_touch_status, gts8_hid_obs_count[2], gts8_hid_obs_last[2], gts8_hid_obs_count[3], gts8_hid_obs_last[3],
            gts8_hid_obs_count[4], gts8_hid_obs_last[4], gts8_hid_obs_count[6], gts8_hid_obs_last[6],
            native_touch_edge_stats[0], native_touch_edge_stats[1], native_touch_edge_stats[2], native_touch_edge_stats[3],
            native_touch_hid_multi[0], native_touch_hid_multi[1], native_touch_hid_multi[2], seen0[0], seen0[1], seen0[2], seen0[3], seen0[4], seen0[5], seen0[6], seen0[7], nSeen0,
            seen6[0], seen6[1], seen6[2], seen6[3], nSeen6, minX, maxX, minY, maxY,
            ev[0], ev[1], ev[2], ev[3], ev[4], ev[5], ev[6], ev[7], ev[8], ev[9], ev[10], ev[11], ev[12], ev[13], ev[14], ev[15],
            ev[16], ev[17], ev[18], ev[19], ev[20], ev[21], ev[22], ev[23], ev[24], ev[25], ev[26], ev[27], ev[28], ev[29], ev[30],
            ev[31], ev[32], ev[33], ev[34], ev[35]);
    }
    uint32_t ws = 0;
    uint32_t rs = i2cXfer(0x01, reg0, 1, ev, 65, &ws);
    if (!(rs & 1u) || (rs & 0x00fffffe & ~0x80u)) {
      native_touch_fail_step = 20; native_touch_stage_value = rs; native_touch_data0 = ws;
      if (++errors > 50) { IOSleep(100); }
      if (++consecFail >= 8) {   // ~1.6 s of unbroken failures: the engine is wedged, re-init it instead of waiting for a reboot
        seGeniReinit();
        ++recoveries;
        printf("gts8-touch: panel unresponsive (%u reads in a row), re-initialized the I2C engine (recovery %u)\n", consecFail, recoveries);
        consecFail = 0;
      }
      IOSleep(8);
      continue;
    }
    consecFail = 0;
    native_touch_ready = native_touch_ready + 1;
    okReads++;
    bool diff = false;
    for (unsigned i = 0; i < 12; ++i) { if (prev[i] != ev[i]) diff = true; prev[i] = ev[i]; }
    if (diff) ++changed;
    {
      bool f = false; for (unsigned i = 0; i < nSeen0; ++i) f |= seen0[i] == ev[0];
      if (!f && nSeen0 < 8) seen0[nSeen0++] = ev[0];
      f = false; for (unsigned i = 0; i < nSeen6; ++i) f |= seen6[i] == ev[6];
      if (!f && nSeen6 < 4) seen6[nSeen6++] = ev[6];
      unsigned x = (unsigned(ev[1]) << 4) | (ev[3] >> 4), y = (unsigned(ev[2]) << 4) | (ev[3] & 15);
      if (x < minX) minX = x; if (x > maxX) maxX = x; if (y < minY) minY = y; if (y > maxY) maxY = y;
    }
    int ids[kSlots], xs[kSlots], ys[kSlots];
    unsigned count = 0;
    for (unsigned i = 0; i < kSlots; ++i) {
      const uint8_t *e = ev + 6 * i;
      unsigned status = e[0] & 7, id = e[0] >> 3;
      // Samsung firmware (nt36523_tablet_i2c/nt36xxx.c): 0 finger, 3 glove, 5 palm are contacts; id 0 or > 10 is empty.
      if ((status != 0 && status != 3 && status != 5) || id < 1 || id > kSlots) continue;
      unsigned x = (unsigned(e[1]) << 4) | (e[3] >> 4), y = (unsigned(e[2]) << 4) | (e[3] & 15);
      if (x >= kPanelW || y >= kPanelH) continue;
      long fx = x, fy = y, fw = kPanelW, fh = kPanelH;
      if (gRotate == 1) { fx = y; fy = long(kPanelW) - 1 - x; fw = kPanelH; fh = kPanelW; }
      else if (gRotate == 3) { fx = long(kPanelH) - 1 - y; fy = x; fw = kPanelH; fh = kPanelW; }
      ids[count] = int(id); xs[count] = int(fx * kHidW / fw); ys[count] = int(fy * kHidH / fh);
      ++count;
    }
    if (count || lastCount) publish(count, ids, xs, ys);
    if (count) ++fingerFrames;
    if (count) { native_touch_data1 = ev[0]; native_touch_data2 = (unsigned(xs[0]) << 16) | unsigned(ys[0]); }
    lastCount = count;
    IOSleep(count ? 8 : 33);
  }
}

// Camera, stage 1 (gts8-cam=1): the rear wide module's EEPROM (vendor DTS qcom,eeprom58, 7-bit 0x58) and focus actuator
// (qcom,actuator0, 0x18) sit on an ordinary QUPv3 I2C bus, wrapper 0 SE2 at 0x00988000 (Linux i2c@988000: pins GPIO8/9 function
// qup2, apps SMMU stream 0x5a3). Both are powered by GPIO-switched fixed LDOs, CAM_LDO_EN (GPIO107) and CAM_IO_LDO_EN (GPIO117).
// The image sensor's reset (CAM_RESET3, GPIO120) is held low, so the sensor itself stays in reset. This scans the bus, reads the
// first 1 KiB of the EEPROM into the log (the module's identity and calibration), and then puts every pin back as it was.
constexpr uint64_t kCamSe = 0x00988000;
constexpr uint16_t kCamSid = 0x5a3;
// gcc-sm8450.c: gcc_qupv3_wrap0_s2_clk (halt 0x27274, vote bit 12) and its RCG at 0x2727c; wrap_0 m/s AHB (bits 6/7); wrap0
// core 2x / core (bits 9/8).
constexpr uint32_t kCamCbcr = 0x27274, kCamRcg = 0x2727c, kCamVotes = (1u << 12) | (1u << 6) | (1u << 7) | (1u << 9) | (1u << 8);
constexpr unsigned kCamPins[5] = {8, 9, 107, 117, 120};

bool camOk(uint32_t st) { return (st & 1u) && !(st & ((1u << 1) | (1u << 10) | (1u << 23))) && !((st >> 24) & 4u); }

void camProbe() {
  vm_offset_t pin[5] = {};
  uint32_t cfg0[5] = {}, io0[5] = {};
  for (unsigned i = 0; i < 5; ++i) {
    pin[i] = ml_io_map(kTlmm + kCamPins[i] * 0x1000ull, 0x1000);
    if (!pin[i]) { IOLog("gts8-cam: cannot map GPIO%u\n", kCamPins[i]); return; }
    cfg0[i] = rd(pin[i], 0); io0[i] = rd(pin[i], 4);
  }
  vm_offset_t s2 = ml_io_map(kCamSe, 0x4000);
  if (!s2 || !gcc) { IOLog("gts8-cam: cannot map the serial engine\n"); return; }
  IOLog("gts8-cam: pins before: 8 %x/%x 9 %x/%x 107 %x/%x 117 %x/%x 120 %x/%x\n", cfg0[0], io0[0], cfg0[1], io0[1], cfg0[2],
        io0[2], cfg0[3], io0[3], cfg0[4], io0[4]);
  // Clocks: the shared votes, and the serial clock's RCG on the 19.2 MHz crystal (CFG source 0, divider bypass; CMD bit 0 latches).
  uint32_t cbBefore = rd(gcc, kCamCbcr), rcgBefore = rd(gcc, kCamRcg + 4);
  wr(gcc, kVote, rd(gcc, kVote) | kCamVotes);
  wr(gcc, kCamRcg + 4, 0);
  wr(gcc, kCamRcg, rd(gcc, kCamRcg) | 1u);
  for (unsigned i = 0; i < 1000 && (rd(gcc, kCamRcg) & 1u); ++i) IODelay(1);
  IODelay(200);
  uint32_t cbAfter = rd(gcc, kCamCbcr);
  uint32_t fw = rd(s2, FW_REV);
  IOLog("gts8-cam: s2 clock %08x -> %08x (rcg cfg was %08x), SE fw %08x\n", cbBefore, cbAfter, rcgBefore, fw);
  if ((cbAfter & 0x80000000u) || ((fw >> 8) & 0xff) != 3) { IOLog("gts8-cam: bus not usable (clock off or not I2C firmware)\n"); return; }
  // Pins: I2C (function 1, 6 mA, no bias: Linux qupv3_se2_i2c_active); reset low; then the two LDOs on (GPIO mode, output high).
  wr(pin[0], 0, (1u << 2) | (2u << 6));
  wr(pin[1], 0, (1u << 2) | (2u << 6));
  wr(pin[4], 4, 0); wr(pin[4], 0, 1u << 9);
  wr(pin[3], 4, 2); wr(pin[3], 0, 1u << 9);
  IOSleep(2);
  wr(pin[2], 4, 2); wr(pin[2], 0, 1u << 9);
  IOSleep(20);
  IOBufferMemoryDescriptor *mem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
      kIODirectionInOut | kIOMemoryPhysicallyContiguous, 4096, 0xfffffff000ULL);
  Bus bus = {s2, nullptr, 0};
  if (mem && mem->prepare() == kIOReturnSuccess) {
    bus.virt = static_cast<uint8_t *>(mem->getBytesNoCopy());
    bus.phys = mem->getPhysicalSegment(0, nullptr);
  }
  const char *err = bus.virt && bus.phys ? nullptr : "no DMA buffer";
  if (!err) {
    vm_offset_t smmu = ml_io_map(kSmmu, 0xd0000);
    if (!smmu) err = "no SMMU map";
    else {
      struct smmu_io io = {reinterpret_cast<void *>(smmu), smmuRd, smmuWr};
      struct smmu_plan plan = smmu_plan_bypass(&io, kCamSid, bus.phys, 4096);
      err = smmu_configure_bypass(&io, &plan, kCamSid);
    }
  }
  if (err) IOLog("gts8-cam: %s\n", err);
  else {
    seGeniInitOn(s2);
    // Who answers: a one-byte read at every address (a missing device is a NACK).
    char list[200]; unsigned n = 0, found = 0;
    list[0] = 0;
    for (unsigned a = 0x08; a < 0x78; ++a) {
      uint8_t b = 0; uint32_t ws = 0;
      uint32_t rs = i2cXferOn(bus, uint8_t(a), nullptr, 0, &b, 1, &ws);
      if (camOk(rs) && n + 4 < sizeof list) { n += snprintf(list + n, sizeof list - n, " %02x", a); ++found; }
    }
    IOLog("gts8-cam: %u device(s) answer on i2c@988000:%s\n", found, found ? list : " none");
    // The EEPROM: 16-bit word address, then 256-byte reads.
    uint8_t buf[256];
    unsigned good = 0;
    for (unsigned off = 0; off < 1024; off += 256) {
      const uint8_t at[2] = {uint8_t(off >> 8), uint8_t(off)};
      uint32_t ws = 0;
      uint32_t rs = i2cXferOn(bus, 0x58, at, 2, buf, 256, &ws);
      if (!camOk(rs)) { IOLog("gts8-cam: eeprom read at %03x failed (w %08x r %08x)\n", off, ws, rs); break; }
      ++good;
      for (unsigned l = 0; l < 256; l += 16) {
        char line[96]; unsigned m = snprintf(line, sizeof line, "%03x:", off + l);
        for (unsigned k = 0; k < 16; ++k) m += snprintf(line + m, sizeof line - m, " %02x", buf[l + k]);
        line[m++] = ' '; line[m++] = '|';
        for (unsigned k = 0; k < 16; ++k) line[m++] = buf[l + k] >= 0x20 && buf[l + k] < 0x7f ? char(buf[l + k]) : '.';
        line[m] = 0;
        IOLog("gts8-cam: ee %s\n", line);
      }
    }
    IOLog("gts8-cam: eeprom %u/4 blocks read\n", good);
  }
  // Power back off and every pin as it was (output value first, then the configuration).
  for (unsigned i = 5; i-- > 0;) { wr(pin[i], 4, io0[i]); wr(pin[i], 0, cfg0[i]); }
  IOLog("gts8-cam: done, pins restored\n");
}
}  // namespace

bool touchProbeStart(void) {
  unsigned diag = 0;
  PE_parse_boot_argn("gts8-touch-diag", &diag, sizeof(diag));
  gDiag = diag;
  gRotate = 0;
  PE_parse_boot_argn("gts8-rotate", &gRotate, sizeof(gRotate));
  if (gRotate != 1 && gRotate != 3) gRotate = 0;
  uint32_t spmiVer = 0, spmiApid = 0xffff, spmiOld = 0xff;
#if !(defined(GTS8_TOUCH_MACOS) && GTS8_TOUCH_MACOS)
  {
    // panic-twrp=<seconds>: the panic screen restarts into recovery after that long (scripts/xnu-panic-screen.c). Samsung's ABL
    // takes the restart reason from the PMIC (qcom-reboot-reason: PMK8350 SDAM 0x7100 + 0x48, bits 7:1; 1 = recovery), so this
    // finds the SPMI arbiter v5 write channel this EE (0) owns for SID 0 peripheral 0x71 (spmi-pmic-arb.c) and hands its address
    // to the panic screen.
    unsigned seconds = 0;
    if (PE_parse_boot_argn("panic-twrp", &seconds, sizeof(seconds)) && seconds) {
      vm_offset_t core = ml_io_map(0x0c400000, 0x3000), cnfg = ml_io_map(0x0c42d000, 0x4000);
      if (core && cnfg) {
        spmiVer = rd(core, 0);
        // Arbiter v7 (this board reads 0x70000000), bus 0: APIDs 0 .. FEATURES[10:0]-1, map at core 0x2000 + 4n, owner at
        // cnfg + 4n, write channel at chnls + 0x1000 * apid, observer at obsrvr + 0x8000 * ee + 0x20 * apid.
        if (spmiVer >= 0x70000000u) {
          uint32_t count = rd(core, 4) & 0x7ff;
          for (uint32_t apid = 0; apid < count && 0x2000 + 4 * apid < 0x3000; ++apid) {
            uint32_t map = rd(core, 0x2000 + 4 * apid);
            if (((map >> 8) & 0xfff) == 0x071 && (rd(cnfg, 4 * apid) & 7) == 0) { spmiApid = apid; break; }
          }
        }
        if (spmiApid != 0xffff) {
          vm_offset_t ch = ml_io_map(0x0c500000 + 0x1000ull * spmiApid, 0x1000);
          vm_offset_t obs = ml_io_map((0x0c440000 + 0x20ull * spmiApid) & ~0xfffull, 0x1000);
          if (obs) {
            obs += (0x20 * spmiApid) & 0xfff;
            wr(obs, 0x00, (1u << 27) | (0x48u << 4));   // EXT_READL offset 0x48, one byte
            for (unsigned i = 0; i < 1000 && !(rd(obs, 0x08) & 1u); ++i) IODelay(1);
            spmiOld = rd(obs, 0x08) & 0xe ? 0x100 | rd(obs, 0x08) : rd(obs, 0x18) & 0xff;
          }
          if (ch) { gts8_panic_imem = ch; gts8_panic_seconds = seconds; }
        }
      }
    }
  }
  {
    // gts8-gpu=<mode>: the Adreno 730 bring-up probe (Gts8GpuProbe.cpp), after the panic-twrp setup above so its panics
    // restart into recovery.
    unsigned gpu = 0;
    if (PE_parse_boot_argn("gts8-gpu", &gpu, sizeof(gpu)) && gpu) {
      // With smp=1 the GMU cold start timed out while the secondary cores were still coming up (v121, v122): wait for
      // the seven of them (ArmCpu's count), at most 3 s.
      unsigned smp = 0;
      if (PE_parse_boot_argn("smp", &smp, sizeof(smp)) && smp)
      {
        unsigned cpus = 8;
        PE_parse_boot_argn("cpus", &cpus, sizeof(cpus));
        const unsigned want = cpus > 1 && cpus <= 8 ? cpus - 1 : 7;
        for (unsigned i = 0; i < 300 && armcpu_smp_running < want; ++i) IOSleep(10);
      }
      gts8_gpu_probe(gpu);
    }
  }
#endif  // GTS8_TOUCH_MACOS: no panic-twrp kernel patch, and the late display probe starts the GPU (LegacyDisplayProbe27.cpp)
  gcc = ml_io_map(kGcc, 0x80000);
  se = ml_io_map(kSe, 0x4000);
  tlmm28 = ml_io_map(kTlmm + 28 * 0x1000, 0x1000);
  tlmm29 = ml_io_map(kTlmm + 29 * 0x1000, 0x1000);
  tlmm46 = ml_io_map(kTlmm + 46 * 0x1000, 0x1000);
  if (!gcc || !se || !tlmm28 || !tlmm29 || !tlmm46) { native_touch_fail_step = 1; return false; }

  uint32_t cb0 = rd(gcc, kCbcrS0), cbm = rd(gcc, kCbcrMAhb), cbs = rd(gcc, kCbcrSAhb), vote0 = rd(gcc, kVote);
  uint32_t rcg = rd(gcc, kRcg), rcgCfg = rd(gcc, kRcg + 4);
  uint32_t p28 = rd(tlmm28, 0), p29 = rd(tlmm29, 0), p46 = rd(tlmm46, 0), in46 = rd(tlmm46, 4);
  // Vote the three clocks on (they are shared votes: setting a bit never turns another master's clock off).
  uint32_t c2 = rd(gcc, kCbcrCore2x), c1 = rd(gcc, kCbcrCore);
  wr(gcc, kVote, vote0 | kVoteS0 | kVoteMAhb | kVoteSAhb | kVoteCore2x | kVoteCore);
  IODelay(200);
  uint32_t c2b = rd(gcc, kCbcrCore2x), c1b = rd(gcc, kCbcrCore);
  uint32_t cb0b = rd(gcc, kCbcrS0), cbmb = rd(gcc, kCbcrMAhb), cbsb = rd(gcc, kCbcrSAhb);
  // The AHB branches run under hardware clock gating (CBCR bit 1), so their CLK_OFF reads 1 while idle; the
  // serial clock's own CLK_OFF is the one to trust.
  bool clocks = !(cb0b & 0x80000000u);
  // Pins: Linux's tsp_i2c_active state, GPIO28/29 function qup8 (select 1), 2 mA, no bias (the board pulls up).
  wr(tlmm28, 0, 1u << 2);
  wr(tlmm29, 0, 1u << 2);
  IODelay(50);
  uint32_t p28b = rd(tlmm28, 0), p29b = rd(tlmm29, 0);

  uint32_t fw = 0, ifd = 0, st = 0, hw = 0, mclk = 0, csel = 0, scl = 0, ws = 0, rs = 0, ws2 = 0, rs2 = 0;
  uint8_t r1[8] = {}, r2[8] = {};
  uint32_t smmuState = 0, pageStatus = 0, dmaMode = 0, gsiEv = 0, genCfg = 0, txIn = 0;
  const char *smmuErr = nullptr;
  if (clocks) {
    fw = rd(se, FW_REV); ifd = rd(se, IF_DISABLE); st = rd(se, STATUS); hw = rd(se, HW_PARAM0);
    mclk = rd(se, M_CLK_CFG); csel = rd(se, CLK_SEL); scl = rd(se, SCL_CNT);
    if (((fw >> 8) & 0xff) == 3) {
      // DMA buffer (tx at 0, rx at 2048), physically contiguous below 40 bits, and the SMMU pass-through for the wrapper.
      IOBufferMemoryDescriptor *mem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
          kIODirectionInOut | kIOMemoryPhysicallyContiguous, 4096, 0xfffffff000ULL);
      if (mem && mem->prepare() == kIOReturnSuccess) {
        dmaVirt = static_cast<uint8_t *>(mem->getBytesNoCopy());
        dmaPhys = mem->getPhysicalSegment(0, nullptr);
      }
      vm_offset_t smmu = ml_io_map(kSmmu, 0xd0000);
      if (dmaVirt && dmaPhys && smmu) {
        struct smmu_io io = {reinterpret_cast<void *>(smmu), smmuRd, smmuWr};
        struct smmu_plan plan = smmu_plan_bypass(&io, kQupSid, dmaPhys, 4096);
        const char *e = smmu_configure_bypass(&io, &plan, kQupSid);
        smmuState = (plan.slot & 0xff) | ((plan.bank & 0xff) << 8) | (plan.reuse ? 0x10000u : 0) | (plan.bank_ready ? 0x20000u : 0);
        smmuErr = e;
      } else {
        smmuErr = "no DMA buffer or SMMU map";
      }
      if (!smmuErr) {
        // geni_se_init + DMA mode (geni_se_select_mode(GENI_SE_DMA)), 8-bit packing.
        // geni_se_init (geni-se.c): GSI events off (firmware left the engine in GSI mode), default clock gating,
        // outputs and force-default, then the interrupt sources.
        wr(se, 0xe18 /* SE_GSI_EVENT_EN */, 0);
        wr(se, M_IRQ_CLEAR, 0xffffffff); wr(se, S_IRQ_CLEAR, 0xffffffff);
        wr(se, DMA_TX_CLR, 0xffffffff); wr(se, DMA_RX_CLR, 0xffffffff);
        wr(se, 0x28 /* SE_GENI_CGC_CTRL */, rd(se, 0x28) | 0x7f);
        wr(se, 0x24 /* GENI_OUTPUT_CTRL */, 0x7f);
        wr(se, 0x20 /* GENI_FORCE_DEFAULT_REG */, 1);
        wr(se, DMA_GENERAL_CFG, rd(se, DMA_GENERAL_CFG) | 0xf);
        wr(se, SE_IRQ_EN, 0xf);
        wr(se, M_IRQ_EN, (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 5) | (1u << 10) | (1u << 11) | (1u << 12));
        wr(se, TX_PACK0, 0x0007F8FE); wr(se, TX_PACK1, 0x000FFEFE);
        wr(se, RX_PACK0, 0x0007F8FE); wr(se, RX_PACK1, 0x000FFEFE); wr(se, BYTE_GRAN, 0);
        wr(se, DMA_MODE, 1);
        // 400 kHz from 19.2 MHz (i2c-qcom-geni table: div 2, t_high 5, t_low 11, t_cycle 22).
        wr(se, CLK_SEL, 0); wr(se, M_CLK_CFG, (2u << 4) | 1); wr(se, SCL_CNT, (5u << 20) | (11u << 10) | 22u);
        // NT36523 (nt36xxx): point the firmware address 0x01 at the event buffer page (0x2FE00), then read the reset
        // state at 0x60 (0xA0-0xA3 once the firmware runs). Address 0x62 is the hardware/boot address.
        dmaMode = rd(se, DMA_MODE); gsiEv = rd(se, 0xe18); genCfg = rd(se, DMA_GENERAL_CFG);
        static const uint8_t page[3] = {0xff, 0x02, 0xfe};
        static const uint8_t r60[1] = {0x60}, r00[1] = {0x00};
        uint32_t ps = 0;
        i2cXfer(0x01, page, 3, nullptr, 0, &ps);
        pageStatus = ps;
        txIn = rd(se, 0xc54 /* SE_DMA_TX_LEN_IN */) | (rd(se, DMA_TX_PTR_L) == uint32_t(dmaPhys) ? 0x80000000u : 0);
        rs = i2cXfer(0x01, r60, 1, r1, 6, &ws);
        if (diag == 1) rs2 = i2cXfer(0x62, r00, 1, r2, 6, &ws2);
      }
    }
  }
  if (diag == 1) {
    panic("gts8 touch diag: spmi %08x apid %x old %x | GCC s0 %08x m %08x s %08x vote %08x -> s0 %08x m %08x s %08x rcg %08x/%08x core %08x %08x -> %08x %08x | "
          "TLMM 28 %08x 29 %08x -> %08x %08x 46 %08x in46 %08x | SE fw %08x ifd %x st %08x hw %08x mclk %08x csel %x scl %08x | "
          "smmu %05x %s dma %x gsi %x cfg %x pa %llx | page %08x txin %08x | rd@01 w %08x r %08x %02x %02x %02x %02x %02x %02x | rd@62 w %08x r %08x %02x %02x %02x %02x %02x %02x",
          spmiVer, spmiApid, spmiOld, cb0, cbm, cbs, vote0, cb0b, cbmb, cbsb, rcg, rcgCfg, c2, c1, c2b, c1b, p28, p29, p28b, p29b, p46, in46, fw, ifd, st, hw, mclk, csel, scl,
          smmuState, smmuErr ? smmuErr : "ok", dmaMode, gsiEv, genCfg, (unsigned long long)dmaPhys, pageStatus, txIn, ws, rs, r1[0], r1[1], r1[2], r1[3], r1[4], r1[5], ws2, rs2, r2[0], r2[1], r2[2], r2[3], r2[4], r2[5]);
  }
  {
    // Camera stage 1 (camProbe above): here, before the touch thread starts and before gts8_input_done, so its SMMU stream setup
    // does not race the Bluetooth, Wi-Fi and USB bring-ups.
    unsigned cam = 0;
    if (PE_parse_boot_argn("gts8-cam", &cam, sizeof(cam)) && cam == 1) camProbe();
  }
  if (!smmuErr && dmaVirt && (rs & 1u) && r1[0] >= 0xa0 && r1[0] <= 0xa3) {
    thread_t th;
    if (kernel_thread_start(touchThread, nullptr, &th) == KERN_SUCCESS) {
      thread_deallocate(th);
      native_touch_fail_step = 0;
      return true;
    }
    native_touch_fail_step = 9;
    return false;
  }
  native_touch_fail_step = clocks ? 3 : 2;
  return false;
}
