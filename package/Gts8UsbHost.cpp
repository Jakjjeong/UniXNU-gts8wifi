// SPDX-License-Identifier: BSD-2-Clause-Patent
// Galaxy Tab S8 (SM-X700, SM8450) USB-C port as a USB host under macOS 27.3 (gts8-usb=1).
//
// Apple's xHCI driver runs unchanged: Gts8UsbXhci is a subclass of the collection's AppleUSBXHCI (usb-xhci-26C5035r.json, the
// reviewed fixture of UniXNU-sheng) that only supplies what a PCI xHCI's provider supplies: the register window, the interrupt and
// 64-bit register access as two 32-bit ones. The host class, the nub and the role-free start follow UniXNU/QcomDwc3 (QcomDwc3.cpp,
// d4e96f3), trimmed to the host role. Everything below the xHCI registers is this board's:
//
//  - The port's power is not the PM8350B's and not the ADSP's: on this tablet Samsung routes VBUS, CC and the D+/D- switch through a
//    MAX77705 (vendor DT: i2c@994000 max77705@66, "max77705-otg", charger,main_charger = "max77705-charger"; the pmic_glink UCSI node
//    is present but the Type-C port manager is the MAX77705's firmware). It sits on QUPv3 wrapper 0 SE5 (0x994000, GPIO206/207
//    function qup5, apps SMMU stream 0x5a3). Its addresses: 0x66 top, 0x69 charger, 0x25 USB-C. When the firmware reports a sink on
//    the cable (CC_STATUS0 0x0A bits 2:0 = 2, cc_SOURCE) the charger's boost drives VBUS: CHG_CNFG_02 0xB9 bits 7:6 OTG_ILIM = 900 mA
//    and CHG_CNFG_00 0xB7 mode | 0x0A (OTG and boost, Samsung's max77705_set_otg: 0 -> 0xA, 4 -> 0xE, 5 -> 0xF), and the switch takes
//    D+/D- to the AP (opcode CONTROL1_W 0x06 = COM_USB 0x09). Never while CHGIN already has a valid input (DETAILS_00 bits 6:5 = 3);
//    off again when the sink leaves. While the boost is on the charger's watchdog is kicked (CNFG_06 WDTCLR = 1) if WDTEN is set, so
//    the charger does not fall back to its defaults (Samsung kicks it at every health poll; S-Boot leaves it on).
//  - The controller: DWC3 at 0xa600000 (SPI 133), QSCRATCH 0xa6f8800, GDSC usb30_prim 0x49004, master 133.33 MHz (the vendor's
//    disconnected rate; the nominal is 200 MHz) and mock UTMI 19.2 MHz (gcc-sm8450.c), apps SMMU stream 0 (iommus = <&apps_smmu 0 0>).
//  - USB 2 only: the SNPS femto v2 HS PHY at 0x88e3000 (phy-qcom-snps-femto-v2.c, with the vendor DT's host tuning
//    qcom,param-host-override-seq), the UTMI clock in place of the PIPE clock (dwc3_qcom_select_utmi_clk). The QMP USB3/DP PHY is not
//    started, so a USB 3 hub or SSD runs at 480 Mbps.
//  - Rails (vendor DT): HS PHY vdd pm8350 L5 (ldob5, 0.88 V), vdda18 pm8350c L1 (ldoc1, 1.8 V), vdda33 pm8350 L2 (ldob2, 3.072 V).
//    Read over SPMI; only a rail read off is voted on through the apps RSC (DRV2, active TCS 2, cmd-db at 0x80860000).
//  - Coherence: Apple's xHCI driver does no cache maintenance. Stream 0 gets its own stage 1 context with an identity map of DRAM in
//    write-back inner shareable 1 GiB blocks (as QcomDwc3's smmuIdentity), so its DMA snoops the caches (vendor DT: dma-coherent).
#include "OriginalUsbXhciABI.h"
#include "SmmuBypass.h"
#include "QcomRpmh.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <IOKit/pwr_mgt/IOPowerConnection.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSCollectionIterator.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/OSKextLib.h>
#include <pexpert/pexpert.h>
#include <kern/thread.h>
#include <sys/proc.h>
#include <kern/clock.h>
#include <mach/mach_time.h>

extern "C" {
vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
vm_offset_t phystokv(uint64_t pa);          // osfmk/arm/pmap/pmap.h: the physical aperture of managed RAM
int pmap_valid_address(uint64_t pa);
boolean_t ml_set_interrupts_enabled(boolean_t enable);
int armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *) __attribute__((weak_import));
int armcpu_spi_mask(uint32_t, bool) __attribute__((weak_import));
extern kmod_info_t g_kernel_kmod_info;
extern struct vnode *rootvnode;
extern volatile uint32_t gts8_input_done;   // LegacyDisplayProbe27.cpp: the touch start (apps SMMU stream table) is done
void gts8_usb_static_init(void) __asm__("__GLOBAL__sub_I_Gts8UsbHost.cpp");
// The 10 s line of LegacyDisplayProbe27.cpp (gts8-usb:). [0] stage (negative: the step that failed), [1] GSNPSID, [2] rails on
// (bit 0 L2B, 1 L5B, 2 L1C) | voted << 8 | read failures << 16, [3] GDSC, [4] SMMU slot | bank << 16, [5] EUD enable, [6] HS PHY
// UTMI_CTRL5 | COMMON0 << 8 | CTRL2 << 16, [7] xHCI start (1 ok, 2 failed) | AppleUSBXHCI load result << 16, [8] interrupts,
// [9] USBCMD, [10] USBSTS, [11] PORTSC 1 (USB 2), [12] PORTSC 2 (USB 3), [13] IOUSBHostDevice count, [14] last vid << 16 | pid,
// [15] host power state, [16] I2C: 1 up, negative the step that failed, [17] CC_STATUS0, [18] BC_STATUS, [19] CHG_CNFG_00,
// [20] CHG_DETAILS_00, [21] CHG_DETAILS_02, [22] VBUS boost on, [23] boost on count, [24] I2C errors, [25] CONTROL1 written (0x100 |
// value), [26] watchdog kicks, [27] MAX77705 PMICID1 | PMICREV << 8, [28] HCSPARAMS1, [29] GCTL, [30] GUSB2PHYCFG, [31] the SMMU
// context's FSR, [32] boost refused (CHGIN valid) count, [33] the QUP stream's SMMU state, [34] CHG_CNFG_02, [35] CHG_CNFG_06,
// [36] CC_STATUS1 | USBC_STATUS2 (SYSMsg) << 8 | PD_STATUS1 << 16, [37] the port firmware's CCCTRL1 | CCCTRL2 << 8 | CCCTRL3 << 16 |
// CTRLREG3 << 24 (opcode reads, 0xff unknown), [38] CC configuration writes (DRP and detection on, force-error and lock-error off),
// [39] UIC_INT | CC_INT << 8 | PD_INT << 16 | VDM_INT << 24 last seen non-zero (read clears them), [40] UIC_FW_REV | HW_REV << 8,
// [44] seconds the boost has been on, [45] VBADC | DETAILS_02 << 8 | OTG_ILIM code << 16 with the boost on, [46] IMAN,
// [47] ERDP low (bit 3 EHB), [50] coherence shim ring changes cleaned, [51] doorbells rung by it, [52] data buffers cleaned, [53] rings tracked, [54] nub sources registered | enabled << 8 | ever enabled << 16, [55] interrupter kicks by the
// 1 ms watch, [56] kicks that found no handler for the interrupter,
// [57] BOT drivers | UAS drivers << 8 | AppleUSBHub instances << 16 | IOMedia << 24, [58] VBYP mV with the boost on, [59] power-tree moves, [60] objects the power-tree pass left, [48] event ring stale reads (cached TRB differed from memory), [49] GSBUSCFG0, [41] AttachSrcErr interrupts seen, [42] firmware auto VBUS (3 switched off at start, 4 write failed), [43] cc_SOURCE reads.
volatile uint32_t gts8_usb_stats[61];
}

