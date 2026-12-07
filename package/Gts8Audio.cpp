// SPDX-License-Identifier: BSD-2-Clause-Patent
// Galaxy Tab S8 (SM-X700) built-in speakers for macOS 27.3, step 1: look before touching. Nothing here makes a sound.
//
// Hardware (vendor DT gts8wifi-rev8, i2c@990000 and the waipio sound node):
//   - four Cirrus Logic CS35L45 smart amplifiers on QUPv3 wrapper 0 SE4 (0x990000, Linux i2c-18, GPIO16/17 function qup4, vendor
//     bus 1 MHz): 0x30 rear left, 0x31 front left, 0x32 rear right, 0x33 front right. One shared reset (TLMM GPIO18, active low) and
//     one shared interrupt (GPIO19). VA/VP come from an always-on supply (dummy_vreg): the amplifiers are powered whenever the tablet is.
//   - PCM reaches them as primary TDM (mi2s0 on GPIO126-129: SCK, DATA0, DATA1, WS), 4 slots, driven by the LPASS audio interface.
//     On waipio that interface, its bit clocks and the LPASS pins belong to the audio DSP (ADSP, AudioReach/SPF behind GPR on GLINK):
//     Android plays through q6prm clock votes and SPF graphs, never by writing LPAIF from the apps processor.
//   - The ADSP image is adsp.mdt + adsp.b00-b24 in the modem partition (image/), PAS id 1, carve-out 0x84500000 + 0x3b00000;
//     SMEM 0x80900000 + 0x200000; SMP2P items 443 (in) / 429 (out), remote pid 2.
//
// gts8-aud=<bits> (default 3; 0 turns all of it off). Every first access to a block this board has not touched before is announced in
// the log (gts8-audio:) and made only once the announcement is on disk (three log rounds, at most 20 s), one at a time:
//   1  amplifiers: wrapper 0 clock votes (the USB host already makes them for SE5), SE4 (first access), the apps SMMU pass-through for
//      the wrapper's stream 0x5a3 (shared with the USB host's SE5), GPIO16/17 to qup4, and if the reset is held low it is released for
//      the reads and put back afterwards. Then, per amplifier, read only: IRQ1_EINT_4 (OTP boot done), DEVID, REVID, OTPID. No amplifier
//      register is written, so no amplifier leaves standby.
//   2  ADSP state from SMEM (DDR, read only): the apps/ADSP partition, SMP2P item 443 and its slave-kernel bits, GLINK item 478. Tells
//      whether anything (UEFI PIL) already started the DSP.
//   4  LPASS (opt-in, first access): one read of the LPASS LPI pin controller at 0x3440000. With the DSP off the LPASS core is expected
//      to be power-collapsed, and such a read may stall the core (as the A710 EPSS domain did): only with a TWRP timer armed.
//   8  keep the amplifier reset released after the reads (default: restored to what the boot left).
//  16  boot the audio DSP and bring GLINK up (Gts8Adsp.cpp; opt-in): the firmware read in place from the NON-HLOS partition, SMP2P,
//      IPCC, AOSS load_state, lcx/lmx proxy votes, PAS init_image/mem_setup/auth_and_reset, then the GLINK handshake. Each first
//      access is announced as above.
//  32  the AudioReach graph for the primary TDM (Gts8AudioGraph.cpp; opt-in, needs 16, refused with 8): opened, started for 3 s without
//      data and taken down. The amplifiers stay in reset.
//  64  with 32: 5 s of silent PCM through that graph from a fixed low DRAM buffer, SMMU stream 0x1801 in pass-through (opt-in).
// 128  with 1, 16, 32 and 64: the speaker test (Gts8AmpTone.cpp; opt-in, AUDIBLE): one quiet 0.3 s tone per speaker, one at a time.
// 256  with 1 and 16: the speakers as a macOS output device (Gts8SpeakerDevice.cpp; opt-in, AUDIBLE); bits 32, 64 and 128 are then not run.
#include <stdint.h>
#include <stddef.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <pexpert/pexpert.h>
#include <kern/thread.h>
#include "Gts8AmpTone.h"
#include "SmmuBypass.h"
extern "C" {
#include "QcomSmem.h"
#include "QcomSmp2p.h"
}

extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern "C" struct vnode *rootvnode;
extern "C" volatile uint64_t gts8_log_sequence;   // LegacyDisplayProbe27.cpp: one per log round (2 s) once it is on disk
// [0] stage reached, [1] amplifiers that answered (bit per address 0x30..0x33), [2] SE4 firmware revision, [3] SMMU plan, [4] DFS level,
// [5] reset GPIO18 CTL | IO << 16 as found, [6] ADSP: bit 0 partition, 1 item 443, 2 item 429, 3 item 478, 4 SMP2P valid, 8.. slave bits,
// [7] LPI read value, [8..11] DEVID per amplifier, [12..15] REVID | OTPID << 8 | EINT_4 << 16 per amplifier.
extern "C" {volatile uint32_t gts8_audio_stats[16];}

#define LOG(fmt, ...) printf("gts8-audio: " fmt "\n", ##__VA_ARGS__)

namespace {
constexpr uint64_t kGcc = 0x00100000, kTlmm = 0x0f100000, kSe4 = 0x00990000, kSmmu = 0x15000000, kSmem = 0x80900000,
    kSmemSize = 0x200000, kLpi = 0x03440000;
// gcc-sm8450.c: wrapper 0 S4 (vote bit 14, branch 0x274dc, RCG 0x274e4), M/S AHB (6, 7), core 2x and core (9, 8), all in 0x62008.
constexpr uint32_t kVote = 0x62008, kVoteBits = 1u << 14 | 1u << 6 | 1u << 7 | 1u << 8 | 1u << 9, kCbcrS4 = 0x274dc, kRcgS4 = 0x274e4;
constexpr uint16_t kQupSid = 0x5a3;   // qupv3_0_geni_se@9c0000: iommus = <&apps_smmu 0x5a3 0x0>
constexpr unsigned kReset = 18, kIrq = 19, kSda = 16;
// GENI serial engine (geni-se.h, i2c-qcom-geni.c), SE DMA as Gts8TouchProbe.cpp / Gts8UsbHost.cpp do it.
constexpr uint32_t FW_REV = 0x68, M_CLK_CFG = 0x48, CLK_SEL = 0x7c, BYTE_GRAN = 0x254, DMA_MODE = 0x258, TX_PACK0 = 0x260,
    TX_PACK1 = 0x264, I2C_TX_LEN = 0x26c, I2C_RX_LEN = 0x270, SCL_CNT = 0x278, RX_PACK0 = 0x284, RX_PACK1 = 0x288, M_CMD0 = 0x600,
    M_IRQ_STATUS = 0x610, M_IRQ_EN = 0x614, M_IRQ_CLEAR = 0x618, S_IRQ_CLEAR = 0x648, SE_IRQ_EN = 0xe1c, DMA_TX_PTR_L = 0xc30,
    DMA_TX_PTR_H = 0xc34, DMA_TX_ATTR = 0xc38, DMA_TX_LEN = 0xc3c, DMA_TX_STAT = 0xc40, DMA_TX_CLR = 0xc44, DMA_TX_EN_SET = 0xc4c,
    DMA_TX_FSM_RST = 0xc58, DMA_RX_PTR_L = 0xd30, DMA_RX_PTR_H = 0xd34, DMA_RX_ATTR = 0xd38, DMA_RX_LEN = 0xd3c, DMA_RX_STAT = 0xd40,
    DMA_RX_CLR = 0xd44, DMA_RX_EN_SET = 0xd4c, DMA_RX_FSM_RST = 0xd58, DMA_GENERAL_CFG = 0xe30;
// CS35L45 (cs35l45.h): 32-bit big-endian register addresses and values over I2C.
constexpr uint32_t kDevid = 0x0, kRevid = 0x4, kOtpid = 0x10, kEint4 = 0xe01c, kOtpBootDone = 1u << 1;
const char *const kAmpName[4] = {"rear-left", "front-left", "rear-right", "front-right"};

inline uint32_t rd(vm_offset_t base, uint32_t off) {return *reinterpret_cast<volatile uint32_t *>(base + off);}
inline void wr(vm_offset_t base, uint32_t off, uint32_t value) {
    *reinterpret_cast<volatile uint32_t *>(base + off) = value;
    __asm__ volatile("dsb sy" ::: "memory");
}

unsigned gBits = 3;

// Announces a first access and returns once the announcement has been written out (three log rounds, at most 20 s).
}  // namespace
extern "C" void gts8_audio_announce(const char *what) {
    LOG("first access to %s next; if the log ends here, that access stopped the board (clear its gts8-aud bit to skip it)", what);
    const uint64_t want = gts8_log_sequence + 3;
    for (unsigned i = 0; i < 100 && gts8_log_sequence < want; ++i) IOSleep(200);
}
extern "C" void gts8_adsp_start(void);   // Gts8Adsp.cpp
extern "C" void gts8_graph_start(bool pcm, bool tone, bool out);  // Gts8AudioGraph.cpp
namespace {
void announce(const char *what) {gts8_audio_announce(what);}

// ---- ADSP state from SMEM (read only) ----
void adspSurvey() {
    announce("SMEM 0x80900000 (DDR, read only)");
    vm_offset_t base = ml_io_map(kSmem, kSmemSize);
    if (!base) {LOG("adsp: SMEM not mapped"); return;}
    QcomSmem smem = {reinterpret_cast<volatile uint8_t *>(base), uint32_t(kSmemSize)};
    QcomSmemPartition part = {};
    const int p = qcom_smem_partition(&smem, QCOM_SMEM_HOST_APPS, 2, &part);
    uint32_t flags = 0, in = 0, inSize = 0, out = 0, outSize = 0, glink = 0, glinkSize = 0, slave = 0;
    int check = 99, entry = -1;
    if (p == QcomSmemOk) {
        flags |= 1;
        if (qcom_smem_find(&smem, &part, 443, &in, &inSize) == QcomSmemOk) flags |= 2;
        if (qcom_smem_find(&smem, &part, 429, &out, &outSize) == QcomSmemOk) flags |= 4;
        if (qcom_smem_find(&smem, &part, 478, &glink, &glinkSize) == QcomSmemOk) flags |= 8;
        if ((flags & 2) && inSize >= QCOM_SMP2P_ITEM_BYTES) {
            QcomSmp2p s = {};
            s.in = reinterpret_cast<volatile uint32_t *>(base + in);
            s.local_pid = 0; s.remote_pid = 2;
            check = qcom_smp2p_check_in(s.in, 0, 2);
            if (!check) {
                flags |= 16;
                entry = qcom_smp2p_find_in(&s, "slave-kernel");
                if (entry >= 0) slave = qcom_smp2p_in_value(&s, entry);
            }
        }
    }
    gts8_audio_stats[6] = flags | (slave & 0xff) << 8;
    // slave-kernel (qcom_q6v5.c): bit 0 fatal, 1 ready, 2 handover, 3 stop ack.
    const char *state = !(flags & 2) ? "never started this boot (no SMP2P item 443)" : check ? "item 443 not valid" :
        entry < 0 ? "no slave-kernel entry" : (slave & 1) ? "crashed (fatal)" : (slave & 2) ? "running (ready)" : "started, not ready";
    LOG("adsp: smem partition %d (offset %x size %x), items 443 %s/%x 429 %s/%x 478 %s/%x, smp2p check %d entry %d slave-kernel %x: DSP %s",
        p, part.offset, part.size, (flags & 2) ? "yes" : "no", inSize, (flags & 4) ? "yes" : "no", outSize, (flags & 8) ? "yes" : "no",
        glinkSize, check, entry, slave, state);
}

// ---- The amplifier bus: wrapper 0 SE4 as a GENI I2C master in SE DMA mode ----
vm_offset_t gcc, tlmm, se;
uint8_t *dmaVirt;
uint64_t dmaPhys;

void cacheRange(void *p, size_t len, bool invalidate) {
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const size_t line = 4u << ((ctr >> 16) & 15);
    for (uintptr_t a = reinterpret_cast<uintptr_t>(p) & ~(line - 1); a < reinterpret_cast<uintptr_t>(p) + len; a += line) {
        if (invalidate) __asm__ volatile("dc civac, %0" ::"r"(a) : "memory");
        else __asm__ volatile("dc cvac, %0" ::"r"(a) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}
uint32_t smmuRd(void *ctx, unsigned o) {return rd(reinterpret_cast<vm_offset_t>(ctx), o);}
void smmuWr(void *ctx, unsigned o, uint32_t v) {wr(reinterpret_cast<vm_offset_t>(ctx), o, v);}

// M_IRQ status | DMA status << 24, bit 23 on timeout (200 ms). Good: bit 0 (M_CMD_DONE) and no error bit.
constexpr uint32_t kErrBits = (1u << 23) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 5) | (1u << 10) | (1u << 11) | (1u << 12);
bool gYield;
uint32_t waitXfer(uint32_t dmaStat, uint32_t dmaClr) {
    uint32_t m = 0, d = 0;
    const unsigned limit = gYield ? 200 : 20000;
    for (unsigned i = 0; i < limit; ++i) {
        if (gYield) IOSleep(1);
        m |= rd(se, M_IRQ_STATUS);
        d |= rd(se, dmaStat);
        if ((m & ((1u << 1) | (1u << 2) | (1u << 3) | (1u << 5))) || ((m & 1u) && (d & 1u))) break;
        if (i == limit - 1) m |= 1u << 23;
        if (!gYield) IODelay(10);
    }
    wr(se, M_IRQ_CLEAR, 0xffffffff);
    wr(se, dmaClr, 0xffffffff);
    if ((m & kErrBits) || (d & (1u << 2))) {
        wr(se, DMA_TX_FSM_RST, 1); wr(se, DMA_RX_FSM_RST, 1); IODelay(100);
        wr(se, DMA_TX_CLR, 0xffffffff); wr(se, DMA_RX_CLR, 0xffffffff); wr(se, M_IRQ_CLEAR, 0xffffffff);
    }
    return (m & 0x00ffffff) | (d << 24);
}
bool good(uint32_t status) {return (status & 1u) && !(status & kErrBits);}

// A CS35L45 register read: the 4-byte address, a repeated start, 4 bytes back. False (and the status in *status) on any error.
bool ampRead(uint8_t addr, uint32_t reg, uint32_t *value, uint32_t *status) {
    for (unsigned i = 0; i < 4; ++i) dmaVirt[i] = uint8_t(reg >> (24 - 8 * i));
    cacheRange(dmaVirt, 4, false);
    wr(se, M_IRQ_CLEAR, 0xffffffff); wr(se, DMA_TX_CLR, 0xffffffff);
    wr(se, I2C_TX_LEN, 4);
    wr(se, M_CMD0, (1u << 27) | (uint32_t(addr) << 9) | (1u << 2));
    wr(se, DMA_TX_EN_SET, 7);
    wr(se, DMA_TX_PTR_L, uint32_t(dmaPhys)); wr(se, DMA_TX_PTR_H, uint32_t(dmaPhys >> 32));
    wr(se, DMA_TX_ATTR, 1); wr(se, DMA_TX_LEN, 4);
    *status = waitXfer(DMA_TX_STAT, DMA_TX_CLR);
    if (!good(*status)) return false;
    uint8_t *buf = dmaVirt + 2048;
    for (unsigned i = 0; i < 4; ++i) buf[i] = 0xee;
    cacheRange(buf, 4, true);
    wr(se, M_IRQ_CLEAR, 0xffffffff); wr(se, DMA_RX_CLR, 0xffffffff);
    wr(se, I2C_RX_LEN, 4);
    wr(se, M_CMD0, (2u << 27) | (uint32_t(addr) << 9));
    wr(se, DMA_RX_EN_SET, 7);
    wr(se, DMA_RX_PTR_L, uint32_t(dmaPhys + 2048)); wr(se, DMA_RX_PTR_H, uint32_t((dmaPhys + 2048) >> 32));
    wr(se, DMA_RX_ATTR, 0); wr(se, DMA_RX_LEN, 4);
    *status = waitXfer(DMA_RX_STAT, DMA_RX_CLR);
    cacheRange(buf, 4, true);
    *value = uint32_t(buf[0]) << 24 | uint32_t(buf[1]) << 16 | uint32_t(buf[2]) << 8 | buf[3];
    return good(*status);
}

// A register write: address and value, 8 bytes.
bool ampWrite(uint8_t addr, uint32_t reg, uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) {dmaVirt[i] = uint8_t(reg >> (24 - 8 * i)); dmaVirt[4 + i] = uint8_t(value >> (24 - 8 * i));}
    cacheRange(dmaVirt, 8, false);
    wr(se, M_IRQ_CLEAR, 0xffffffff); wr(se, DMA_TX_CLR, 0xffffffff);
    wr(se, I2C_TX_LEN, 8);
    wr(se, M_CMD0, (1u << 27) | (uint32_t(addr) << 9));
    wr(se, DMA_TX_EN_SET, 7);
    wr(se, DMA_TX_PTR_L, uint32_t(dmaPhys)); wr(se, DMA_TX_PTR_H, uint32_t(dmaPhys >> 32));
    wr(se, DMA_TX_ATTR, 1); wr(se, DMA_TX_LEN, 8);
    return good(waitXfer(DMA_TX_STAT, DMA_TX_CLR));
}

int busInit() {
    gcc = ml_io_map(kGcc, 0x80000);
    tlmm = ml_io_map(kTlmm + kSda * 0x1000u, 4 * 0x1000u);   // GPIO16..19
    vm_offset_t smmu = ml_io_map(kSmmu, 0xd0000);
    if (!gcc || !tlmm || !smmu) {LOG("amps: GCC, TLMM or SMMU not mapped"); return -1;}
    const uint32_t vote = rd(gcc, kVote), cbcr = rd(gcc, kCbcrS4);
    wr(gcc, kVote, vote | kVoteBits);   // shared votes: setting a bit never turns another master's clock off
    IODelay(200);
    const uint32_t cbcrOn = rd(gcc, kCbcrS4);
    LOG("amps: GCC vote %08x -> %08x, S4 branch %08x -> %08x", vote, rd(gcc, kVote), cbcr, cbcrOn);
    if (cbcrOn & 0x80000000u) {LOG("amps: wrapper 0 SE4 clock stays off"); return -2;}

    announce("QUP wrapper 0 SE4 (0x990000, the amplifiers' I2C engine)");
    se = ml_io_map(kSe4, 0x4000);
    if (!se) {LOG("amps: SE4 not mapped"); return -1;}
    const uint32_t fw = rd(se, FW_REV);
    gts8_audio_stats[2] = fw;
    LOG("amps: SE4 firmware %08x (protocol %u, 3 = I2C)", fw, (fw >> 8) & 0xff);
    if (((fw >> 8) & 0xff) != 3) return -3;

    IOBufferMemoryDescriptor *mem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryPhysicallyContiguous, 4096, 0xfffffff000ULL);
    if (!mem || mem->prepare() != kIOReturnSuccess) {LOG("amps: no DMA buffer"); return -4;}
    dmaVirt = static_cast<uint8_t *>(mem->getBytesNoCopy());
    dmaPhys = mem->getPhysicalSegment(0, nullptr);
    struct smmu_io io = {reinterpret_cast<void *>(smmu), smmuRd, smmuWr};
    struct smmu_plan plan = smmu_plan_bypass(&io, kQupSid, dmaPhys, 4096);
    const char *e = smmu_configure_bypass(&io, &plan, kQupSid);
    gts8_audio_stats[3] = (plan.slot & 0xff) | ((plan.bank & 0xff) << 8) | (plan.reuse ? 0x10000u : 0) | (e ? 0x80000000u : 0);
    LOG("amps: SMMU stream %x slot %u bank %u %s: %s", kQupSid, plan.slot, plan.bank, plan.reuse ? "(already mapped)" : "", e ? e : "ok");
    if (e) {dmaVirt = nullptr; return -5;}

