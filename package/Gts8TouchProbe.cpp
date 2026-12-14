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
#include <IOKit/IOUserClient.h>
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
constexpr unsigned kCamPins[10] = {8, 9, 107, 117, 120, 103, 112, 113, 110, 111};
constexpr unsigned kCamPinCount = 10;

bool camOk(uint32_t st) { return (st & 1u) && !(st & ((1u << 1) | (1u << 10) | (1u << 23))) && !((st >> 24) & 4u); }


// Camera, stage 1b (gts8-cam=2): wake the rear wide image sensor (vendor DTS qcom,cam-sensor0: CCI0 master 1, MCLK3 at 19.2 MHz,
// reset CAM_RESET3) and read its chip ID. Everything runs from the 19.2 MHz crystal, so no camera PLL is needed.
// Camera clock controller (camcc-sm8450.c, base 0x0ade0000): titan_top_gdsc 0x131dc (CCI and CPAS sit in it), the critical
// cam_cc_gdsc_clk 0x1320c, RCGs slow_ahb 0x10034, camnoc_axi 0x13194, cci_0 0x1312c, mclk3 0x15054, and the branches
// camnoc_axi 0x131ac, cpas_ahb 0x13164, core_ahb 0x131f0, cci_0 0x13144, mclk3 0x1506c. Pins (pinctrl-sm8450.c): CCI0 master 1
// SDA/SCL GPIO112/113 function cci_i2c (1, 2 mA, pull-up), MCLK3 GPIO103 function cam_mclk (1).
// CCI (i2c-qcom-cci.c, v2): polled, queue 0 for writes and queue 1 for reads, 100 kHz timings for a 19.2 MHz CCI clock.
constexpr uint64_t kCamcc = 0x0ade0000, kCci0 = 0x0ac15000;
constexpr uint32_t kGdscr = 0x131dc, kGdscClk = 0x1320c;
constexpr uint32_t kCamRcgs[4] = {0x10034, 0x13194, 0x1312c, 0x15054};
constexpr uint32_t kCamBranches[5] = {0x131ac, 0x13164, 0x131f0, 0x13144, 0x1506c};
unsigned kM = 1;   // CCI master in use (0: GPIO110/111, 1: GPIO112/113)
constexpr uint32_t CCI_RESET = 0x004, CCI_QSTART = 0x008, CCI_HALT = 0x034, CCI_IRQ_GCLR = 0xc00, CCI_IRQ_MASK = 0xc04,
    CCI_IRQ_CLR = 0xc08, CCI_IRQ_ST = 0xc0c;
inline uint32_t cciQ(uint32_t reg, unsigned q) { return reg + 0x200 * kM + 0x100 * q; }
vm_offset_t cci;

void cciClear(uint32_t st) { wr(cci, CCI_IRQ_CLR, st); wr(cci, CCI_IRQ_GCLR, 1); }
// Waits for any of `want` (or a master 1 error). Returns the status seen, bit 31 on timeout.
uint32_t cciWait(uint32_t want) {
  uint32_t st = 0;
  for (unsigned i = 0; i < 20000; ++i) {
    st |= rd(cci, CCI_IRQ_ST);
    if (st & (want | (kM ? 0x60ee6000u : 0x18000ee6u))) break;
    if (i == 19999) st |= 0x80000000u;
    IODelay(10);
  }
  cciClear(st & 0x7fffffffu);
  return st;
}
void cciInitMaster() {
  wr(cci, CCI_IRQ_MASK, 0x7fffffffu);
  // [CCI_CLK_RATE_19_2MHZ][I2C_MODE_STANDARD]: thigh 78, tlow 114, tsu_sto 28, tsu_sta 28, thd_dat 10, thd_sta 77, tbuf 118,
  // trdhld 6, tsp 1.
  wr(cci, 0x100 + 0x100 * kM, (78u << 16) | 114u);
  wr(cci, 0x104 + 0x100 * kM, (28u << 16) | 28u);
  wr(cci, 0x108 + 0x100 * kM, (10u << 16) | 77u);
  wr(cci, 0x10c + 0x100 * kM, 118u);
  wr(cci, 0x110 + 0x100 * kM, (1u << 8) | (6u << 4) | 1u);
}
// After an error: halt master 1's queues, reset it, and load the timings again.
void cciRecover() {
  wr(cci, CCI_HALT, 1u << kM);
  cciWait(kM ? 1u << 26 : 1u << 25);
  wr(cci, CCI_RESET, kM ? 0x0003f001u : 0x000003f1u);
  cciWait(1u << 24);
  cciInitMaster();
}
uint32_t cciRun(unsigned q, uint32_t want) {
  wr(cci, cciQ(0x300, q), rd(cci, cciQ(0x304, q)));
  wr(cci, CCI_QSTART, 1u << (kM * 2 + q));
  uint32_t st = cciWait(want);
  if (st & (0x80000000u | (kM ? 0x60ee6000u : 0x18000ee6u))) cciRecover();
  return st;
}
// Write `len` (<= 3) bytes to 7-bit `addr`. True on an acknowledged write.
bool cciWrite(uint8_t addr, const uint8_t *b, unsigned len, uint32_t *stOut) {
  wr(cci, cciQ(0x310, 0), 1u | (uint32_t(addr & 0x7f) << 4));
  // The WRITE command byte and the data bytes, packed four to a queue word (cci_i2c_write); at most 11 data bytes.
  uint8_t load[12] = {uint8_t(9u | (len << 4))};
  for (unsigned i = 0; i < len && i < 11; ++i) load[i + 1] = b[i];
  for (unsigned j = 0; j < len + 1; j += 4)
    wr(cci, cciQ(0x310, 0), uint32_t(load[j]) | uint32_t(load[j + 1]) << 8 | uint32_t(load[j + 2]) << 16 | uint32_t(load[j + 3]) << 24);
  wr(cci, cciQ(0x310, 0), 8u | (1u << 8));   // REPORT with its interrupt
  const uint32_t rep = kM ? 1u << 16 : 1u << 4, err = 0x80000000u | (kM ? 0x60ee6000u : 0x18000ee6u);
  uint32_t st = cciRun(0, rep);
  if (stOut) *stOut = st;
  return (st & rep) && !(st & err);
}
// Read `len` (<= 8) bytes from 7-bit `addr`.
bool cciRead(uint8_t addr, uint8_t *b, unsigned len, uint32_t *stOut) {
  wr(cci, cciQ(0x310, 1), 1u | (uint32_t(addr & 0x7f) << 4));
  wr(cci, cciQ(0x310, 1), 10u | (len << 4));
  const uint32_t done = kM ? 1u << 12 : 1u << 0, err = 0x80000000u | (kM ? 0x60ee6000u : 0x18000ee6u);
  uint32_t st = cciRun(1, done);
  if (stOut) *stOut = st;
  if (!(st & done) || (st & err)) return false;
  unsigned words = rd(cci, 0x11c + 0x100 * kM), idx = 0;
  bool first = true;
  while (words--) {
    uint32_t v = rd(cci, 0x118 + 0x100 * kM);
    for (unsigned i = 0; i < 4 && idx < len; ++i) {
      if (first) { first = false; continue; }
      b[idx++] = uint8_t(v >> (8 * i));
    }
  }
  return idx == len;
}
// A 16-bit register read: address write, then a separate read (the CCI driver's two-message transfer).
bool cciReg16(uint8_t addr, uint16_t reg, uint8_t *b, unsigned len) {
  const uint8_t at[2] = {uint8_t(reg >> 8), uint8_t(reg)};
  uint32_t st;
  return cciWrite(addr, at, 2, &st) && cciRead(addr, b, len, &st);
}