namespace {
constexpr uint64_t kGcc = 0x00100000, kTlmm = 0x0f100000, kCore = 0x0a600000, kGlobals = kCore + 0xc000, kQscratch = 0x0a6f8800,
    kHsPhy = 0x088e3000, kEud = 0x088e2000, kSmmu = 0x15000000, kSpmiCore = 0x0c400000, kSpmiObs = 0x0c440000,
    kRsc = 0x17a20000, kCmdDb = 0x80860000, kQupSe = 0x00994000;
constexpr uint32_t kCmdDbSize = 0x20000, kIrq = 133 + 32, kSid = 0x0, kQupSid = 0x5a3, kTcs = 2;
#define LOG(fmt, ...) printf("gts8-usb: " fmt "\n", ##__VA_ARGS__)
void stage(int value) {gts8_usb_stats[0] = (uint32_t)value;}
void barrier() {__asm__ volatile("dsb sy" ::: "memory");}
inline uint32_t rd(vm_offset_t base, uint32_t off) {return *reinterpret_cast<volatile uint32_t *>(base + off);}
inline void wr(vm_offset_t base, uint32_t off, uint32_t value) {*reinterpret_cast<volatile uint32_t *>(base + off) = value; barrier();}
inline void setClr(vm_offset_t base, uint32_t off, uint32_t set, uint32_t clear) {wr(base, off, (rd(base, off) & ~clear) | set);}
bool waitBits(vm_offset_t base, uint32_t off, uint32_t mask, uint32_t value, unsigned ms) {
    for (unsigned i = 0; i < ms * 10; ++i) {
        if ((rd(base, off) & mask) == value) return true;
        IODelay(100);
    }
    return (rd(base, off) & mask) == value;
}
vm_offset_t gcc, tlmm, globals, xhciRegs, scratch, hsphy, smmu;

// ---- PMIC rails over SPMI (arbiter v7, EE 0 observer channels; Gts8BluetoothProbe.cpp's reader) ----
vm_offset_t spmiCore, spmiObs;
int spmiApid(uint8_t sid, uint8_t periph) {
    const uint32_t count = rd(spmiCore, 4) & 0x7ff;
    for (uint32_t apid = 0; apid < count && 0x2000 + 4 * apid < 0x3000; ++apid)
        if (((rd(spmiCore, 0x2000 + 4 * apid) >> 8) & 0xfff) == ((uint32_t(sid) << 8) | periph)) return int(apid);
    return -1;
}
int spmiRead(int apid, uint8_t reg) {
    if (apid < 0 || 0x20u * unsigned(apid) >= 0x8000u) return -1;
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
struct Rail {const char *name, *rpmh; uint8_t sid; uint16_t base; uint32_t mv;};
const Rail kRails[] = {
    {"pm8350 l2 (vdda33)", "ldob2", 1, 0x4100, 3072},
    {"pm8350 l5 (vdd)", "ldob5", 1, 0x4400, 880},
    {"pm8350c l1 (vdda18)", "ldoc1", 2, 0x4000, 1800},
};
// Active votes on the apps RSC (QcomDwc3's powerRails): mode HPM, the DT voltage, enable.
bool rpmhVote(unsigned mask) {
    uint8_t *db = static_cast<uint8_t *>(IOMallocData(kCmdDbSize));
    vm_offset_t dbw = ml_io_map(kCmdDb, kCmdDbSize), rsc = ml_io_map(kRsc, 0x10000);
    bool ok = db && dbw && rsc;
    if (ok) {
        for (uint32_t i = 0; i < kCmdDbSize; i += 4) {const uint32_t w = rd(dbw, i); memcpy(db + i, &w, 4);}
        const QcomRscLayout layout = qcom_rsc_layout(rd(rsc, 0));
        auto send = [&](uint32_t address, uint32_t value) {
            QcomRpmhWrite writes[16];
            const unsigned n = qcom_rpmh_active_request(&layout, kTcs, &address, &value, 1, writes, 16);
            for (unsigned i = 0; i < n; ++i) wr(rsc, 0xd00 + writes[i].offset, writes[i].value);
            IOSleep(2);
            const unsigned m = qcom_rpmh_finish(&layout, kTcs, writes, 16);
            for (unsigned i = 0; i < m; ++i) wr(rsc, 0xd00 + writes[i].offset, writes[i].value);
        };
        for (unsigned i = 0; i < sizeof kRails / sizeof kRails[0]; ++i) {
            if (!(mask & (1u << i))) continue;
            QcomRpmhResource res;
            const int found = qcom_cmd_db_find(db, kCmdDbSize, kRails[i].rpmh, &res);
            if (found) {LOG("rails: %s not in the command DB (%d)", kRails[i].rpmh, found); ok = false; continue;}
            send(res.address + 8, 7);
            send(res.address, kRails[i].mv);
            send(res.address + 4, 1);
            gts8_usb_stats[2] = gts8_usb_stats[2] | (1u << (8 + i));
            LOG("rails: voted %s %u mV at %05x", kRails[i].rpmh, kRails[i].mv, res.address);
        }
    }
    if (db) IOFreeData(db, kCmdDbSize);
    return ok;
}
bool powerRails() {
    spmiCore = ml_io_map(kSpmiCore, 0x3000);
    spmiObs = ml_io_map(kSpmiObs, 0x8000);
    if (!spmiCore || !spmiObs || rd(spmiCore, 0) < 0x70000000u) {LOG("rails: SPMI arbiter not v7, not read"); return false;}
    unsigned off = 0;
    for (unsigned i = 0; i < sizeof kRails / sizeof kRails[0]; ++i) {
        const Rail &r = kRails[i];
        const int apid = spmiApid(r.sid, uint8_t(r.base >> 8));
        const int status = spmiRead(apid, 0x08), en = spmiRead(apid, 0x46), lsb = spmiRead(apid, 0x40), msb = spmiRead(apid, 0x41);
        if (status < 0 || en < 0) {gts8_usb_stats[2] = gts8_usb_stats[2] + (1u << 16); off |= 1u << i; LOG("rails: %s not readable (apid %d)", r.name, apid); continue;}
        const bool on = (en & 0x80) || (status & 0x80);
        if (on) gts8_usb_stats[2] = gts8_usb_stats[2] | (1u << i); else off |= 1u << i;
        LOG("rails: %s status %02x en %02x %u mV: %s", r.name, status, en, unsigned(lsb & 0xff) | unsigned(msb & 0xff) << 8, on ? "on" : "OFF");
    }
    if (!off) return true;
    const bool voted = rpmhVote(off);
    IOSleep(5);
    return voted;
}

// ---- GCC (gcc-sm8450.c) ----
bool gdscOn(uint32_t offset) {
    setClr(gcc, offset, 1u << 11, 1u);   // RETAIN_FF_ENABLE on, SW_COLLAPSE off
    const bool ok = waitBits(gcc, offset, 0x80000000u, 0x80000000u, 100);
    gts8_usb_stats[3] = rd(gcc, offset);
    return ok;
}
bool branch(uint32_t offset, bool voted) {
    setClr(gcc, offset, 1u, 0);
    return waitBits(gcc, offset, 0x80000000u, 0, 10) || voted;
}
// An RCG's CFG (cmd + 4): divider 4:0, source 10:8, M/N mode 13:12; then UPDATE (cmd bit 0).
bool rcg(uint32_t cmd, uint32_t cfg) {
    setClr(gcc, cmd + 4, cfg, 0x371fu);
    setClr(gcc, cmd, 1u, 0);
    return waitBits(gcc, cmd, 1u, 0, 10);
}
bool clocksAndResets() {
    // dwc3_qcom_probe: the core reset (GCC_USB30_PRIM_BCR 0x49000) pulsed.
    setClr(gcc, 0x49000, 1u, 0); IODelay(20); setClr(gcc, 0x49000, 0, 1u);
    // Master 133.33 MHz (GPLL0 main, source 1, half divider 8 = 4.5), mock UTMI 19.2 MHz (XO).
    const bool master = rcg(0x49028, 1u << 8 | 8u), utmi = rcg(0x49040, 0);
    // cfg_noc and aggre axi (voted), master, mock UTMI, sleep, the USB3_0 reference clock (dwc3 "xo").
    const bool b = branch(0x49084, true) && branch(0x49088, true) && branch(0x49018, false) && branch(0x49024, false) &&
                   branch(0x49020, false) && branch(0x9c010, false);
    LOG("clocks: master rcg %s utmi rcg %s branches %s (master %08x utmi %08x sleep %08x clkref %08x)", master ? "ok" : "stuck",
        utmi ? "ok" : "stuck", b ? "on" : "OFF", rd(gcc, 0x49018), rd(gcc, 0x49024), rd(gcc, 0x49020), rd(gcc, 0x9c010));
    return b;
}
// SNPS femto v2 (phy-qcom-snps-femto-v2.c qcom_snps_hsphy_init), GCC_QUSB2PHY_PRIM_BCR 0x22000 as its reset; the vendor DT's host
// tuning (qcom,param-host-override-seq: X0 0xe7, X1 0x0b, X2 0x2f, X3 0x03) in place of the mainline tuning parameters.
void hsPhyInit() {
    setClr(gcc, 0x22000, 1u, 0); IODelay(150); setClr(gcc, 0x22000, 0, 1u); IODelay(50);
    setClr(hsphy, 0x94, 1u << 1, 0);          // CFG0: UTMI_PHY_CMN_CTRL_OVERRIDE_EN
    setClr(hsphy, 0x50, 1u << 1, 0);          // UTMI_CTRL5: POR
    setClr(hsphy, 0x54, 0, 7u << 4);          // COMMON0: FSEL 0
    setClr(hsphy, 0x58, 1u << 5, 0);          // COMMON1: PLLBTUNE
    setClr(hsphy, 0xa0, 2u, 3u);              // REFCLK_CTRL: REFCLK_SEL default
    setClr(hsphy, 0x58, 1u << 4, 0);          // COMMON1: VBUSVLDEXTSEL0
    setClr(hsphy, 0x60, 1u, 0);               // CTRL1: VBUSVLDEXT0
    wr(hsphy, 0x6c, 0xe7); wr(hsphy, 0x70, 0x0b); wr(hsphy, 0x74, 0x2f); wr(hsphy, 0x78, 0x03);
    setClr(hsphy, 0x5c, 1u, 0);               // COMMON2: VREGBYPASS
    setClr(hsphy, 0x64, 3u << 2, 0);          // CTRL2: USB2_SUSPEND_N_SEL | USB2_SUSPEND_N
    setClr(hsphy, 0x3c, 1u, 0);               // UTMI_CTRL0: SLEEPM
    setClr(hsphy, 0x54, 0, 1u << 2);          // COMMON0: SIDDQ off
    setClr(hsphy, 0x50, 0, 1u << 1);          // UTMI_CTRL5: POR off
    setClr(hsphy, 0x64, 0, 1u << 3);          // CTRL2: USB2_SUSPEND_N_SEL off
    setClr(hsphy, 0x94, 0, 1u << 1);          // CFG0: override off
    gts8_usb_stats[6] = (rd(hsphy, 0x50) & 0xff) | (rd(hsphy, 0x54) & 0xff) << 8 | (rd(hsphy, 0x64) & 0xff) << 16;
}
// dwc3_qcom_select_utmi_clk (no PIPE clock: the QMP PHY does not run) and no VBUS override (dwc3-qcom: only a peripheral has one).
void glueHost() {
    setClr(scratch, 0x08, 1u << 8, 0); IOSleep(1);
    setClr(scratch, 0x08, 1u | 1u << 3, 0); IOSleep(1);
    setClr(scratch, 0x08, 0, 1u << 8);
    setClr(scratch, 0x10, 0, 1u << 20 | 1u << 28);
    setClr(scratch, 0x30, 0, 1u << 24);
}
// The core: a soft reset with both PHY interfaces in reset, then the host port capability (__dwc3_set_mode), the PHY suspend quirks of
// the vendor DT (snps,dis_u2_susphy_quirk, dis_u3_susphy_quirk, dis_enblslpm) and its snps,disable-clk-gating.
void coreHost() {
    setClr(globals, 0x110, 1u << 11, 0);                 // GCTL.CORESOFTRESET
    setClr(globals, 0x200, 1u << 31, 0);                 // GUSB2PHYCFG.PHYSOFTRST
    setClr(globals, 0x2c0, 1u << 31, 0);                 // GUSB3PIPECTL.PHYSOFTRST
    IOSleep(100);
    setClr(globals, 0x200, 0, 1u << 31);
    setClr(globals, 0x2c0, 0, 1u << 31);
    IOSleep(10);
    setClr(globals, 0x110, 0, 1u << 11);
    setClr(globals, 0x110, 1u << 12 | 1u, 3u << 12);     // PRTCAPDIR host, DSBLCLKGTNG
    setClr(globals, 0x200, 0, 1u << 6 | 1u << 8);        // SUSPHY, ENBLSLPM off
    setClr(globals, 0x2c0, 0, 1u << 17);                 // SUSPHY off
    // GUCTL.HSTINAUTORETRY (bit 14, host IN auto retry): the core retries a failed IN itself without counting it against the
    // endpoint's error count. v88 found it already set by the hardware. v91: every GET_DESCRIPTOR stays in progress until Apple's
    // 5 s timeout stops it (code 27, attempts ~8 s apart): with auto retry a data stage that keeps failing on the bus never ends.
    // Off by default now, so a failing IN ends in a transfer event with its completion code (4 transaction error, 6 stall, ...);
    // gts8-usb-autoretry=1 keeps it on. gts8-usb-toutcal=<0-7> sets GUSB2PHYCFG TOUTCAL (bits 2:0, the HS/FS inter-packet timeout
    // calibration in PHY clocks), which Linux leaves at the reset value.
    const uint32_t guctl = rd(globals, 0x12c);
    unsigned autoretry = 0, toutcal = 0xff;
    PE_parse_boot_argn("gts8-usb-autoretry", &autoretry, sizeof autoretry);
    setClr(globals, 0x12c, autoretry ? 1u << 14 : 0, autoretry ? 0 : 1u << 14);
    if (PE_parse_boot_argn("gts8-usb-toutcal", &toutcal, sizeof toutcal) && toutcal <= 7) setClr(globals, 0x200, toutcal, 7u);
    LOG("core: GUCTL %08x -> %08x (HSTINAUTORETRY bit 14), GUCTL1 %08x, GUCTL2 %08x, GFLADJ %08x, GUSB2PHYCFG %08x, GUSB3PIPECTL %08x", guctl,
        rd(globals, 0x12c), rd(globals, 0x11c), rd(globals, 0x608), rd(globals, 0x630), rd(globals, 0x200), rd(globals, 0x2c0));
    gts8_usb_stats[29] = rd(globals, 0x110); gts8_usb_stats[30] = rd(globals, 0x200);
}

// ---- Stream 0: a stage 1 identity context with write-back attributes (QcomDwc3.cpp smmuIdentity) ----
IOBufferMemoryDescriptor *gSmmuTable;
unsigned gSmmuBank = 0xffffffffu, gSmmuPages;
bool smmuIdentity() {
    const uint32_t idr0 = rd(smmu, 0x20), idr1 = rd(smmu, 0x24);
    unsigned groups = idr0 & 255;
    if (groups > 128) groups = 128;
    const unsigned banks = idr1 & 255, pages = 1u << (((idr1 >> 28) & 7) + 1);
    if ((idr1 >> 31) || !groups || banks < 2 || banks > 128 || pages > 128 || (pages + banks) * 4096u > 0xd0000u) {LOG("smmu: geometry %08x %08x", idr0, idr1); return false;}
    uint64_t used[2] = {};
    unsigned slot = 0xffffffffu;
    for (unsigned i = 0; i < groups; ++i) {
        const uint32_t smr = rd(smmu, 0x800 + 4 * i);
        if (!(smr & 0x80000000u)) {if (slot == 0xffffffffu) slot = i; continue;}
        const uint32_t s2cr = rd(smmu, 0xc00 + 4 * i);
        if (((smr ^ kSid) & 0xffff & ~((smr >> 16) & 0x7fff)) == 0) {LOG("smmu: stream %x already mapped: SMR %08x S2CR %08x", kSid, smr, s2cr); return false;}
        if (((s2cr >> 16) & 3) == 0) used[(s2cr & 127) / 64] |= 1ull << ((s2cr & 127) % 64);
    }
    if (slot == 0xffffffffu) {LOG("smmu: no free stream match"); return false;}
    // The last bank is the shared bypass bank (SmmuBypass.h). Take the highest bank no stream uses and no firmware left enabled.
    unsigned bank = 0xffffffffu;
    for (unsigned b = banks - 1; b-- > 0;) {
        if ((used[b / 64] >> (b % 64)) & 1) continue;
        if (rd(smmu, (pages + b) * 4096u) & 1u) continue;
        bank = b;
        break;
    }
    if (bank == 0xffffffffu) {LOG("smmu: no free context bank"); return false;}
    gSmmuTable = IOBufferMemoryDescriptor::withOptions((IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryPhysicallyContiguous, 4096, 4096);
    if (!gSmmuTable || gSmmuTable->prepare() != kIOReturnSuccess) return false;
    uint64_t *table = static_cast<uint64_t *>(gSmmuTable->getBytesNoCopy());
    bzero(table, 4096);
    // T0SZ 28: 64 GiB, the walk starts at level 1. Blocks: AF, inner shareable, AP read/write, attribute 0. DRAM starts at 2 GiB.
    for (uint64_t i = 2; i < 64; ++i) table[i] = i << 30 | 1ull << 10 | 3ull << 8 | 1ull << 6 | 1ull;
    for (uintptr_t at = reinterpret_cast<uintptr_t>(table); at < reinterpret_cast<uintptr_t>(table) + 4096; at += 64) __asm__ volatile("dc cvac, %0" :: "r"(at) : "memory");
    barrier();
    const uint64_t tablePa = gSmmuTable->getPhysicalSegment(0, nullptr, 0);
    const vm_offset_t cb = smmu + (pages + bank) * 4096u;
    wr(smmu, 0x1800 + 4 * bank, 1);                                   // CBA2R: AArch64
    wr(smmu, 0x1000 + 4 * bank, 1u << 16 | 0xfu << 12 | 3u << 8);     // CBAR: stage 1 with stage 2 bypass
    wr(cb, 0x10, 2u | 7u << 15);                                      // TCR2: 40-bit output
    wr(cb, 0x30, 28u | 1u << 8 | 1u << 10 | 3u << 12 | 1u << 23);     // TCR: walks cacheable inner shareable, 4 KiB, no TTBR1
    wr(cb, 0x20, (uint32_t)tablePa); wr(cb, 0x24, (uint32_t)(tablePa >> 32));
    wr(cb, 0x28, 0); wr(cb, 0x2c, 0);
    wr(cb, 0x38, 0xff); wr(cb, 0x3c, 0);                              // MAIR: attribute 0 Normal write-back
    wr(cb, 0x610, 0); wr(cb, 0x7f0, 0);                               // TLBIASID, TLBSYNC
    for (unsigned i = 0; i < 1000 && (rd(cb, 0x7f4) & 1u); ++i) IODelay(10);
    wr(cb, 0x58, rd(cb, 0x58));                                       // FSR cleared
    wr(cb, 0x0, 1u | 1u << 1 | 1u << 2 | 1u << 5 | 1u << 12);         // SCTLR: M, TRE, AFE, CFRE, ASIDPNE
    wr(smmu, 0xc00 + 4 * slot, bank);                                 // S2CR translate to the bank, then the match
    wr(smmu, 0x800 + 4 * slot, 0x80000000u | kSid);
    gts8_usb_stats[4] = slot | bank << 16;
    gSmmuBank = bank; gSmmuPages = pages;
    const bool ok = (rd(cb, 0) & 1u) && (rd(smmu, 0xc00 + 4 * slot) & 255) == bank && rd(smmu, 0x800 + 4 * slot) == (0x80000000u | kSid);
    LOG("smmu: stream %x -> slot %u bank %u (%s)", kSid, slot, bank, ok ? "ok" : "readback differs");
    return ok;
}

// ---- MAX77705 on QUPv3 wrapper 0 SE5 (GENI I2C in SE DMA mode, Gts8TouchProbe.cpp's transfer) ----
constexpr uint32_t M_CLK_CFG = 0x48, CLK_SEL = 0x7c, BYTE_GRAN = 0x254, DMA_MODE = 0x258, TX_PACK0 = 0x260, TX_PACK1 = 0x264,
    I2C_TX_LEN = 0x26c, I2C_RX_LEN = 0x270, SCL_CNT = 0x278, RX_PACK0 = 0x284, RX_PACK1 = 0x288, M_CMD0 = 0x600, M_IRQ_STATUS = 0x610,
    M_IRQ_EN = 0x614, M_IRQ_CLEAR = 0x618, S_IRQ_CLEAR = 0x648, SE_IRQ_EN = 0xe1c, DMA_TX_PTR_L = 0xc30, DMA_TX_PTR_H = 0xc34,
    DMA_TX_ATTR = 0xc38, DMA_TX_LEN = 0xc3c, DMA_TX_STAT = 0xc40, DMA_TX_CLR = 0xc44, DMA_TX_EN_SET = 0xc4c, DMA_TX_FSM_RST = 0xc58,
    DMA_RX_PTR_L = 0xd30, DMA_RX_PTR_H = 0xd34, DMA_RX_ATTR = 0xd38, DMA_RX_LEN = 0xd3c, DMA_RX_STAT = 0xd40, DMA_RX_CLR = 0xd44,
    DMA_RX_EN_SET = 0xd4c, DMA_RX_FSM_RST = 0xd58, DMA_GENERAL_CFG = 0xe30;
constexpr uint8_t kTop = 0x66, kCharger = 0x69, kUsbc = 0x25;
vm_offset_t qse;
uint8_t *dmaVirt;
uint64_t dmaPhys;
IOLock *gI2cLock;
void cacheRange(void *p, size_t len, bool invalidate) {
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const size_t line = 4u << ((ctr >> 16) & 15);
    for (uintptr_t a = reinterpret_cast<uintptr_t>(p) & ~(line - 1); a < reinterpret_cast<uintptr_t>(p) + len; a += line) {
        if (invalidate) __asm__ volatile("dc civac, %0" ::"r"(a) : "memory");
        else __asm__ volatile("dc cvac, %0" ::"r"(a) : "memory");
    }
    barrier();
}
uint32_t waitXfer(uint32_t dmaStat, uint32_t dmaClr) {
    uint32_t m = 0, d = 0;
    for (unsigned i = 0; i < 20000; ++i) {
        m |= rd(qse, M_IRQ_STATUS);
        d |= rd(qse, dmaStat);
        const bool err = m & ((1u << 1) | (1u << 2) | (1u << 3) | (1u << 5));
        if (err || ((m & 1u) && (d & 1u))) break;
        if (i == 19999) m |= 1u << 23;
        IODelay(10);
    }
    wr(qse, M_IRQ_CLEAR, 0xffffffff);
    wr(qse, dmaClr, 0xffffffff);
    const bool bad = (m & ((1u << 23) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 5))) || (d & (1u << 2));
    if (bad) {
        wr(qse, DMA_TX_FSM_RST, 1); wr(qse, DMA_RX_FSM_RST, 1); IODelay(100);
        wr(qse, DMA_TX_CLR, 0xffffffff); wr(qse, DMA_RX_CLR, 0xffffffff); wr(qse, M_IRQ_CLEAR, 0xffffffff);
    }
    return bad ? 0 : 1;
}
// Writes tx (a repeated start if a read follows), then reads rxLen bytes. False on any error.
bool i2cXfer(uint8_t addr, const uint8_t *tx, unsigned txLen, uint8_t *rx, unsigned rxLen) {
    if (!qse || !dmaVirt || txLen > 64 || rxLen > 64) return false;
    IOLockLock(gI2cLock);
    bool ok = true;
    if (txLen) {
        for (unsigned i = 0; i < txLen; ++i) dmaVirt[i] = tx[i];
        cacheRange(dmaVirt, txLen, false);
        wr(qse, M_IRQ_CLEAR, 0xffffffff); wr(qse, DMA_TX_CLR, 0xffffffff);
        wr(qse, I2C_TX_LEN, txLen);
        wr(qse, M_CMD0, (1u << 27) | (uint32_t(addr) << 9) | (rxLen ? (1u << 2) : 0));
        wr(qse, DMA_TX_EN_SET, 7);
        wr(qse, DMA_TX_PTR_L, uint32_t(dmaPhys)); wr(qse, DMA_TX_PTR_H, uint32_t(dmaPhys >> 32));
        wr(qse, DMA_TX_ATTR, 1); wr(qse, DMA_TX_LEN, txLen);
        ok = waitXfer(DMA_TX_STAT, DMA_TX_CLR);
    }
    if (ok && rxLen) {
        uint8_t *buf = dmaVirt + 2048;
        for (unsigned i = 0; i < rxLen; ++i) buf[i] = 0xee;
        cacheRange(buf, rxLen, true);
        wr(qse, M_IRQ_CLEAR, 0xffffffff); wr(qse, DMA_RX_CLR, 0xffffffff);
        wr(qse, I2C_RX_LEN, rxLen);
        wr(qse, M_CMD0, (2u << 27) | (uint32_t(addr) << 9));
        wr(qse, DMA_RX_EN_SET, 7);
        wr(qse, DMA_RX_PTR_L, uint32_t(dmaPhys + 2048)); wr(qse, DMA_RX_PTR_H, uint32_t((dmaPhys + 2048) >> 32));
        wr(qse, DMA_RX_ATTR, 0); wr(qse, DMA_RX_LEN, rxLen);
        ok = waitXfer(DMA_RX_STAT, DMA_RX_CLR);
        cacheRange(buf, rxLen, true);
        for (unsigned i = 0; i < rxLen; ++i) rx[i] = buf[i];
    }
    IOLockUnlock(gI2cLock);
    if (!ok) gts8_usb_stats[24] = gts8_usb_stats[24] + 1;
    return ok;
}
int regRead(uint8_t addr, uint8_t reg) {
    uint8_t v = 0;
    return i2cXfer(addr, &reg, 1, &v, 1) ? int(v) : -1;
}
bool regWrite(uint8_t addr, uint8_t reg, uint8_t value) {
    const uint8_t b[2] = {reg, value};
    return i2cXfer(addr, b, 2, nullptr, 0);
}
uint32_t smmuRd(void *ctx, unsigned o) {return rd(reinterpret_cast<vm_offset_t>(ctx), o);}
void smmuWr(void *ctx, unsigned o, uint32_t v) {wr(reinterpret_cast<vm_offset_t>(ctx), o, v);}
// GPIO206/207 to qup5 with pull-up, the wrapper 0 clocks voted on, the serial engine's clock at XO and the I2C bus at 100 kHz.
int i2cInit() {
    gI2cLock = IOLockAlloc();
    qse = ml_io_map(kQupSe, 0x4000);
    if (!gI2cLock || !qse || !tlmm) return -1;
    wr(tlmm, 206 * 0x1000u, 1u << 12 | 1u << 2 | 3u);   // egpio enable, function 1 (qup5), 2 mA, pull-up
    wr(tlmm, 207 * 0x1000u, 1u << 12 | 1u << 2 | 3u);
    // gcc-sm8450.c: wrapper 0 S5 (vote bit 15), M/S AHB (6, 7), core 2x and core (9, 8) in the shared vote register 0x62008.
    setClr(gcc, 0x62008, 1u << 15 | 1u << 6 | 1u << 7 | 1u << 8 | 1u << 9, 0);
    IODelay(200);
    if (rd(gcc, 0x27610) & 0x80000000u) {LOG("i2c: wrapper 0 SE5 clock stays off (%08x)", rd(gcc, 0x27610)); return -2;}
    const uint32_t fw = rd(qse, 0x68);
    if (((fw >> 8) & 0xff) != 3) {LOG("i2c: SE5 firmware %08x is not I2C", fw); return -3;}
    IOBufferMemoryDescriptor *mem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryPhysicallyContiguous, 4096, 0xfffffff000ULL);
    if (!mem || mem->prepare() != kIOReturnSuccess) return -4;
    dmaVirt = static_cast<uint8_t *>(mem->getBytesNoCopy());
    dmaPhys = mem->getPhysicalSegment(0, nullptr);
    struct smmu_io io = {reinterpret_cast<void *>(smmu), smmuRd, smmuWr};
    struct smmu_plan plan = smmu_plan_bypass(&io, kQupSid, dmaPhys, 4096);
    const char *e = smmu_configure_bypass(&io, &plan, kQupSid);
    gts8_usb_stats[33] = (plan.slot & 0xff) | ((plan.bank & 0xff) << 8) | (plan.reuse ? 0x10000u : 0) | (e ? 0x80000000u : 0);
    if (e) {LOG("i2c: SMMU stream %x: %s", kQupSid, e); dmaVirt = nullptr; return -5;}
    // The serial clock: DFS (CMD_DFSR bit 0) selects a level per engine, so take the XO level; otherwise the RCG straight at XO.
    const uint32_t cmd = 0x27618;
    unsigned level = 0;
    if (rd(gcc, cmd + 0x14) & 1u) {
        level = 8;
        for (unsigned i = 0; i < 8 && level == 8; ++i) {
            const uint32_t cfg = rd(gcc, cmd + 0x1c + 4 * i);
            if (((cfg >> 8) & 7u) == 0 && (cfg & 31u) <= 1) level = i;
        }
        if (level == 8) {LOG("i2c: no XO level in the SE5 DFS table"); dmaVirt = nullptr; return -6;}
    } else {
        rcg(cmd, 0);
    }
    // geni_se_init + DMA mode, 8-bit packing (i2c-qcom-geni.c), SCL 100 kHz from 19.2 MHz (div 7, t_high 10, t_low 12, cycle 26).
    wr(qse, 0xe18, 0);                                 // SE_GSI_EVENT_EN
    wr(qse, M_IRQ_CLEAR, 0xffffffff); wr(qse, S_IRQ_CLEAR, 0xffffffff);
    wr(qse, DMA_TX_CLR, 0xffffffff); wr(qse, DMA_RX_CLR, 0xffffffff);
    setClr(qse, 0x28, 0x7f, 0);                        // SE_GENI_CGC_CTRL
    wr(qse, 0x24, 0x7f);                               // GENI_OUTPUT_CTRL
    wr(qse, 0x20, 1);                                  // GENI_FORCE_DEFAULT_REG
    setClr(qse, DMA_GENERAL_CFG, 0xf, 0);
    wr(qse, SE_IRQ_EN, 0xf);
    wr(qse, M_IRQ_EN, (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 5) | (1u << 10) | (1u << 11) | (1u << 12));
    wr(qse, TX_PACK0, 0x0007F8FE); wr(qse, TX_PACK1, 0x000FFEFE);
    wr(qse, RX_PACK0, 0x0007F8FE); wr(qse, RX_PACK1, 0x000FFEFE); wr(qse, BYTE_GRAN, 0);
    wr(qse, DMA_MODE, 1);
    wr(qse, CLK_SEL, level); wr(qse, M_CLK_CFG, (7u << 4) | 1); wr(qse, SCL_CNT, (10u << 20) | (12u << 10) | 26u);
    const int id = regRead(kTop, 0x00), rev = regRead(kTop, 0x01);
    gts8_usb_stats[27] = uint32_t(id & 0xff) | uint32_t(rev & 0xff) << 8;
    LOG("i2c: SE5 fw %08x level %u, MAX77705 PMICID1 %d PMICREV %d", fw, level, id, rev);
    if (id < 0) return -7;
    const int hw = regRead(kUsbc, 0x00), fwRev = regRead(kUsbc, 0x01);
    gts8_usb_stats[40] = uint32_t(fwRev & 0xff) | uint32_t(hw & 0xff) << 8;
    LOG("i2c: USB-C UIC_HW_REV %02x UIC_FW_REV %02x", hw & 0xff, fwRev & 0xff);
    return 1;
}

// ---- The port firmware's opcode window (max77705_usbc.c max77705_i2c_opcode_write / _read) ----
// An opcode and its data go to OPCODE_WRITE (0x21), a 0 to OPCODE_WRITE_END (0x41) ends it; the answer waits at OPCODE_READ (0x51),
// the opcode first.
constexpr uint8_t kOpWrite = 0x21, kOpWriteEnd = 0x41, kOpRead = 0x51, kOpCtrl1R = 0x05, kOpCcCtrl1R = 0x0b, kOpCcCtrl1W = 0x0c,
    kOpCcCtrl2R = 0x0d, kOpCcCtrl2W = 0x0e, kOpCcCtrl3R = 0x0f, kOpCtrlReg3R = 0x1c, kOpCtrlReg3W = 0x1d;
// CC Control1 (max77705.h): CCSrcSnk 4, CCSnkSrc 3 (the two halves of DRP toggling), CCDetEn 0. max77705_usbc_probe's default
// op_ctrl1_w is all three. CC Control2 bit 7 forces the CC error state (max77705_set_CCForceError writes 0x84: the CC lines open);
// CTRLREG3 bit 1 is LOCK_ERROR_EN (max77705_cc_open_work_func clears it to leave that state).
constexpr uint8_t kCcSrcSnk = 1u << 4, kCcSnkSrc = 1u << 3, kCcDetEn = 1u << 0, kCcForceError = 1u << 7, kLockErrorEn = 1u << 1;
bool opcodeSend(const uint8_t *data, unsigned length) {
    uint8_t w[8] = {kOpWrite};
    if (length > 6) return false;
    for (unsigned i = 0; i < length; ++i) w[1 + i] = data[i];
    static const uint8_t end[2] = {kOpWriteEnd, 0};
    return i2cXfer(kUsbc, w, length + 1, nullptr, 0) && i2cXfer(kUsbc, end, 2, nullptr, 0);
}
// The answer to opcode op (its first data byte), or -1 when none came in 100 ms.
int opcodeAnswer(uint8_t op) {
    for (unsigned i = 0; i < 10; ++i) {
        IOSleep(10);
        uint8_t reg = kOpRead, answer[2] = {0, 0};
        if (i2cXfer(kUsbc, &reg, 1, answer, 2) && answer[0] == op) return answer[1];
    }
    return -1;
}
int opcodeRead(uint8_t op) {return opcodeSend(&op, 1) ? opcodeAnswer(op) : -1;}
bool opcodeWrite(uint8_t op, uint8_t value) {
    const uint8_t b[2] = {op, value};
    if (!opcodeSend(b, 2)) return false;
    opcodeAnswer(op);   // CCCTRL1_W answers (read_length 1); the others may not: either way the window is free again
    return true;
}
uint32_t ccControls() {
    const int c1 = opcodeRead(kOpCcCtrl1R), c2 = opcodeRead(kOpCcCtrl2R), c3 = opcodeRead(kOpCcCtrl3R), r3 = opcodeRead(kOpCtrlReg3R);
    return uint32_t(c1 & 0xff) | uint32_t(c2 & 0xff) << 8 | uint32_t(c3 & 0xff) << 16 | uint32_t(r3 & 0xff) << 24;
}
// What Samsung's driver leaves the port in: DRP toggling with detection on, no forced CC error, no error lock. Only bits that differ
// are written; the log has the values before and after.
void ccConfigure(const char *why) {
    const int c1 = opcodeRead(kOpCcCtrl1R), c2 = opcodeRead(kOpCcCtrl2R), r3 = opcodeRead(kOpCtrlReg3R), sw = opcodeRead(kOpCtrl1R);
    LOG("cc (%s): CCCTRL1 %02x CCCTRL2 %02x CTRLREG3 %02x CONTROL1 %02x", why, c1 & 0xff, c2 & 0xff, r3 & 0xff, sw & 0xff);
    bool wrote = false;
    if (r3 >= 0 && (r3 & kLockErrorEn)) {wrote = opcodeWrite(kOpCtrlReg3W, uint8_t(r3 & ~kLockErrorEn)) || wrote; LOG("cc: LOCK_ERROR_EN cleared");}
    if (c2 >= 0 && (c2 & kCcForceError)) {wrote = opcodeWrite(kOpCcCtrl2W, uint8_t(c2 & ~kCcForceError)) || wrote; LOG("cc: CC force error cleared");}
    const uint8_t want = kCcSrcSnk | kCcSnkSrc | kCcDetEn;
    if (c1 < 0 || (c1 & want) != want) {
        // Unread (no answer): Samsung's default value itself.
        const uint8_t value = c1 < 0 ? want : uint8_t(c1 | want);
        wrote = opcodeWrite(kOpCcCtrl1W, value) || wrote;
        LOG("cc: CCCTRL1 %02x -> %02x (DRP, detection on)", c1 & 0xff, value);
    }
    if (wrote) gts8_usb_stats[38] = gts8_usb_stats[38] + 1;
    gts8_usb_stats[37] = ccControls();
    LOG("cc: now CCCTRL1/2/3/CTRLREG3 %08x", gts8_usb_stats[37]);
}

// The fuel gauge's VBYP measurement in mV (MAX77705 FG at 0x36, VBYP_REG 0xB3, 16 bits little endian, 0.427246 mV a count:
// max77705_fuelgauge.c max77705_fg_read_vbyp), or -1.
constexpr uint8_t kFuelGauge = 0x36;
int readVbypMv() {
    uint8_t reg = 0xb3, d[2] = {};
    if (!i2cXfer(kFuelGauge, &reg, 1, d, 2)) return -1;
    const uint32_t w = uint32_t(d[0]) | uint32_t(d[1]) << 8;
    return int(uint64_t(w) * 427246 / 1000000);
}
// ---- VBUS: the MAX77705's boost when the port firmware sees a sink ----
bool gVbusOn, gLinkSeen;
// OTG_ILIM code (1 = 900 mA), the last VBADC logged with the boost on, polls with a bypass overcurrent in a row.
unsigned gIlim = 1, gLastVbadc = 0xff, gBypTicks, gOverTicks;
bool gIlimArg;
uint64_t gHoldOffUntil;   // mach time before which a sink does not turn the boost on again (after a protection stop)
unsigned gDetached, gWdtTicks;
uint64_t gBoostTicks;   // 500 ms polls with the boost on
bool chargerUnlock() {
    const int c6 = regRead(kCharger, 0xbd);
    if (c6 < 0) return false;
    if (((c6 >> 2) & 3) == 3) return true;
    return regWrite(kCharger, 0xbd, uint8_t(c6 | 0x0c));   // CHGPROT = 3: the protected settings writable
}
void switchToAp() {
    // CONTROL1_W (0x06) = COM_USB (0x09): D+/D- to the AP, written through the firmware's opcode window (0x21 data, 0x41 end).
    static const uint8_t w1[3] = {0x21, 0x06, 0x09}, w2[2] = {0x41, 0x00};
    if (i2cXfer(kUsbc, w1, 3, nullptr, 0) && i2cXfer(kUsbc, w2, 2, nullptr, 0)) gts8_usb_stats[25] = 0x109;
}
// Samsung's OTG path (max77705_charger.c): OTG_ILIM 900 mA (CNFG_02 7:6), the mode from the state table (no input: 0 -> 0x0A, boost and
// OTG only), VBYPSET 0 = 5.0 V (CNFG_11 6:0, set at init; wireless TX raises it), and CHGINSEL off while the port sources
// (CNFG_12 bit 5: max77705_change_charge_path / PRSWAP_SNKTOSWAP; cc_SINK sets it again). v82 ran mode 0x0F (buck and charger on
// as well) with whatever VBYPSET and CHGINSEL were: BYP_DTLS bit 0 ("bypass overcurrent limit", max77705_bypass_irq) hiccuped VBUS
// every ~0.56 s with only a keyboard, and VBADC once read 4 (6.5-7.5 V). Off restores the mode and CHGINSEL that were there.
int gSavedMode = -1, gSavedCnfg12 = -1;
void boost(bool on) {
    if (!chargerUnlock()) {LOG("vbus: charger lock not opened"); return;}
    const int c2 = regRead(kCharger, 0xb9), c0 = regRead(kCharger, 0xb7), c11 = regRead(kCharger, 0xc2), c12 = regRead(kCharger, 0xc3);
    if (c2 < 0 || c0 < 0 || c11 < 0 || c12 < 0) {LOG("vbus: charger registers not readable"); return;}
    if (on) {
        gSavedMode = c0 & 0x0f; gSavedCnfg12 = c12;
        regWrite(kCharger, 0xc2, uint8_t(c11 & ~0x7f));                   // VBYPSET 5.0 V
        regWrite(kCharger, 0xc3, uint8_t(c12 & ~0x20));                   // CHGINSEL off: CHGIN is our output now
        // OTG_ILIM: 900 mA (Samsung's max77705_set_otg). gts8-usb-ilim=1200 or 1500 (the charger's two higher settings, its largest is
        // 1.5 A) for a hub with a bus-powered SSD; nothing above.
        unsigned ilim = 900;
        gIlimArg = PE_parse_boot_argn("gts8-usb-ilim", &ilim, sizeof ilim);
        if (gIlimArg || gIlim < 1) gIlim = ilim >= 1500 ? 3 : ilim >= 1200 ? 2 : 1;
        regWrite(kCharger, 0xb9, uint8_t((c2 & ~0xc0) | (gIlim << 6)));
        regWrite(kCharger, 0xb7, uint8_t((c0 & ~0x0f) | 0x0a));           // mode 0x0A: boost and OTG, no buck, no charging
        switchToAp();
        gts8_usb_stats[23] = gts8_usb_stats[23] + 1;
    } else {
        regWrite(kCharger, 0xb7, uint8_t((c0 & ~0x0f) | (gSavedMode >= 0 ? (gSavedMode & ~0x0a) : (c0 & 0x0f & ~0x0a))));
        if (gSavedCnfg12 >= 0) regWrite(kCharger, 0xc3, uint8_t(gSavedCnfg12));
    }
    gVbusOn = on;
    gBoostTicks = 0; gLinkSeen = false; gDetached = 0; gBypTicks = 0; gOverTicks = 0;
    if (!on) gts8_usb_stats[44] = 0;
    gts8_usb_stats[22] = on;
    LOG("vbus: boost %s: CNFG_00 %02x -> %02x, CNFG_02 %02x -> %02x, CNFG_11 %02x -> %02x, CNFG_12 %02x -> %02x", on ? "ON" : "off", c0,
        regRead(kCharger, 0xb7) & 0xff, c2, regRead(kCharger, 0xb9) & 0xff, c11, regRead(kCharger, 0xc2) & 0xff, c12, regRead(kCharger, 0xc3) & 0xff);
}
// Every 20 ms: UIC/CC/PD/VDM_INT, USBC_STATUS1/2, BC_STATUS and CC_STATUS0 in one read (0x02..0x0a). The interrupt bits are kept
// for vbusPoll's log (the read clears them).
//
// v74/v76 (ORICO hub): the firmware sees the hub's Rd, goes to Attached.SRC and reports CC_INT AttachSrcErrI (0x20) without CCStat ever
// reading 2, even at 20 ms: it wants VBUS at vSafe5V before it reports the attach, where Samsung's AP has the boost running already.
// With the firmware's auto VBUS (opcode 0x54 = 2) it closed its CHGIN switch onto the un-boosted BYP node: VBUS at battery level
// (USBC_STATUS1 VBADC 1 = 3.8-4.5 V, BYP_DTLS 1, CC_INT VSAFE0VI), the attach failed again and the hub blinked.
// So an AttachSrcErr is taken as "a sink is on the cable": the boost (OTG at 900 mA, CNFG_00 | 0x0A) goes on at once, as for
// cc_SOURCE. AttachSrcErr comes only from a sink (Rd); a source (Rp, a charger) gives cc_SINK. Never while VBUS is already above
// 4.5 V (VBADC >= 2) or CHGIN is valid, never with CCStat = SINK.
uint8_t gPendingInts[4];
bool gSourceSeen;
void sourceWatch() {
    uint8_t reg = 0x02, b[9] = {};
    if (!i2cXfer(kUsbc, &reg, 1, b, 9)) return;
    for (unsigned i = 0; i < 4; ++i) gPendingInts[i] |= b[i];
    const uint8_t st1 = b[4], cc = b[8];
    const unsigned vbadc = st1 >> 4, ccstat = cc & 7;
    const bool srcErr = b[1] & 0x20;
    if (srcErr) {
        gts8_usb_stats[41] = gts8_usb_stats[41] + 1;
        LOG("cc: AttachSrcErr (%u): CC_STATUS0 %02x USBC_STATUS1 %02x BC %02x CC_INT %02x, boost %s", gts8_usb_stats[41], cc, st1, b[6],
            b[1], gVbusOn ? "on" : "off");
    }
    if (ccstat == 2) {gts8_usb_stats[43] = gts8_usb_stats[43] + 1; gSourceSeen = true;}
    if (gVbusOn || (ccstat != 2 && !srcErr) || mach_absolute_time() < gHoldOffUntil) return;
    const int d0 = regRead(kCharger, 0xb3);
    // VBUS already there in any amount (VBADC >= 1, 3.8 V and up, or BC_STATUS VBUSDet): someone else sources it; do not boost on top.
    if (ccstat == 1 || vbadc >= 1 || (b[6] & 0x80) || d0 < 0 || ((d0 >> 5) & 3) == 3) {
        gts8_usb_stats[32] = gts8_usb_stats[32] + 1;
        uint8_t r = 0x0b, more[3] = {};
        i2cXfer(kUsbc, &r, 1, more, 3);
        LOG("vbus: %s but CCStat %u VBADC %u BC %02x DETAILS_00 %02x: no boost | CC_STATUS0 %02x CC_STATUS1 %02x PD_STATUS0 %02x PD_STATUS1 %02x",
            srcErr ? "AttachSrcErr" : "cc_SOURCE", ccstat, vbadc, b[6], d0 & 0xff, cc, more[0], more[1], more[2]);
        // The partner powers itself (VBUS from its side): D+/D- to the AP anyway, so the link can come up without our boost.
        switchToAp();
        return;
    }
    LOG("vbus: %s (CC_STATUS0 %02x, VBADC %u, DETAILS_00 %02x): boost on", srcErr ? "AttachSrcErr" : "cc_SOURCE", cc, vbadc, d0);
    boost(true);
    gDetached = 0;
}
void vbusPoll() {
    const int cc = regRead(kUsbc, 0x0a), bc = regRead(kUsbc, 0x08), c0 = regRead(kCharger, 0xb7), d0 = regRead(kCharger, 0xb3),
              d2 = regRead(kCharger, 0xb5);
    {
        // The raw port state, logged on every change: CC_STATUS0/1, BC_STATUS, USBC_STATUS1/2, PD_STATUS0/1, the interrupt
        // registers (cleared by the read; nothing else reads them), CHGIN.
        uint8_t reg = 0x02, ints[4] = {}, st[12] = {};
        const bool gotInts = i2cXfer(kUsbc, &reg, 1, ints, 4);
        for (unsigned i = 0; i < 4; ++i) {ints[i] |= gPendingInts[i]; gPendingInts[i] = 0;}
        reg = 0x06;
        const bool gotSt = i2cXfer(kUsbc, &reg, 1, st, 8);   // 0x06..0x0d
        const uint32_t intWord = uint32_t(ints[0]) | uint32_t(ints[1]) << 8 | uint32_t(ints[2]) << 16 | uint32_t(ints[3]) << 24;
        if (gotInts && intWord) gts8_usb_stats[39] = intWord;
        if (gotSt) gts8_usb_stats[36] = uint32_t(st[5]) | uint32_t(st[1]) << 8 | uint32_t(st[7]) << 16;
        static uint8_t last[8];
        static int lastD0 = -2;
        bool changed = gotSt && (memcmp(last, st, 8) != 0);
        changed = changed || (d0 != lastD0) || (gotInts && intWord);
        if (changed) {
            LOG("port: CC_STATUS0 %02x CC_STATUS1 %02x BC %02x USBC_STATUS1 %02x SYSMsg %02x PD_STATUS0 %02x PD_STATUS1 %02x | INT uic %02x "
                "cc %02x pd %02x vdm %02x | DETAILS_00 %02x CNFG_00 %02x", st[4], st[5], st[2], st[0], st[1], st[6], st[7], ints[0], ints[1],
                ints[2], ints[3], d0 & 0xff, c0 & 0xff);
            if (gotSt) memcpy(last, st, 8);
            lastD0 = d0;
        }
    }
    gts8_usb_stats[17] = uint32_t(cc); gts8_usb_stats[18] = uint32_t(bc); gts8_usb_stats[19] = uint32_t(c0);
    gts8_usb_stats[20] = uint32_t(d0); gts8_usb_stats[21] = uint32_t(d2);
    static unsigned slow;
    if (!(slow++ % 20)) {
        gts8_usb_stats[34] = uint32_t(regRead(kCharger, 0xb9)); gts8_usb_stats[35] = uint32_t(regRead(kCharger, 0xbd));
        // v106: after the start (a PC on the cable) no port: line came for 200 s although the PC was swapped for the hub: the MUIC
        // registers and the interrupts never changed. Every 10 s, changed or not, the port as the MUIC reports it next to what the
        // charger measures itself: DETAILS_00 CHGIN_DTLS (bits 6:5, 3 = a valid input) and the fuel gauge's VBYP (with the boost off,
        // the input side), so a stuck MUIC state shows against the real VBUS.
        const int d1 = regRead(kCharger, 0xb4);
        LOG("port 10s: CC_STATUS0 %02x BC %02x | CHG DETAILS_00 %02x (CHGIN_DTLS %d) DETAILS_01 %02x CNFG_00 %02x | VBYP %d mV | boost %u",
            cc & 0xff, bc & 0xff, d0 & 0xff, d0 >= 0 ? (d0 >> 5) & 3 : -1, d1 & 0xff, c0 & 0xff, readVbypMv(), gVbusOn);
    }
    // Every 30 s with nothing attached and the boost off: the CC configuration read back, and put back if the firmware dropped it.
    // (v83: with the boost on, CC_STATUS0 reads 0 and the firmware had cleared CCSnkSrc itself; rewriting it then is wrong.)
    if (!(slow % 60) && cc >= 0 && !(cc & 7) && !gVbusOn) {
        const uint32_t now = ccControls();
        const uint8_t c1 = now & 0xff, c2 = (now >> 8) & 0xff, r3 = now >> 24;
        if (now != gts8_usb_stats[37]) LOG("cc: CCCTRL1/2/3/CTRLREG3 %08x -> %08x", gts8_usb_stats[37], now);
        gts8_usb_stats[37] = now;
        const uint8_t want = kCcSrcSnk | kCcSnkSrc | kCcDetEn;
        if ((c1 != 0xff && (c1 & want) != want) || (c2 != 0xff && (c2 & kCcForceError)) || (r3 != 0xff && (r3 & kLockErrorEn)))
            ccConfigure("periodic");
    }
    if (cc < 0 || c0 < 0 || d0 < 0) return;
    const unsigned ccstat = cc & 7;
    if (ccstat == 2 && !gVbusOn && mach_absolute_time() >= gHoldOffUntil) {
        // cc_SOURCE missed by the watch (or refused there): the same guard.
        const int st1 = regRead(kUsbc, 0x06);
        if (((d0 >> 5) & 3) == 3 || bc < 0 || (bc & 0x80) || st1 < 0 || ((st1 >> 4) & 15) >= 1) {gts8_usb_stats[32] = gts8_usb_stats[32] + 1; return;}
        LOG("vbus: sink attached (CC_STATUS0 %02x, BC %02x)", cc, bc);
        boost(true);
        gDetached = 0;
    } else if (gVbusOn) {
        // v79: with our VBUS up the firmware reports nothing on CC (CC_STATUS0 00) although the hub is there; it shows the pin again
        // only when VBUS is off. So CC cannot say "gone" while the boost runs. What decides instead is the USB link: the xHCI ports'
        // connect status (PORTSC CCS, read every second by hostStats). Off when the link that was up drops for 2 s, or when no link
        // comes within 30 s of the boost (then the hub's Rd, seen with VBUS off, turns it on again: one retry every ~30 s).
        // Off at once on cc_SINK (a source partner), and never on if CHGIN was valid before the boost (the guard at turn-on).
        const bool link = (gts8_usb_stats[11] & 1u) || (gts8_usb_stats[12] & 1u);
        if (ccstat == 1) {
            LOG("vbus: cc_SINK with the boost on (CC_STATUS0 %02x): boost off", cc);
            boost(false);
        } else if (link) {
            gLinkSeen = true;
            gDetached = 0;
        } else if (++gDetached >= 60) {
            // v81: devices whose link flaps (CCS 1 -> 0 -> 1) lost VBUS with the 2 s rule. Off only after 30 s without any connect.
            LOG("vbus: no USB connect for 30 s (link seen %u, PORTSC %08x/%08x, CC_STATUS0 %02x): boost off", gLinkSeen,
                gts8_usb_stats[11], gts8_usb_stats[12], cc);
            boost(false);
        }
        if (gVbusOn) {
            // VBUS under load: USBC_STATUS1 VBADC (2 = 4.5-5.5 V) and DETAILS_02 BYP_DTLS (bit 0: bypass overcurrent limit).
            const int st1 = regRead(kUsbc, 0x06);
            gts8_usb_stats[45] = uint32_t(st1 >= 0 ? (st1 >> 4) & 15 : 0xff) | uint32_t(d2 & 0xff) << 8 | gIlim << 16;
            if (st1 >= 0 && ((st1 >> 4) & 15) != gLastVbadc) {
                LOG("vbus: VBADC %d -> %d (DETAILS_02 %02x, ILIM code %u, VBYP %d mV)", int(gLastVbadc), (st1 >> 4) & 15, d2 & 0xff, gIlim, readVbypMv());
                gLastVbadc = (st1 >> 4) & 15;
            }
            // Protection: VBUS above 5.5 V (VBADC >= 3) off at once; a bypass overcurrent (BYP_DTLS bit 0) held for 5 s off, as
            // Samsung's max77705_bypass_irq does at once. Either holds the boost off for 30 s.
            const unsigned vbadc = st1 >= 0 ? (st1 >> 4) & 15 : 0;
            gBypTicks = (d2 & 1) ? gBypTicks + 1 : 0;
            // v97: a bus-powered hub with an audio interface behind it pulled VBUS down every ~1.15 s at 900 mA (VBADC 2 -> 0 with
            // BYP_DTLS bit 0, the boost's current limit), and the hub reconnected each time. A bypass overcurrent with the boost on
            // raises OTG_ILIM once to 1.5 A, the MAX77705's largest OTG setting, and keeps it for later boosts (gts8-usb-ilim overrides).
            if ((d2 & 1) && gIlim < 3 && !gIlimArg) {
                const int c2 = regRead(kCharger, 0xb9);
                if (c2 >= 0 && regWrite(kCharger, 0xb9, uint8_t((c2 & ~0xc0) | 0xc0))) {
                    LOG("vbus: bypass overcurrent at OTG_ILIM code %u (DETAILS_02 %02x): OTG_ILIM -> 1.5 A", gIlim, d2 & 0xff);
                    gIlim = 3;
                }
            }
            // Over-voltage. v100: with only a 2.4G dongle behind the hub, VBADC read 4 and then 3 through 160 ms of our own boost
            // (DETAILS_00 CHGIN valid, not over OVLO) although v83/v97/v98 read 2 with heavier loads: the MUIC's VBADC (Samsung's
            // table: 2 = 4.5-5.5 V, 3 = 5.5-6.5 V, 4 = 6.5-7.5 V) does not follow the boost's output at light load. The decision is
            // now the fuel gauge's VBYP measurement (FG 0x36 register 0xB3, 0.427246 mV a count, max77705_fg_read_vbyp), BYP being the
            // node the OTG switch feeds VBUS from: above 6000 mV for two polls (500 ms), or above 6500 mV on four readings over
            // 160 ms, cuts the boost. Only if VBYP cannot be read does VBADC decide as before (3 for 500 ms, >= 4 confirmed).
            const int vbyp = readVbypMv();
            gts8_usb_stats[58] = uint32_t(vbyp < 0 ? 0 : vbyp);
            bool high = false;
            if (vbyp >= 0) {
                gOverTicks = vbyp > 6000 ? gOverTicks + 1 : 0;
                if (vbyp > 6500) {
                    high = true;
                    int seen[4] = {};
                    for (unsigned i = 0; i < 4; ++i) {IOSleep(40); seen[i] = readVbypMv(); if (seen[i] >= 0 && seen[i] <= 6500) high = false;}
                    LOG("vbus: VBYP %d mV, then %d %d %d %d mV over 160 ms: %s", vbyp, seen[0], seen[1], seen[2], seen[3], high ? "stays high" : "a transient");
                }
                static int lastLogged = -10000;
                if ((vbyp - lastLogged > 300 || lastLogged - vbyp > 300) && vbadc >= 3) {
                    LOG("vbus: VBADC %u but VBYP %d mV (DETAILS_00 %02x): %s", vbadc, vbyp, d0 & 0xff, vbyp > 6000 ? "high" : "the boost's own output, kept");
                    lastLogged = vbyp;
                }
            } else {
                gOverTicks = vbadc >= 3 ? gOverTicks + 1 : 0;
                if (vbadc >= 4) {
                    high = true;
                    unsigned seen[4] = {};
                    for (unsigned i = 0; i < 4; ++i) {
                        IOSleep(40);
                        const int again = regRead(kUsbc, 0x06);
                        seen[i] = again >= 0 ? (again >> 4) & 15 : 15;
                        if (again >= 0 && seen[i] < 4) high = false;
                    }
                    LOG("vbus: VBYP unreadable; VBADC %u, then %u %u %u %u over 160 ms: %s", vbadc, seen[0], seen[1], seen[2], seen[3], high ? "stays high" : "a transient");
                }
            }
            const bool ovlo = ((d0 >> 5) & 3) == 2;
            if (high || ovlo || gOverTicks >= 2 || gBypTicks >= 10) {
                LOG("vbus: %s (VBADC %u, DETAILS_02 %02x): boost off, 30 s hold | USBC_STATUS1 %02x BC %02x CC_STATUS0 %02x DETAILS_00 %02x "
                    "DETAILS_01 %02x CNFG_00 %02x CNFG_11 %02x CNFG_12 %02x", ovlo ? "CHGIN over OVLO" : (high || gOverTicks >= 2) ? "VBUS over-voltage" : "bypass overcurrent for 5 s",
                    vbadc, d2 & 0xff, st1 & 0xff, regRead(kUsbc, 0x08) & 0xff, cc & 0xff, d0 & 0xff, regRead(kCharger, 0xb4) & 0xff, c0 & 0xff,
                    regRead(kCharger, 0xc2) & 0xff, regRead(kCharger, 0xc3) & 0xff);
                boost(false);
                uint64_t hold;
                nanoseconds_to_absolutetime(30ull * 1000000000ull, &hold);
                gHoldOffUntil = mach_absolute_time() + hold;
                gts8_usb_stats[32] = gts8_usb_stats[32] + 1;
                return;
            }
            // The D+/D- switch read back every 10 s; COM_USB (0x09) written again if the firmware moved it.
            if (!(gBoostTicks % 20)) {
                const int sw = opcodeRead(kOpCtrl1R);
                if (sw >= 0 && sw != 0x09) {LOG("vbus: CONTROL1 %02x, COM_USB again", sw); switchToAp();}
                if (sw >= 0) gts8_usb_stats[25] = 0x100 | uint32_t(sw);
            }
        }
        if (gVbusOn) {gBoostTicks = gBoostTicks + 1; gts8_usb_stats[44] = uint32_t(gBoostTicks / 2);}
    }
    // While the boost runs: the charger's watchdog fed every 10 s if it is on (CNFG_00 bit 4), or it restores its defaults.
    if (gVbusOn && (c0 & 0x10) && ++gWdtTicks >= 20) {
        gWdtTicks = 0;
        const int c6 = regRead(kCharger, 0xbd);
        if (c6 >= 0 && regWrite(kCharger, 0xbd, uint8_t((c6 & ~3) | 1))) gts8_usb_stats[26] = gts8_usb_stats[26] + 1;
    }
}
}  // namespace