    // The serial clock: with DFS (CMD_DFSR bit 0) the engine picks a level, so take the XO one; otherwise the RCG straight at XO.
    unsigned level = 0;
    if (rd(gcc, kRcgS4 + 0x14) & 1u) {
        level = 8;
        for (unsigned i = 0; i < 8 && level == 8; ++i) {
            const uint32_t cfg = rd(gcc, kRcgS4 + 0x1c + 4 * i);
            if (((cfg >> 8) & 7u) == 0 && (cfg & 31u) <= 1) level = i;
        }
        if (level == 8) {LOG("amps: no XO level in the SE4 DFS table"); return -6;}
    } else {
        wr(gcc, kRcgS4 + 4, rd(gcc, kRcgS4 + 4) & ~0x371fu);   // CFG: source XO, no divider, no M/N
        wr(gcc, kRcgS4, rd(gcc, kRcgS4) | 1u);                  // UPDATE
        for (unsigned i = 0; i < 10 && (rd(gcc, kRcgS4) & 1u); ++i) IODelay(1);
    }
    gts8_audio_stats[4] = level;

    // Pins (qupv3_se4_i2c_active): GPIO16/17 function 1 (qup4), 2 mA, pull-up.
    LOG("amps: GPIO16 %08x GPIO17 %08x -> qup4", rd(tlmm, 0), rd(tlmm, 0x1000));
    wr(tlmm, 0x0000, 1u << 2 | 3u);
    wr(tlmm, 0x1000, 1u << 2 | 3u);
    IODelay(50);