// ---- Camera stage 2a (gts8-cam=3): stream the Hi-1337 into CSIPHY1 and count what CSID-lite0 receives ----
// The sensor's register tables come from the boot payload's addon (gts8-firmware/camera/hi1337.regs, packed on the build host from
// the tablet's own vendor files; never in this repository): "H1337RG1", a section count, then sections {id, count, count x {u16 addr,
// u8 data width, u8 0, u32 data}}. Ids: 1 init, 10-13 modes (4128x3096, 4128x2320, 2000x1500, 1000x748), 20 stream on, 21 stream off.
const uint8_t *gCamRegs;
uint32_t gCamRegsSize;
const uint8_t *camSection(uint32_t id, uint32_t *count) {
  if (!gCamRegs || gCamRegsSize < 12 || memcmp(gCamRegs, "H1337RG1", 8)) return nullptr;
  uint32_t n; memcpy(&n, gCamRegs + 8, 4);
  uint32_t at = 12;
  for (uint32_t i = 0; i < n && at + 8 <= gCamRegsSize; ++i) {
    uint32_t sid, c; memcpy(&sid, gCamRegs + at, 4); memcpy(&c, gCamRegs + at + 4, 4);
    if (at + 8 + 8ull * c > gCamRegsSize) return nullptr;
    if (sid == id) { *count = c; return gCamRegs + at + 8; }
    at += 8 + 8 * c;
  }
  return nullptr;
}
// Writes one section to the sensor (7-bit 0x21). Returns the number of failed writes.
unsigned camWriteSection(uint32_t id, unsigned *total) {
  uint32_t c = 0;
  const uint8_t *e = camSection(id, &c);
  *total = c;
  if (!e) return 0xffffffffu;
  unsigned fails = 0;
  for (uint32_t i = 0; i < c; ++i, e += 8) {
    uint16_t a; uint32_t v; memcpy(&a, e, 2); memcpy(&v, e + 4, 4);
    uint8_t b[4] = {uint8_t(a >> 8), uint8_t(a), 0, 0};
    unsigned len;
    if (e[2] == 1) { b[2] = uint8_t(v); len = 3; }
    else { b[2] = uint8_t(v >> 8); b[3] = uint8_t(v); len = 4; }
    uint32_t st;
    if (!cciWrite(0x21, b, len, &st)) ++fails;
  }
  return fails;
}
// CSIPHY v2.1 lane settings, Linux lane_regs_sm8550 (2PH DPHY; the board's PHYs are v2.1.0): {address, value, delay us, kind}, kind 1
// is the settle count.
struct PhyReg { uint16_t addr; uint8_t val, delay, kind; };
const PhyReg kPhyRegs[] = {{0x0E90,0x0F,0x00,0},{0x0E98,0x08,0x00,0},{0x0E94,0x07,0x01,0},{0x00A0,0x00,0x00,0},{0x0090,0x0F,0x00,0},{0x0098,0x08,0x00,0},{0x0094,0x07,0x01,0},{0x0494,0x00,0x00,0},{0x04A0,0x00,0x00,0},{0x0490,0x0F,0x00,0},{0x0498,0x08,0x00,0},{0x0494,0x07,0x01,0},{0x0894,0x00,0x00,0},{0x08A0,0x00,0x00,0},{0x0890,0x0F,0x00,0},{0x0898,0x08,0x00,0},{0x0894,0x07,0x01,0},{0x0C94,0x00,0x00,0},{0x0CA0,0x00,0x00,0},{0x0C90,0x0F,0x00,0},{0x0C98,0x08,0x00,0},{0x0C94,0x07,0x01,0},{0x0E30,0x00,0x00,0},{0x0E28,0x04,0x00,0},{0x0E00,0x80,0x00,0},{0x0E0C,0xFF,0x00,0},{0x0E38,0x1F,0x00,0},{0x0E2C,0x01,0x00,0},{0x0E34,0x0F,0x00,0},{0x0E1C,0x0A,0x00,0},{0x0E14,0x60,0x00,0},{0x0E3C,0xB8,0x00,0},{0x0E04,0x0C,0x00,0},{0x0E20,0x00,0x00,0},{0x0E08,0x10,0x00,1},{0x0E10,0x52,0x00,0},{0x0030,0x00,0x00,0},{0x0000,0x8E,0x00,0},{0x0038,0xFE,0x00,0},{0x002C,0x01,0x00,0},{0x0034,0x0F,0x00,0},{0x001C,0x0A,0x00,0},{0x0014,0x60,0x00,0},{0x003C,0xB8,0x00,0},{0x0004,0x0C,0x00,0},{0x0020,0x00,0x00,0},{0x0008,0x10,0x00,1},{0x0010,0x52,0x00,0},{0x0430,0x00,0x00,0},{0x0400,0x8E,0x00,0},{0x0438,0xFE,0x00,0},{0x042C,0x01,0x00,0},{0x0434,0x0F,0x00,0},{0x041C,0x0A,0x00,0},{0x0414,0x60,0x00,0},{0x043C,0xB8,0x00,0},{0x0404,0x0C,0x00,0},{0x0420,0x00,0x00,0},{0x0408,0x10,0x00,1},{0x0410,0x52,0x00,0},{0x0830,0x00,0x00,0},{0x0800,0x8E,0x00,0},{0x0838,0xFE,0x00,0},{0x082C,0x01,0x00,0},{0x0834,0x0F,0x00,0},{0x081C,0x0A,0x00,0},{0x0814,0x60,0x00,0},{0x083C,0xB8,0x00,0},{0x0804,0x0C,0x00,0},{0x0820,0x00,0x00,0},{0x0808,0x10,0x00,1},{0x0810,0x52,0x00,0},{0x0C30,0x00,0x00,0},{0x0C00,0x8E,0x00,0},{0x0C38,0xFE,0x00,0},{0x0C2C,0x01,0x00,0},{0x0C34,0x0F,0x00,0},{0x0C1C,0x0A,0x00,0},{0x0C14,0x60,0x00,0},{0x0C3C,0xB8,0x00,0},{0x0C04,0x0C,0x00,0},{0x0C20,0x00,0x00,0},{0x0C08,0x10,0x00,1},{0x0C10,0x52,0x00,0},{0x0094,0xD7,0x00,0},{0x005C,0x04,0x00,0},{0x0060,0xBD,0x00,0},{0x0064,0x7F,0x00,0},{0x0494,0xD7,0x00,0},{0x045C,0x04,0x00,0},{0x0460,0xBD,0x00,0},{0x0464,0x7F,0x00,0},{0x0894,0xD7,0x00,0},{0x085C,0x04,0x00,0},{0x0860,0xBD,0x00,0},{0x0864,0x7F,0x00,0},{0x0C94,0xD7,0x00,0},{0x0C5C,0x04,0x00,0},{0x0C60,0xBD,0x00,0},{0x0C64,0x7F,0x00,0},};
// camcc (camcc-sm8450.c): PLL0 (Lucid EVO at 0x0), RCGs cphy_rx 0x1104c, csi1phytimer 0x15104, ife_lite 0x13000, ife_lite_csid 0x13024;
// branches csiphy1 0x15120, csi1phytimer 0x1511c, ife_lite 0x13018, ife_lite_csid 0x1303c, ife_lite_cphy_rx 0x13044, ife_lite_ahb
// 0x13048, cpas_ife_lite 0x13020.
constexpr uint32_t kPipeBranches[7] = {0x15120, 0x1511c, 0x13018, 0x1303c, 0x13044, 0x13048, 0x13020};
constexpr uint64_t kCsiphy1 = 0x0ace6000, kCsidLite0 = 0x0acc6000;


// ---- Camera stage 2b (gts8-cam=4): one raw frame through CSID-lite0 RDI0 into IFE-lite0 write master 0 ----
// IFE-lite0 registers at CSID-lite0 + 0x1000 (SM8550 places vfe_lite0 at csid_lite0 + 0x1000; the vendor node spans both), bus layout
// of camss-vfe-680.c (lite offsets). The write master reaches memory through the apps SMMU as one of the IFE streams
// (vendor msm_cam_smmu_ife: 0x800 with mask 0x460); all eight are mapped pass-through. The frame (1000x748 RAW10, MIPI-packed, stride
// 1280) lands in a 4 MiB buffer (FRAME_INCR 0, so every frame rewrites the start). A 2x2-averaged, 8x-subsampled thumbnail (125x93, 8 bit)
// goes to the log as hex.
unsigned gCamMode;
constexpr unsigned kW = 1000, kH = 748, kStride = 1264, kFrameBytes = 1u << 20;   // 1250-byte packed lines padded to 16 (v229: exactly 1264 x 748 bytes written)
// Allocated in bsd_init (gts8_camera_preload), while physically contiguous memory below 4 GiB is still easy to find: 4 MiB failed at
// the probe's time (v226). The write master's address register is 32 bits wide and the streams pass through the SMMU.
IOBufferMemoryDescriptor *gCamFrame;

// The macOS RAM run starts at 0x840000000, so nothing it allocates is below 4 GiB, and the write master's address register is 32 bits:
// the IFE streams get a stage-1 translation context of their own in the apps SMMU (ARM SMMUv2 / MMU-500 programming, as Linux
// arm-smmu does it): one free context bank, AArch64 4K tables with a 32-bit input (start level 1), IOVA kIova -> the frame buffer, 1 MiB.
constexpr uint32_t kIova = 0x10000000;
IOBufferMemoryDescriptor *gCamTables;   // three 4K pages: level 1, level 2, level 3
const char *camSmmuMap(vm_offset_t smmu, uint64_t pa) {
  if (!gCamTables) return "no table memory";
  uint64_t *t = static_cast<uint64_t *>(gCamTables->getBytesNoCopy());
  uint64_t tp = gCamTables->getPhysicalSegment(0, nullptr);
  uint32_t idr0 = rd(smmu, 0x20), idr1 = rd(smmu, 0x24);
  unsigned smrs = idr0 & 255, banks = idr1 & 255, pages = 1u << (((idr1 >> 28) & 7) + 1);
  if (smrs > 128) smrs = 128;
  if (banks < 3) return "too few context banks";
  // A context bank nobody uses: translation off and no stream-match group pointing at it (the last bank is the shared bypass bank).
  unsigned bank = 0xffffffffu;
  for (unsigned c = banks - 2; c-- > 0 && bank == 0xffffffffu;) {
    if (rd(smmu, (pages + c) * 4096u) & 1u) continue;
    bool used = false;
    for (unsigned i = 0; i < smrs && !used; ++i)
      if ((rd(smmu, 0x800 + 4 * i) & 0x80000000u) && (rd(smmu, 0xc00 + 4 * i) & 255) == c && !((rd(smmu, 0xc00 + 4 * i) >> 16) & 3)) used = true;
    if (!used) bank = c;
  }
  if (bank == 0xffffffffu) return "no free context bank";
  // Tables: L1[0] -> L2, L2[kIova >> 21] -> L3, L3[0..255] -> the buffer's pages (AF, inner shareable, EL0/1 read-write, attr 0).
  for (unsigned i = 0; i < 3 * 512; ++i) t[i] = 0;
  t[(kIova >> 30) & 3] = (tp + 4096) | 3u;
  t[512 + ((kIova >> 21) & 511)] = (tp + 8192) | 3u;
  for (unsigned i = 0; i < 256; ++i) t[1024 + ((kIova >> 12) & 511) + i] = (pa + 4096ull * i) | (1u << 10) | (3u << 8) | (1u << 6) | 3u;
  cacheRange(t, 3 * 4096, false);
  vm_offset_t cb = smmu + (pages + bank) * 4096u;
  wr(cb, 0x0, 0);                                    // SCTLR off while programming
  wr(smmu, 0x1000 + 4 * bank, 0x10000);              // CBAR: stage 1 translate, stage 2 bypass
  wr(smmu, 0x1800 + 4 * bank, 1);                    // CBA2R: AArch64
  wr(cb, 0x10, 2);                                   // TCR2: 40-bit output
  wr(cb, 0x30, 32u | (1u << 8) | (1u << 10) | (3u << 12) | (1u << 23));   // TCR: T0SZ 32, WB walks, inner shareable, 4K, EPD1
  wr(cb, 0x20, uint32_t(tp)); wr(cb, 0x24, uint32_t(tp >> 32));            // TTBR0, ASID 0
  wr(cb, 0x38, 0x44); wr(cb, 0x3c, 0);               // MAIR: attr 0 normal non-cacheable
  wr(cb, 0x618, 0);                                  // TLBIALL
  wr(cb, 0x7f0, 0);                                  // TLBSYNC
  for (unsigned i = 0; i < 1000 && (rd(cb, 0x7f4) & 1u); ++i) IODelay(1);
  wr(cb, 0x0, 1u | (1u << 1) | (1u << 2) | (1u << 5));   // SCTLR: M, TRE, AFE, CFRE
  // The eight IFE streams (vendor msm_cam_smmu_ife) to the bank: S2CR first, then SMR, in free groups.
  static const uint16_t sids[8] = {0x800, 0x820, 0x840, 0x860, 0xc00, 0xc20, 0xc40, 0xc60};
  for (uint16_t sid : sids)
    for (unsigned i = 0; i < smrs; ++i) {
      uint32_t smr = rd(smmu, 0x800 + 4 * i);
      if ((smr & 0x80000000u) && (((smr ^ sid) & 0xffff & ~((smr >> 16) & 0x7fff)) == 0)) return "IFE stream already mapped";
    }
  unsigned done = 0;
  for (unsigned i = 0; i < smrs && done < 8; ++i) {
    if (rd(smmu, 0x800 + 4 * i) & 0x80000000u) continue;
    wr(smmu, 0xc00 + 4 * i, bank);
    wr(smmu, 0x800 + 4 * i, 0x80000000u | sids[done]);
    ++done;
  }
  IOLog("gts8-cam: smmu bank %u, tables %llx, %u streams\n", bank, (unsigned long long)tp, done);
  return done == 8 ? nullptr : "not enough free stream groups";
}