// ---- The host controller's provider and Apple's xHCI class (QcomDwc3.cpp, host role only) ----
// v94: Apple's TRBs carry Interrupter Target 1 (dword 2 bits 31:22): transfer completions go to interrupter 1 (of the 3 HCSPARAMS1
// offers), commands and port changes to 0. On a Mac each interrupter has its own MSI vector; this nub gave Apple one source, so
// interrupter 1's events were never handled and every transfer ended in Apple's 5 s timeout (code 27) although it had run.
// Now the nub offers kSources sources, all on the one SPI 133 (the DWC3 ORs its interrupters onto it): every interrupt calls every
// registered, enabled source's handler, and each checks its own interrupter. The line is unmasked only while no source that was enabled
// is disabled (a level source that Apple disables until its work loop runs must not leave the line asserted and unmasked).
constexpr int kSources = 4;
class Gts8UsbNub : public IOService {
    OSDeclareDefaultStructors(Gts8UsbNub)
    IOInterruptAction action[kSources] = {};
    OSObject *target[kSources] = {};
    void *refcon[kSources] = {};
    bool enabled[kSources] = {};
    static Gts8UsbNub *volatile active;
    static void primary(void *) {
        gts8_usb_stats[8] = gts8_usb_stats[8] + 1;
        Gts8UsbNub *self = active;
        if (!self) return;
        for (int i = 0; i < kSources; ++i)
            if (self->action[i] && self->enabled[i]) self->action[i](self->target[i], self->refcon[i], self, i);
    }
    bool everEnabled[kSources] = {};
    // Unmasked while some source is enabled and no source that was ever enabled is disabled now (a source registered but never
    // enabled does not hold the line masked).
    void unmask() {
        bool any = false, held = false;
        for (int i = 0; i < kSources; ++i) {
            if (!action[i]) continue;
            any = any || enabled[i];
            held = held || (everEnabled[i] && !enabled[i]);
        }
        if (armcpu_spi_mask) armcpu_spi_mask(kIrq, !(any && !held));
        uint32_t m = 0;
        for (int i = 0; i < kSources; ++i) m |= (action[i] ? 1u : 0) << i | (enabled[i] ? 1u : 0) << (8 + i) | (everEnabled[i] ? 1u : 0) << (16 + i);
        gts8_usb_stats[54] = m;
    }
public:
    // v95: only interrupter 0 raises SPI 133 (the vendor DT gives the DWC3 core one interrupt; its other interrupters' outputs are
    // not wired), so interrupter 1, where Apple's transfer completions go, stayed pending for seconds. The 1 ms watch calls this for
    // an interrupter whose IMAN.IP is set: its own source's handler if Apple registered and enabled one, as from the interrupt, with
    // interrupts masked on this CPU. Returns false when there is no handler for it.
    static bool kick(int interrupter) {
        Gts8UsbNub *self = active;
        if (!self || interrupter < 0 || interrupter >= kSources || !self->action[interrupter] || !self->enabled[interrupter]) return false;
        const boolean_t was = ml_set_interrupts_enabled(FALSE);
        self->action[interrupter](self->target[interrupter], self->refcon[interrupter], self, interrupter);
        ml_set_interrupts_enabled(was);
        return true;
    }
    IOReturn getInterruptType(int source, int *type) override {
        if (source < 0 || source >= kSources || !type) return kIOReturnNoInterrupt;
        *type = kIOInterruptTypeLevel;
        return kIOReturnSuccess;
    }
    IOReturn registerInterrupt(int source, OSObject *owner, IOInterruptAction handler, void *context) override {
        if (source < 0 || source >= kSources || !handler) return kIOReturnNoInterrupt;
        if (action[source]) return kIOReturnNoResources;
        target[source] = owner; refcon[source] = context; enabled[source] = false;
        __asm__ volatile("dmb ish" ::: "memory");
        action[source] = handler;
        active = this;
        __asm__ volatile("dmb ish" ::: "memory");
        static bool attached;
        if (!attached) {
            if (!armcpu_spi_attach || armcpu_spi_attach(kIrq, false, primary, nullptr, nullptr, nullptr) != kIOReturnSuccess) {
                action[source] = nullptr; return kIOReturnNoResources;
            }
            attached = true;
        }
        LOG("nub: interrupt source %d registered", source);
        unmask();
        return kIOReturnSuccess;
    }
    IOReturn unregisterInterrupt(int source) override {
        if (source < 0 || source >= kSources) return kIOReturnNoInterrupt;
        enabled[source] = false; everEnabled[source] = false;
        action[source] = nullptr; target[source] = nullptr; refcon[source] = nullptr;
        unmask();
        return kIOReturnSuccess;
    }
    IOReturn enableInterrupt(int source) override {
        if (source < 0 || source >= kSources) return kIOReturnNoInterrupt;
        enabled[source] = true;
        if (!everEnabled[source]) {everEnabled[source] = true; LOG("nub: interrupt source %d enabled", source);}
        unmask();
        return kIOReturnSuccess;
    }
    IOReturn disableInterrupt(int source) override {
        if (source < 0 || source >= kSources) return kIOReturnNoInterrupt;
        enabled[source] = false;
        unmask();
        return kIOReturnSuccess;
    }
};
OSDefineMetaClassAndStructors(Gts8UsbNub, IOService)
Gts8UsbNub *volatile Gts8UsbNub::active;