    // geni_se_init + DMA mode, 8-bit packing; SCL 100 kHz from 19.2 MHz (div 7, t_high 10, t_low 12, cycle 26). The vendor runs this
    // bus at 1 MHz; 100 kHz is the slow, safe rate for a first look.
    wr(se, 0xe18, 0);                                   // SE_GSI_EVENT_EN
    wr(se, M_IRQ_CLEAR, 0xffffffff); wr(se, S_IRQ_CLEAR, 0xffffffff);
    wr(se, DMA_TX_CLR, 0xffffffff); wr(se, DMA_RX_CLR, 0xffffffff);
    wr(se, 0x28, rd(se, 0x28) | 0x7f);                 // SE_GENI_CGC_CTRL
    wr(se, 0x24, 0x7f);                                 // GENI_OUTPUT_CTRL
    wr(se, 0x20, 1);                                    // GENI_FORCE_DEFAULT_REG
    wr(se, DMA_GENERAL_CFG, rd(se, DMA_GENERAL_CFG) | 0xf);
    wr(se, SE_IRQ_EN, 0xf);
    wr(se, M_IRQ_EN, (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 5) | (1u << 10) | (1u << 11) | (1u << 12));
    wr(se, TX_PACK0, 0x0007F8FE); wr(se, TX_PACK1, 0x000FFEFE);
    wr(se, RX_PACK0, 0x0007F8FE); wr(se, RX_PACK1, 0x000FFEFE); wr(se, BYTE_GRAN, 0);
    wr(se, DMA_MODE, 1);
    wr(se, CLK_SEL, level); wr(se, M_CLK_CFG, (7u << 4) | 1); wr(se, SCL_CNT, (10u << 20) | (12u << 10) | 26u);
    LOG("amps: SE4 ready, DFS level %u, 100 kHz", level);
    return 0;
}