void camCapture(vm_offset_t csid) {
  vm_offset_t ife = ml_io_map(kCsidLite0 + 0x1000, 0x1800);
  if (!ife) { IOLog("gts8-cam: no IFE-lite map\n"); return; }
  IOBufferMemoryDescriptor *mem = gCamFrame;
  if (!mem) { IOLog("gts8-cam: no frame buffer\n"); return; }
  uint8_t *buf = static_cast<uint8_t *>(mem->getBytesNoCopy());
  uint64_t pa = mem->getPhysicalSegment(0, nullptr);
  for (unsigned i = 0; i < kFrameBytes; i += 4) *reinterpret_cast<uint32_t *>(buf + i) = 0x5a5a5a5au;
  cacheRange(buf, kFrameBytes, false);
  vm_offset_t smmu = ml_io_map(kSmmu, 0xd0000);
  const char *mapErr = smmu ? camSmmuMap(smmu, pa) : "no SMMU map";
  unsigned mapped = mapErr ? 0 : 1;
  IOLog("gts8-cam: frame buffer pa %llx -> iova %x, ife-lite hw %08x %08x, smmu %s\n", (unsigned long long)pa, kIova, rd(ife, 0),
        rd(ife, 4), mapErr ? mapErr : "translation context ready");
  if (!mapped) return;
  // Write master 0 (camss-vfe-680.c vfe_wm_start, lite offsets).
  // Frame-based mode (CFG bit 16; downstream's RDI default: width 0xffff, height 0, stride 0xffff): the 1250-byte RAW10 lines are not
  // a multiple of 16 bytes, and line-based mode stopped with an image violation after the first line (v228).
  wr(ife, 0x40c, 0xffff);
  wr(ife, 0x410, 0);
  wr(ife, 0x414, 0xffff);
  wr(ife, 0x418, 0);
  wr(ife, 0x408, 0);
  wr(ife, 0x460, 1); wr(ife, 0x464, 0xffffffffu);
  wr(ife, 0x43c, 1); wr(ife, 0x438, 0); wr(ife, 0x434, 1); wr(ife, 0x430, 0);
  wr(ife, 0x404, kIova);
  wr(ife, 0x24, 0); wr(ife, 0x28, 0); wr(ife, 0x218, 0); wr(ife, 0x21c, 0);
  wr(ife, 0x400, 1u | (1u << 16));
  // CSID-lite0 RDI0: payload only (0xf), RAW10 (data type 0x2b), VC 0, MIPI packing; resume at frame boundary; register update.
  wr(csid, 0x544, 0);
  wr(csid, 0x500, (0xfu << 12) | (0x2bu << 16));
  wr(csid, 0x510, 1u << 15);
  wr(csid, 0x54c, 0); wr(csid, 0x548, 1);
  wr(csid, 0x504, 0);
  wr(csid, 0x500, rd(csid, 0x500) | 0x80000000u);
  wr(csid, 0xf0, 0xffffffffu);
  wr(csid, 0x18, (1u << 4) | (1u << 20));
  wr(csid, 0x504, 1);
  // Auto exposure (gts8-cam=4): the write master keeps rewriting the buffer every frame. Hi-847-style registers (Linux hi847.c, same
  // family): frame length 0x020e, exposure 0x020a (lines), analog gain 0x0212 (gain = 1 + value / 16, at most 240). The 1000x748 mode
  // runs at about 120 fps (frame length 0x340); stretch it to 0xd00 (about 30 fps) so the exposure can grow, then aim the mean of the
  // 8-bit samples at 110.
  IOSleep(150);
  {
    auto reg16 = [](uint16_t r, uint16_t v) { uint8_t b[4] = {uint8_t(r >> 8), uint8_t(r), uint8_t(v >> 8), uint8_t(v)}; uint32_t st; return cciWrite(0x21, b, 4, &st); };
    const unsigned fll = 0xd00, expMax = fll - 4;
    reg16(0x020e, fll);
    unsigned exp = 0x33c, gain = 0;
    for (unsigned it = 0; it < 8; ++it) {
      // Re-arm the write master for one more frame (v231: without a new address and register update it wrote only the first frame,
      // so the mean never moved): mark the buffer, give the address again, register update through CSID-lite0.
      IOSleep(70);
      *reinterpret_cast<volatile uint32_t *>(buf) = 0x5a5a5a5au;
      cacheRange(buf, 64, false);
      wr(ife, 0x404, kIova);
      wr(csid, 0x18, (1u << 4) | (1u << 20));
      IOSleep(70);
      cacheRange(buf, kStride * kH, true);
      const bool fresh = *reinterpret_cast<volatile uint32_t *>(buf) != 0x5a5a5a5au;
      unsigned sum = 0, n = 0;
      for (unsigned y = 0; y < kH; y += 8) for (unsigned x = 0; x < kW; x += 8) { sum += buf[y * kStride + (x / 4) * 5 + (x % 4)]; ++n; }
      unsigned mean = sum / n;
      // total exposure in 1/16 gain units
      uint64_t total = uint64_t(exp) * (16 + gain), want = total * 110 / (mean ? mean : 1);
      if (want > uint64_t(expMax) * (16 + 240)) want = uint64_t(expMax) * (16 + 240);
      if (want < 4 * 16) want = 4 * 16;
      if (want / 16 <= expMax) { exp = unsigned(want / 16); gain = 0; }
      else { exp = expMax; gain = unsigned(want / expMax) - 16; if (gain > 240) gain = 240; }
      bool ok = reg16(0x020a, uint16_t(exp)) && reg16(0x0212, uint16_t(gain));
      IOLog("gts8-cam: ae %u: %s frame, mean %u -> exposure %u lines, analog gain %u/16 + 1 (%s)\n", it, fresh ? "new" : "old", mean, exp, gain, ok ? "ok" : "write failed");
      if (mean >= 95 && mean <= 125 && it) break;
    }
    // One last frame with the final settings.
    wr(ife, 0x404, kIova);
    wr(csid, 0x18, (1u << 4) | (1u << 20));
    IOSleep(150);
  }
  IOLog("gts8-cam: rdi0 irq %08x cfg0 %08x | ife bus irq %08x %08x viol %08x ovf %08x img %08x addr %08x top %08x %08x\n",
        rd(csid, 0xec), rd(csid, 0x500), rd(ife, 0x228), rd(ife, 0x22c), rd(ife, 0x264), rd(ife, 0x268), rd(ife, 0x270),
        rd(ife, 0x470), rd(ife, 0x1c), rd(ife, 0x20));
  // Stop: RDI halt at frame boundary, write master off.
  wr(csid, 0x504, 0);
  IOSleep(40);
  wr(ife, 0x400, 0);
  wr(csid, 0x500, rd(csid, 0x500) & ~0x80000000u);
  cacheRange(buf, kFrameBytes, true);
  unsigned changed = 0, sum = 0;
  for (unsigned i = 0; i < kFrameBytes; i += 4) if (*reinterpret_cast<uint32_t *>(buf + i) != 0x5a5a5a5au) ++changed;
  // 8-bit MSBs of RAW10 MIPI: pixel x of a row at byte (x / 4) * 5 + x % 4.
  auto px = [&](unsigned x, unsigned y) -> unsigned { return buf[y * kStride + (x / 4) * 5 + (x % 4)]; };
  for (unsigned y = 0; y < kH; y += 8) for (unsigned x = 0; x < kW; x += 8) sum += px(x, y);
  IOLog("gts8-cam: frame words changed %u of %u (one frame %u), mean %u\n", changed, kFrameBytes / 4, kStride * kH / 4, sum / ((kH / 8 + 1) * (kW / 8)));
  if (changed) {
    // Colour: every 4th 2x2 Bayer cell (250 x 187 cells), the four 8-bit samples of each (top-left, top-right, bottom-left,
    // bottom-right) as hex, 50 cells per log line, 5 lines a row.
    static const char hx[] = "0123456789abcdef";
    char line[50 * 8 + 1];
    for (unsigned cy = 0; cy < 187; ++cy) {
      for (unsigned part = 0; part < 5; ++part) {
        for (unsigned k = 0; k < 50; ++k) {
          unsigned x = (part * 50 + k) * 4, y = cy * 4;
          unsigned v[4] = {px(x, y), px(x + 1, y), px(x, y + 1), px(x + 1, y + 1)};
          for (unsigned q = 0; q < 4; ++q) { line[k * 8 + 2 * q] = hx[v[q] >> 4]; line[k * 8 + 2 * q + 1] = hx[v[q] & 15]; }
        }
        line[400] = 0;
        IOLog("gts8-cam: bayer %03u %u %s\n", cy, part, line);
        IOSleep(3);
      }
    }
  }
}