class Gts8UsbXhci : public AppleUSBXHCI {
    OSDeclareDefaultStructors(Gts8UsbXhci)
public:
    // An idle port lets the family take the controller to off, and nothing (no Type-C transport) would wake it: kPowerStateOn always.
    uint32_t XHCI_DESIRED_POWER() override {return 3;}
    // write-64-hi-lo-quirk: a 64-bit register is two 32-bit accesses, the high half written first.
    uint64_t XHCI_READ64(void *base, uint32_t offset) override {
        volatile uint32_t *at = reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(base) + offset);
        const uint64_t low = at[0];
        return low | (uint64_t)at[1] << 32;
    }
    void XHCI_WRITE64(void *base, uint32_t offset, uint64_t value) override {
        volatile uint32_t *at = reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(base) + offset);
        at[1] = (uint32_t)(value >> 32);
        barrier();
        at[0] = (uint32_t)value;
        barrier();
    }
};
OSDefineMetaClassAndStructors(Gts8UsbXhci, AppleUSBXHCI)

namespace {
Gts8UsbXhci *gHost;
void idle_set(IOService *svc) {
    unsigned idle = 0;
    PE_parse_boot_argn("gts8-usb-idle", &idle, sizeof idle);
    if (idle) svc->setProperty("UsbIdlePolicy", 3600000ull, 32);
}
bool publishHost() {
    Gts8UsbNub *nub = OSTypeAlloc(Gts8UsbNub);
    IODeviceMemory *range = IODeviceMemory::withRange(kCore, 0x8000);   // DWC3_XHCI_REGS_END: the host registers below the global ones
    OSArray *ranges = range ? OSArray::withObjects((const OSObject **)&range, 1) : nullptr;
    OSData *zero = OSData::withBytes("\0\0\0\0", 4);
    bool done = false;
    if (nub && nub->init() && ranges && zero) {
        nub->setDeviceMemory(ranges);
        nub->setName("usb-host0");
        nub->setProperty("bus-number", zero);
        if (nub->attach(IOService::getPlatform())) {
            nub->registerService();
            Gts8UsbXhci *host = OSTypeAlloc(Gts8UsbXhci);
            if (host) {
                // The base idle policy the family may read from its controller or provider (see the device loop in hostStats).
                unsigned idle = 0;
                PE_parse_boot_argn("gts8-usb-idle", &idle, sizeof idle);
                if (idle) nub->setProperty("UsbIdlePolicy", 3600000ull, 32);
            }
            if (host && host->init() && (idle_set(host), true) && host->attach(nub)) {
                done = host->start(nub);
                if (!done) host->detach(nub);
                else gHost = host;
            }
            if (!done) OSSafeReleaseNULL(host);
        }
    }
    gts8_usb_stats[7] = (gts8_usb_stats[7] & 0xffff0000u) | (done ? 1u : 2u);
    OSSafeReleaseNULL(ranges); OSSafeReleaseNULL(range); OSSafeReleaseNULL(zero);
    if (!done && nub) OSSafeReleaseNULL(nub);
    return done;
}
// DRAM through the kernel's physical aperture (phystokv), only for addresses pmap manages (pmap_valid_address). v89 panicked in
// pmap_assert_free: the shim kept IOMemoryMaps of DRAM pages, and when the VM freed such a page our mapping was still there. No
// mapping of DRAM is ever created now.
uintptr_t physVa(uint64_t pa) {
    if (pa < 0x80000000ull || !pmap_valid_address(pa)) return 0;
    return uintptr_t(phystokv(pa));
}
// Reads len bytes of DRAM at pa after a clean+invalidate of each line (what the controller wrote; nothing the CPU wrote is lost).
bool readPhys(uint64_t pa, void *out, unsigned len) {
    if (!len || ((pa & 0x3fff) + len) > 0x4000) return false;
    const uintptr_t va = physVa(pa);
    if (!va || physVa(pa + len - 1) != va + len - 1) return false;
    for (uintptr_t a = va & ~63ul; a < va + len; a += 64) __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
    memcpy(out, reinterpret_cast<const void *>(va), len);
    return true;
}
// count contexts of ctx bytes at pa, 8 dwords a line; for an Endpoint Context the TR Dequeue Pointer (dwords 2-3) and DCS (bit 0) spelled out.
void dumpContexts(const char *what, uint64_t pa, unsigned count, unsigned ctx) {
    for (unsigned i = 0; i < count; ++i) {
        uint32_t d[16] = {};
        if (!readPhys(pa + uint64_t(i) * ctx, d, ctx > 64 ? 64 : ctx)) {LOG("xhci: %s context %u at %llx not readable", what, i, pa + uint64_t(i) * ctx); return;}
        LOG("xhci: %s ctx %u @%llx: %08x %08x %08x %08x %08x %08x %08x %08x", what, i, pa + uint64_t(i) * ctx, d[0], d[1], d[2], d[3], d[4], d[5],
            d[6], d[7]);
        if (ctx == 64)
            LOG("xhci: %s ctx %u +32: %08x %08x %08x %08x %08x %08x %08x %08x", what, i, d[8], d[9], d[10], d[11], d[12], d[13], d[14], d[15]);
    }
}
// Event TRBs of interrupter 0 up to its ERDP, read from memory (cache lines invalidated first): each one printed once, at most the 8
// before ERDP whenever ERDP moved. Type (dword 3 bits 15:10), completion code (dword 2 bits 31:24), slot (dword 3 bits 31:24),
// endpoint (bits 20:16), the TRB pointer. Types: 32 transfer, 33 command completion, 34 port status change; codes: 1 success,
// 4 USB transaction error, 5 TRB error, 6 stall, 13 short packet, 17 parameter error, 19 context state error, 21 event ring full.
// The ERST entry (segment base, size) is logged once, with a note if ERDP lies outside it.
unsigned gOkLogs;
void dumpEvents(uint64_t erstba, uint64_t erdp) {
    static bool erstLogged;
    static uint64_t lastDeq;
    const uint64_t deq = erdp & ~0xfull;
    if (!erstLogged) {
        uint32_t erst[4] = {};
        if (readPhys(erstba & ~0x3full, erst, 16)) {
            erstLogged = true;
            const uint64_t base = erst[0] | uint64_t(erst[1]) << 32;
            const uint32_t count = erst[2] & 0xffff;
            LOG("xhci: ERST %llx entry 0: segment %llx, %u TRBs; ERDP %llx %s", erstba, base, count, erdp,
                deq >= base && deq < base + count * 16ull ? "inside" : "OUTSIDE the segment");
        }
    }
    if (!deq || deq == lastDeq) return;
    uint64_t from = deq >= 8 * 16 ? deq - 8 * 16 : deq;
    if (lastDeq && lastDeq < deq && lastDeq > from) from = lastDeq;
    if ((from & ~0x3fffull) != (deq & ~0x3fffull)) from = deq & ~0x3fffull;   // stay in one page
    for (uint64_t at = from; at < deq; at += 16) {
        uint32_t t[4] = {};
        if (!readPhys(at, t, 16)) break;
        LOG("xhci: event @%llx: type %u code %u slot %u ep %u ptr %08x%08x param %06x C %u", at, (t[3] >> 10) & 63u, t[2] >> 24, t[3] >> 24,
            (t[3] >> 16) & 31u, t[1], t[0], t[2] & 0xffffffu, t[3] & 1u);
        // A transfer that did not end in success or short packet: the SMMU context's fault state, the global fault state, and the
        // transfer ring around the TRB it stopped at (what Apple queued: setup / data / status stages).
        const unsigned type = (t[3] >> 10) & 63u, code = t[2] >> 24;
        // A completed Address Device / Configure Endpoint / Evaluate Context command: the command TRB, the Input Context it named
        // (Input Control, Slot, EP0: 3 contexts) and the slot's Output Device Context (Slot, EP0), all as dwords, for the EP0 TR Dequeue
        // Pointer and its DCS bit on both sides (v90: Apple's ring at R, the controller stopped at R + 0x200).
        if (type == 33 && code == 1) {
            uint32_t c[4] = {};
            const uint64_t cmdAt = (t[0] | uint64_t(t[1]) << 32) & ~0xfull;
            const unsigned ctype = readPhys(cmdAt, c, 16) ? (c[3] >> 10) & 63u : 0;
            if (ctype == 11 || ctype == 12 || ctype == 13) {
                const unsigned ctx = (rd(xhciRegs, 0x10) & (1u << 2)) ? 64 : 32, slot = c[3] >> 24;
                const uint64_t input = (c[0] | uint64_t(c[1]) << 32) & ~0xfull;
                LOG("xhci: command @%llx type %u slot %u: %08x %08x %08x %08x; input context %llx (contexts %u bytes)", cmdAt, ctype, slot, c[0], c[1],
                    c[2], c[3], input, ctx);
                dumpContexts("input", input, 3, ctx);
                const uint32_t cap = rd(xhciRegs, 0);
                const vm_offset_t op = xhciRegs + (cap & 0xffu);
                const uint64_t dcbaap = (rd(op, 0x30) | uint64_t(rd(op, 0x34)) << 32) & ~0x3full;
                uint32_t entry[2] = {};
                if (slot && dcbaap && readPhys(dcbaap + 8 * slot, entry, 8)) {
                    const uint64_t output = (entry[0] | uint64_t(entry[1]) << 32) & ~0x3full;
                    LOG("xhci: DCBAA[%u] = %llx", slot, output);
                    dumpContexts("output", output, 2, ctx);
                }
            }
        }
        if (type == 32 && code != 1 && code != 13) {
            if (gSmmuBank != 0xffffffffu) {
                const vm_offset_t cb = smmu + (gSmmuPages + gSmmuBank) * 4096u;
                LOG("xhci: transfer code %u: SMMU bank %u FSR %08x FAR %08x%08x FSYNR0 %08x FSYNR1 %08x | GFSR %08x GFSYNR0 %08x", code, gSmmuBank,
                    rd(cb, 0x58), rd(cb, 0x64), rd(cb, 0x60), rd(cb, 0x68), rd(cb, 0x6c), rd(smmu, 0x48), rd(smmu, 0x50));
            }
            const uint64_t trbAt = (t[0] | uint64_t(t[1]) << 32) & ~0xfull;
            for (uint64_t r = trbAt >= 0x30 ? trbAt - 0x30 : trbAt; r <= trbAt + 0x10; r += 16) {
                uint32_t q[4] = {};
                if (!readPhys(r, q, 16)) break;
                LOG("xhci: ring @%llx%s: %08x %08x %08x %08x (type %u, C %u)", r, r == trbAt ? " (stopped here)" : "", q[0], q[1], q[2], q[3],
                    (q[3] >> 10) & 63u, q[3] & 1u);
            }
            // The request it belongs to: back from the stopped TRB to the nearest Setup TRB (at most 8), decoded.
            for (unsigned back = 0; back <= 8 && trbAt >= 16 * back; ++back) {
                uint32_t q[4] = {};
                if (!readPhys(trbAt - 16 * back, q, 16)) break;
                if (((q[3] >> 10) & 63u) == 2) {
                    LOG("xhci: stopped request (Setup %u TRBs back): bmRequestType %02x bRequest %02x wValue %04x wIndex %04x wLength %u", back,
                        q[0] & 0xff, (q[0] >> 8) & 0xff, q[0] >> 16, q[1] & 0xffff, q[1] >> 16);
                    break;
                }
            }
            // The port and the endpoint at that moment.
            const uint32_t cap = rd(xhciRegs, 0);
            const vm_offset_t op = xhciRegs + (cap & 0xffu);
            LOG("xhci: at the stop: PORTSC %08x/%08x (PLS %u/%u)", rd(op, 0x400), rd(op, 0x410), (rd(op, 0x400) >> 5) & 15u, (rd(op, 0x410) >> 5) & 15u);
        }
        if (type == 32 && (code == 1 || code == 13) && gOkLogs < 200) {
            // What works: successful transfers (type 32, code 1 success / 13 short packet), the residual length in param.
            ++gOkLogs;
            LOG("xhci: transfer ok slot %u ep %u code %u residual %u", t[3] >> 24, (t[3] >> 16) & 31u, code, t[2] & 0xffffffu);
        }
    }
    lastDeq = deq;
}
// USB MIDI (class 1 / subclass 3 streaming interfaces): which interfaces exist, what is attached to each (a kernel driver, a user
// client of CoreMIDI's AppleMIDIUSBDriver running in MIDIServer), the interface's exclusive owner, and whether MIDIServer runs.
// macOS 27's class-compliant USB MIDI driver is the CFPlugin com.apple.AppleMIDIUSBDriver loaded by MIDIServer
// (CoreMIDI.framework/MIDIServer; CoreMIDI also loads DriverKit MIDI drivers); it opens the interface through the IOUSBHost
// user clients. Logged on change, from the stats thread.
void midiStats() {
    char line[300] = {};
    unsigned used = 0, count = 0;
    OSDictionary *m = IOService::serviceMatching("IOUSBHostInterface");
    OSIterator *it = m ? IOService::getMatchingServices(m) : nullptr;
    while (OSObject *o = it ? it->getNextObject() : nullptr) {
        IOService *intf = OSDynamicCast(IOService, o);
        OSNumber *cls = intf ? OSDynamicCast(OSNumber, intf->getProperty("bInterfaceClass")) : nullptr;
        OSNumber *sub = intf ? OSDynamicCast(OSNumber, intf->getProperty("bInterfaceSubClass")) : nullptr;
        if (!cls || !sub || cls->unsigned32BitValue() != 1 || sub->unsigned32BitValue() != 3) continue;
        ++count;
        OSNumber *loc = OSDynamicCast(OSNumber, intf->getProperty("locationID"));
        OSObject *owner = intf->getProperty("UsbExclusiveOwner");
        OSString *ownerName = OSDynamicCast(OSString, owner);
        used += snprintf(line + used, used < sizeof line ? sizeof line - used : 0, " [%s loc %08x owner %s children:", intf->getName(),
                         loc ? loc->unsigned32BitValue() : 0, ownerName ? ownerName->getCStringNoCopy() : (owner ? "?" : "-"));
        OSIterator *kids = intf->getChildIterator(gIOServicePlane);
        while (OSObject *k = kids ? kids->getNextObject() : nullptr) {
            IORegistryEntry *e = OSDynamicCast(IORegistryEntry, k);
            if (e && used < sizeof line) used += snprintf(line + used, sizeof line - used, " %s", e->getMetaClass()->getClassName());
        }
        OSSafeReleaseNULL(kids);
        if (used < sizeof line) used += snprintf(line + used, sizeof line - used, "]");
    }
    OSSafeReleaseNULL(it); OSSafeReleaseNULL(m);
    bool midiServer = false;
    for (int pid = 1; pid < 4000 && !midiServer; ++pid) {
        proc_t p = proc_find(pid);
        if (!p) continue;
        char name[64] = {};
        proc_name(pid, name, sizeof name);
        proc_rele(p);
        midiServer = !strcmp(name, "MIDIServer");
    }
    static uint32_t lastHash = 0xffffffffu;
    uint32_t hash = count * 2654435761u ^ (midiServer ? 0x5a5a5a5au : 0);
    for (unsigned i = 0; i < used && i < sizeof line; ++i) hash = hash * 31 + uint8_t(line[i]);
    if (hash != lastHash) {
        lastHash = hash;
        LOG("midi: %u MIDI streaming interface(s), MIDIServer %s:%s", count, midiServer ? "running" : "not running", line);
    }
}
void hostStats() {
    const uint32_t cap = rd(xhciRegs, 0);
    const vm_offset_t op = xhciRegs + (cap & 0xffu);
    gts8_usb_stats[9] = rd(op, 0); gts8_usb_stats[10] = rd(op, 4);
    const uint32_t p1 = rd(op, 0x400), p2 = rd(op, 0x410);
    if (p1 != gts8_usb_stats[11] || p2 != gts8_usb_stats[12])
        LOG("xhci: PORTSC %08x/%08x -> %08x/%08x (CCS %u/%u, speed %u, PLS %u), USBSTS %08x", gts8_usb_stats[11], gts8_usb_stats[12], p1, p2,
            p1 & 1u, p2 & 1u, (p1 >> 10) & 15u, (p1 >> 5) & 15u, rd(op, 4));
    gts8_usb_stats[11] = p1; gts8_usb_stats[12] = p2;
    gts8_usb_stats[28] = rd(xhciRegs, 4);
    {
        // Interrupter 0 (RTSOFF + 0x20): IMAN, ERDP (bit 3 EHB). The event TRB at ERDP read through a cached mapping, then again after
        // a clean+invalidate of its line: a difference means the controller's writes did not reach the CPU's view (no coherence), which
        // Apple's driver, doing no cache maintenance, cannot see.
        const uint32_t rts = rd(xhciRegs, 0x18) & ~0x1fu, cmd = rd(op, 0), sts = rd(op, 4);
        static bool rtsBad;
        if (!(rts && rts + 0x20 + 32 * 8 <= 0x8000) && !rtsBad) {rtsBad = true; LOG("xhci: RTSOFF %08x outside the window", rd(xhciRegs, 0x18));}
        if (rts && rts + 0x20 + 32 * 8 <= 0x8000) {
            const uint32_t iman = rd(xhciRegs, rts + 0x20);
            const uint64_t erdp = rd(xhciRegs, rts + 0x38) | uint64_t(rd(xhciRegs, rts + 0x3c)) << 32;
            static uint32_t lastIman = 0xffffffffu, lastErdp, lastCmd, lastSts;
            uint32_t before[4] = {}, after[4] = {};
            bool probed = false;
            const uint64_t pa = erdp & ~0xfull;
            if (const uintptr_t va = physVa(pa)) {
                volatile uint32_t *trb = reinterpret_cast<volatile uint32_t *>(va);
                for (unsigned i = 0; i < 4; ++i) before[i] = trb[i];
                __asm__ volatile("dc civac, %0\n dsb sy" :: "r"(trb) : "memory");
                for (unsigned i = 0; i < 4; ++i) after[i] = trb[i];
                probed = true;
                if (memcmp(before, after, sizeof before)) {
                    gts8_usb_stats[48] = gts8_usb_stats[48] + 1;
                    LOG("xhci: event TRB at %llx stale in the cache: %08x %08x %08x %08x -> %08x %08x %08x %08x", pa, before[0], before[1],
                        before[2], before[3], after[0], after[1], after[2], after[3]);
                }
            }
            if (iman != lastIman || uint32_t(erdp) != lastErdp || cmd != lastCmd || sts != lastSts) {
                LOG("xhci: USBCMD %08x USBSTS %08x RTSOFF %x IMAN0 %08x ERDP0 %llx (EHB %u) TRB@ERDP %08x %08x %08x %08x (type %u, C %u)%s", cmd, sts,
                    rts, iman, erdp, unsigned(erdp >> 3) & 1u, after[0], after[1], after[2], after[3], (after[3] >> 10) & 63u, after[3] & 1u,
                    probed ? "" : " (not read)");
                // Every interrupter the controller has (HCSPARAMS1 MaxIntrs, bits 18:8): Apple's driver may put its event rings on others.
                const unsigned intrs = (rd(xhciRegs, 4) >> 8) & 0x7ff;
                for (unsigned i = 0; i < intrs && i < 8 && rts + 0x20 + 32 * i + 0x20 <= 0x8000; ++i) {
                    const uint32_t b = rts + 0x20 + 32 * i;
                    LOG("xhci: interrupter %u: IMAN %08x IMOD %08x ERSTSZ %08x ERSTBA %08x%08x ERDP %08x%08x", i, rd(xhciRegs, b), rd(xhciRegs, b + 4),
                        rd(xhciRegs, b + 8), rd(xhciRegs, b + 0x14), rd(xhciRegs, b + 0x10), rd(xhciRegs, b + 0x1c), rd(xhciRegs, b + 0x18));
                }
                lastIman = iman; lastErdp = uint32_t(erdp); lastCmd = cmd; lastSts = sts;
            }
            gts8_usb_stats[46] = iman; gts8_usb_stats[47] = uint32_t(erdp);
            // (the event TRBs are dumped by the port watch thread every millisecond)
        }
    }
    if (gSmmuBank != 0xffffffffu) gts8_usb_stats[31] = rd(smmu, (gSmmuPages + gSmmuBank) * 4096u + 0x58);
    if (gHost) gts8_usb_stats[15] = (uint32_t)gHost->getPowerState();
    // What the system's stack enumerated: how many devices now, the last one's vendor and product (kept after it leaves).
    OSDictionary *match = IOService::serviceMatching("IOUSBHostDevice");
    OSIterator *devices = match ? IOService::getMatchingServices(match) : nullptr;
    uint32_t count = 0;
    while (OSObject *object = devices ? devices->getNextObject() : nullptr) {
        ++count;
        IORegistryEntry *entry = OSDynamicCast(IORegistryEntry, object);
        OSNumber *vendor = entry ? OSDynamicCast(OSNumber, entry->getProperty("idVendor")) : nullptr;
        OSNumber *product = entry ? OSDynamicCast(OSNumber, entry->getProperty("idProduct")) : nullptr;
        if (vendor && product) gts8_usb_stats[14] = vendor->unsigned32BitValue() << 16 | (product->unsigned32BitValue() & 0xffffu);
    }
    if (count != gts8_usb_stats[13]) {
        LOG("devices: %u (last %04x:%04x)", count, gts8_usb_stats[14] >> 16, gts8_usb_stats[14] & 0xffff);
        // Apple's port objects (AppleUSBHostPort and subclasses: root and hub ports): their number, string and boolean properties,
        // for the power budget and the port policy behind the suspends right after a reset (at most 60 lines a change).
        static const char *const kPropClasses[2] = {"AppleUSBHostPort", "IOUSBHostDevice"};
        unsigned plines = 0;
        for (const char *propClass : kPropClasses) {
        OSDictionary *pm = IOService::serviceMatching(propClass);
        OSIterator *ports = pm ? IOService::getMatchingServices(pm) : nullptr;
        while (OSObject *o = ports ? ports->getNextObject() : nullptr) {
            IORegistryEntry *e = OSDynamicCast(IORegistryEntry, o);
            OSDictionary *props = e ? e->dictionaryWithProperties() : nullptr;
            OSCollectionIterator *ki = props ? OSCollectionIterator::withCollection(props) : nullptr;
            char line[240]; unsigned used = 0;
            used += snprintf(line, sizeof line, "%s:", e ? e->getName() : "?");
            while (OSSymbol *k = ki ? OSDynamicCast(OSSymbol, ki->getNextObject()) : nullptr) {
                OSObject *v = props->getObject(k);
                char item[96] = {};
                if (OSNumber *n = OSDynamicCast(OSNumber, v)) snprintf(item, sizeof item, " %s=%llu", k->getCStringNoCopy(), n->unsigned64BitValue());
                else if (OSBoolean *b = OSDynamicCast(OSBoolean, v)) snprintf(item, sizeof item, " %s=%s", k->getCStringNoCopy(), b->isTrue() ? "yes" : "no");
                else if (OSString *str = OSDynamicCast(OSString, v)) snprintf(item, sizeof item, " %s=%s", k->getCStringNoCopy(), str->getCStringNoCopy());
                else continue;
                const size_t len = strlen(item);
                if (used + len >= sizeof line - 1) {if (plines < 90) {++plines; LOG("port props %s", line);} used = 0; line[0] = 0;}
                strlcat(line, item, sizeof line); used = strlen(line);
            }
            if (used && plines < 90) {++plines; LOG("port props %s", line);}
            OSSafeReleaseNULL(ki); OSSafeReleaseNULL(props);
        }
        OSSafeReleaseNULL(ports); OSSafeReleaseNULL(pm);
        }
    }
    gts8_usb_stats[13] = count;
    {
        // v99: Apple sends SET_FEATURE(PORT_SUSPEND) to a hub port right after the device's reset (and set the root port to U3 6 ms
        // after Address Device in v98), so the device's first GET_DESCRIPTOR meets a suspended device. IOUSBHostFamily names its power
        // states Off, Sleep, Suspended, On (the controller sits at 3), defers enumeration "due to current power state", and idles a
        // device into Suspended. Every second: the power state of the root domain, of each port object and of each USB device, logged
        // on change; with gts8-usb-portpm (default 1) a port or device below On while something is connected on it gets makeUsable()
        // (the power management device desire for its highest state), at most once a second each.
        static uint32_t lastRoot = 0xffffffffu;
        IOPMrootDomain *root = IOService::getPMRootDomain();
        const uint32_t rootState = root ? uint32_t(root->getPowerState()) : 0xffu;
        if (rootState != lastRoot) {LOG("pm: root domain power state %u", rootState); lastRoot = rootState;}
        static unsigned portpm = 2;
        if (portpm == 2) {portpm = 0; PE_parse_boot_argn("gts8-usb-portpm", &portpm, sizeof portpm);}
        // v104: every USB object's power parent is IOPMrootDomain. IOService::joinPMtree hands a driver to the platform expert, whose
        // generic PMRegisterDevice (IOPlatformExpert.cpp) puts it under the root domain; Apple's ARM platform expert follows the
        // provider instead. With gts8-usb-pmtree=1 (default) each USB port, USB device and hub driver hanging off the root domain is
        // moved under its nearest service-plane ancestor that is itself in the power tree (port -> controller, device -> its port,
        // hub driver -> its device, hub port -> the hub driver): addPowerChild there first, then removePowerChild from the root
        // domain only if that worked. Once per object, each logged.
        static unsigned pmtree = 2;
        if (pmtree == 2) {pmtree = 0; PE_parse_boot_argn("gts8-usb-pmtree", &pmtree, sizeof pmtree);}
        {
            static bool said;
            static unsigned passes;
            // The log ring is 1 MiB: say it at the first pass and every 30th (about a minute) so that a late log still shows it.
            if (!said || !(++passes % 30)) {
                said = true;
                LOG("pm: tree pass %u: gts8-usb-pmtree=%u, root domain %p, controller %p, moved %u, left %u", passes, pmtree, root, gHost,
                    gts8_usb_stats[59], gts8_usb_stats[60]);
            }
        }
        if (pmtree && root) {
            // Each object's decision is logged once (by object pointer): moved, or why not.
            static const void *seen[64];
            auto once = [](const void *obj) -> bool {
                for (const void *&slot : seen) {if (slot == obj) return false; if (!slot) {slot = obj; return true;}}
                return false;
            };
            static const char *const kTreeClasses[4] = {"AppleUSBHostPort", "IOUSBHostDevice", "AppleUSBHub", "AppleUSBHostPort"};
            for (const char *cls : kTreeClasses) {
                OSDictionary *m = IOService::serviceMatching(cls);
                OSIterator *it = m ? IOService::getMatchingServices(m) : nullptr;
                while (OSObject *o = it ? it->getNextObject() : nullptr) {
                    IOService *svc = OSDynamicCast(IOService, o);
                    if (!svc) continue;
                    // Its power-plane parents: the IOPowerConnection objects, whose own parent is the power parent.
                    IORegistryEntry *toRoot = nullptr;
                    const char *firstParent = "none", *firstConn = "none";
                    OSIterator *pp = svc->getParentIterator(gIOPowerPlane);
                    while (OSObject *c = pp ? pp->getNextObject() : nullptr) {
                        IORegistryEntry *conn = OSDynamicCast(IORegistryEntry, c);
                        IORegistryEntry *pe = conn ? conn->getParentEntry(gIOPowerPlane) : nullptr;
                        if (conn && !strcmp(firstConn, "none")) firstConn = conn->getMetaClass()->getClassName();
                        if (pe && !strcmp(firstParent, "none")) firstParent = pe->getMetaClass()->getClassName();
                        if (pe && pe == static_cast<IORegistryEntry *>(root)) toRoot = conn;
                    }
                    if (toRoot) toRoot->retain();
                    OSSafeReleaseNULL(pp);
                    if (!toRoot) {
                        if (once(svc)) {gts8_usb_stats[60] = gts8_usb_stats[60] + 1; LOG("pm: tree: %s %s not under the root domain (connection %s, parent %s): left", cls, svc->getName(), firstConn, firstParent);}
                        continue;
                    }
                    IOPowerConnection *conn = OSDynamicCast(IOPowerConnection, toRoot);
                    // The nearest ancestor that is in the power tree (has a power-plane parent of its own, or is the controller).
                    IOService *parent = nullptr;
                    for (IOService *up = svc->getProvider(); up && !parent; up = up->getProvider()) {
                        if (up == static_cast<IOService *>(root)) break;
                        OSIterator *upp = up->getParentIterator(gIOPowerPlane);
                        const bool inTree = upp && upp->getNextObject();
                        OSSafeReleaseNULL(upp);
                        if (inTree || up == gHost) parent = up;
                    }
                    if (!parent || !conn) {
                        if (once(svc)) {
                            gts8_usb_stats[60] = gts8_usb_stats[60] + 1;
                            LOG("pm: tree: %s %s under the root domain but %s: left", cls, svc->getName(),
                                !conn ? "its connection is not an IOPowerConnection" : "no provider of it is in the power tree");
                        }
                        toRoot->release();
                        continue;
                    }
                    const IOReturn added = parent->addPowerChild(svc);
                    IOReturn removed = kIOReturnNotAttached;
                    if (added == kIOReturnSuccess) removed = root->removePowerChild(conn);
                    gts8_usb_stats[59] = gts8_usb_stats[59] + 1;
                    LOG("pm: %s %s moved from IOPMrootDomain to %s %s: addPowerChild %x, removePowerChild %x", cls, svc->getName(),
                        parent->getMetaClass()->getClassName(), parent->getName(), added, removed);
                    toRoot->release();
                }
                OSSafeReleaseNULL(it); OSSafeReleaseNULL(m);
            }
        }
        static const char *const kPmClasses[2] = {"AppleUSBHostPort", "IOUSBHostDevice"};
        for (const char *cls : kPmClasses) {
            OSDictionary *m = IOService::serviceMatching(cls);
            OSIterator *it = m ? IOService::getMatchingServices(m) : nullptr;
            unsigned index = 0;
            while (OSObject *o = it ? it->getNextObject() : nullptr) {
                IOService *svc = OSDynamicCast(IOService, o);
                if (!svc) continue;
                const unsigned state = unsigned(svc->getPowerState());
                static uint32_t lastState[2][16];
                const unsigned c = cls[0] == 'A' ? 0 : 1;
                if (index < 16 && lastState[c][index] != state + 1) {
                    lastState[c][index] = state + 1;
                    OSNumber *loc = OSDynamicCast(OSNumber, svc->getProperty("locationID"));
                    // The object's own table: the highest state it reports for a fully powered domain (maxCapabilityForDomainState with every
                    // flag), and its power parent's state (v102: is 2 already this object's top state, or a cap?).
                    const unsigned top = unsigned(svc->maxCapabilityForDomainState(~IOPMPowerFlags(0)));
                    unsigned parentState = 0xff;
                    const char *parentName = "-";
                    OSIterator *pp = svc->getParentIterator(gIOPowerPlane);
                    if (IORegistryEntry *conn = pp ? OSDynamicCast(IORegistryEntry, pp->getNextObject()) : nullptr) {
                        if (IOService *parent = OSDynamicCast(IOService, conn->getParentEntry(gIOPowerPlane))) {
                            parentState = unsigned(parent->getPowerState());
                            parentName = parent->getMetaClass()->getClassName();
                        }
                    }
                    OSSafeReleaseNULL(pp);
                    // AppleUSBHostPort keeps its own view (26C5035r disassembly): +680 its current power state (setPowerStateGated,
                    // maxCapabilityForDomainState), +696 the power floor and +700 the floor sessions (setPowerFloorGated), +664 its controller.
                    uint32_t own = 0, floor = 0, sessions = 0;
                    if (c == 0) {
                        const uint8_t *raw = reinterpret_cast<const uint8_t *>(svc);
                        memcpy(&own, raw + 680, 4); memcpy(&floor, raw + 696, 4); memcpy(&sessions, raw + 700, 4);
                    }
                    LOG("pm: %s %s (%s) location %08x power state %u (top %u, power parent %s %u, own %u floor %u sessions %u)", cls, svc->getName(),
                        svc->getMetaClass()->getClassName(), loc ? loc->unsigned32BitValue() : 0, state, top, parentName, parentState, own, floor, sessions);
                }
                // Connected: a device object exists, or the port reports a connection (UsbPortStatus / kUSBHostPortPropertyConnected
                // are not published, so a port is taken as connected when a device below it exists: its first child).
                bool connected = c == 1;
                if (!connected) {
                    OSIterator *kids = svc->getChildIterator(gIOServicePlane);
                    connected = kids && kids->getNextObject();
                    OSSafeReleaseNULL(kids);
                }
                // v102: Apple stops the new device's EP0 0.3 ms after Address Device and sends PORT_SUSPEND to its hub port before
                // the first GET_DESCRIPTOR, as if its idle policy were 0 ms ("base idle policy %d ms", "consensus idle policy timeout").
                // UsbIdlePolicy (ms; Apple merges 1000 into billboard devices) set to one hour on every port and device object
                // (gts8-usb-idle=0 leaves it).
                static unsigned idle = 2;
                if (idle == 2) {idle = 0; PE_parse_boot_argn("gts8-usb-idle", &idle, sizeof idle);}
                if (idle && !svc->getProperty("UsbIdlePolicy")) {
                    svc->setProperty("UsbIdlePolicy", 3600000ull, 32);
                    LOG("pm: %s %s: UsbIdlePolicy set to 3600000 ms", cls, svc->getName());
                }
                if (portpm && connected && state < 3) {
                    // v101: makeUsable (the PM device desire) left the hub device at 2 and its ports at 1 for 30 s. Also the driver desire
                    // (changePowerStateTo 3: the floor the idle timer may not go below) and, once per object, the temporary clamp on.
                    static void *clamped[32];
                    bool first = true;
                    for (void *&slot : clamped) {if (slot == svc) {first = false; break;} if (!slot) {slot = svc; break;}}
                    const IOReturn r1 = svc->changePowerStateToPriv(3), r2 = svc->changePowerStateTo(3), r3 = first ? svc->temporaryPowerClampOn() : 0;
                    LOG("pm: %s %s power state %u with a device: changePowerStateToPriv(3) %x, changePowerStateTo(3) %x%s %x", cls, svc->getName(),
                        state, r1, r2, first ? ", temporaryPowerClampOn" : "", r3);
                }
                ++index;
            }
            OSSafeReleaseNULL(it); OSSafeReleaseNULL(m);
        }
    }
    {
        // Mass storage: BOT and UAS drivers attached, and the IOMedia count (internal UFS media included), logged on change.
        auto countOf = [](const char *cls) -> uint32_t {
            OSDictionary *m = IOService::serviceMatching(cls);
            OSIterator *it = m ? IOService::getMatchingServices(m) : nullptr;
            uint32_t n = 0;
            while (it && it->getNextObject()) ++n;
            OSSafeReleaseNULL(it); OSSafeReleaseNULL(m);
            return n;
        };
        const uint32_t bot = countOf("IOUSBMassStorageDriver"), uas = countOf("IOUSBMassStorageUASDriver"), media = countOf("IOMedia"),
                       hubs = countOf("AppleUSBHub");
        const uint32_t word = bot | uas << 8 | hubs << 16 | media << 24;
        if (word != gts8_usb_stats[57]) LOG("storage: BOT drivers %u, UAS drivers %u, USB hubs %u, IOMedia %u", bot, uas, hubs, media);
        gts8_usb_stats[57] = word;
    }
    OSSafeReleaseNULL(devices); OSSafeReleaseNULL(match);
}
// ---- Coherence shim (gts8-usb-shim, default 1) ----
// v87/v88: Enable Slot and Address Device complete, but the first EP0 transfer never runs: the controller stops at a TRB it reads as
// empty (cycle bit not matching) and Apple ends it (code 27). AppleUSBXHCI does no cache maintenance (Apple's fabric is coherent).
// Here, every millisecond while a port has a device: each enabled endpoint's transfer ring page (found from the output device
// contexts: DCBAAP -> DCBAA[slot] -> endpoint context TR Dequeue Pointer) is compared with the copy taken last time in the CPU's
// view; changed TRBs are cleaned to memory (DC CVAC, never invalidate: nothing Apple wrote is lost), the data buffers of new transfer
// TRBs are cleaned (OUT) or cleaned and invalidated (IN, so that the CPU later reads what the controller wrote), and the endpoint's
// doorbell is rung again so that the controller fetches the TRBs it may have read stale (ringing with nothing new is harmless).
// The output contexts are only read (the controller writes them; their lines are invalidated first).
uintptr_t shimVa(uint64_t pa) {return physVa(pa);}
void cacheOp(uintptr_t va, uint64_t len, bool invalidate) {
    for (uintptr_t a = va & ~63ul; a < va + len; a += 64) {
        if (invalidate) __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
        else __asm__ volatile("dc cvac, %0" :: "r"(a) : "memory");
    }
}
// A physical range in 16 KiB pieces.
void cachePhys(uint64_t pa, uint64_t len, bool invalidate) {
    while (len) {
        const uint64_t n = 0x4000 - (pa & 0x3fff) < len ? 0x4000 - (pa & 0x3fff) : len;
        const uintptr_t va = shimVa(pa);
        if (va) cacheOp(va, n, invalidate);
        pa += n; len -= n;
    }
}
// A ring is followed from the endpoint's TR Dequeue Pointer (exact address, DCS masked) forward, at most 64 TRBs, up to and including a
// Link TRB (type 6), and never past its 16 KiB page. (v89 scanned the whole 16 KiB page and took Apple's other structures in it, page
// pointer lists, for TRBs.)
constexpr unsigned kShimTrbs = 64;
struct ShimRing {uint32_t slot, dci; uint64_t start; uint8_t *copy;};
ShimRing gRings[16];
unsigned gShimLogs;
void shimRing(ShimRing &r, unsigned epType, bool running) {
    const uintptr_t va = shimVa(r.start);
    if (!va) return;
    const unsigned room = unsigned((0x4000 - (r.start & 0x3fff)) / 16), count = room < kShimTrbs ? room : kShimTrbs;
    const uint8_t *now = reinterpret_cast<const uint8_t *>(va);
    bool changed = false;
    for (unsigned i = 0; i < count; ++i) {
        const unsigned off = i * 16;
        uint32_t t[4];
        memcpy(t, now + off, 16);
        const unsigned type = (t[3] >> 10) & 63u;
        if (memcmp(now + off, r.copy + off, 16)) {
            changed = true;
            memcpy(r.copy + off, now + off, 16);
            // Normal, Data stage, Isoch: the buffer (not immediate data, IDT bit 6). Direction: a Data stage's DIR (bit 16), else the
            // endpoint type (5-7 IN).
            if ((type == 1 || type == 3 || type == 5) && !(t[3] & (1u << 6))) {
                const uint64_t buf = t[0] | uint64_t(t[1]) << 32;
                const uint32_t len = t[2] & 0x1ffffu;
                const bool in = type == 3 ? (t[3] >> 16) & 1u : epType >= 5;
                if (buf && len) {cachePhys(buf, len, in); gts8_usb_stats[52] = gts8_usb_stats[52] + 1;}
            }
            cacheOp(va + off, 16, false);
            if (gShimLogs < 40) {
                ++gShimLogs;
                LOG("shim: slot %u dci %u TRB @%llx: %08x %08x %08x %08x (type %u, C %u)", r.slot, r.dci, r.start + off, t[0], t[1], t[2], t[3],
                    type, t[3] & 1u);
            }
        }
        if (type == 6) break;   // Link TRB: the segment ends here
    }
    if (!changed) return;
    __asm__ volatile("dsb sy" ::: "memory");
    gts8_usb_stats[50] = gts8_usb_stats[50] + 1;
    const uint32_t dboff = rd(xhciRegs, 0x14) & ~3u;
    // Only a running endpoint: a stopped or halted one is Apple's to restart (its stop / Set TR Dequeue sequence must not be crossed).
    if (running && dboff && dboff + 4 * 64 <= 0x8000) {wr(xhciRegs, dboff + 4 * r.slot, r.dci); gts8_usb_stats[51] = gts8_usb_stats[51] + 1;}
}
void shimTrack(uint32_t slot, uint32_t dci, uint64_t start) {
    for (ShimRing &r : gRings) if (r.copy && r.slot == slot && r.dci == dci && r.start == start) return;
    ShimRing *use = nullptr;
    for (ShimRing &r : gRings) if (r.copy && r.slot == slot && r.dci == dci) {use = &r; break;}
    if (!use) for (ShimRing &r : gRings) if (!r.copy) {use = &r; break;}
    if (!use) return;
    if (!use->copy) use->copy = static_cast<uint8_t *>(IOMallocZero(kShimTrbs * 16));
    if (!use->copy) return;
    bzero(use->copy, kShimTrbs * 16);   // every non-zero TRB counts as new the first time
    use->slot = slot; use->dci = dci; use->start = start;
    unsigned n = 0;
    for (ShimRing &r : gRings) n += r.copy && r.start;
    gts8_usb_stats[53] = n;
    if (gShimLogs < 40) {++gShimLogs; LOG("shim: tracking slot %u dci %u ring at %llx", slot, dci, start);}
}
void shimPass() {
    const uint32_t cap = rd(xhciRegs, 0);
    const vm_offset_t op = xhciRegs + (cap & 0xffu);
    const uint64_t dcbaap = (rd(op, 0x30) | uint64_t(rd(op, 0x34)) << 32) & ~0x3full;
    if (!dcbaap) return;
    const unsigned ctx = (rd(xhciRegs, 0x10) & (1u << 2)) ? 64 : 32;
    const uintptr_t dva = shimVa(dcbaap);
    if (!dva) return;
    cacheOp(dva, 8 * 9, true);   // CPU-written: clean and invalidate keeps it
    for (uint32_t slot = 1; slot <= 8; ++slot) {
        const uint64_t devctx = *reinterpret_cast<volatile uint64_t *>(dva + 8 * slot) & ~0x3full;
        if (!devctx) continue;
        const uintptr_t cva = shimVa(devctx);
        if (!cva) continue;
        cacheOp(cva, ctx * 32, true);   // the output context: written by the controller only
        for (uint32_t dci = 1; dci < 32; ++dci) {
            const volatile uint32_t *ep = reinterpret_cast<const volatile uint32_t *>(cva + ctx * dci);
            if (!(ep[0] & 7u)) continue;   // disabled
            const uint64_t deq = (ep[2] | uint64_t(ep[3]) << 32) & ~0xfull;
            if (!deq) continue;
            if (gShimLogs < 40) {
                static uint64_t lastRaw[9][32];
                const uint64_t raw = ep[2] | uint64_t(ep[3]) << 32;
                if (lastRaw[slot][dci] != raw) {
                    lastRaw[slot][dci] = raw;
                    ++gShimLogs;
                    LOG("shim: slot %u dci %u output EP context: state %u type %u TR Dequeue %llx DCS %u (dwords %08x %08x %08x %08x %08x)", slot, dci,
                        ep[0] & 7u, (ep[1] >> 3) & 7u, raw & ~0xfull, unsigned(raw & 1u), ep[0], ep[1], ep[2], ep[3], ep[4]);
                }
            }
            shimTrack(slot, dci, deq);
            for (ShimRing &r : gRings) if (r.copy && r.slot == slot && r.dci == dci) shimRing(r, (ep[1] >> 3) & 7u, (ep[0] & 7u) == 1);
        }
    }
}
// Port watch: PORTSC 1 and 2 sampled every millisecond, each change logged with a millisecond timestamp (with PORTPMSC/PORTLI),
// at most 2000 lines; the event TRBs are dumped from here too. v92: after the connect PORTSC reads 0x0e000663 (PED 1, FS, PLS 3 = U3) through every attempt, and a USB 2 port
// in U3 runs no transfers. gts8-usb-u0 (default 1): a connected, enabled port seen in U3 is resumed as xHCI 4.15.2.3 has software do
// it for USB 2: PLS = Resume (15) with LWS, 20 ms, then PLS = U0 with LWS; at most once a second per port, each logged; only before
// the first device is enumerated.
// Transfer completions per (slot, endpoint): success, short packet, other (with the last other code), for isochronous audio.
struct EpCounts {uint8_t slot, ep, lastCode, used; uint32_t ok, shortPkt, other;};
EpCounts gEp[32];
void epCount(unsigned slot, unsigned ep, unsigned code) {
    EpCounts *e = nullptr;
    for (EpCounts &c : gEp) {if (c.used && c.slot == slot && c.ep == ep) {e = &c; break;} if (!c.used && !e) e = &c;}
    if (!e) return;
    if (!e->used) {e->used = 1; e->slot = uint8_t(slot); e->ep = uint8_t(ep);}
    if (code == 1) ++e->ok; else if (code == 13) ++e->shortPkt; else {++e->other; e->lastCode = uint8_t(code);}
}
void epSummary() {
    char line[256] = {};
    unsigned used = 0;
    for (const EpCounts &c : gEp) {
        if (!c.used) continue;
        used += snprintf(line + used, used < sizeof line ? sizeof line - used : 0, " %u/%u:%u/%u/%u(%u)", c.slot, c.ep, c.ok, c.shortPkt, c.other,
                         c.lastCode);
        if (used >= sizeof line - 24) {LOG("endpoints:%s", line); used = 0; line[0] = 0;}
    }
    if (used) LOG("endpoints (slot/ep: ok/short/other(last code)):%s", line);
}
constexpr uint32_t kPortRO = 1u << 0 | 1u << 3 | 0xfu << 10 | 1u << 30, kPortRWS = 0xfu << 5 | 1u << 9 | 3u << 14 | 7u << 25;
uint64_t msNow() {uint64_t ns; absolutetime_to_nanoseconds(mach_absolute_time(), &ns); return ns / 1000000;}
void portWrite(vm_offset_t reg, uint32_t pls) {
    const uint32_t v = rd(reg, 0);
    const uint32_t keep = ((v & kPortRO) | (v & kPortRWS) | (1u << 16)) & ~(0xfu << 5);
    wr(reg, 0, keep | ((pls & 15u) << 5));   // LWS with the new PLS; no RW1C bit set
}
void portThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "gts8-usb-port");
    unsigned u0 = 1;
    PE_parse_boot_argn("gts8-usb-u0", &u0, sizeof u0);
    LOG("port: watch every 1 ms, U3 resume %s (gts8-usb-u0)", u0 ? "on" : "off");
    uint32_t last[2] = {0xffffffffu, 0xffffffffu};
    uint64_t lastResume[2] = {};
    unsigned lines = 0;
    for (;;) {
        const uint32_t cap = rd(xhciRegs, 0);
        const vm_offset_t op = xhciRegs + (cap & 0xffu);
        for (unsigned p = 0; p < 2; ++p) {
            const vm_offset_t reg = op + 0x400 + 0x10 * p;
            const uint32_t v = rd(reg, 0);
            if (v != last[p] && lines < 2000) {
                ++lines;
                LOG("port %u @%llu ms: PORTSC %08x (CCS %u PED %u PR %u PLS %u PP %u speed %u CSC %u PEC %u PRC %u PLC %u) PMSC %08x LI %08x", p + 1,
                    msNow(), v, v & 1u, (v >> 1) & 1u, (v >> 4) & 1u, (v >> 5) & 15u, (v >> 9) & 1u, (v >> 10) & 15u, (v >> 17) & 1u, (v >> 18) & 1u,
                    (v >> 21) & 1u, (v >> 22) & 1u, rd(reg, 4), rd(reg, 8));
            }
            last[p] = v;
            // Only while nothing on the bus has been enumerated yet (no IOUSBHostDevice): v97 forced a hub that Apple had put into
            // selective suspend (no devices behind it) back to U0; Apple, believing it suspended, no longer polled its status-change
            // endpoint, and the suspended-hub remote wakeup that would report a new device never came. Once a device exists, Apple's
            // own suspend and resume run untouched.
            if (u0 && gts8_usb_stats[13] == 0 && (v & 3u) == 3u && ((v >> 5) & 15u) == 3u && !(v & (1u << 4))) {
                const uint64_t now = msNow();
                if (now - lastResume[p] >= 1000) {
                    lastResume[p] = now;
                    portWrite(reg, 15);
                    IOSleep(20);
                    portWrite(reg, 0);
                    IOSleep(2);
                    LOG("port %u @%llu ms: U3 -> resume -> U0 written, PORTSC now %08x", p + 1, msNow(), rd(reg, 0));
                }
            }
        }
        {
            // An interrupter other than 0 with IMAN.IP set for more than 50 ms: nobody handles it (logged at most every 5 s).
            static uint64_t pendingSince[4], lastSaid[4];
            const uint32_t rts = rd(xhciRegs, 0x18) & ~0x1fu;
            for (unsigned i = 1; i < 4 && rts && rts + 0x20 + 32 * i + 0x20 <= 0x8000; ++i) {
                const uint32_t iman = rd(xhciRegs, rts + 0x20 + 32 * i);
                const uint64_t now = msNow();
                if (!(iman & 1u)) {pendingSince[i] = 0; continue;}
                if (!pendingSince[i]) pendingSince[i] = now;
                // Pending: run the interrupter's handler now (it acknowledges IMAN.IP and consumes the events). Once a millisecond at most.
                if (Gts8UsbNub::kick(int(i))) gts8_usb_stats[55] = gts8_usb_stats[55] + 1;
                else gts8_usb_stats[56] = gts8_usb_stats[56] + 1;
                if (now - pendingSince[i] > 50 && now - lastSaid[i] > 5000) {
                    lastSaid[i] = now;
                    LOG("xhci: interrupter %u IMAN %08x pending for %llu ms, ERDP %08x%08x", i, iman, now - pendingSince[i],
                        rd(xhciRegs, rts + 0x20 + 32 * i + 0x1c), rd(xhciRegs, rts + 0x20 + 32 * i + 0x18));
                }
            }
        }
        {
            // Event TRBs within a millisecond of their consumption (Apple reuses rings; a dump a second later may read zeros).
            const uint32_t rts = rd(xhciRegs, 0x18) & ~0x1fu;
            if (rts && rts + 0x40 <= 0x8000) {
                const uint64_t erdp = rd(xhciRegs, rts + 0x38) | uint64_t(rd(xhciRegs, rts + 0x3c)) << 32;
                dumpEvents(rd(xhciRegs, rts + 0x30) | uint64_t(rd(xhciRegs, rts + 0x34)) << 32, erdp);
            }
            // Interrupter 1 (Apple's transfer completions): the events consumed since the last look, at most 600 lines: slot, endpoint,
            // code, residual length. A hub's status-change endpoint completing (a short IN on its interrupt endpoint) shows a port change.
            if (rts && rts + 0x60 <= 0x8000) {
                static uint64_t last1;
                static unsigned lines1;
                const uint64_t deq = (rd(xhciRegs, rts + 0x58) | uint64_t(rd(xhciRegs, rts + 0x5c)) << 32) & ~0xfull;
                if (deq && deq != last1) {
                    uint64_t from = last1 && last1 < deq && deq - last1 <= 64 * 16 ? last1 : (deq >= 16 * 4 ? deq - 16 * 4 : deq);
                    if ((from & ~0x3fffull) != (deq & ~0x3fffull)) from = deq & ~0x3fffull;
                    for (uint64_t at = from; at < deq; at += 16) {
                        uint32_t t[4] = {};
                        if (!readPhys(at, t, 16)) break;
                        // Per-endpoint transfer completion counts (all events, also past the line cap): for isochronous audio,
                        // success / short packet against errors (14 ring underrun, 15 ring overrun, 23 missed service, 4 transaction,
                        // 6 stall, 26 stopped ...); logged every 10 s by epSummary().
                        if (((t[3] >> 10) & 63u) == 32) epCount(t[3] >> 24, (t[3] >> 16) & 31u, t[2] >> 24);
                        if (lines1 >= 1500) continue;
                        ++lines1;
                        LOG("xhci: i1 event @%llx: type %u code %u slot %u ep %u residual %u ptr %08x%08x", at, (t[3] >> 10) & 63u, t[2] >> 24,
                            t[3] >> 24, (t[3] >> 16) & 31u, t[2] & 0xffffffu, t[1], t[0]);
                        // An EP0 transfer event (DCI 1): the request it ended, from the nearest Setup TRB before the event's TRB (v98: the
                        // hub's class requests, e.g. SET_FEATURE PORT_SUSPEND = 23 03 0002 <port>, and every device's requests).
                        if (((t[3] >> 10) & 63u) == 32 && ((t[3] >> 16) & 31u) == 1) {
                            const uint64_t trbAt = (t[0] | uint64_t(t[1]) << 32) & ~0xfull;
                            for (unsigned back = 0; back <= 4 && trbAt >= 16 * back; ++back) {
                                uint32_t q[4] = {};
                                if (!readPhys(trbAt - 16 * back, q, 16)) break;
                                if (((q[3] >> 10) & 63u) == 2) {
                                    LOG("xhci: i1   slot %u request %02x %02x wValue %04x wIndex %04x wLength %u -> code %u", t[3] >> 24, q[0] & 0xff,
                                        (q[0] >> 8) & 0xff, q[0] >> 16, q[1] & 0xffff, q[1] >> 16, t[2] >> 24);
                                    break;
                                }
                            }
                        }
                    }
                }
                if (deq) last1 = deq;
            }
        }
        {
            static uint64_t lastSummary;
            const uint64_t now = msNow();
            if (now - lastSummary >= 10000) {lastSummary = now; epSummary();}
        }
        IOSleep(1);
    }
}
void shimThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "gts8-usb-shim");
    for (;;) {
        const bool device = (gts8_usb_stats[11] & 1u) || (gts8_usb_stats[12] & 1u);
        if (gts8_usb_stats[0] == 12 && device) {shimPass(); IOSleep(1);}
        else IOSleep(50);
    }
}
bool bringUp() {
    stage(1);
    // The whole xHCI window (0x0-0x7fff): the runtime registers may lie past the first page. v84: an edit put the QSCRATCH map into
    // this line's comment, so scratch stayed 0 and the start stopped at stage -1; each map is now its own statement and logged.
    globals = ml_io_map(kGlobals, 0x1000);
    xhciRegs = ml_io_map(kCore, 0x8000);
    scratch = ml_io_map(kQscratch & ~0xfffull, 0x1000);
    hsphy = ml_io_map(kHsPhy, 0x1000);
    const vm_offset_t eud = ml_io_map(kEud, 0x1000);
    if (!gcc || !tlmm || !globals || !xhciRegs || !scratch || !hsphy || !smmu || !eud) {
        LOG("map: gcc %lx tlmm %lx globals %lx xhci %lx scratch %lx hsphy %lx smmu %lx eud %lx", (unsigned long)gcc, (unsigned long)tlmm,
            (unsigned long)globals, (unsigned long)xhciRegs, (unsigned long)scratch, (unsigned long)hsphy, (unsigned long)smmu, (unsigned long)eud);
        stage(-1); return false;
    }
    scratch += kQscratch & 0xfff;
    gts8_usb_stats[5] = rd(eud, 0);
    if (gts8_usb_stats[5] & 1u) LOG("EUD is enabled (%08x): the HS lines may be held by the debug hub", gts8_usb_stats[5]);
    stage(2);
    if (!powerRails()) LOG("rails: not confirmed on, going on");
    stage(3);
    if (!gdscOn(0x49004)) {LOG("gdsc usb30_prim stays off (%08x)", gts8_usb_stats[3]); stage(-3); return false;}
    stage(4);
    if (!clocksAndResets()) {stage(-4); return false;}
    stage(5);
    if (!smmuIdentity()) {stage(-5); return false;}
    stage(6);
    hsPhyInit();
    IOSleep(2);
    glueHost();
    stage(7);
    const uint32_t id = rd(globals, 0x120);
    gts8_usb_stats[1] = id;
    if ((id & 0xffff0000u) != 0x55330000u && (id & 0xffff0000u) != 0x33310000u && (id & 0xffff0000u) != 0x33320000u) {
        LOG("core: GSNPSID %08x is not a DWC3", id); stage(-7); return false;
    }
    coreHost();
    {
        // GSBUSCFG0 (0xc100): bits 31:16 are the AXI cache attributes of the core's data/descriptor reads and writes (REQINFO).
        // gts8-usb-cache=<hex 16 bits> sets them (an experiment for coherence; the SMMU context's write-back attributes are the default way).
        const uint32_t before = rd(globals, 0x100);
        unsigned cache = 0;
        if (PE_parse_boot_argn("gts8-usb-cache", &cache, sizeof cache)) wr(globals, 0x100, (before & 0xffffu) | (cache & 0xffffu) << 16);
        gts8_usb_stats[49] = rd(globals, 0x100);
        LOG("core: GSBUSCFG0 %08x -> %08x, GSBUSCFG1 %08x", before, gts8_usb_stats[49], rd(globals, 0x104));
    }
    stage(8);
    LOG("core %08x in host mode: GCTL %08x GUSB2PHYCFG %08x HCSPARAMS1 %08x, HS PHY %06x", id, gts8_usb_stats[29], gts8_usb_stats[30],
        rd(xhciRegs, 4), gts8_usb_stats[6]);
    return true;
}
// The 1 s statistics and registry passes (device counts, port properties, power states and the opt-in power experiments), on a
// thread of their own so that an IOKit call that blocks there cannot stop the CC watch, the boost or its protections.
void statsThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "gts8-usb-stats");
    for (;;) {
        if (gts8_usb_stats[0] == 12) hostStats();
        static unsigned n;
        if (gts8_usb_stats[0] == 12 && !(n++ % 10)) midiStats();
        IOSleep(1000);
    }
}
void usbThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "gts8-usb");
    // After the touch start (the apps SMMU stream table has no lock between its users) and the root mount.
    for (unsigned t = 0; t < 300 && !gts8_input_done; ++t) IOSleep(100);
    for (unsigned t = 0; t < 1200 && !rootvnode; ++t) IOSleep(100);
    IOSleep(3000);
    tlmm = ml_io_map(kTlmm, 0x300000); gcc = ml_io_map(kGcc, 0x1f0000); smmu = ml_io_map(kSmmu, 0xd0000);
    const int i2c = gcc && tlmm && smmu ? i2cInit() : -1;
    gts8_usb_stats[16] = uint32_t(i2c);
    if (i2c == 1) {
        vbusPoll();
        // The firmware's own VBUS control off (max77705_usbc_disable_auto_vbus, Samsung's probe default): v76 turned it on, and the
        // firmware keeps it across an AP restart. It switches VBUS without the boost (battery level on VBUS).
        const bool off = opcodeWrite(0x54, 0x00);
        gts8_usb_stats[42] = off ? 3 : 4;
        LOG("cc: firmware auto VBUS %s", off ? "off" : "off: write failed");
        ccConfigure("start");
        // Host only: D+/D- to the AP from the start (CONTROL1 reads 0x3f, COM_OPEN, at boot), so a partner on its own power links too.
        switchToAp();
        LOG("cc: CONTROL1 COM_USB %s", gts8_usb_stats[25] == 0x109 ? "written" : "write failed");
        vbusPoll();
    }
    if (bringUp()) {
        // AppleUSBXHCI has no personality that matches here: its load runs its constructors and IOUSBHostFamily's.
        const OSReturn loaded = OSKextLoadKextWithIdentifier("com.apple.driver.usb.AppleUSBXHCI");
        gts8_usb_stats[7] = uint32_t(loaded) << 16;
        void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
        if (!handle) stage(-9);
        else {
            gts8_usb_static_init();
            if (OSMetaClass::postModLoad(handle)) stage(-10);
            else {
                stage(11);
                const bool started = publishHost();
                stage(started ? 12 : -11);
                if (started) {
                    thread_t st = THREAD_NULL;
                    if (kernel_thread_start(statsThread, nullptr, &st) == KERN_SUCCESS) thread_deallocate(st);
                }
                if (started) {
                    thread_t pt = THREAD_NULL;
                    if (kernel_thread_start(portThread, nullptr, &pt) == KERN_SUCCESS) thread_deallocate(pt);
                }
                // The shim is off by default since v96: the real fault was the unwired interrupters 1-2 (the 1 ms kick), and the controller's
                // DMA proved coherent both ways (command ring and input contexts read, event rings and HID data written, no maintenance by
                // Apple). Its clean+invalidate of IN buffers could race a running bulk IN (mass storage). gts8-usb-shim=1 turns it on.
                unsigned shim = 0;
                PE_parse_boot_argn("gts8-usb-shim", &shim, sizeof shim);
                if (started && shim) {
                    thread_t t = THREAD_NULL;
                    if (kernel_thread_start(shimThread, nullptr, &t) == KERN_SUCCESS) thread_deallocate(t);
                    LOG("shim: coherence shim on (gts8-usb-shim=1)");
                }
                LOG("AppleUSBXHCI load %x, host controller %s", loaded, started ? "started" : "FAILED to start");
                LOG("xhci: CAPLENGTH/HCIVERSION %08x HCSPARAMS1 %08x HCSPARAMS2 %08x HCCPARAMS1 %08x DBOFF %08x RTSOFF %08x HCCPARAMS2 %08x",
                    rd(xhciRegs, 0), rd(xhciRegs, 4), rd(xhciRegs, 8), rd(xhciRegs, 0x10), rd(xhciRegs, 0x14), rd(xhciRegs, 0x18), rd(xhciRegs, 0x1c));
            }
        }
    }
    for (;;) {
        if (i2c == 1) vbusPoll();
        // hostStats runs on its own thread (statsThread): v106/v107 stopped here for good inside it (the power-tree pass's
        // addPowerChild / removePowerChild never returned), which also stopped the CC watch and the boost.
        for (unsigned i = 0; i < 25; ++i) {
            if (i2c == 1) sourceWatch();
            IOSleep(20);
        }
    }
}
}  // namespace

// The late display probe (LegacyDisplayProbe27.cpp) calls this; gts8-usb=1 runs the port as a host.
extern "C" void gts8_usb_start(void) {
    unsigned mode = 0;
    if (!PE_parse_boot_argn("gts8-usb", &mode, sizeof mode) || !mode) return;
    static bool started;
    if (started) return;
    started = true;
    thread_t thread = THREAD_NULL;
    if (kernel_thread_start(usbThread, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