void ampsProbe() {
    gts8_audio_stats[0] = 1;
    const int b = busInit();
    if (b) {gts8_audio_stats[0] = uint32_t(-10 + b); LOG("amps: bus not ready (%d), amplifiers not read", b); return;}
    gts8_audio_stats[0] = 2;

    // The shared reset, GPIO18 (CTL: function 5:2, OE 9; IO: bit 0 in, bit 1 out). Released (driven high) only if it is held low.
    const uint32_t ctl = rd(tlmm, (kReset - kSda) * 0x1000u), io = rd(tlmm, (kReset - kSda) * 0x1000u + 4);
    const uint32_t irqCtl = rd(tlmm, (kIrq - kSda) * 0x1000u), irqIo = rd(tlmm, (kIrq - kSda) * 0x1000u + 4);
    gts8_audio_stats[5] = (ctl & 0xffff) | (io & 0xffff) << 16;
    const bool released = !(ctl & 0x3cu) && (ctl & (1u << 9)) && (io & 2u);
    const bool inputHigh = !(ctl & (1u << 9)) && (io & 1u);
    LOG("amps: reset GPIO18 ctl %08x io %08x (%s), irq GPIO19 ctl %08x io %08x", ctl, io,
        released ? "released" : inputHigh ? "input, high" : "held or floating", irqCtl, irqIo);
    bool changed = false;
    if (!released) {
        LOG("amps: releasing the amplifier reset (GPIO18 high) for the reads; the amplifiers come up in standby, outputs off");
        wr(tlmm, (kReset - kSda) * 0x1000u + 4, 2u);        // out high first, then the output enable: no low glitch
        wr(tlmm, (kReset - kSda) * 0x1000u, 1u << 9);       // function gpio, OE, 2 mA, no pull (cs35l45_gpio_default)
        changed = true;
        IOSleep(10);                                         // OTP boot takes about 2 ms (cs35l45_initialize polls 5 ms)
    }

    uint32_t answered = 0;
    for (unsigned n = 0; n < 4; ++n) {
        const uint8_t addr = uint8_t(0x30 + n);
        uint32_t eint = 0, devid = 0, revid = 0, otpid = 0, st = 0;
        bool ok = ampRead(addr, kEint4, &eint, &st);
        if (ok) ok = ampRead(addr, kDevid, &devid, &st);
        if (ok) ok = ampRead(addr, kRevid, &revid, &st);
        if (ok) ok = ampRead(addr, kOtpid, &otpid, &st);
        if (!ok) {
            LOG("amp %s @%02x: no answer (status %08x)", kAmpName[n], addr, st);
            continue;
        }
        answered |= 1u << n;
        gts8_audio_stats[8 + n] = devid;
        gts8_audio_stats[12 + n] = (revid & 0xff) | (otpid & 0xff) << 8 | (eint & 0xffff) << 16;
        const bool known = devid == 0x35a450 || devid == 0x35a460;
        LOG("amp %s @%02x: DEVID %06x (%s) REVID %02x OTPID %02x EINT_4 %08x (OTP boot %s)", kAmpName[n], addr, devid,
            known ? "CS35L45" : "unexpected", revid & 0xff, otpid & 0xff, eint, (eint & kOtpBootDone) ? "done" : "not done");
    }
    gts8_audio_stats[1] = answered;

    if (changed && !(gBits & 8)) {
        wr(tlmm, (kReset - kSda) * 0x1000u + 4, io & 2u);
        wr(tlmm, (kReset - kSda) * 0x1000u, ctl);
        LOG("amps: reset GPIO18 put back (ctl %08x io %08x)", ctl, io & 2u);
    }
    gts8_audio_stats[0] = 3;
    LOG("amps: %u of 4 CS35L45 answered (mask %x)", __builtin_popcount(answered), answered);
}