void camPipeline(vm_offset_t cc) {
  PE_parse_boot_argn("gts8-cam", &gCamMode, sizeof(gCamMode));
  if (!gCamRegs) { IOLog("gts8-cam: no register tables in the addon\n"); return; }
  // PLL0: 19.2 MHz x 62.5 = 1200 MHz; outputs main 1200, even 600, odd 400 (cam_cc_pll0_config; clk-alpha-pll.c Lucid EVO).
  uint32_t mode0 = rd(cc, 0);
  bool pllWasOn = (mode0 & 0x80000000u) && (mode0 & 1u);
  if (!pllWasOn) {
    wr(cc, 0x10, 0x3eu | (0x44u << 16));
    wr(cc, 0x14, 0x8000);
    wr(cc, 0x20, 0x20485699); wr(cc, 0x24, 0x00182261); wr(cc, 0x28, 0x32aa299c);
    wr(cc, 0x18, 0x00008400); wr(cc, 0x1c, 0x00000805);
    wr(cc, 0x2c, 0); wr(cc, 0x30, 0); wr(cc, 0x34, 0);
    wr(cc, 0, rd(cc, 0) & ~1u);            // outputs off
    wr(cc, 0x04, 0);                        // standby
    wr(cc, 0, rd(cc, 0) | (1u << 2));       // out of reset
    wr(cc, 0x04, 1);                        // run
    for (unsigned i = 0; i < 2000 && !(rd(cc, 0) & 0x80000000u); ++i) IODelay(1);
    wr(cc, 0x18, rd(cc, 0x18) | 7u);        // main, even, odd outputs
    wr(cc, 0, rd(cc, 0) | 1u);              // global output
  }
  uint32_t mode1 = rd(cc, 0);
  IOLog("gts8-cam: pll0 mode %08x -> %08x (%s)\n", mode0, mode1, (mode1 & 0x80000000u) ? "locked" : "NOT locked");
  if (!(mode1 & 0x80000000u)) return;
  // RCGs: cphy_rx = main / 3 (400 MHz; source 1, divider field 2*3-1), csi1phytimer = odd (400 MHz; source 3, divider 1),
  // ife_lite and ife_lite_csid = odd (400 MHz).
  const uint32_t rcg[4][2] = {{0x1104c, (1u << 8) | 5u}, {0x15104, (3u << 8) | 1u}, {0x13000, (3u << 8) | 1u}, {0x13024, (3u << 8) | 1u}};
  for (auto &r : rcg) {
    wr(cc, r[0] + 4, r[1]);
    wr(cc, r[0], rd(cc, r[0]) | 1u);
    for (unsigned k = 0; k < 1000 && (rd(cc, r[0]) & 1u); ++k) IODelay(1);
  }
  uint32_t pb0[7];
  for (unsigned i = 0; i < 7; ++i) { pb0[i] = rd(cc, kPipeBranches[i]); wr(cc, kPipeBranches[i], pb0[i] | 1u); }
  IODelay(100);
  IOLog("gts8-cam: rcg %08x %08x %08x %08x branches %08x %08x %08x %08x %08x %08x %08x\n", rd(cc, 0x1104c + 4), rd(cc, 0x15104 + 4),
        rd(cc, 0x13000 + 4), rd(cc, 0x13024 + 4), rd(cc, kPipeBranches[0]), rd(cc, kPipeBranches[1]), rd(cc, kPipeBranches[2]),
        rd(cc, kPipeBranches[3]), rd(cc, kPipeBranches[4]), rd(cc, kPipeBranches[5]), rd(cc, kPipeBranches[6]));
  bool clkOk = true;
  for (unsigned i = 0; i < 7; ++i) if (rd(cc, kPipeBranches[i]) & 0x80000000u) clkOk = false;
  vm_offset_t phy = ml_io_map(kCsiphy1, 0x2000), csid = ml_io_map(kCsidLite0, 0x1000);
  if (clkOk && phy && csid) {
    // CSIPHY1 (camss-csiphy-3ph-1-0.c, common block at 0x1000, status at +0xb0): reset, revision, lanes on (clock + 4 data lanes),
    // the lane table with settle count 30 (about 1 Gb/s with the 400 MHz timer), every PHY interrupt masked.
    wr(phy, 0x1000, 1); IODelay(5000); wr(phy, 0x1000, 0);
    wr(phy, 0x1000 + 4 * 6, 2);
    uint32_t rev = rd(phy, 0x10b0 + 4 * 12) | rd(phy, 0x10b0 + 4 * 13) << 8 | rd(phy, 0x10b0 + 4 * 14) << 16 | rd(phy, 0x10b0 + 4 * 15) << 24;
    wr(phy, 0x1000 + 4 * 5, 0x80u | 0x01u | 0x04u | 0x10u | 0x40u);
    wr(phy, 0x1000 + 4 * 6, 1);
    wr(phy, 0x1000 + 4 * 7, 2);
    wr(phy, 0x1000, 0);
    for (const PhyReg &r : kPhyRegs) { wr(phy, r.addr, r.kind == 1 ? 30u : r.val); if (r.delay) IODelay(r.delay); }
    for (unsigned i = 11; i < 22; ++i) wr(phy, 0x1000 + 4 * i, 0);
    // CSID-lite0 (camss-csid-680.c): reset, then RX from CSIPHY1 (PHY_NUM_SEL = 1 + 1), 4 lanes in order, ECC correction; every
    // interrupt source unmasked so the status registers latch.
    wr(csid, 0x0c, 1u | (1u << 4));
    wr(csid, 0x80, 1);
    wr(csid, 0x10, 1u << 1);
    for (unsigned i = 0; i < 1000 && !(rd(csid, 0x7c) & 1u); ++i) IODelay(10);
    uint32_t csidRst = rd(csid, 0x7c);
    wr(csid, 0x84, 0xffffffffu); wr(csid, 0x14, 1);
    wr(csid, 0x200, 3u | (0x3210u << 4) | (2u << 20));
    wr(csid, 0x204, 1u);
    wr(csid, 0xa0, 0xffffffffu); wr(csid, 0x80, 0xffffffffu);
    wr(csid, 0xa4, 0xffffffffu); wr(csid, 0x14, 1);
    IOLog("gts8-cam: csiphy1 rev %08x, csid-lite0 hw %08x reset %08x\n", rev, rd(csid, 0), csidRst);
    // The sensor: init, the 1000x748 mode, stream on.
    unsigned nInit = 0, nMode = 0, nOn = 0;
    uint64_t t0 = mach_absolute_time();
    unsigned fInit = camWriteSection(1, &nInit);
    unsigned fMode = camWriteSection(13, &nMode);
    unsigned fOn = camWriteSection(20, &nOn);
    uint64_t t1 = mach_absolute_time(), ns = 0;
    absolutetime_to_nanoseconds(t1 - t0, &ns);
    IOLog("gts8-cam: sensor init %u/%u failed, mode %u/%u, stream on %u/%u (%llu ms)\n", fInit, nInit, fMode, nMode, fOn, nOn,
          (unsigned long long)(ns / 1000000));
    for (unsigned t = 0; t < 5; ++t) {
      IOSleep(100);
      uint32_t st[11];
      for (unsigned i = 0; i < 11; ++i) st[i] = rd(phy, 0x10b0 + 4 * i) & 0xff;
      IOLog("gts8-cam: t+%u00ms csid pkts %u ecc %08x crc %08x rx_irq %08x top %08x | phy st %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
            t + 1, rd(csid, 0x240), rd(csid, 0x244), rd(csid, 0x248), rd(csid, 0x9c), rd(csid, 0x7c), st[0], st[1], st[2], st[3], st[4],
            st[5], st[6], st[7], st[8], st[9], st[10]);
    }
    if (gCamMode >= 4) camCapture(csid);
    unsigned nOff = 0;
    camWriteSection(21, &nOff);
    IOSleep(20);
    // PHY lanes off, CSID reset.
    wr(phy, 0x1000 + 4 * 5, 0); wr(phy, 0x1000 + 4 * 6, 0);
    wr(csid, 0x10, 1u << 1);
  } else {
    IOLog("gts8-cam: pipeline clocks not running or no map (phy %lx csid %lx)\n", (unsigned long)phy, (unsigned long)csid);
  }
  for (unsigned i = 7; i-- > 0;) wr(cc, kPipeBranches[i], pb0[i]);
  for (auto &r : rcg) { wr(cc, r[0] + 4, 0); wr(cc, r[0], rd(cc, r[0]) | 1u); }
  if (!pllWasOn) { wr(cc, 0, rd(cc, 0) & ~1u); wr(cc, 0x04, 0); wr(cc, 0, rd(cc, 0) & ~(1u << 2)); }
  IOLog("gts8-cam: pipeline off, pll0 mode %08x\n", rd(cc, 0));
}

void camSensorProbe(vm_offset_t *pin) {
  vm_offset_t cc = ml_io_map(kCamcc, 0x20000);
  cci = ml_io_map(kCci0, 0x1000);
  if (!cc || !cci) { IOLog("gts8-cam: cannot map camcc/CCI\n"); return; }
  // GCC side: the camera's AHB is always on; vote the HF AXI branch (gcc_camera_hf_axi_clk 0x36010) for the camera NoC.
  wr(gcc, 0x36010, rd(gcc, 0x36010) | 1u);
  wr(cc, kGdscClk, rd(cc, kGdscClk) | 1u);
  uint32_t gdsc0 = rd(cc, kGdscr);
  if (gdsc0 & 1u) wr(cc, kGdscr, gdsc0 & ~1u);
  for (unsigned i = 0; i < 1000 && !(rd(cc, kGdscr) & 0x80000000u); ++i) IODelay(10);
  uint32_t gdsc1 = rd(cc, kGdscr);
  IOLog("gts8-cam: titan gdsc %08x -> %08x\n", gdsc0, gdsc1);
  if (!(gdsc1 & 0x80000000u)) { IOLog("gts8-cam: titan power domain did not come up\n"); return; }
  uint32_t br0[5];
  for (unsigned i = 0; i < 4; ++i) {
    wr(cc, kCamRcgs[i] + 4, 0);
    wr(cc, kCamRcgs[i], rd(cc, kCamRcgs[i]) | 1u);
    for (unsigned k = 0; k < 1000 && (rd(cc, kCamRcgs[i]) & 1u); ++k) IODelay(1);
  }
  for (unsigned i = 0; i < 5; ++i) { br0[i] = rd(cc, kCamBranches[i]); wr(cc, kCamBranches[i], br0[i] | 1u); }
  IODelay(100);
  IOLog("gts8-cam: camcc branches %08x %08x %08x %08x %08x\n", rd(cc, kCamBranches[0]), rd(cc, kCamBranches[1]),
        rd(cc, kCamBranches[2]), rd(cc, kCamBranches[3]), rd(cc, kCamBranches[4]));
  if (rd(cc, kCamBranches[3]) & 0x80000000u) { IOLog("gts8-cam: CCI clock is off, stopping\n"); }
  else {
    uint32_t ver = rd(cci, 0);
    // Pins: CCI (GPIO112/113, pin index 6/7), then MCLK3 (GPIO103, index 5), then reset (GPIO120, index 4) released.
    wr(pin[6], 0, (1u << 2) | 3u);
    wr(pin[7], 0, (1u << 2) | 3u);
    wr(pin[5], 0, (1u << 2) | (1u << 6));
    IOSleep(2);
    wr(pin[4], 4, 2);
    IOSleep(10);
    wr(pin[8], 0, (1u << 2) | 3u);
    wr(pin[9], 0, (1u << 2) | 3u);
    wr(cci, CCI_IRQ_MASK, 0x7fffffffu);
    wr(cci, CCI_RESET, 0x0f73f3f7u);
    uint32_t rst = cciWait(1u << 24);
    IOLog("gts8-cam: CCI version %08x, reset %08x\n", ver, rst);
    // Both masters; on master 1 (the wide sensor's) once with the sensor running and once with it held in reset: an address that
    // only answers out of reset is the sensor.
    for (unsigned pass = 0; pass < 3; ++pass) {
      kM = pass == 0 ? 0 : 1;
      if (pass == 2) { wr(pin[4], 4, 0); IOSleep(5); }
      cciInitMaster();
      char list[200]; unsigned n = 0, found = 0;
      uint8_t hits[8];
      list[0] = 0;
      for (unsigned a = 0x08; a < 0x78; ++a) {
        const uint8_t at[2] = {0, 0};
        uint32_t st = 0;
        if (cciWrite(uint8_t(a), at, 2, &st)) {
          if (found < 8) hits[found] = uint8_t(a);
          ++found;
          if (n + 4 < sizeof list) n += snprintf(list + n, sizeof list - n, " %02x", a);
        }
      }
      IOLog("gts8-cam: master %u%s: %u device(s):%s\n", kM, pass == 2 ? " (sensor in reset)" : "", found, found ? list : " none");
      if (pass == 2) break;
      // Each device: the first 64 bytes from register 0 (EEPROM text or sensor ID), then the usual ID registers.
      for (unsigned h = 0; h < found && h < 8; ++h) {
        // Windows: 0x0000 (CCS / Samsung ID), 0x0700 and 0x0f00 (SK hynix ID at 0x0716 / 0x0f16), 0x3000 (OmniVision ID at 0x300a).
        static const uint16_t wins[4] = {0x0000, 0x0700, 0x0f00, 0x3000};
        for (unsigned wi = 0; wi < 4 * 8; ++wi) {
          const unsigned off = wins[wi / 8] + (wi % 8) * 8;
          uint8_t d[8] = {};
          bool ok = cciReg16(hits[h], uint16_t(off), d, 8);
          char asc[9];
          for (unsigned k = 0; k < 8; ++k) asc[k] = d[k] >= 0x20 && d[k] < 0x7f ? char(d[k]) : '.';
          asc[8] = 0;
          IOLog("gts8-cam: m%u %02x @%04x %s %02x %02x %02x %02x %02x %02x %02x %02x |%s\n", kM, hits[h], off, ok ? "ok" : "fail",
                d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7], asc);
        }
      }
    }
  }
  {
    unsigned camMode = 0;
    PE_parse_boot_argn("gts8-cam", &camMode, sizeof(camMode));
    if (camMode >= 3 && !(rd(cc, kCamBranches[3]) & 0x80000000u)) {
      // The scan's last pass held the sensor in reset: release it again and give it time to boot.
      wr(pin[4], 4, 2);
      IOSleep(10);
      kM = 1;
      cciInitMaster();
      camPipeline(cc);
    }
  }
  // Sensor back into reset, MCLK pin restored by the caller; clocks back as they were, power domain back as it was.
  wr(pin[4], 4, 0);
  IOSleep(1);
  for (unsigned i = 5; i-- > 0;) wr(cc, kCamBranches[i], br0[i]);
  if (gdsc0 & 1u) wr(cc, kGdscr, gdsc0);
  IOLog("gts8-cam: sensor probe done, gdsc %08x\n", rd(cc, kGdscr));
}


// ---- Camera streaming (gts8-cam=5): the Gts8Camera service below switches the rear camera on when a client asks for frames ----
// Everything the probes above found, in one sequence: LDOs and reset, the Titan power domain and the crystal clocks, CCI0 master 1,
// MCLK3, the sensor out of reset; camera PLL0, CSIPHY1, CSID-lite0; the sensor's init and 1000x748 mode at about 30 fps; the IFE
// streams' SMMU context; then one frame at a time into the DMA buffer (the write master is re-armed per frame), each finished frame
// copied into the published buffer under a sequence counter (odd while it is being written), with auto exposure on every frame.

// The two cameras (vendor DTS): rear wide = qcom,cam-sensor0 (CCI0 master 1, MCLK3, CSIPHY1), front = qcom,cam-sensor12 (CCI1 master 1
// on GPIO208/209, which are eGPIOs: their TLMM ownership bit 12 must be set; MCLK4, CSIPHY4). Both are Hi-1337s with identical
// tables; the I/O LDO (GPIO117) is shared. Pins in the probe's order: SE2 SDA/SCL, core LDO, I/O LDO, reset, MCLK, CCI SDA/SCL, (unused).
struct CamCfg {
  unsigned pins[10];
  uint64_t cciBase, phyBase;
  uint32_t cciRcg, cciBranch, mclkRcg, mclkBranch, phyTimerRcg, phyTimerBranch, phyBranch;
  unsigned phyNum;
  bool cciEgpio, focus;
};
const CamCfg kCamCfg[2] = {
  {{8, 9, 107, 117, 120, 103, 112, 113, 110, 111}, 0x0ac15000, 0x0ace6000, 0x1312c, 0x13144, 0x15054, 0x1506c, 0x15104, 0x1511c, 0x15120, 1, false, true},
  {{8, 9, 25, 117, 24, 104, 208, 209, 110, 111}, 0x0ac16000, 0x0acec000, 0x13148, 0x13160, 0x15070, 0x15088, 0x1516c, 0x15184, 0x15188, 4, true, false},
};
unsigned gCamIdx;   // the camera the stream thread runs
volatile unsigned gCamWantIdx;   // the camera the last start asked for
struct CamHw {
  vm_offset_t pin[kCamPinCount] = {};
  uint32_t cfg0[kCamPinCount] = {}, io0[kCamPinCount] = {};
  vm_offset_t cc = 0, phy = 0, csid = 0, ife = 0;
  uint32_t gdsc0 = 0, br0[5] = {}, pb0[7] = {};
  uint32_t rcgs[4] = {}, branches[5] = {}, prcgs[4][2] = {}, pbranches[7] = {};
  bool pllWasOn = false;
} gCamHw;
IOBufferMemoryDescriptor *gCamPub;          // the published frame: kStride x kH bytes of RAW10 (MIPI packed, GRBG)
volatile uint32_t gCamSeq, gCamWant, gCamRunning, gCamFrames;
volatile uint32_t gCamExposure = 0x33c, gCamGain;
bool gCamSmmuReady;
constexpr unsigned kPubBytes = kStride * kH;

bool camReg16(uint16_t r, uint16_t v) {
  uint8_t b[4] = {uint8_t(r >> 8), uint8_t(r), uint8_t(v >> 8), uint8_t(v)};
  uint32_t st;
  return cciWrite(0x21, b, 4, &st);
}