// ---- LPASS (opt-in): is the audio subsystem's register space reachable with the DSP off? ----
void lpassProbe() {
    announce("LPASS LPI pin controller 0x3440000 (expected to stall with the DSP off)");
    vm_offset_t lpi = ml_io_map(kLpi, 0x1000);
    if (!lpi) {LOG("lpass: not mapped"); return;}
    const uint32_t v = rd(lpi, 0);
    gts8_audio_stats[7] = v;
    LOG("lpass: LPI GPIO0 config %08x: the LPASS core answered with the DSP off", v);
}

void audioThread(void *, wait_result_t) {
    // After the root mount (at most 120 s) and 30 s more, when the boot's own first accesses are over and the log thread runs.
    for (unsigned i = 0; i < 1200 && !rootvnode; ++i) IOSleep(100);
    IOSleep(30000);
    LOG("start (gts8-aud=%u: 1 amplifier IDs, 2 ADSP state, 4 LPASS read, 8 keep reset released, 16 ADSP boot + GLINK, 32 TDM graph, 64 silent PCM, 128 speaker test, 256 speaker output)", gBits);
    if (gBits & 2) adspSurvey();
    if (gBits & 1) ampsProbe();
    if (gBits & 4) lpassProbe();
    if (gBits & 16) gts8_adsp_start();   // its own thread; its lines are gts8-audio: adsp:
    if (gBits & 256) {
        if ((gBits & (1 | 8 | 16)) != (1 | 16) || gts8_audio_stats[1] != 0xf)
            LOG("out: bit 256 needs bits 1 and 16, refuses 8, and needs all four amplifiers to have answered (%x): nothing is started", gts8_audio_stats[1]);
        else gts8_graph_start(true, false, true);
    } else if ((gBits & 128) && ((gBits & (1 | 8 | 16 | 32 | 64)) != (1 | 16 | 32 | 64) || gts8_audio_stats[1] != 0xf)) {
        LOG("tone: bit 128 needs bits 1, 16, 32 and 64, refuses 8, and needs all four amplifiers to have answered (%x): nothing is started", gts8_audio_stats[1]);
    } else if ((gBits & 32) && (gBits & 16) && !(gBits & 8)) gts8_graph_start(gBits & 64, gBits & 128, false);
    else if (gBits & (32 | 64)) LOG("graph: bit 32 needs bit 16, bit 64 needs both, and bit 8 is refused (the amplifiers must stay in reset): not started");
    LOG("done; amplifiers %x, ADSP %x", gts8_audio_stats[1], gts8_audio_stats[6]);
    thread_terminate(current_thread());
}
}  // namespace