// ---- Focus: the DW9808 voice-coil driver at 0x0c on i2c@988000 (QUP wrapper 0 SE2, the rear module's EEPROM bus) ----
// Its start-up comes from the same vendor file as the sensor tables: 0x02 = 1 then 0 (power-down off), 0x06 = 0x60, 0x07 = 0x05,
// 0x02 = 2 (ring control); the lens position is 10 bits in 0x03 (high) / 0x04 (low).
Bus gAfBus;
bool gAfReady;
IOBufferMemoryDescriptor *gAfDma;
bool afWrite(uint8_t r, uint8_t v) {
  const uint8_t b[2] = {r, v};
  uint32_t ws = 0;
  i2cXferOn(gAfBus, 0x0c, b, 2, nullptr, 0, &ws);
  return camOk(ws);
}
void afMove(unsigned pos) { afWrite(0x03, uint8_t((pos >> 8) & 3)); afWrite(0x04, uint8_t(pos)); }
bool afInit() {
  vm_offset_t s2 = gAfBus.se ? gAfBus.se : ml_io_map(kCamSe, 0x4000);
  if (!s2 || !gcc) return false;
  wr(gcc, kVote, rd(gcc, kVote) | kCamVotes);
  wr(gcc, kCamRcg + 4, 0);
  wr(gcc, kCamRcg, rd(gcc, kCamRcg) | 1u);
  for (unsigned i = 0; i < 1000 && (rd(gcc, kCamRcg) & 1u); ++i) IODelay(1);
  IODelay(200);
  if ((rd(gcc, kCamCbcr) & 0x80000000u) || ((rd(s2, FW_REV) >> 8) & 0xff) != 3) { IOLog("gts8-cam: focus: I2C bus not usable\n"); return false; }
  vm_offset_t *pin = gCamHw.pin;
  wr(pin[0], 0, (1u << 2) | (2u << 6));
  wr(pin[1], 0, (1u << 2) | (2u << 6));
  if (!gAfDma) {
    gAfDma = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous, 4096, 0xfffffff000ULL);
    if (!gAfDma || gAfDma->prepare() != kIOReturnSuccess) { gAfDma = nullptr; return false; }
    gAfBus = {s2, static_cast<uint8_t *>(gAfDma->getBytesNoCopy()), gAfDma->getPhysicalSegment(0, nullptr)};
    vm_offset_t smmu = ml_io_map(kSmmu, 0xd0000);
    if (!smmu) return false;
    struct smmu_io io = {reinterpret_cast<void *>(smmu), smmuRd, smmuWr};
    struct smmu_plan plan = smmu_plan_bypass(&io, kCamSid, gAfBus.phys, 4096);
    if (const char *e = smmu_configure_bypass(&io, &plan, kCamSid)) { IOLog("gts8-cam: focus: %s\n", e); return false; }
  }
  seGeniInitOn(s2);
  bool ok = afWrite(0x02, 0x01);
  IODelay(1000);
  ok = ok && afWrite(0x02, 0x00);
  IODelay(1000);
  ok = ok && afWrite(0x06, 0x60) && afWrite(0x07, 0x05) && afWrite(0x02, 0x02);
  IOLog("gts8-cam: focus: DW9808 %s\n", ok ? "ready" : "did not answer");
  return ok;
}
// Contrast in the centre: the sum of |green(x + 2) - green(x)| over every 4th line of the middle half, relative to the brightness.
unsigned afSharpness(const uint8_t *buf) {
  uint64_t d = 0, sum = 0;
  for (unsigned y = kH / 4; y < 3 * kH / 4; y += 4) {
    const uint8_t *l = buf + y * kStride;
    unsigned prev = l[((kW / 4) / 4) * 5 + (kW / 4) % 4];
    for (unsigned x = kW / 4 + 2; x < 3 * kW / 4; x += 2) {
      unsigned v = l[(x / 4) * 5 + (x % 4)];
      d += v > prev ? v - prev : prev - v;
      sum += v;
      prev = v;
    }
  }
  return unsigned(d * 10000 / (sum + 1));
}

bool camOn() {
  CamHw &h = gCamHw;
  if (!gCamRegs || !gCamFrame || !gCamTables || !gcc) { IOLog("gts8-cam: stream: missing tables, buffers or GCC\n"); return false; }
  const CamCfg &c = kCamCfg[gCamIdx];
  const uint32_t rcgs[4] = {0x10034, 0x13194, c.cciRcg, c.mclkRcg};
  const uint32_t branches[5] = {0x131ac, 0x13164, 0x131f0, c.cciBranch, c.mclkBranch};
  const uint32_t prcgs[4][2] = {{0x1104c, (1u << 8) | 5u}, {c.phyTimerRcg, (3u << 8) | 1u}, {0x13000, (3u << 8) | 1u}, {0x13024, (3u << 8) | 1u}};
  const uint32_t pbranches[7] = {c.phyBranch, c.phyTimerBranch, 0x13018, 0x1303c, 0x13044, 0x13048, 0x13020};
  memcpy(h.rcgs, rcgs, sizeof rcgs); memcpy(h.branches, branches, sizeof branches);
  memcpy(h.prcgs, prcgs, sizeof prcgs); memcpy(h.pbranches, pbranches, sizeof pbranches);
  for (unsigned i = 0; i < kCamPinCount; ++i) {
    h.pin[i] = ml_io_map(kTlmm + c.pins[i] * 0x1000ull, 0x1000);
    if (!h.pin[i]) return false;
    h.cfg0[i] = rd(h.pin[i], 0); h.io0[i] = rd(h.pin[i], 4);
  }
  if (!h.cc) h.cc = ml_io_map(kCamcc, 0x20000);
  cci = ml_io_map(c.cciBase, 0x1000);
  h.phy = ml_io_map(c.phyBase, 0x2000);
  if (!h.csid) h.csid = ml_io_map(kCsidLite0, 0x1000);
  if (!h.ife) h.ife = ml_io_map(kCsidLite0 + 0x1000, 0x1800);
  if (!h.cc || !cci || !h.phy || !h.csid || !h.ife) return false;
  vm_offset_t cc = h.cc, *pin = h.pin;
  // Power: sensor in reset, I/O LDO, then the core LDO.
  wr(pin[4], 4, 0); wr(pin[4], 0, 1u << 9);
  wr(pin[3], 4, 2); wr(pin[3], 0, 1u << 9);
  IOSleep(2);
  wr(pin[2], 4, 2); wr(pin[2], 0, 1u << 9);
  IOSleep(10);
  // Titan domain and the crystal clocks (slow AHB, camnoc, CCI, MCLK3).
  wr(gcc, 0x36010, rd(gcc, 0x36010) | 1u);
  wr(cc, kGdscClk, rd(cc, kGdscClk) | 1u);
  h.gdsc0 = rd(cc, kGdscr);
  if (h.gdsc0 & 1u) wr(cc, kGdscr, h.gdsc0 & ~1u);
  for (unsigned i = 0; i < 1000 && !(rd(cc, kGdscr) & 0x80000000u); ++i) IODelay(10);
  if (!(rd(cc, kGdscr) & 0x80000000u)) { IOLog("gts8-cam: stream: titan domain did not come up\n"); return false; }
  for (unsigned i = 0; i < 4; ++i) {
    wr(cc, rcgs[i] + 4, 0);
    wr(cc, rcgs[i], rd(cc, rcgs[i]) | 1u);
    for (unsigned k = 0; k < 1000 && (rd(cc, rcgs[i]) & 1u); ++k) IODelay(1);
  }
  for (unsigned i = 0; i < 5; ++i) { h.br0[i] = rd(cc, branches[i]); wr(cc, branches[i], h.br0[i] | 1u); }
  IODelay(100);
  // CCI pins, MCLK3, reset released; CCI0 reset and master 1.
  const uint32_t cciPin = (1u << 2) | 3u | (c.cciEgpio ? 1u << 12 : 0u);
  wr(pin[6], 0, cciPin);
  wr(pin[7], 0, cciPin);
  wr(pin[5], 0, (1u << 2) | (1u << 6));
  IOSleep(2);
  wr(pin[4], 4, 2);
  IOSleep(10);
  wr(cci, CCI_IRQ_MASK, 0x7fffffffu);
  wr(cci, CCI_RESET, 0x0f73f3f7u);
  cciWait(1u << 24);
  kM = 1;
  cciInitMaster();
  // PLL0 (1200 MHz) and the pipeline clocks.
  uint32_t mode0 = rd(cc, 0);
  h.pllWasOn = (mode0 & 0x80000000u) && (mode0 & 1u);
  if (!h.pllWasOn) {
    wr(cc, 0x10, 0x3eu | (0x44u << 16)); wr(cc, 0x14, 0x8000);
    wr(cc, 0x20, 0x20485699); wr(cc, 0x24, 0x00182261); wr(cc, 0x28, 0x32aa299c);
    wr(cc, 0x18, 0x00008400); wr(cc, 0x1c, 0x00000805);
    wr(cc, 0x2c, 0); wr(cc, 0x30, 0); wr(cc, 0x34, 0);
    wr(cc, 0, rd(cc, 0) & ~1u); wr(cc, 0x04, 0); wr(cc, 0, rd(cc, 0) | (1u << 2)); wr(cc, 0x04, 1);
    for (unsigned i = 0; i < 2000 && !(rd(cc, 0) & 0x80000000u); ++i) IODelay(1);
    wr(cc, 0x18, rd(cc, 0x18) | 7u); wr(cc, 0, rd(cc, 0) | 1u);
  }
  if (!(rd(cc, 0) & 0x80000000u)) { IOLog("gts8-cam: stream: PLL0 did not lock\n"); return false; }
  for (auto &r : prcgs) {
    wr(cc, r[0] + 4, r[1]); wr(cc, r[0], rd(cc, r[0]) | 1u);
    for (unsigned k = 0; k < 1000 && (rd(cc, r[0]) & 1u); ++k) IODelay(1);
  }
  for (unsigned i = 0; i < 7; ++i) { h.pb0[i] = rd(cc, pbranches[i]); wr(cc, pbranches[i], h.pb0[i] | 1u); }
  IODelay(100);
  // CSIPHY1 and CSID-lite0 RX.
  vm_offset_t phy = h.phy, csid = h.csid, ife = h.ife;
  wr(phy, 0x1000, 1); IODelay(5000); wr(phy, 0x1000, 0);
  wr(phy, 0x1000 + 4 * 5, 0x80u | 0x01u | 0x04u | 0x10u | 0x40u);
  wr(phy, 0x1000 + 4 * 6, 1); wr(phy, 0x1000 + 4 * 7, 2); wr(phy, 0x1000, 0);
  for (const PhyReg &r : kPhyRegs) { wr(phy, r.addr, r.kind == 1 ? 30u : r.val); if (r.delay) IODelay(r.delay); }
  for (unsigned i = 11; i < 22; ++i) wr(phy, 0x1000 + 4 * i, 0);
  wr(csid, 0x0c, 1u | (1u << 4)); wr(csid, 0x80, 1); wr(csid, 0x10, 1u << 1);
  for (unsigned i = 0; i < 1000 && !(rd(csid, 0x7c) & 1u); ++i) IODelay(10);
  wr(csid, 0x84, 0xffffffffu); wr(csid, 0x14, 1);
  wr(csid, 0x200, 3u | (0x3210u << 4) | ((c.phyNum + 1) << 20)); wr(csid, 0x204, 1u);
  // The sensor: init, 1000x748, 30 fps frame length, the current exposure, stream on.
  unsigned n = 0, fails = camWriteSection(1, &n);
  fails += camWriteSection(13, &n);
  camReg16(0x020e, 0xd00); camReg16(0x020a, uint16_t(gCamExposure)); camReg16(0x0212, uint16_t(gCamGain));
  fails += camWriteSection(20, &n);
  if (fails) IOLog("gts8-cam: stream: %u sensor writes failed\n", fails);
  // The IFE streams' SMMU context (once), the write master (frame-based) and CSID RDI0.
  if (!gCamSmmuReady) {
    vm_offset_t smmu = ml_io_map(kSmmu, 0xd0000);
    const char *e = smmu ? camSmmuMap(smmu, gCamFrame->getPhysicalSegment(0, nullptr)) : "no SMMU map";
    if (e) { IOLog("gts8-cam: stream: %s\n", e); return false; }
    gCamSmmuReady = true;
  }
  wr(ife, 0x40c, 0xffff); wr(ife, 0x410, 0); wr(ife, 0x414, 0xffff); wr(ife, 0x418, 0); wr(ife, 0x408, 0);
  wr(ife, 0x460, 1); wr(ife, 0x464, 0xffffffffu);
  wr(ife, 0x43c, 1); wr(ife, 0x438, 0); wr(ife, 0x434, 1); wr(ife, 0x430, 0);
  wr(ife, 0x24, 0); wr(ife, 0x28, 0); wr(ife, 0x218, 0); wr(ife, 0x21c, 0);
  wr(ife, 0x404, kIova);
  wr(ife, 0x400, 1u | (1u << 16));
  wr(csid, 0x544, 0); wr(csid, 0x500, (0xfu << 12) | (0x2bu << 16)); wr(csid, 0x510, 1u << 15);
  wr(csid, 0x54c, 0); wr(csid, 0x548, 1); wr(csid, 0x504, 0);
  wr(csid, 0x500, rd(csid, 0x500) | 0x80000000u);
  wr(csid, 0xf0, 0xffffffffu);
  wr(csid, 0x18, (1u << 4) | (1u << 20));
  wr(csid, 0x504, 1);
  gAfReady = c.focus && afInit();
  return true;
}