// For the speaker test (Gts8AmpTone.cpp), after the ID probe is over.
extern "C" int gts8_amp_read(uint8_t address, uint32_t reg, uint32_t *value) {
    uint32_t status = 0;
    return dmaVirt && se && ampRead(address, reg, value, &status) ? 0 : -1;
}
extern "C" int gts8_amp_write(uint8_t address, uint32_t reg, uint32_t value) {return dmaVirt && se && ampWrite(address, reg, value) ? 0 : -1;}

extern "C" void gts8_amp_bus_yield(int yield) {gYield = yield != 0;}
extern "C" int gts8_amp_bus_fast(void) {
    if (!dmaVirt || !se) return -1;
    wr(se, M_CLK_CFG, (2u << 4) | 1); wr(se, SCL_CNT, (5u << 20) | (11u << 10) | 22u);   // i2c-qcom-geni.c, 19.2 MHz; as Gts8TouchProbe.cpp
    return 0;
}

// The late display probe (LegacyDisplayProbe27.cpp) calls this; the work runs on its own thread.
extern "C" void gts8_audio_start(void) {
    static bool started;
    if (started) return;
    started = true;
    unsigned bits = 3;
    PE_parse_boot_argn("gts8-aud", &bits, sizeof(bits));
    gBits = bits;
    if (!bits) {LOG("off (gts8-aud=0)"); return;}
    thread_t thread = THREAD_NULL;
    if (kernel_thread_start(audioThread, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
    else LOG("no thread");
}