void camOff() {
  CamHw &h = gCamHw;
  if (!h.cc) return;
  vm_offset_t cc = h.cc, *pin = h.pin;
  unsigned n = 0;
  if (gAfReady) { afMove(0x60); IOSleep(10); afWrite(0x02, 0x01); gAfReady = false; }
  if (cci) camWriteSection(21, &n);
  if (h.csid) { wr(h.csid, 0x504, 0); IOSleep(40); wr(h.csid, 0x500, rd(h.csid, 0x500) & ~0x80000000u); }
  if (h.ife) wr(h.ife, 0x400, 0);
  if (h.phy) { wr(h.phy, 0x1000 + 4 * 5, 0); wr(h.phy, 0x1000 + 4 * 6, 0); }
  if (h.csid) wr(h.csid, 0x10, 1u << 1);
  for (unsigned i = 7; i-- > 0;) wr(cc, h.pbranches[i], h.pb0[i]);
  for (auto &r : h.prcgs) { wr(cc, r[0] + 4, 0); wr(cc, r[0], rd(cc, r[0]) | 1u); }
  if (!h.pllWasOn) { wr(cc, 0, rd(cc, 0) & ~1u); wr(cc, 0x04, 0); wr(cc, 0, rd(cc, 0) & ~(1u << 2)); }
  wr(pin[4], 4, 0);
  IOSleep(1);
  for (unsigned i = 5; i-- > 0;) wr(cc, h.branches[i], h.br0[i]);
  if (h.gdsc0 & 1u) wr(cc, kGdscr, h.gdsc0);
  for (unsigned i = kCamPinCount; i-- > 0;) { wr(pin[i], 4, h.io0[i]); wr(pin[i], 0, h.cfg0[i]); }
}

void camStreamThread(void *, wait_result_t) {
  thread_set_thread_name(current_thread(), "gts8-camera");
 restart:
  gCamIdx = gCamWantIdx;
  if (!camOn()) { IOLog("gts8-cam: stream: could not start\n"); camOff(); gCamRunning = 0; gCamWant = 0; thread_terminate(current_thread()); return; }
  IOLog("gts8-cam: stream: %s camera running (1000x748 RAW10 GRBG, ~30 fps)\n", gCamIdx ? "front" : "rear");
  uint8_t *buf = static_cast<uint8_t *>(gCamFrame->getBytesNoCopy());
  uint8_t *pub = static_cast<uint8_t *>(gCamPub->getBytesNoCopy());
  vm_offset_t ife = gCamHw.ife, csid = gCamHw.csid;
  const unsigned lastLine = kStride * (kH - 1);
  unsigned misses = 0;
  unsigned afState = 0, afPos = 0, afBest = 0, afBestPos = 0, afWait = 0, afFineEnd = 0, afLocked = 0, afLow = 0;
  while (gCamWant && gCamWantIdx == gCamIdx) {
    // Re-arm for one frame: mark the start of the last line, give the address, register update.
    *reinterpret_cast<volatile uint32_t *>(buf + lastLine) = 0x5a5a5a5au;
    cacheRange(buf + lastLine, 64, false);
    wr(ife, 0x404, kIova);
    wr(csid, 0x18, (1u << 4) | (1u << 20));
    bool done = false;
    for (unsigned t = 0; t < 60 && !done; ++t) {
      IOSleep(2);
      cacheRange(buf + lastLine, 64, true);
      done = *reinterpret_cast<volatile uint32_t *>(buf + lastLine) != 0x5a5a5a5au;
    }
    if (!done) { if (++misses % 30 == 1) IOLog("gts8-cam: stream: no frame (%u misses)\n", misses); continue; }
    cacheRange(buf, kPubBytes, true);
    gCamSeq = gCamSeq + 1;
    __asm__ volatile("dmb ish" ::: "memory");
    memcpy(pub, buf, kPubBytes);
    __asm__ volatile("dmb ish" ::: "memory");
    gCamSeq = gCamSeq + 1;
    gCamFrames = gCamFrames + 1;
    // Auto exposure: mean of the 8-bit samples towards 110, half a step per frame; exposure first (up to the frame), then gain.
    unsigned sum = 0, cnt = 0;
    for (unsigned y = 0; y < kH; y += 8) for (unsigned x = 0; x < kW; x += 8) { sum += buf[y * kStride + (x / 4) * 5 + (x % 4)]; ++cnt; }
    unsigned mean = sum / cnt;
    if (mean < 95 || mean > 125) {
      const unsigned expMax = 0xd00 - 4;
      uint64_t total = uint64_t(gCamExposure) * (16 + gCamGain);
      uint64_t want = total * 110 / (mean ? mean : 1);
      want = (total + want) / 2;
      if (want > uint64_t(expMax) * 256) want = uint64_t(expMax) * 256;
      if (want < 64) want = 64;
      unsigned exp, gain;
      if (want / 16 <= expMax) { exp = unsigned(want / 16); gain = 0; }
      else { exp = expMax; gain = unsigned(want / expMax) - 16; if (gain > 240) gain = 240; }
      if (exp != gCamExposure) camReg16(0x020a, uint16_t(exp));
      if (gain != gCamGain) camReg16(0x0212, uint16_t(gain));
      gCamExposure = exp; gCamGain = gain;
    }
    // Autofocus (contrast search): a coarse sweep of the lens range, a fine one around the best, then hold; search again when the
    // contrast stays below 60 % of the locked value for 1.5 s. Each position gets two frames to settle and is measured on the third.
    if (gAfReady) {
      const unsigned sharp = afSharpness(buf);
      if (afState == 0) { afPos = 0x60; afBest = 0; afBestPos = 0x60; afWait = 2; afState = 1; afMove(afPos); }
      else if (afWait) --afWait;
      else if (afState == 1 || afState == 2) {
        if (sharp > afBest) { afBest = sharp; afBestPos = afPos; }
        const unsigned step = afState == 1 ? 64 : 12, end = afState == 1 ? 0x3c0 : afFineEnd;
        if (afPos + step <= end) { afPos += step; afMove(afPos); afWait = 2; }
        else if (afState == 1) {
          afState = 2; afFineEnd = afBestPos + 64 > 0x3ff ? 0x3ff : afBestPos + 64;
          afPos = afBestPos > 64 ? afBestPos - 64 : 0; afBest = 0; afMove(afPos); afWait = 2;
        } else {
          afState = 3; afMove(afBestPos); afLocked = afBest; afLow = 0;
          IOLog("gts8-cam: focus: locked at %u (contrast %u)\n", afBestPos, afBest);
        }
      } else if (afState == 3) {
        afLow = sharp * 10 < afLocked * 6 ? afLow + 1 : 0;
        if (afLow > 45) afState = 0;
      }
    }
    if (gCamFrames % 900 == 1) IOLog("gts8-cam: stream: frame %u, mean %u, exposure %u, gain %u\n", gCamFrames, mean, gCamExposure, gCamGain);
  }
  camOff();
  if (gCamWant && gCamWantIdx != gCamIdx) { IOLog("gts8-cam: stream: switching camera\n"); goto restart; }
  IOLog("gts8-cam: stream: stopped after %u frames\n", gCamFrames);
  gCamRunning = 0;
  thread_terminate(current_thread());
}

void camStreamStart(unsigned idx) {
  // Never blocks the caller (v238: Logic Pro hung at start-up while the extension switched cameras): the wanted camera is recorded and
  // the stream thread switches to it.
  gCamWantIdx = idx > 1 ? 0 : idx;
  gCamWant = 1;
  if (gCamRunning) return;
  gCamRunning = 1;
  thread_t th;
  if (kernel_thread_start(camStreamThread, nullptr, &th) == KERN_SUCCESS) thread_deallocate(th);
  else gCamRunning = 0;
}
  gCamIdx = idx;
  gCamWant = 1;
  if (gCamRunning) return;
  gCamRunning = 1;
  thread_t th;
  if (kernel_thread_start(camStreamThread, nullptr, &th) == KERN_SUCCESS) thread_deallocate(th);
  else gCamRunning = 0;
}

void camProbe() {
  vm_offset_t pin[kCamPinCount] = {};
  uint32_t cfg0[kCamPinCount] = {}, io0[kCamPinCount] = {};
  for (unsigned i = 0; i < kCamPinCount; ++i) {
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
  unsigned cam = 0;
  PE_parse_boot_argn("gts8-cam", &cam, sizeof(cam));
  if (cam >= 2) camSensorProbe(pin);
  // Power back off and every pin as it was (output value first, then the configuration).
  for (unsigned i = kCamPinCount; i-- > 0;) { wr(pin[i], 4, io0[i]); wr(pin[i], 0, cfg0[i]); }
  IOLog("gts8-cam: done, pins restored\n");
}
}  // namespace

// ---- Gts8Camera: the rear camera for user space ----
// IOServiceOpen type 0 on the "Gts8Camera" service, then:
//   method 0 (no arguments): start streaming;  method 1: stop;
//   method 2: scalar outputs {sequence, width 1000, height 748, stride 1264, format 'grb0' (RAW10 MIPI packed, GRBG), frames}
//   memory type 0 (IOConnectMapMemory): the published frame, read only. A frame is complete when the sequence is even and has not
//   changed across the copy.
// NativeSandboxGrantProcess "*": the camera extension runs sandboxed.
class Gts8CameraUserClient : public IOUserClient {
  OSDeclareDefaultStructors(Gts8CameraUserClient)
  bool started = false;
 public:
  IOReturn clientClose() override {
    if (started) { gCamWant = 0; started = false; }
    terminate();
    return kIOReturnSuccess;
  }
  IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *, OSObject *, void *) override {
    switch (selector) {
    case 0: started = true; camStreamStart(args->scalarInputCount ? unsigned(args->scalarInput[0]) : 0); return kIOReturnSuccess;
    case 1:
      // Stop: only the camera named (when one is), so that a client still using the other camera keeps it.
      started = false;
      if (!args->scalarInputCount || unsigned(args->scalarInput[0]) == gCamWantIdx) gCamWant = 0;
      return kIOReturnSuccess;
    case 2: {
      if (args->scalarOutputCount < 6) return kIOReturnBadArgument;
      args->scalarOutput[0] = gCamSeq; args->scalarOutput[1] = kW; args->scalarOutput[2] = kH; args->scalarOutput[3] = kStride;
      args->scalarOutput[4] = 0x67726230; args->scalarOutput[5] = gCamFrames;   // format 'grb0'
      if (args->scalarOutputCount >= 7) { args->scalarOutput[6] = gCamRunning ? gCamIdx : 0xff; args->scalarOutputCount = 7; return kIOReturnSuccess; }
      args->scalarOutputCount = 6;
      return kIOReturnSuccess;
    }
    default: return kIOReturnUnsupported;
    }
  }
  IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override {
    if (type != 0 || !gCamPub) return kIOReturnBadArgument;
    gCamPub->retain();
    *memory = gCamPub;
    *options = kIOMapReadOnly;
    return kIOReturnSuccess;
  }
};
OSDefineMetaClassAndStructors(Gts8CameraUserClient, IOUserClient)

class Gts8Camera : public IOService {
  OSDeclareDefaultStructors(Gts8Camera)
 public:
  IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler) override {
    if (type != 0) return kIOReturnBadArgument;
    Gts8CameraUserClient *client = OSTypeAlloc(Gts8CameraUserClient);
    if (!client || !client->initWithTask(owningTask, securityID, type)) { OSSafeReleaseNULL(client); return kIOReturnNoMemory; }
    if (!client->attach(this)) { client->release(); return kIOReturnError; }
    if (!client->start(this)) { client->detach(this); client->release(); return kIOReturnError; }
    *handler = client;
    return kIOReturnSuccess;
  }
};
OSDefineMetaClassAndStructors(Gts8Camera, IOService)

static void gts8CameraPublish() {
  gCamPub = IOBufferMemoryDescriptor::withOptions(kIODirectionInOut | kIOMemoryKernelUserShared, kPubBytes, 4096);
  if (!gCamPub || !gCamRegs || !gCamFrame || !gCamTables) { IOLog("gts8-cam: no camera service (tables, buffers)\n"); return; }
  Gts8Camera *service = OSTypeAlloc(Gts8Camera);
  if (!service || !service->init()) { OSSafeReleaseNULL(service); return; }
  service->setName("Gts8Camera");
  service->setProperty("NativeSandboxGrantProcess", "*");
  service->setProperty("Gts8CameraFormat", "1000x748 RAW10 GRBG");
  if (!service->attach(IOService::getResourceService()) || !service->start(IOService::getResourceService())) { service->release(); return; }
  service->registerService();
  IOLog("gts8-cam: Gts8Camera service published\n");
}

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
    if (PE_parse_boot_argn("gts8-cam", &cam, sizeof(cam)) && cam >= 1 && cam <= 4) camProbe();
    if (cam == 5) gts8CameraPublish();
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

// Camera tables (camPipeline): copied from the boot payload's addon in bsd_init, before boot-payload-release frees it
// (LegacyDisplayProbe27.cpp calls this next to the Wi-Fi preload). Stored zlib blocks, as Gts8WifiProbe.cpp reads them.
extern "C" int native_ram_block_gpu_addon(const uint8_t **data, uint64_t *bytes);
extern "C" void gts8_camera_preload(void) {
  unsigned cam = 0;
  if (!PE_parse_boot_argn("gts8-cam", &cam, sizeof(cam)) || cam < 3) return;
  const uint8_t *a = nullptr;
  uint64_t n = 0;
  if (cam >= 4) {
    IOBufferMemoryDescriptor *mem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        kIODirectionInOut | kIOMemoryPhysicallyContiguous, kFrameBytes, 0xfffffff000ULL);
    if (mem && mem->prepare() == kIOReturnSuccess) gCamFrame = mem;
    IOBufferMemoryDescriptor *tab = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        kIODirectionInOut | kIOMemoryPhysicallyContiguous, 3 * 4096, 0xfffffff000ULL);
    if (tab && tab->prepare() == kIOReturnSuccess) gCamTables = tab;
  }
  if (!native_ram_block_gpu_addon(&a, &n) || !a || n < 24 || memcmp(a, "NGPUADD2", 8)) return;
  uint32_t count;
  memcpy(&count, a + 8, 4);
  uint64_t at = 24;
  static const char kName[] = "gts8-firmware/camera/hi1337.regs";
  for (uint32_t i = 0; i < count && at + 24 <= n; ++i) {
    uint32_t plen; uint64_t bytes, packed;
    memcpy(&plen, a + at, 4); memcpy(&bytes, a + at + 8, 8); memcpy(&packed, a + at + 16, 8);
    at += 24;
    if (!plen || plen > 160 || at + plen > n) return;
    const char *path = reinterpret_cast<const char *>(a + at);
    at += (plen + 7) & ~7u;
    if (packed > n - at) return;
    const uint8_t *z = a + at;
    at += (packed + 7) & ~7ull;
    if (plen != sizeof(kName) || memcmp(path, kName, sizeof(kName)) || !bytes || bytes > (1u << 20)) continue;
    uint8_t *out = static_cast<uint8_t *>(IOMallocData(bytes));
    if (!out) return;
    uint64_t zAt = 2, done = 0;
    bool last = false;
    while (!last && zAt + 5 <= packed) {
      const uint8_t h = z[zAt];
      last = h & 1;
      if (h & 6) break;
      uint16_t len, nlen;
      memcpy(&len, z + zAt + 1, 2); memcpy(&nlen, z + zAt + 3, 2);
      zAt += 5;
      if (uint16_t(~nlen) != len || zAt + len > packed || done + len > bytes) break;
      memcpy(out + done, z + zAt, len);
      zAt += len; done += len;
    }
    if (done != bytes) { IOFreeData(out, bytes); return; }
    gCamRegs = out; gCamRegsSize = uint32_t(bytes);
    return;
  }
}
