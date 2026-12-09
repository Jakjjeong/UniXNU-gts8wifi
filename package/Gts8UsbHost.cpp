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
#include "Gts8Spmi.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <IOKit/pwr_mgt/IOPowerConnection.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSCollectionIterator.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSArray.h>
#include <libkern/OSKextLib.h>
#include <pexpert/pexpert.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <sys/proc.h>
#include <kern/clock.h>
#include <mach/mach_time.h>

extern "C" {
// ap_therm and the charger thermistor in 0.1 C (-10000: not read yet), every 10 s, for the CPU frequency log (LegacyDisplayProbe27.cpp).
volatile int gts8_ap_therm_x10 = -10000, gts8_chg_therm_x10 = -10000;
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
void gts8_idle_fast(uint32_t us) __attribute__((weak_import));
// osfmk/kern/timer_call.h (its struct needs MACH_KERNEL_PRIVATE headers; only the opaque calls are used here).
struct timer_call;
struct timer_call *timer_call_alloc(void (*func)(void *, void *), void *param0);
boolean_t timer_call_enter(struct timer_call *call, uint64_t deadline, uint32_t flags);
boolean_t timer_call_cancel(struct timer_call *call);
vm_offset_t ml_static_vtop(vm_offset_t va);   // osfmk/arm64/arm_vm_init.c: the physical address of a static kernel (collection) address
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
#define BLOG(fmt, ...) printf("gts8-batt: " fmt "\n", ##__VA_ARGS__)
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
    // GUCTL.HSTINAUTORETRY (bit 14, host IN auto retry). v91 turned it off because every GET_DESCRIPTOR stayed in progress until
    // Apple's 5 s timeout; v94/v95 found the real cause (interrupter 1's events never handled). The databook defines the bit for
    // SuperSpeed only (a non-terminating retry ACK, Retry = 1 with NumP != 0, after a CRC error or an internal overrun on an IN); our
    // port runs USB 2 only (no QMP PHY), so it changes nothing for the bulk and interrupt INs behind the hub. On by default again, as
    // Linux's dwc3_core_init sets it for host and OTG; gts8-usb-autoretry=0 clears it. gts8-usb-toutcal=<0-7> sets GUSB2PHYCFG
    // TOUTCAL (bits 2:0, the HS/FS inter-packet timeout calibration in PHY clocks), which Linux leaves at the reset value.
    const uint32_t guctl = rd(globals, 0x12c), guctl1 = rd(globals, 0x11c);
    unsigned autoretry = 1, toutcal = 0xff;
    PE_parse_boot_argn("gts8-usb-autoretry", &autoretry, sizeof autoretry);
    setClr(globals, 0x12c, autoretry ? 1u << 14 : 0, autoretry ? 0 : 1u << 14);
    if (PE_parse_boot_argn("gts8-usb-toutcal", &toutcal, sizeof toutcal) && toutcal <= 7) setClr(globals, 0x200, toutcal, 7u);
    // GUCTL1 park mode disables (bit 15 FS/LS, 16 HS, 17 SS: snps,parkmode-disable-{fsls,hs,ss}-quirk). Upstream sm8450.dtsi carries
    // the SS one (a host hang under load); the vendor DT none; the SS instance does not run here. gts8-usb-park=<bits 1 FS/LS, 2 HS,
    // 4 SS> (default 4) sets them, so HS park mode (bursts to one async endpoint) can be turned off for a bulk test with 6.
    unsigned park = 4;
    PE_parse_boot_argn("gts8-usb-park", &park, sizeof park);
    setClr(globals, 0x11c, (park & 7u) << 15, 7u << 15);
    LOG("core: GUCTL1 %08x -> %08x (gts8-usb-park=%u)", guctl1, rd(globals, 0x11c), park & 7u);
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
// VBYP as read just before the boost went on; -1 once a different value was read. The fuel gauge does not always measure it: v168 read 8867 mV, the
// 9 V charger's, for 10 minutes after that charger was unplugged.
int gVbypBefore = -1;
void boost(bool on) {
    if (!chargerUnlock()) {LOG("vbus: charger lock not opened"); return;}
    gVbypBefore = on ? readVbypMv() : -1;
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
// An AttachSrcErr (CC_INT bit 5) that vbusPoll's read cleared before sourceWatch saw it (v138r: the start-up vbusPoll read CC_INT
// 0x28 with the hub attached at power-on, and the boost never came).
bool gSrcErrMissed;
bool gSourceSeen;
void sourceWatch() {
    uint8_t reg = 0x02, b[9] = {};
    if (!i2cXfer(kUsbc, &reg, 1, b, 9)) return;
    for (unsigned i = 0; i < 4; ++i) gPendingInts[i] |= b[i];
    const uint8_t st1 = b[4], cc = b[8];
    const unsigned vbadc = st1 >> 4, ccstat = cc & 7;
    bool srcErr = b[1] & 0x20;
    if (gSrcErrMissed) {
        gSrcErrMissed = false;
        if (!srcErr) LOG("cc: AttachSrcErr seen by the port log's interrupt read (CC_STATUS0 %02x): handled here", cc);
        srcErr = true;
    }
    // A partner on the cable from power-on: CC_STATUS0 CCPinStat (bits 7:6) names a CC pin while CCStat (bits 2:0) stays 0, "no
    // connection" (v138r: 0x40 for 6 minutes, the firmware never moved on). Held for 5 s with the boost off it counts as one
    // AttachSrcErr, so the same checks below decide (no boost while VBUS or CHGIN is there). Once per such state.
    {
        static uint64_t pinSince;
        static bool tried;
        const bool pinOnly = (cc & 0xc0) && !(cc & 7);
        uint64_t nowNs = 0;
        absolutetime_to_nanoseconds(mach_absolute_time(), &nowNs);
        const uint64_t nowMs = nowNs / 1000000;
        if (!pinOnly || gVbusOn) {pinSince = 0; tried = false;}
        else if (!pinSince) pinSince = nowMs;
        else if (!tried && nowMs - pinSince >= 5000) {
            tried = true;
            LOG("cc: CC pin %u attached (CC_STATUS0 %02x) with no CC state for 5 s: taken as an AttachSrcErr", cc >> 6, cc);
            srcErr = true;
        }
    }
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
        if (gotInts && (ints[1] & 0x20)) gSrcErrMissed = true;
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
            if (vbyp >= 0 && vbyp != gVbypBefore) gVbypBefore = -1;   // it does measure
            if (vbyp > 6000 && gVbypBefore >= 0) {
                // Exactly what it read before the boost: an old value, not our output (v168: the 9 V charger's, so the hub got no power and the phone
                // behind it could not come back in tethering mode). Then VBADC decides, from 5 (7.5 V) up for two polls, because it reads 4 with
                // our own 5 V; the boost must still be set to 5.0 V, and CHGIN's own over-voltage flag counts as always (below).
                const int c11 = regRead(kCharger, 0xc2);
                gOverTicks = vbadc >= 5 ? gOverTicks + 1 : 0;
                if (c11 < 0 || (c11 & 0x7f)) high = true;
                if (!gBoostTicks) LOG("vbus: VBYP %d mV is the value from before the boost: not used (VBADC %u, VBYPSET %02x)", vbyp, vbadc, c11 & 0xff);
            } else if (vbyp >= 0) {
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

// ---- The battery (gts8-batt, default 1): fuel gauge, thermistors, charge control and its thermal guard ----
// Everything here runs on the I2C thread (usbThread, every 2 s from battTick), next to vbusPoll and in the same order, so no
// register of the charger is written by two threads. Only the IOKit publication (Gts8Battery, an IOPMPowerSource) runs on a
// thread of its own (battThread): an IOKit call that blocks there cannot stop the CC watch, the boost or the guard.
//
// Fuel gauge (MAX77705 FG at 0x36, ModelGauge m5 words, little endian; register names from Samsung's max77705-private.h):
// RepCap 0x05, RepSOC 0x06 (1/256 %), Temp 0x08 (1/256 C, signed), VCell 0x09 (78.125 uV), Current 0x0A / AvgCurrent 0x0B
// (signed, 1.5625 uV over the sense resistor, positive = charging), FullCap 0x10, TTE 0x11 / TTF 0x20 (5.625 s), Cycles 0x17,
// DesignCap 0x18, AvgVCell 0x19, Config 0x1D, FullCapNom 0x23, FullCapRep 0x35. The vendor DT (max77705-fuelgauge) gives
// fuelgauge,fg_resistor = 5 and battery0,capacity = 0xb40: Samsung's driver multiplies the 10 mOhm current LSB (156.25 uA) by
// fg_resistor and the 0.5 mAh capacity LSB as well (memory of max77705_fuelgauge.c, not source on disk), i.e. a 2 mOhm sense
// resistor: 781.25 uA and 2.5 mAh a count, DesignCap 0xb40 = 7200 mAh against the DT's battery_full_capacity 7760 mAh. The 10 s
// line shows DesignCap raw so the scale can be checked against the DT value on the device. Cycles: 1 % a count (m5 Cycles LSB as
// in MAX17050/MAX1726x, from memory). The FG's Temp register is host-written when Config.TEx (bit 8) is set (Samsung writes the
// battery temperature into it, using_temp_compensation): it is shown, never trusted, then.
// Battery temperature: the vendor DT's battery node says thermal_source = 2 (SEC_BATTERY_THERMAL_SOURCE_ADC): bat_thm is ADC7
// virtual channel 0x145 (PM8350, SID 1, AMUX THM2 100k pull-up), blkt_thm 0x146, chg_thm 0x148, read on PMK8350's VADC (SID 0
// peripheral 0x31, "qcom,spmi-adc7") ratiometric, 200 us settle, scale fn 5 (HW_CALIB_DEFAULT: uV = code * 1.875 V / 0x70e4);
// Samsung's temp_table_adc / blkt / chg_temp_table_adc map those uV to 0.1 C (90.0 .. -20.0 C). Conversion as
// qcom-spmi-adc5.c adc7_do_conversion: APP_SID 0x40 (bits 3:0), DIG_PARAM 0x42, FAST_AVG 0x43, CH_SEL 0x44, DELAY 0x45,
// EN_CTL1 0x46 bit 7, CONV_REQ 0x47 bit 7, STATUS1 0x08 (EOC bit 0, REQ_STS bit 1, fault bit 7), DATA 0x50/0x51. Reads go
// through the EE 0 observer channel, writes through the EE 0 channel (only if the ownership table gives EE 0 the APID), as
// twrpChannel in LegacyDisplayProbe27.cpp.
//
// Charger (max77705-private.h names; field layouts from Samsung's max77705_charger.c, memory): CNFG_00 0xB7 mode 3:0 (bit 0
// CHG, bit 2 BUCK, 0x05 charge, 0x04 buck only), WDTEN bit 4; CNFG_02 0xB9 CHG_CC 5:0 in 50 mA (0x3F = 3150 mA = the DT's
// battery,max_charging_current), OTG_ILIM 7:6 untouched; CNFG_09 0xC0 CHGIN_ILIM 6:0 in 25 mA ((code + 1) * 25 read; written
// as ma / 25 - 1, never above the request); DETAILS_01 0xB4 CHG_DTLS 3:0 (0-2 charging, 3 top-off, 4 done, 8 off).
// USB PD (the MAX77705 firmware's sink): OPCODE_CURRENT_SRCCAP 0x30 answers [0x30, sel << 3 | count, PDO 1..count LE];
// OPCODE_SRCCAP_REQUEST 0x32 [position] requests a PDO (max77705.h opcodes; Samsung's max77705_select_pdo). Only fixed PDOs
// of exactly 5 V or 9 V are ever requested; never an APDO/PPS (that path is the sm5440 direct charger, not driven here).
//
// Switches (boot arguments, all optional):
//  gts8-batt=0      no battery code at all (default 1: read, log every 10 s, publish to macOS, thermal guard).
//  gts8-chg-guard=0 the thermal guard only logs (default 1: it may lower CHG_CC or stop charging; it never raises anything).
//  gts8-chg-normal=0 the charger keeps its own values in mode 0 (default 1: CHG_CC 1500 mA, CHGIN_ILIM <= 1800 mA at 5 V with
//                   the guard on and a plausible battery temperature; v112 found 100 mA / 500 mA left in the charger).
//  gts8-chg=<n>     1 (default) adaptive fast charging at 5 V: CHG_CC up to 2500 mA, stepped by board heat (below);
//                   0 normal 5 V charging as above (1500 mA, also stepped down by heat); 2 as 1 plus the 9 V fixed PDO while the
//                   heat step is 1000 mA or more (CHGIN_ILIM for the battery plus 5 W, <= 1650 mA). Fast only while the battery temperature
//                   is validated (below) and 15-38 C; otherwise normal.
//                   3 charge priority: as 2, but the heat step ignores ap_therm (the board heat is the CPU's, not the charger's,
//                   and macOS does not sleep, so the board sits warm even with the screen off). The charger-IC taper (chg_thm),
//                   the battery-temperature gate and Samsung's 80 C limit still hold, and a board reading of 55 C is a hard backstop.
// Heat steps (v114: CHG_CC 2500 / ILIM 3000 at 5 V gave +1.6 A but chg_thm 65 -> 71 C and ap_therm 44 -> 50 C with the battery at
// 32 C: the heat is the charger IC's and the board's). The allowed CHG_CC follows ap_therm and chg_thm: 2500 mA up to ap 42 /
// chg 64 C, falling linearly to 1500 mA at ap 46 / chg 68 C; 1500 mA (v113's comfortable charge, ap 44-47 / chg 61-65 C) is the
// floor below ap 49 / chg 72 C; 1000 mA from ap 49 / chg 72 C, 500 mA from ap 51 / chg 75 C (v137: the old linear fall below
// 1500 mA held a warm-idling board at 750 mA and +0.07 A). 250 mA steps. Down at once; up one step per 30 s and only if 1.5 C cooler readings still allow it. A missing ap or chg reading
// allows 1500 mA at most. CHGIN_ILIM follows as 6/5 of CHG_CC at 5 V (2500 -> 3000, 1500 -> 1800). The tiers below cap it further.
// Thermal tiers (battery thermistor, 0.1 C; charger thermistor chg_thm as a second limit), escalation at once, recovery with
// hysteresis: taper >= 40 C (CHG_CC <= 1000 mA, 5 V; back < 38), hot >= 45 C (CHG_CC <= 500 mA; back < 43), stop >= 50 C,
// < 0 C or chg_thm >= 90 C (CNFG_00 CHG off, buck on; back < 47 and >= 2 C, chg < 85). Charger thermistor: Samsung's own
// chg_high_temp 80 C / recovery 77 C (CHG_CC <= 1900, CHGIN_ILIM <= 1000 mA, 5 V). v112 read chg_thm 57-63 C with the battery at
// 30 C and ap_therm shown next to it: the SoC idles hot on this port. Samsung's wire limits (vendor DT) are 42 C warm, 50 C overheat. An unreadable or implausible temperature never relaxes a tier and
// always ends faster charging (the charger's own settings come back).
constexpr int kNoTemp = -10000;
constexpr int kFgResistor = 5;             // vendor DT fuelgauge,fg_resistor
constexpr int kNormalCcMa = 1500, kChgHighCcMa = 1900, kChgHighIlimMa = 1000;
constexpr int kFastCcMa = 2500, kTaperCcMa = 1000, kHotCcMa = 500, kPd9IlimMa = 1650, kPd9MinCcMa = 1000, kPdPreIlimMa = 500;
enum : unsigned {kTierNormal, kTierTaper, kTierHot, kTierStop};
const char *const kTierName[] = {"normal", "taper", "hot", "STOP"};
struct BattSnap {
    uint32_t seq;
    bool fgOk, input, charging, full, fast, tempValid;
    int socX10, vcellMv, avgVcellMv, curMa, avgMa, repCapMah, fullCapMah, nomCapMah, designMah, designRaw, cycles, tteMin, ttfMin;
    int fgTempX10, batX10, blktX10, chgX10;
    bool fgTempHost;
    unsigned chgDtls, chginDtls, tier, rp;
    int ccMa, ilimMa, mode, pdMv, pdMa, adapterMv, adapterMa;
};
BattSnap gBatt;                 // written by battTick under gBattLock, read by battThread
IOLock *gBattLock;
volatile bool gStaticDone;      // the late static initialisers ran (Gts8Battery's metaclass exists)
unsigned gBattOn = 1, gChgMode = 1, gGuardOn = 1, gNormalOn = 1;

// ---- PMK8350 ADC7 over SPMI ----
constexpr uint64_t kSpmiCnfgPa = 0x0c42d000, kSpmiChnlsPa = 0x0c500000;
vm_offset_t aCore, aObs, aCh;
int aApid = -1;
int adcRd(uint8_t reg) {
    const Gts8SpmiGuard guard;
    const vm_offset_t ch = aObs + 0x20u * unsigned(aApid);
    wr(ch, 0x00, (1u << 27) | (uint32_t(reg) << 4));
    uint32_t st = 0;
    for (unsigned i = 0; i < 1000; ++i) {st = rd(ch, 0x08); if (st & 1u) break; IODelay(1);}
    if (!(st & 1u) || (st & 0xeu)) return -1;
    return int(rd(ch, 0x18) & 0xff);
}
bool adcWr(uint8_t reg, uint8_t value) {
    const Gts8SpmiGuard guard;
    wr(aCh, 0x10, value);
    wr(aCh, 0x00, uint32_t(reg) << 4);   // EXT_WRITEL, one byte
    uint32_t st = 0;
    for (unsigned i = 0; i < 1000; ++i) {st = rd(aCh, 0x08); if (st & 1u) break; IODelay(1);}
    return (st & 1u) && !(st & 0xeu);
}
bool adcInit() {
    aCore = ml_io_map(kSpmiCore, 0x3000); aObs = ml_io_map(kSpmiObs, 0x8000);
    const vm_offset_t cnfg = ml_io_map(kSpmiCnfgPa, 0x4000);
    if (!aCore || !aObs || !cnfg || rd(aCore, 0) < 0x70000000u) {BLOG("adc: SPMI arbiter not v7"); return false;}
    const uint32_t count = rd(aCore, 4) & 0x7ff;
    uint32_t owner = 0xff;
    for (uint32_t apid = 0; apid < count && 0x2000 + 4 * apid < 0x3000; ++apid)
        if (((rd(aCore, 0x2000 + 4 * apid) >> 8) & 0xfff) == 0x031) {aApid = int(apid); owner = rd(cnfg, 4 * apid) & 7; break;}
    if (aApid < 0 || 0x20u * unsigned(aApid) >= 0x8000u) {BLOG("adc: PMK8350 VADC (SID 0 0x31) not in the APID map"); aApid = -1; return false;}
    const int type = adcRd(0x04), sub = adcRd(0x05), rev = adcRd(0x01);
    if (owner != 0 || type != 0x08) {
        BLOG("adc: apid %d owner EE %u type %02x subtype %02x: not used", aApid, owner, type & 0xff, sub & 0xff);
        aApid = -1;
        return false;
    }
    aCh = ml_io_map(kSpmiChnlsPa + 0x1000ull * unsigned(aApid), 0x1000);
    if (!aCh) {aApid = -1; return false;}
    BLOG("adc: PMK8350 VADC apid %d type %02x subtype %02x rev %02x, SID %02x EN_CTL1 %02x", aApid, type, sub & 0xff, rev & 0xff,
        adcRd(0x40) & 0xff, adcRd(0x46) & 0xff);
    return true;
}
// One conversion of ADC7 virtual channel (sid << 8 | channel); the code, or -1.
int adcConvert(unsigned vchan) {
    if (aApid < 0) return -1;
    const uint8_t sid = uint8_t(vchan >> 8), chan = uint8_t(vchan);
    const int app = adcRd(0x40), dig = adcRd(0x42), avg = adcRd(0x43), dly = adcRd(0x45), en = adcRd(0x46);
    if (app < 0 || dig < 0 || avg < 0 || dly < 0 || en < 0) return -1;
    if ((app & 0x0f) != sid && !adcWr(0x40, uint8_t((app & ~0x0f) | sid))) return -1;
    if (!(en & 0x80) && !adcWr(0x46, uint8_t(en | 0x80))) return -1;
    // DIG_PARAM: CAL_VAL 0 (timer), CAL_SEL 1 (ratiometric), DEC_RATIO 2 (the default); one sample; 200 us settle (code 2).
    if (!adcWr(0x42, uint8_t((dig & ~0x7c) | (1u << 4) | (2u << 2))) || !adcWr(0x43, uint8_t(avg & ~7)) || !adcWr(0x44, chan) ||
        !adcWr(0x45, uint8_t((dly & ~0x0f) | 2)))
        return -1;
    // The selection read back before and after the conversion, and the data twice: a disturbed SPMI byte must not become a temperature.
    const auto selected = [&] {const int a = adcRd(0x40), c = adcRd(0x44); return a >= 0 && (a & 0x0f) == sid && c == chan;};
    if (!selected() || !adcWr(0x47, 0x80)) return -1;
    int st = -1;
    for (unsigned i = 0; i < 25; ++i) {
        IOSleep(1);
        st = adcRd(0x08);
        if (st >= 0 && (st & 3) == 1) break;
    }
    if (st < 0 || (st & 3) != 1 || (st & 0x80)) return -1;
    const int lo = adcRd(0x50), hi = adcRd(0x51);
    if (lo < 0 || hi < 0 || adcRd(0x50) != lo || adcRd(0x51) != hi || !selected()) return -1;
    const int code = lo | hi << 8;
    if (code == 0x8000) return -1;
    return code > 0x7fff ? 0 : code;
}
// Samsung's tables (vendor DT battery node): uV, falling with temperature, for 90.0 .. -20.0 C in 5 C steps.
const int kThmBat[23] = {0x11e8f, 0x15022, 0x18aee, 0x1d013, 0x22133, 0x2804f, 0x2f0fd, 0x3741d, 0x40883, 0x4b441, 0x571b5, 0x64436,
                         0x7276b, 0x817d4, 0x90f0d, 0xa07c8, 0xaf958, 0xbdab4, 0xca912, 0xd5f3b, 0xdfb29, 0xe7f49, 0xee9b3};
const int kThmBlkt[23] = {0x1199e, 0x14bc4, 0x18670, 0x1cc92, 0x21c1a, 0x27a5a, 0x2eadd, 0x36e2b, 0x40292, 0x4afbf, 0x56de1, 0x6413e,
                          0x725a8, 0x81740, 0x90f6e, 0xa08bd, 0xaf9a8, 0xbdba5, 0xcaac2, 0xd610c, 0xdfd29, 0xe80ae, 0xeea9e};
const int kThmChg[23] = {0xec4b, 0x12160, 0x15cd5, 0x1a7a3, 0x1e588, 0x232a5, 0x2a304, 0x32468, 0x3ba57, 0x464f1, 0x521eb, 0x5f470,
                         0x6d8cf, 0x7cb4a, 0x8c52c, 0x9c407, 0xabaa9, 0xba12c, 0xc7a4c, 0xd3429, 0xdd74d, 0xe6239, 0xed23a};
// sec_thermistor@0 (ap_therm, ADC7 0x144, PM8350 THM1): only shown, as a second look at the board's heat next to chg_thm.
const int kThmAp[23] = {0xbd91, 0xf5b3, 0x13a97, 0x17951, 0x1c44a, 0x21fc8, 0x28764, 0x303df, 0x39129, 0x4349f, 0x4e6d4, 0x5b5f8,
                        0x692aa, 0x77ec8, 0x87187, 0x96d66, 0xa68ad, 0xb541e, 0xc302e, 0xcf03e, 0xd9dc2, 0xe316d, 0xeaa50};
int adcUv(int code) {return code < 0 ? -1 : int(int64_t(code) * 1875000 / 0x70e4);}
// 0.1 C from uV through a table, or kNoTemp outside it (open or shorted thermistor, or beyond 90 / -20 C).
int thmTemp(const int (&table)[23], int uv) {
    if (uv < table[0] || uv > table[22]) return kNoTemp;
    for (unsigned i = 0; i < 22; ++i)
        if (uv <= table[i + 1]) return 900 - 50 * int(i) - int(int64_t(50) * (uv - table[i]) / (table[i + 1] - table[i]));
    return kNoTemp;
}
// ---- Filtered thermistors ----
// v141c: single wrong samples (bat 49.9 C between 33.0 C ones, "--") each threw charging back to the charger's own 100 / 500 mA. None
// in v112-v137; they came with the key polling (083f8e4), whose SPMI reads ran at the same time as the ADC's until 80fa6d6's mutex.
// On top of that mutex: the median of 3 conversions (one retry); a step of more than 5 C from the last value counts only when the
// next measurement confirms it (2 s for the battery, so real heat still acts promptly); without a good measurement the last
// value is held for 10 s, then there is none. fresh is false while a value is held: nothing is raised on a held value.
constexpr int kThmJump = 50;
constexpr uint64_t kThmHoldMs = 10000;
struct Thm {const char *name; unsigned chan; const int (*table)[23]; int value, pending; uint64_t goodMs; bool fresh; unsigned odd;};
Thm gThmBat = {"bat", 0x145, &kThmBat, kNoTemp, kNoTemp, 0, false, 0}, gThmBlkt = {"blkt", 0x146, &kThmBlkt, kNoTemp, kNoTemp, 0, false, 0},
    gThmChg = {"chg", 0x148, &kThmChg, kNoTemp, kNoTemp, 0, false, 0}, gThmAp = {"ap", 0x144, &kThmAp, kNoTemp, kNoTemp, 0, false, 0};
uint64_t battMs() {uint64_t ns = 0; absolutetime_to_nanoseconds(mach_absolute_time(), &ns); return ns / 1000000;}
int absDiff(int a, int b) {return a > b ? a - b : b - a;}
int thmSample(const Thm &t) {
    int v[3] = {};
    unsigned n = 0;
    for (unsigned tries = 0; tries < 4 && n < 3; ++tries) {
        const int c = thmTemp(*t.table, adcUv(adcConvert(t.chan)));
        if (c != kNoTemp) v[n++] = c;
    }
    if (n < 2) return kNoTemp;
    if (n == 2) return absDiff(v[0], v[1]) <= kThmJump ? (v[0] + v[1]) / 2 : kNoTemp;
    const int lo = v[0] < v[1] ? v[0] : v[1], hi = v[0] < v[1] ? v[1] : v[0];
    return v[2] < lo ? lo : v[2] > hi ? hi : v[2];
}
int thmRead(Thm &t) {
    const int m = thmSample(t);
    const uint64_t now = battMs();
    const bool near = m != kNoTemp && (t.value == kNoTemp || absDiff(m, t.value) <= kThmJump);
    const bool confirmed = m != kNoTemp && t.pending != kNoTemp && absDiff(m, t.pending) <= kThmJump;
    t.fresh = near || confirmed;
    if (t.fresh) {
        if (!near) BLOG("adc: %s stepped %d -> %d (0.1 C), confirmed", t.name, t.value, m);
        t.value = m; t.pending = kNoTemp; t.goodMs = now;
        return m;
    }
    ++t.odd;
    t.pending = m;
    if (t.value != kNoTemp && now - t.goodMs >= kThmHoldMs) {
        BLOG("adc: %s: no good reading for 10 s (last %d, now %d, 0.1 C; -10000 none)", t.name, t.value, m);
        t.value = kNoTemp;
    }
    return t.value;
}

// ---- Fuel gauge ----
bool fgWord(uint8_t reg, int &out) {
    uint8_t d[2] = {};
    if (!i2cXfer(kFuelGauge, &reg, 1, d, 2)) return false;
    out = int(uint32_t(d[0]) | uint32_t(d[1]) << 8);
    return true;
}
int fgMa(int raw) {return int(int64_t(int16_t(raw)) * 15625 * kFgResistor / 100000);}
int fgMah(int raw) {return raw * kFgResistor / 2;}
int fgMv(int raw) {return int(int64_t(raw) * 78125 / 1000000);}
int fgMin(int raw) {return raw == 0xffff ? -1 : raw * 3 / 32;}   // 5.625 s a count

// ---- Charger fields ----
int ccMaOf(int c2) {const int c = c2 & 0x3f; return c < 2 ? 100 : c * 50;}
uint8_t ccCodeOf(int ma) {int c = ma / 50; return uint8_t(c < 2 ? 2 : c > 0x3f ? 0x3f : c);}
int ilimMaOf(int c9) {const int c = c9 & 0x7f; return c < 3 ? 100 : (c + 1) * 25;}
uint8_t ilimCodeOf(int ma) {int c = ma / 25 - 1; return uint8_t(c < 3 ? 3 : c > 0x7f ? 0x7f : c);}
const char *dtlsName(unsigned d) {
    static const char *const n[16] = {"precharge", "fast CC", "fast CV", "top-off", "done", "dtls5", "timer fault", "suspended", "off",
                                      "dtls9", "dtlsA", "watchdog", "dtlsC", "dtlsD", "dtlsE", "dtlsF"};
    return n[d & 15];
}
const char *t10(char (&b)[12], int v) {
    if (v == kNoTemp) snprintf(b, sizeof b, "--");
    else snprintf(b, sizeof b, "%s%d.%d", v < 0 ? "-" : "", (v < 0 ? -v : v) / 10, (v < 0 ? -v : v) % 10);
    return b;
}

// ---- USB PD source capabilities and requests (the port firmware's opcode window) ----
struct PdCaps {unsigned n, sel; uint32_t pdo[7];};
bool opcodeQuery(uint8_t op, const uint8_t *arg, unsigned n, uint8_t *answer, unsigned len) {
    uint8_t w[6] = {op};
    if (n > 5 || len > 32) return false;
    for (unsigned i = 0; i < n; ++i) w[1 + i] = arg[i];
    if (!opcodeSend(w, 1 + n)) return false;
    for (unsigned i = 0; i < 15; ++i) {
        IOSleep(10);
        uint8_t reg = kOpRead;
        if (i2cXfer(kUsbc, &reg, 1, answer, len) && answer[0] == op) return true;
    }
    return false;
}
bool pdReadCaps(PdCaps &c) {
    uint8_t a[30] = {};
    c.n = 0;
    if (!opcodeQuery(0x30, nullptr, 0, a, sizeof a)) return false;   // OPCODE_CURRENT_SRCCAP
    const unsigned n = a[1] & 7;
    if (!n) return false;
    for (unsigned i = 0; i < n; ++i)
        c.pdo[i] = uint32_t(a[2 + 4 * i]) | uint32_t(a[3 + 4 * i]) << 8 | uint32_t(a[4 + 4 * i]) << 16 | uint32_t(a[5 + 4 * i]) << 24;
    c.sel = (a[1] >> 3) & 7;
    // USB PD: the first PDO is always the fixed 5 V supply. Anything else is not a list read right.
    if ((c.pdo[0] >> 30) != 0 || ((c.pdo[0] >> 10) & 0x3ff) != 100) return false;
    c.n = n;
    return true;
}
bool pdoFixed(uint32_t p) {return (p >> 30) == 0;}
int pdoMv(uint32_t p) {return int((p >> 10) & 0x3ff) * 50;}
int pdoMa(uint32_t p) {return int(p & 0x3ff) * 10;}
unsigned pdFind9(const PdCaps &c) {
    for (unsigned i = 0; i < c.n; ++i) if (pdoFixed(c.pdo[i]) && pdoMv(c.pdo[i]) == 9000) return i + 1;
    return 0;
}
void pdLogCaps(const PdCaps &c) {
    char line[256];
    unsigned at = 0;
    for (unsigned i = 0; i < c.n && at < sizeof line - 48; ++i) {
        const uint32_t p = c.pdo[i];
        if (pdoFixed(p)) at += snprintf(line + at, sizeof line - at, " | %u fixed %d mV %d mA", i + 1, pdoMv(p), pdoMa(p));
        else if ((p >> 30) == 3) at += snprintf(line + at, sizeof line - at, " | %u pps %u-%u mV %u mA", i + 1, ((p >> 8) & 0xff) * 100,
                                                ((p >> 17) & 0xff) * 100, (p & 0x7f) * 50);
        else at += snprintf(line + at, sizeof line - at, " | %u type %u %08x", i + 1, p >> 30, p);
    }
    BLOG("chg: pd: source caps, %u PDOs, contract PDO %u%s", c.n, c.sel, line);
}
bool gPdEver;   // a 9 V request was sent since the start
void pdRequest(unsigned pos) {
    uint8_t a[2] = {}, arg = uint8_t(pos);
    const bool answered = opcodeQuery(0x32, &arg, 1, a, 2);   // OPCODE_SRCCAP_REQUEST; the answer is optional
    if (pos != 1) gPdEver = true;
    BLOG("chg: pd: request PDO %u: %s (answer %02x)", pos, answered ? "answered" : "no answer", a[1]);
}
// Waits up to 1.5 s for VBYP (the charger's input side with the boost off) to be within [lo, hi] mV with CHGIN still valid.
int pdWaitInput(int lo, int hi, bool &ok) {
    int v = -1;
    ok = false;
    for (unsigned i = 0; i < 15; ++i) {
        IOSleep(100);
        v = readVbypMv();
        const int d0 = regRead(kCharger, 0xb3);
        if (v >= lo && v <= hi && d0 >= 0 && ((d0 >> 5) & 3) == 3) {ok = true; break;}
    }
    return v;
}

// ---- Charge control: everything written is read back first; the charger's own values are kept to be put back ----
int gSavedCc = -1, gSavedIlim = -1;   // CHG_CC / CHGIN_ILIM codes before our first write (-1: ours are not in place)
int gHeatCc;              // the heat step's CHG_CC (0: not set since the input came)
unsigned gHeatTick;       // battTick count at the last step up
// The CHG_CC a board-heat reading allows (0.1 C; kNoTemp: no reading): see "Heat steps" above.
// full: 2500 mA at or below; norm: 1500 mA from here (linear in between); low: 1000 mA from here; min: 500 mA from here.
int heatCapOne(int t, int full, int norm, int low, int min) {
    if (t <= full) return 2500;
    if (t < norm) return 2500 - (t - full) * 1000 / (norm - full);
    if (t < low) return 1500;
    if (t < min) return 1000;
    return 500;
}
bool gChgPrio;   // gts8-chg=3: charging ignores the board (ap) heat, which is the CPU's, not the charger's; the charger-IC
                 // and battery limits still govern, and a 55 C board reading is still a hard backstop.
int heatCap(int ap, int chg) {
    const bool apOk = ap != kNoTemp && ap > 0 && ap < 1000, chgOk = chg != kNoTemp && chg > 0 && chg < 1000;
    int a = gChgPrio ? (apOk && ap >= 550 ? 500 : 2500)         // charge priority: only a 55 C board backstop
                     : apOk ? heatCapOne(ap, 420, 460, 490, 510) : 1500;
    int c = chgOk ? heatCapOne(chg, 640, 680, 720, 750) : 1500;
    if (!apOk && !chgOk) a = c = 1500;
    const int v = a < c ? a : c;
    return v / 250 * 250;
}
bool gChgStopped, gFast, gNormal, gChgHigh, gTempPlausible, gTempJudged, gValidatedNow;
unsigned gTier = kTierNormal, gTempGood, gCapsTries, gPdOurs, gTicks;
bool gPdFail, gInputPrev, gWdtKick;
unsigned gOffTicks;
bool gStuckHigh;
unsigned gDtlsPrev = 0xff;
// Relaxing anything (a lower tier, the end of a thermal stop or of the 80 C limit, a heat step up) needs kCoolTicks fresh
// readings in a row (10 s) that all allow it: one wrong cool reading, within 5 C of the last or not, never raises the current.
constexpr unsigned kCoolTicks = 5;
unsigned gTierCool, gHighCool, gHeatCool;
uint64_t gCrossMs;                  // when the cross-check last held
unsigned gPd9Tick, gPdBad;          // battTick count of the last step back from 9 V (0: none), bad 9 V readings in a row
PdCaps gCaps;
bool chgWriteCc(int code, const char *why) {
    const int c2 = regRead(kCharger, 0xb9);
    if (c2 < 0 || !chargerUnlock()) return false;
    if ((c2 & 0x3f) == code) return true;
    const bool ok = regWrite(kCharger, 0xb9, uint8_t((c2 & 0xc0) | (code & 0x3f)));
    const int now = regRead(kCharger, 0xb9);
    BLOG("chg: CHG_CC %d -> %d mA (%s)%s", ccMaOf(c2), ccMaOf(now), why, ok && now >= 0 && (now & 0x3f) == code ? "" : ": readback differs");
    return ok;
}
bool chgWriteIlim(int code, const char *why) {
    const int c9 = regRead(kCharger, 0xc0);
    if (c9 < 0 || !chargerUnlock()) return false;
    if ((c9 & 0x7f) == code) return true;
    const bool ok = regWrite(kCharger, 0xc0, uint8_t((c9 & 0x80) | (code & 0x7f)));
    const int now = regRead(kCharger, 0xc0);
    BLOG("chg: CHGIN_ILIM %d -> %d mA (%s)%s", ilimMaOf(c9), ilimMaOf(now), why, ok && now >= 0 && (now & 0x7f) == code ? "" : ": readback differs");
    return ok;
}
void chgRestore(const char *why) {
    if (gSavedCc >= 0 && chgWriteCc(gSavedCc, why)) gSavedCc = -1;
    if (gSavedIlim >= 0 && chgWriteIlim(gSavedIlim, why)) gSavedIlim = -1;
}
void chgStop(bool stop, const char *why) {
    const int c0 = regRead(kCharger, 0xb7);
    if (c0 < 0 || gVbusOn || (c0 & 0x0a)) return;   // never next to the boost (OTG/BOOST bits)
    if (stop == !(c0 & 1)) {gChgStopped = stop; return;}
    chargerUnlock();
    regWrite(kCharger, 0xb7, uint8_t(stop ? (c0 & ~1) : (c0 | 1)));
    gChgStopped = stop;
    BLOG("chg: charging %s: CNFG_00 %02x -> %02x (%s)", stop ? "STOPPED" : "on again", c0, regRead(kCharger, 0xb7) & 0xff, why);
}
// The tier for this reading (0.1 C; chg may be kNoTemp): hotter at once, cooler only past each tier's recovery temperature.
// The cold stop (below 0 C) only with a temperature judged plausible at boot: a wrong scale must not stop charging that way.
unsigned tierFor(unsigned cur, int bat, int chg, bool cold) {
    const int c = chg == kNoTemp ? -1000 : chg;
    const unsigned raw = (bat >= 500 || c >= 900 || (cold && bat < 0)) ? kTierStop : bat >= 450 ? kTierHot : bat >= 400 ? kTierTaper : kTierNormal;
    if (raw >= cur) return raw;
    unsigned t = cur;
    while (t > raw) {
        const bool back = t == kTierStop ? (bat < 470 && (bat >= 20 || !cold) && c < 850) : t == kTierHot ? bat < 430 : bat < 380;
        if (!back) break;
        --t;
    }
    return t;
}
// Every 2 s on the I2C thread.
void battTick() {
    BattSnap n = {};
    char b1[12], b2[12], b3[12], b4[12], b5[12];
    ++gTicks;
    // Fuel gauge.
    int soc = 0, vcell = 0, avgV = 0, cur = 0, avg = 0, rep = 0, full = 0, nom = 0, design = 0, cyc = 0, tte = 0, temp = 0, cfg = 0;
    n.fgOk = fgWord(0x06, soc) && fgWord(0x09, vcell) && fgWord(0x0a, cur) && fgWord(0x0b, avg) && fgWord(0x05, rep) && fgWord(0x35, full);
    if (n.fgOk) {
        fgWord(0x19, avgV); fgWord(0x23, nom); fgWord(0x18, design); fgWord(0x17, cyc); fgWord(0x11, tte);
        const bool t = fgWord(0x08, temp), c = fgWord(0x1d, cfg);
        n.socX10 = soc * 10 / 256; n.vcellMv = fgMv(vcell); n.avgVcellMv = fgMv(avgV); n.curMa = fgMa(cur); n.avgMa = fgMa(avg);
        n.repCapMah = fgMah(rep); n.fullCapMah = fgMah(full); n.nomCapMah = fgMah(nom); n.designMah = fgMah(design); n.designRaw = design;
        n.cycles = cyc / 100; n.tteMin = fgMin(tte);
        // The gauge's TTF register stays 0 while charging (v141c), so the estimate is the missing charge over the average current.
        // macOS needs it to change: the login window's battery (LoginUIKit LUIBatteryStatusController, 26C5035r) refreshes only on
        // com.apple.system.powersources.timeremaining and .lowbattery, not on .percent.
        n.ttfMin = n.avgMa >= 50 && n.fullCapMah > n.repCapMah ? (n.fullCapMah - n.repCapMah) * 60 / n.avgMa : -1;
        if (n.ttfMin > 5999) n.ttfMin = -1;
        n.fgTempX10 = t ? int16_t(temp) * 10 / 256 : kNoTemp;
        n.fgTempHost = !c || (cfg & 0x100);
        if (n.socX10 > 1000) n.socX10 = 1000;
    } else {
        n.fgTempX10 = kNoTemp;
    }
    // Thermistors.
    const int bat = thmRead(gThmBat);
    n.batX10 = bat;
    n.blktX10 = thmRead(gThmBlkt);
    n.chgX10 = thmRead(gThmChg);
    const bool ok = bat != kNoTemp;
    gTempGood = !ok ? 0 : gThmBat.fresh ? gTempGood + 1 : gTempGood;
    const bool crossBlkt = n.blktX10 != kNoTemp && bat != kNoTemp && n.blktX10 - bat <= 100 && bat - n.blktX10 <= 100;
    const bool crossFg = !n.fgTempHost && n.fgTempX10 != kNoTemp && bat != kNoTemp && n.fgTempX10 - bat <= 100 && bat - n.fgTempX10 <= 100;
    if (!gTempJudged && gTempGood >= 3) {
        // Once per boot: a tablet that just booted is near room temperature, so a first reading outside 10-45 C suggests a wrong
        // conversion or table: faster charging and the cold stop never act on it then. The heat tiers still do (they only lower
        // or stop charging, the safe side of a wrong reading).
        gTempJudged = true;
        gTempPlausible = bat >= 100 && bat <= 450;
        BLOG("chg: temp: bat %s C blkt %s C chg %s C fg %s C%s: %s, cross-check %s", t10(b1, bat), t10(b2, n.blktX10), t10(b3, n.chgX10),
            t10(b4, n.fgTempX10), n.fgTempHost ? " (host-written)" : "", gTempPlausible ? "plausible" : "IMPLAUSIBLE (fast charging and the cold stop off; the heat tiers still act)",
            crossBlkt ? "blkt agrees" : crossFg ? "fg agrees" : "none agrees (fast charging stays off)");
    }
    // Held values count as valid (thmRead gives up after 10 s); a cross-check that fails must fail for 10 s. The battery's own heat
    // tiers below do not wait for either.
    const bool valid = ok && gTempJudged;
    if (crossBlkt || crossFg) gCrossMs = battMs();
    const bool validated = valid && gTempPlausible && gCrossMs && battMs() - gCrossMs < kThmHoldMs;
    if (validated != gValidatedNow && gTempJudged) BLOG("chg: temp: %s (bat %s C blkt %s C fg %s C)", validated ? "validated" : "NOT validated",
                                                     t10(b1, bat), t10(b2, n.blktX10), t10(b4, n.fgTempX10));
    gValidatedNow = validated;
    n.tempValid = validated;
    // Charger and port.
    const int c0 = regRead(kCharger, 0xb7), d0 = regRead(kCharger, 0xb3), d1 = regRead(kCharger, 0xb4), c2 = regRead(kCharger, 0xb9),
              c9 = regRead(kCharger, 0xc0), cc = regRead(kUsbc, 0x0a);
    const bool regsOk = c0 >= 0 && d0 >= 0 && d1 >= 0 && c2 >= 0 && c9 >= 0;
    n.chginDtls = d0 >= 0 ? (d0 >> 5) & 3 : 0xff;
    // Off only after two readings in a row (4 s): one failed I2C read must not end a PD contract's bookkeeping.
    const bool inputNow = regsOk && n.chginDtls == 3 && !gVbusOn;
    gOffTicks = inputNow ? 0 : gOffTicks + 1;
    n.input = inputNow || (gInputPrev && gOffTicks < 2 && !gVbusOn);
    n.chgDtls = d1 >= 0 ? d1 & 15 : 0xff;
    n.mode = c0; n.ccMa = c2 >= 0 ? ccMaOf(c2) : -1; n.ilimMa = c9 >= 0 ? ilimMaOf(c9) : -1;
    n.rp = cc >= 0 ? (cc >> 4) & 3 : 0;
    n.charging = n.input && n.chgDtls <= 3 && !gChgStopped;
    n.full = n.input && n.chgDtls == 4;
    if (n.input != gInputPrev) {
        static const char *const rpName[4] = {"none", "default", "1.5 A", "3.0 A"};
        BLOG("chg: input %s: DETAILS_00 %02x CC_STATUS0 %02x (Rp %s) BC %02x VBYP %d mV | CHG_CC %d mA CHGIN_ILIM %d mA CNFG_00 %02x (WDTEN %d) "
            "CHG_DTLS %u | soc %d%% bat %s C", n.input ? "ON" : "off", d0 & 0xff, cc & 0xff, rpName[n.rp], regRead(kUsbc, 0x08) & 0xff,
            readVbypMv(), n.ccMa, n.ilimMa, c0 & 0xff, (c0 >> 4) & 1, n.chgDtls, n.socX10 / 10, t10(b1, bat));
        gInputPrev = n.input;
        gCapsTries = 0; gCaps.n = 0; gPdOurs = 0; gPdFail = false; gPdBad = 0; gPd9Tick = 0; gDtlsPrev = 0xff;
        if (!n.input) {
            if (gFast) BLOG("chg: fast: off (input gone)");
            gFast = false; gNormal = false; gHeatCc = 0;
            chgRestore("input gone");
            if (gChgStopped) chgStop(false, "input gone");
        }
    }
    if (n.chgDtls != gDtlsPrev && n.input) {
        BLOG("chg: state: %s -> %s (soc %d.%d%%, %d mA, bat %s C, CHG_CC %d mA, ILIM %d mA)", gDtlsPrev == 0xff ? "-" : dtlsName(gDtlsPrev),
            dtlsName(n.chgDtls), n.socX10 / 10, n.socX10 % 10, n.curMa, t10(b1, bat), n.ccMa, n.ilimMa);
    }
    gDtlsPrev = n.input ? n.chgDtls : 0xff;
    // USB PD: the source's list once the input has settled (up to 3 tries, 10 s apart), logged; read only.
    if (n.input && !gCaps.n && gCapsTries < 3 && (gTicks % 5) == 2) {
        ++gCapsTries;
        if (pdReadCaps(gCaps)) pdLogCaps(gCaps);
        else if (gCapsTries == 3) BLOG("chg: pd: no source capabilities (not a PD source, or the list was not readable)");
    }
    // Thermal tier (only on a valid reading; an invalid one never relaxes a tier).
    const unsigned before = gTier;
    if (valid) {
        const unsigned next = tierFor(gTier, bat, n.chgX10, gTempPlausible);
        gTierCool = next < gTier && gThmBat.fresh && gThmChg.fresh ? gTierCool + 1 : 0;
        if (next > gTier || gTierCool >= kCoolTicks) {gTier = next; gTierCool = 0;}
    } else {
        gTierCool = 0;
    }
    if (gTier != before)
        BLOG("chg: thermal: bat %s C chg %s C: %s -> %s%s", t10(b1, bat), t10(b2, n.chgX10), kTierName[before], kTierName[gTier],
            gGuardOn ? "" : " (gts8-chg-guard=0: logged only)");
    // The charger thermistor (chg_thm): Samsung's own limit for this model (vendor DT battery,chg_high_temp 80.0 C,
    // chg_high_temp_recovery 77.0 C, chg_charging_limit_current 1900 mA, chg_input_limit_current 1000 mA), on a valid reading.
    if (valid && n.chgX10 != kNoTemp) {
        gHighCool = gChgHigh && n.chgX10 < 770 && gThmChg.fresh ? gHighCool + 1 : 0;
        const bool high = gChgHigh ? gHighCool < kCoolTicks : n.chgX10 >= 800;
        if (high != gChgHigh) BLOG("chg: thermal: charger thermistor %s C: %s%s", t10(b2, n.chgX10), high ? "HIGH (CHG_CC <= 1900, ILIM <= 1000 mA)" : "back under 77 C",
                                   gGuardOn ? "" : " (gts8-chg-guard=0: logged only)");
        gChgHigh = high;
    }
    // Fast charging: only with the guard on, a validated battery temperature, the normal tier, 15-38 C to start (12-40 C to stay),
    // a readable charger thermistor and not over Samsung's 80 C; the heat steps decide how fast.
    bool fast = gChgMode >= 1 && gGuardOn && n.input && regsOk && validated && gTier == kTierNormal && n.chgX10 != kNoTemp && !gChgHigh;
    fast = fast && (gFast ? (bat >= 120 && bat < 400) : (bat >= 150 && bat < 380));
    // Normal 5 V charging (gts8-chg-normal, default 1): v112 found the charger left at CHG_CC 100 mA / CHGIN_ILIM 500 mA (the
    // bootloader's or recovery's values), which drains the tablet on a charger. With the guard on and a stable battery temperature
    // judged plausible at boot: CHG_CC 1500 mA, CHGIN_ILIM what the source offers at 5 V up to 1800 mA; the guard's caps apply.
    const bool normal = gNormalOn && gGuardOn && n.input && regsOk && valid && gTempPlausible;
    if (normal != gNormal) {
        BLOG("chg: normal 5 V: %s (bat %s C, chg %s C)", normal ? "ON" : "off, the charger's own values", t10(b1, bat), t10(b2, n.chgX10));
        gNormal = normal;
    }
    if (fast != gFast) {
        BLOG("chg: fast: %s (mode %u, bat %s C, chg %s C, tier %s, temp %s)", fast ? "ON" : "off", gChgMode, t10(b1, bat), t10(b2, n.chgX10),
            kTierName[gTier], validated ? "validated" : "not validated");
        gFast = fast;
    }
    if (!gTempJudged && gTicks == 15) BLOG("chg: temp: no valid battery thermistor reading in 30 s: guard and fast charging stay off");
    if (n.input && regsOk) {
        const int origCc = gSavedCc >= 0 ? ccMaOf(gSavedCc) : n.ccMa, origIlim = gSavedIlim >= 0 ? ilimMaOf(gSavedIlim) : n.ilimMa;
        int wantCc = -1, wantIlim = -1, ilim5 = -1;
        bool want9 = false;
        const unsigned tier = gGuardOn ? gTier : kTierNormal;
        unsigned pos9 = 0;
        // 5 V: what the source offers at 5 V (its 5 V PDO, else Rp 1.5 / 3.0 A, else a BC1.2 DCP/CDP 1.5 A), at most 3 A.
        const int bcNow = regRead(kUsbc, 0x08), chgTyp = bcNow >= 0 ? bcNow & 3 : 0;
        int src5 = gCaps.n ? pdoMa(gCaps.pdo[0]) : n.rp == 3 ? 3000 : n.rp == 2 ? 1500 : (chgTyp == 2 || chgTyp == 3) ? 1500 : 0;
        if (src5 > 3000) src5 = 3000;
        if (gNormal || gFast) {
            // Heat step: down at once to what the readings allow, up one 250 mA step per 30 s if 1.5 C cooler readings allow it.
            const int ap = gts8_ap_therm_x10, chg = n.chgX10;
            const int top = gFast ? kFastCcMa : kNormalCcMa;
            const int down = heatCap(ap, chg), up = heatCap(ap == kNoTemp ? ap : ap + 15, chg == kNoTemp ? chg : chg + 15);
            const int before = gHeatCc;
            const char *why = nullptr;
            gHeatCool = gHeatCc && gThmAp.fresh && gThmChg.fresh && gThmBat.fresh && up >= gHeatCc + 250 ? gHeatCool + 1 : 0;
            if (!gHeatCc) {gHeatCc = down < kNormalCcMa ? down : kNormalCcMa; gHeatTick = gTicks; why = "start";}
            if (gHeatCc > top) {gHeatCc = top; why = "mode";}
            if (down < gHeatCc) {gHeatCc = down; why = "hotter";}
            else if (gHeatCc < top && gHeatCool >= kCoolTicks && gTicks - gHeatTick >= 15) {gHeatCc += 250; gHeatTick = gTicks; gHeatCool = 0; why = "cooler";}
            if (gHeatCc < before) gHeatTick = gTicks;   // a step down restarts the 30 s before the next step up
            if (gHeatCc != before) {
                char h1[12], h2[12], h3[12];
                BLOG("chg: heat: CHG_CC %d -> %d mA (%s, %s) | ap %s C chg %s C bat %s C | I %d mA soc %d.%d%%", before, gHeatCc, why,
                     gFast ? "fast" : "normal", t10(h1, ap), t10(h2, chg), t10(h3, bat), n.curMa, n.socX10 / 10, n.socX10 % 10);
            }
            wantCc = gHeatCc;
            const int ilimHeat = gHeatCc * 6 / 5;
            ilim5 = src5 > 0 ? (src5 < ilimHeat ? src5 : ilimHeat) : -1;
            wantIlim = ilim5;
            // 9 V (gts8-chg=2): from the 1000 mA step up, at the earliest 60 s after a step back to 5 V. The input limit covers the
            // battery (CHG_CC at 4 V) and 5 W for the system at 88 % efficiency: 1000 mA -> 1136, 1500 -> 1388, 2000 -> 1641 mA, at most
            // 1650 mA. v141c: at 5 V the input limit, not CHG_CC, starved the battery.
            pos9 = gFast && gChgMode >= 2 && !gPdFail && !gStuckHigh && gHeatCc >= kPd9MinCcMa &&
                   (gPdOurs || !gPd9Tick || gTicks - gPd9Tick >= 30) ? pdFind9(gCaps) : 0;
            if (pos9) {
                int ilim9 = (gHeatCc * 4 + 5000) * 100 / (9 * 88);
                if (ilim9 > kPd9IlimMa) ilim9 = kPd9IlimMa;
                if (ilim9 > pdoMa(gCaps.pdo[pos9 - 1])) ilim9 = pdoMa(gCaps.pdo[pos9 - 1]);
                if (ilim9 >= kPdPreIlimMa) {want9 = true; wantIlim = ilim9;}
            }
        }
        // The guard's caps over whatever is wanted (or over the charger's own values when nothing is).
        int capCc = 100000, capIlim = 100000;
        if (tier == kTierHot) capCc = kHotCcMa;
        if (tier == kTierTaper) capCc = kTaperCcMa;
        if (gGuardOn && gChgHigh) {
            if (capCc > kChgHighCcMa) capCc = kChgHighCcMa;
            capIlim = kChgHighIlimMa;
            want9 = false;
        }
        if ((wantCc >= 0 ? wantCc : origCc) > capCc) wantCc = capCc;
        if ((wantIlim > 0 ? wantIlim : origIlim) > capIlim) wantIlim = capIlim;
        // At 9 V the input is checked every 2 s: above 10.5 V at once, outside 7.5-10.5 V (or unreadable) twice in a row, ends 9 V for
        // this attach.
        if (gPdOurs) {
            const int v = readVbypMv();
            gPdBad = v < 7500 || v > 10500 ? gPdBad + 1 : 0;
            if (v > 10500 || gPdBad >= 2) {
                BLOG("chg: pd: 9 V contract but VBYP %d mV: back to 5 V until the cable is plugged again", v);
                gPdFail = true; want9 = false; wantIlim = ilim5;
            }
        }
        // 9 V up: input limit to 500 mA first, then the request, then VBYP must reach 8-10 V with CHGIN valid; else back to 5 V
        // for this attach. 9 V down: the 5 V PDO, VBYP back under 6.5 V.
        if (want9 && gPdOurs != pos9) {
            if (gSavedIlim < 0) gSavedIlim = c9 & 0x7f;
            chgWriteIlim(ilimCodeOf(kPdPreIlimMa), "before 9 V");
            pdRequest(pos9);
            bool up = false;
            const int v = pdWaitInput(8000, 10000, up);
            if (up) {
                gPdOurs = pos9;
                BLOG("chg: pd: contract PDO %u: %d mV %d mA (VBYP %d mV)", pos9, pdoMv(gCaps.pdo[pos9 - 1]), pdoMa(gCaps.pdo[pos9 - 1]), v);
            } else {
                BLOG("chg: pd: 9 V not seen (VBYP %d mV): back to PDO 1, no 9 V until the cable is plugged again", v);
                gPdFail = true;
                pdRequest(1);
                bool down = false;
                pdWaitInput(4000, 6500, down);
                gStuckHigh = !down;
                want9 = false;
                wantIlim = ilim5;
            }
        } else if (!want9 && (gPdOurs || (gPdEver && readVbypMv() > 6500)) && (!gStuckHigh || !(gTicks % 15))) {
            if (gSavedIlim < 0) gSavedIlim = c9 & 0x7f;
            chgWriteIlim(ilimCodeOf(kPdPreIlimMa), "before 5 V");
            pdRequest(1);
            bool down = false;
            const int v = pdWaitInput(4000, 6500, down);
            BLOG("chg: pd: contract PDO 1: 5000 mV (VBYP %d mV%s)", v, down ? "" : ", NOT back under 6.5 V: input limit stays 500 mA");
            gPdOurs = 0; gPdBad = 0; gPd9Tick = gTicks;
            gStuckHigh = !down;
        }
        // A source that stays above 6.5 V after our 5 V request: 500 mA input limit (4.5 W at 9 V) until it is back.
        if (gStuckHigh) {
            const int v = readVbypMv();
            if (v >= 0 && v <= 6500) {gStuckHigh = false; BLOG("chg: pd: input back under 6.5 V");}
            else wantIlim = kPdPreIlimMa;
        }
        if (wantCc >= 0) {if (gSavedCc < 0) gSavedCc = c2 & 0x3f; chgWriteCc(ccCodeOf(wantCc), gFast ? "fast" : gNormal ? (tier == kTierNormal && !gChgHigh ? "normal 5 V" : "normal 5 V, guard cap") : "guard cap");}
        else if (gSavedCc >= 0 && chgWriteCc(gSavedCc, "the charger's own value")) gSavedCc = -1;
        if (wantIlim > 0) {if (gSavedIlim < 0) gSavedIlim = c9 & 0x7f; chgWriteIlim(ilimCodeOf(wantIlim), gStuckHigh ? "input above 6.5 V" : gPdOurs ? "fast, 9 V" : gFast ? "fast, 5 V" : gNormal ? "normal 5 V" : "guard cap");}
        else if (gSavedIlim >= 0 && chgWriteIlim(gSavedIlim, "the charger's own value")) gSavedIlim = -1;
        const bool stop = tier == kTierStop;
        if (stop != gChgStopped || (stop && (c0 & 1))) chgStop(stop, stop ? "thermal stop" : "thermal recovery");
        // While our values are in place the charger's watchdog (if WDTEN) is fed here, so a stopped guard lets it expire and the
        // charger fall back to its own settings.
        if ((gSavedCc >= 0 || gSavedIlim >= 0) && (c0 & 0x10)) {
            const int c6 = regRead(kCharger, 0xbd);
            if (c6 >= 0) regWrite(kCharger, 0xbd, uint8_t((c6 & ~3) | 1));
            if (!gWdtKick) {gWdtKick = true; BLOG("chg: charger watchdog on (WDTEN): fed every 2 s while our values are in place");}
        }
    } else if (!regsOk && (gSavedCc >= 0 || gSavedIlim >= 0 || gFast)) {
        BLOG("chg: charger registers unreadable: fast off, the charger's own values back");
        gFast = false; gNormal = false;
        chgRestore("read failure");
    }
    // The contract for the report.
    if (gCaps.n && gCaps.sel >= 1 && gCaps.sel <= gCaps.n) {n.pdMv = pdoMv(gCaps.pdo[gCaps.sel - 1]); n.pdMa = pdoMa(gCaps.pdo[gCaps.sel - 1]);}
    if (gPdOurs) {n.pdMv = pdoMv(gCaps.pdo[gPdOurs - 1]); n.pdMa = pdoMa(gCaps.pdo[gPdOurs - 1]);}
    n.adapterMv = n.input ? (n.pdMv ? n.pdMv : 5000) : 0;
    n.adapterMa = n.input ? (n.pdMa ? n.pdMa : n.rp == 3 ? 3000 : n.rp == 2 ? 1500 : 500) : 0;
    n.tier = gTier; n.fast = gFast;
    n.charging = n.input && n.chgDtls <= 3 && !gChgStopped;
    if (!(gTicks % 5)) {
        gts8_chg_therm_x10 = n.chgX10;
        BLOG("soc %d.%d%% %d mV (avg %d) I %d mA (avg %d) cap %d/%d mAh nom %d design %d (raw %x) cyc %d tte %d ttf %d min | "
            "T bat %s blkt %s chg %s%s ap %s fg %s%s C ok %d validated %d | in %d %s CNFG_00 %02x CC %d ILIM %d mA | pd %d mV %d mA | tier %s normal %d fast %d step %d mode %u guard %u | odd %u/%u/%u/%u",
            n.socX10 / 10, n.socX10 % 10, n.vcellMv, n.avgVcellMv, n.curMa, n.avgMa, n.repCapMah, n.fullCapMah, n.nomCapMah, n.designMah,
            n.designRaw, n.cycles, n.tteMin, n.ttfMin, t10(b1, bat), t10(b2, n.blktX10), t10(b3, n.chgX10), gChgHigh ? "!" : "", t10(b5, gts8_ap_therm_x10),
            t10(b4, n.fgTempX10), n.fgTempHost ? "h" : "", int(valid), int(validated), int(n.input), n.chgDtls <= 15 ? dtlsName(n.chgDtls) : "?", c0 & 0xff, n.ccMa, n.ilimMa,
            n.pdMv, n.pdMa, kTierName[gTier], int(gNormal), int(gFast), gHeatCc, gChgMode, gGuardOn, gThmBat.odd, gThmBlkt.odd, gThmChg.odd, gThmAp.odd);
        if (!n.fgOk) BLOG("fuel gauge (I2C 0x36) not readable");
    }
    IOLockLock(gBattLock);
    n.seq = gBatt.seq + 1;
    gBatt = n;
    IOLockUnlock(gBattLock);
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
// gts8-usb-isotimer: the GIC distributor (0x17100000, its first page) and a software-pended SPI 133 waiting for primary().
vm_offset_t gGicd;
volatile uint32_t gSwPend;
constexpr uint32_t kGicdWord = 4 * (kIrq / 32), kGicdBit = 1u << (kIrq % 32);
// SPI 133 storm detector: dispatches in the current 100 ms window, its start, the limit (gts8-usb-storm=<per 100 ms>, default
// 4000, 0 off), when the line was masked for a storm (0: not masked) and how often.
volatile uint64_t gStormWindowAt, gStormMasked, gStorm100ms;
volatile uint32_t gStormCount, gStormLimit = 0xffffffffu, gStormTrips;
class Gts8UsbNub : public IOService {
    OSDeclareDefaultStructors(Gts8UsbNub)
    IOInterruptAction action[kSources] = {};
    OSObject *target[kSources] = {};
    void *refcon[kSources] = {};
    bool enabled[kSources] = {};
    static Gts8UsbNub *volatile active;
    static void primary(void *) {
        gts8_usb_stats[8] = gts8_usb_stats[8] + 1;
        // A pending state the isochronous timer set (GICD_ISPENDR) is cleared first (GICD_ICPENDR), so it can never keep the line
        // pending; the level input pends it again by itself while interrupter 0 still asserts it.
        if (gSwPend && gGicd) {*reinterpret_cast<volatile uint32_t *>(gGicd + 0x280 + kGicdWord) = kGicdBit; barrier(); gSwPend = 0;}
        Gts8UsbNub *self = active;
        if (!self) return;
        for (int i = 0; i < kSources; ++i)
            if (self->action[i] && self->enabled[i]) self->action[i](self->target[i], self->refcon[i], self, i);
        // Storm detector (v124-v126 reset the board without a panic about 100 s in, as audio started): more than gStormLimit
        // dispatches within 100 ms mask the line (armcpu_spi_mask, from IRQ context) and leave it to the 1 ms watch, which logs
        // it, runs the handlers itself and unmasks after 10 ms.
        const uint64_t now = mach_absolute_time();
        if (now - gStormWindowAt > gStorm100ms) {gStormWindowAt = now; gStormCount = 0;}
        gStormCount = gStormCount + 1;
        if (gStormCount > gStormLimit && !gStormMasked) {
            gStormMasked = now;
            gStormTrips = gStormTrips + 1;
            if (armcpu_spi_mask) armcpu_spi_mask(kIrq, true);
        }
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
        if (armcpu_spi_mask) armcpu_spi_mask(kIrq, !(any && !held) || gStormMasked);
        uint32_t m = 0;
        for (int i = 0; i < kSources; ++i) m |= (action[i] ? 1u : 0) << i | (enabled[i] ? 1u : 0) << (8 + i) | (everEnabled[i] ? 1u : 0) << (16 + i);
        gts8_usb_stats[54] = m;
    }
public:
    // The storm mask lifted (gStormMasked cleared by the watch): the line's mask from the sources' state again.
    static void stormRelease() {if (Gts8UsbNub *self = active) self->unmask();}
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

// ---- The battery as macOS sees it: an IOPMPowerSource (gts8-batt) ----
// powerd matches IOPMPowerSource services (IOServiceMatching("IOPMPowerSource"), PowerManagement's BatteryTimeRemaining.c, from
// memory of the open source; powerd itself is not on disk here) and reads the standard keys of IOPM.h from the registry each
// time the source sends kIOPMMessageBatteryStatusHasChanged (IOPMPowerSource::updateStatus). CurrentCapacity / MaxCapacity are
// percent (MaxCapacity 100) and AppleRawCurrentCapacity / AppleRawMaxCapacity mAh, as Apple Silicon's AppleSmartBattery publishes
// them; Temperature is 0.01 C. The class is this board's own (not AppleSmartBattery, which the kernel collection's
// AppleSmartBatteryManager defines). It is not in the power plane (the USB power-tree work hung there, v106/v107).
class Gts8Battery : public IOPMPowerSource {
    OSDeclareDefaultStructors(Gts8Battery)
    void num(const char *key, long long value, unsigned bits = 32) {
        const OSSymbol *k = OSSymbol::withCString(key);
        OSNumber *v = OSNumber::withNumber(static_cast<unsigned long long>(value), bits);
        if (k && v) setPSProperty(k, v);
        OSSafeReleaseNULL(v);
        OSSafeReleaseNULL(k);
    }
    void flag(const char *key, bool value) {
        const OSSymbol *k = OSSymbol::withCString(key);
        if (k) setPSProperty(k, value ? kOSBooleanTrue : kOSBooleanFalse);
        OSSafeReleaseNULL(k);
    }
    void text(const char *key, const char *value) {
        const OSSymbol *k = OSSymbol::withCString(key);
        OSString *v = OSString::withCString(value);
        if (k && v) setPSProperty(k, v);
        OSSafeReleaseNULL(v);
        OSSafeReleaseNULL(k);
    }
public:
    void publish(const BattSnap &s);
    unsigned registryPercent() {
        OSNumber *n = OSDynamicCast(OSNumber, getProperty(kIOPMPSCurrentCapacityKey));
        return n ? n->unsigned32BitValue() : 0xffffffffu;
    }
};
OSDefineMetaClassAndStructors(Gts8Battery, IOPMPowerSource)

void Gts8Battery::publish(const BattSnap &s) {
    int pct = (s.socX10 + 5) / 10;
    if (s.full) pct = 100;
    pct = pct < 0 ? 0 : pct > 100 ? 100 : pct;
    setBatteryInstalled(true);
    setExternalConnected(s.input);
    setExternalChargeCapable(s.input);
    // powerd lets the percentage rise only while AppleRawExternalConnected is true (or within 60 s of its change); without the key it
    // keeps the lower old value, so macOS followed the battery down but not up (v149: registry 27 -> 35 %, the user saw no change).
    // Read in the iOS 27.2 powerd (0x10000a1b0); the macOS 27.3 powerd is not on disk here. ExternalConnected does not stand in for it.
    flag("AppleRawExternalConnected", s.input);
    setIsCharging(s.charging);
    setAtWarnLevel(false);
    setAtCriticalLevel(false);
    setCurrentCapacity(unsigned(pct));
    setMaxCapacity(100);
    setVoltage(unsigned(s.vcellMv > 0 ? s.vcellMv : 0));
    setAmperage(s.avgMa);
    setCycleCount(unsigned(s.cycles > 0 ? s.cycles : 0));
    setLocation(0);
    const int remaining = s.charging ? s.ttfMin : s.input ? 0 : s.tteMin;
    setTimeRemaining(remaining >= 0 ? remaining : 65535);
    num(kIOPMPSDesignCapacityKey, s.designMah);
    num("AppleRawCurrentCapacity", s.repCapMah);
    num("AppleRawMaxCapacity", s.fullCapMah);
    num("NominalChargeCapacity", s.nomCapMah ? s.nomCapMah : s.fullCapMah);
    num("AppleRawBatteryVoltage", s.vcellMv);
    num("InstantAmperage", s.curMa);
    num("AvgTimeToEmpty", !s.input && s.tteMin >= 0 ? s.tteMin : 65535);
    num("AvgTimeToFull", s.charging && s.ttfMin >= 0 ? s.ttfMin : 65535);
    num("InstantTimeToEmpty", !s.input && s.tteMin >= 0 ? s.tteMin : 65535);
    if (s.batX10 != kNoTemp) num(kIOPMPSBatteryTemperatureKey, s.batX10 * 10);
    num("PermanentFailureStatus", 0);
    // UpdateTime (calendar seconds, as AppleSmartBattery publishes it): it changes on every publication, so updateStatus always
    // finds a change and always sends kIOPMMessageBatteryStatusHasChanged (v136: macOS kept the first percentage for 9 minutes).
    clock_sec_t sec = 0;
    clock_usec_t usec = 0;
    clock_get_calendar_microtime(&sec, &usec);
    num("UpdateTime", (long long)sec, 64);
    flag("FullyCharged", s.full);
    text(kIOPMPSManufacturerKey, "Samsung");
    text("DeviceName", "SM-X700 battery");
    // Board diagnostics (ioreg -rc Gts8Battery): thermal tier, faster charging on, temperature validated.
    text("Gts8ThermalTier", kTierName[s.tier & 3]);
    flag("Gts8FastCharging", s.fast);
    flag("Gts8TemperatureValidated", s.tempValid);
    if (s.input) {
        OSDictionary *d = OSDictionary::withCapacity(6);
        if (d) {
            OSNumber *watts = OSNumber::withNumber(uint64_t(s.adapterMv) * uint64_t(s.adapterMa) / 1000000, 32);
            OSNumber *ma = OSNumber::withNumber(uint64_t(s.adapterMa), 32), *mv = OSNumber::withNumber(uint64_t(s.adapterMv), 32);
            OSString *what = OSString::withCString(s.pdMv ? "pd charger" : "usb type-c");
            if (watts) d->setObject(kIOPMPSAdapterDetailsWattsKey, watts);
            if (ma) d->setObject(kIOPMPSAdapterDetailsAmperageKey, ma);
            if (mv) d->setObject("AdapterVoltage", mv);
            if (what) d->setObject(kIOPMPSAdapterDetailsDescriptionKey, what);
            d->setObject("IsWireless", kOSBooleanFalse);
            const OSSymbol *k = OSSymbol::withCString(kIOPMPSAdapterDetailsKey);
            if (k) setPSProperty(k, d);
            OSSafeReleaseNULL(k); OSSafeReleaseNULL(watts); OSSafeReleaseNULL(ma); OSSafeReleaseNULL(mv); OSSafeReleaseNULL(what);
            d->release();
        }
    }
    updateStatus();
}

namespace {
Gts8UsbXhci *gHost;
void idle_set(IOService *svc) {
    unsigned idle = 0;
    PE_parse_boot_argn("gts8-usb-idle", &idle, sizeof idle);
    if (idle) svc->setProperty("UsbIdlePolicy", 3600000ull, 32);
}
// ---- gts8-usb-int0: AppleUSBXHCI's transfer TRBs aimed at interrupter 0 ----
// Only interrupter 0 has an interrupt line here (SPI 133); Apple's TRBs name interrupter 1 (bulk, interrupt, control: io) and 2
// (isochronous) in dword 2 bits 31:22, and AppleUSBXHCI insists on 3 interrupters ("%d interrupters supported, %d are required"),
// so their events only reached Apple through the 1 ms watch (v121-v123: the SSL 2 Mk II's playback underran; v124/v125's timer
// calls reset the board). 26C5035r writes the target as an immediate in four functions:
//   AppleUSBXHCIRequest::prepare           +0x14f4 orr w8,w8,#0x400000  +0x14fc mov w9,#0x400000  +0x17c4 mov w8,#0x400000
//                                          +0x18e0 mov w8,#0x400000     +0x199c mov w10,#0x400000
//   AppleUSBXHCISparseRequest::prepare     +0x204  mov w11,#0x400000
//   AppleUSBXHCIIsochronousRequest::prepare +0x1208 mov w11,#0x800000   +0x16b4 orr w9,w9,#0x800000  +0x2408 mov w9,#0x800000
// Each becomes the same instruction without the target (mov wN,#0 / mov wN,wN), so every transfer event lands in interrupter 0's
// ring and raises the SPI; Apple's primaryInterrupt handles transfer events like ioInterrupt (AppleUSBXHCIDevice::transferEvent ->
// AppleUSBXHCIEndpoint -> the ring's transferEvent, the isochronous ring's own override included). The collection keeps Apple's
// layout with one slide: the runtime address of AppleUSBXHCI::gMetaClass (0xfffffe000cc7c3f8 in the 26C5035r kernelcache) gives
// it. Every word and both neighbours are checked first; a group is patched only if all its sites match (or are already patched),
// otherwise nothing of it is written and the 1 ms watch keeps serving that interrupter. The words are written through an uncached
// alias of their physical page (the text mapping stays read-only and executable), then the data and instruction cache lines of
// the text address are cleaned / invalidated. Before AppleUSBXHCI starts, so no TRB was built yet.
// gts8-usb-int0=<bits> (default 0 = off since v127: Apple's primaryInterrupt does not service rings set up for interrupters 1-2
// correctly: with 3 WindowServer stalled, with 2 almost every isochronous event was an under/overrun until AppleUSBXHCI reset the
// controller): 1 io targets, 2 isochronous targets.
struct XhciSite {uint64_t va; uint32_t before, old, after, repl; unsigned group;};
constexpr uint64_t kXhciMetaVa = 0xfffffe000cc7c3f8ull;
constexpr XhciSite kXhciSites[] = {
    {0xfffffe000b450800ull, 0x530f3908, 0x320a0108, 0xeb00035f, 0x2a0803e8, 1},   // orr w8,w8,#0x400000 -> mov w8,w8
    {0xfffffe000b450808ull, 0xeb00035f, 0x52a00809, 0x1a882128, 0x52800009, 1},   // mov w9,#0x400000 -> mov w9,#0
    {0xfffffe000b450ad0ull, 0xf900015f, 0x52a00808, 0xb9000948, 0x52800008, 1},
    {0xfffffe000b450becull, 0x9a90014a, 0x52a00808, 0xb9000148, 0x52800008, 1},
    {0xfffffe000b450ca8ull, 0x9a90016b, 0x52a0080a, 0xb900016a, 0x5280000a, 1},
    {0xfffffe000b497fb8ull, 0x9a90018c, 0x52a0080b, 0xb900018b, 0x5280000b, 1},   // AppleUSBXHCISparseRequest::prepare
    {0xfffffe000b473ab8ull, 0x9a90018c, 0x52a0100b, 0xb900018b, 0x5280000b, 2},   // isochronous: mov w11,#0x800000 -> #0
    {0xfffffe000b473f64ull, 0x2a094729, 0x32090129, 0x5280010a, 0x2a0903e9, 2},   // orr w9,w9,#0x800000 -> mov w9,w9
    {0xfffffe000b474cb8ull, 0x9a90016b, 0x52a01009, 0xb9000169, 0x52800009, 2},
};
unsigned xhciInt0() {
    unsigned want = 0;   // v127b (3): the desktop never came; v127d (2): isochronous errors piled up into controller resets
    PE_parse_boot_argn("gts8-usb-int0", &want, sizeof want);
    want &= 3u;
    if (!want) {LOG("int0: off (gts8-usb-int0=0): transfer events stay on interrupters 1-2 (1 ms watch)"); return 0;}
    const OSMetaClass *meta = Gts8UsbXhci::metaClass ? Gts8UsbXhci::metaClass->getSuperClass() : nullptr;
    if (!meta || strcmp(meta->getClassName(), "AppleUSBXHCI")) {LOG("int0: AppleUSBXHCI's metaclass not found: not patched"); return 0;}
    const uint64_t delta = uint64_t(uintptr_t(meta)) - kXhciMetaVa;
    auto word = [&](uint64_t va) {return *reinterpret_cast<const volatile uint32_t *>(uintptr_t(va + delta));};
    unsigned done = 0;
    for (unsigned g = 1; g <= 2; g <<= 1) {
        if (!(want & g)) continue;
        bool match = true;
        unsigned already = 0, sites = 0;
        for (const XhciSite &x : kXhciSites) {
            if (x.group != g) continue;
            ++sites;
            const uint32_t b = word(x.va - 4), w = word(x.va), a = word(x.va + 4);
            if (b != x.before || a != x.after || (w != x.old && w != x.repl)) {
                match = false;
                LOG("int0: %s site %llx: %08x %08x %08x, expected %08x %08x|%08x %08x: group not patched", g == 1 ? "io" : "isochronous",
                    x.va + delta, b, w, a, x.before, x.old, x.repl, x.after);
            }
            already += w == x.repl;
        }
        if (!match) continue;
        unsigned wrote = 0;
        for (const XhciSite &x : kXhciSites) {
            if (x.group != g || word(x.va) == x.repl) continue;
            const uintptr_t va = uintptr_t(x.va + delta);
            const uint64_t pa = ml_static_vtop(va);
            const vm_offset_t map = pa ? ml_io_map(pa & ~0x3fffull, 0x4000) : 0;
            if (!map) {LOG("int0: site %lx: no alias of pa %llx", (unsigned long)va, pa); continue;}
            __asm__ volatile("dc civac, %0\n dsb sy" :: "r"(va) : "memory");
            *reinterpret_cast<volatile uint32_t *>(map + (pa & 0x3fff)) = x.repl;
            __asm__ volatile("dsb sy\n dc civac, %0\n dsb ish\n ic ivau, %0\n dsb ish\n isb" :: "r"(va) : "memory");
            if (word(x.va) == x.repl) ++wrote;
            else LOG("int0: site %lx reads %08x after the write", (unsigned long)va, word(x.va));
        }
        if (wrote + already == sites) done |= g;
        LOG("int0: %s Interrupter Target -> 0: %u of %u sites written, %u already, slide %llx", g == 1 ? "io (was 1)" : "isochronous (was 2)",
            wrote, sites, already, delta);
    }
    return done;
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
// gts8-usb-v (default 0): extra xHCI logging. v117l: a 15-minute boot's 1 MiB log held only its last 50 s, 9140 lines of them the
// failing-transfer dump of interrupter 0 (an isochronous IN's ring overrun, code 15, 20 a second, 8 lines each). By default every
// transfer event is counted (endpoints line), and only the first event of each slot / endpoint / completion code is logged, with the
// endpoint and slot contexts. Bits: 1 every event of interrupters 1-2 and each EP0 request (at most 1500 lines), 2 every event of
// interrupter 0 with the ring dump of each failed transfer, the whole input and output contexts of each command, and the interrupter
// registers whenever ERDP or IMAN moves, 4 successful transfers on interrupter 0 (at most 200).
unsigned gVerbose;
uint64_t msNow() {uint64_t ns; absolutetime_to_nanoseconds(mach_absolute_time(), &ns); return ns / 1000000;}
uint64_t usNow() {uint64_t ns; absolutetime_to_nanoseconds(mach_absolute_time(), &ns); return ns / 1000;}
// The last time (us) an isochronous transfer event was seen: any event on interrupter 2 (Apple's isochronous completions), or a
// ring underrun / overrun / missed service (codes 14, 15, 23) on interrupter 0. Drives the isochronous fast mode of the port watch.
volatile uint64_t gIsoSeenUs;
uint32_t gIsoUnderruns, gIsoOverruns, gIsoMissed;
// Transfer events per interrupter (0-2), the endpoint type of each slot/DCI from its context (epLine), and the gts8-usb-int0
// result (0 not patched, bit 0 io targets, bit 1 isochronous targets).
uint32_t gXferEvents[3];
uint8_t gEpType[65][32];
unsigned gInt0Mode;
// The controller's output device context of a slot (DCBAA[slot]), 0 if none; context size from HCCPARAMS1.CSZ.
unsigned ctxSize() {return (rd(xhciRegs, 0x10) & (1u << 2)) ? 64 : 32;}
uint64_t outputCtx(unsigned slot) {
    const vm_offset_t op = xhciRegs + (rd(xhciRegs, 0) & 0xffu);
    const uint64_t dcbaap = (rd(op, 0x30) | uint64_t(rd(op, 0x34)) << 32) & ~0x3full;
    uint32_t e[2] = {};
    if (!slot || slot > 255 || !dcbaap || !readPhys(dcbaap + 8 * slot, e, 8)) return 0;
    return (e[0] | uint64_t(e[1]) << 32) & ~0x3full;
}
// The slot context, one line: speed (1 FS, 2 LS, 3 HS), route string, hub / MTT / ports, the TT hub slot and port of a FS/LS device
// behind a HS hub, TT think time (0-3: 8-32 FS bit times), USB address, slot state (1 default, 2 addressed, 3 configured).
void slotLine(unsigned slot, const char *why) {
    const uint64_t out = outputCtx(slot);
    uint32_t s[4] = {};
    if (!out || !readPhys(out, s, 16)) {LOG("xhci: slot %u %s: no output context", slot, why); return;}
    LOG("xhci: slot %u %s: speed %u route %05x hub %u MTT %u ports %u root port %u TT slot %u port %u TTT %u address %u state %u entries %u", slot,
        why, (s[0] >> 20) & 15u, s[0] & 0xfffffu, (s[0] >> 26) & 1u, (s[0] >> 25) & 1u, s[1] >> 24, (s[1] >> 16) & 0xffu, s[2] & 0xffu,
        (s[2] >> 8) & 0xffu, (s[2] >> 16) & 3u, s[3] & 0xffu, s[3] >> 27, s[0] >> 27);
}
// An endpoint context, one line (xHCI 6.2.3): type, state (0 disabled, 1 running, 2 halted, 3 stopped, 4 error), Max Packet Size,
// Max Burst, Mult, Interval (2^n x 125 us), CErr, Average TRB Length, Max ESIT Payload, TR Dequeue Pointer and DCS.
void epLine(unsigned slot, unsigned dci, const char *why) {
    static const char *const kType[8] = {"invalid", "isoch-out", "bulk-out", "intr-out", "control", "isoch-in", "bulk-in", "intr-in"};
    const uint64_t out = outputCtx(slot);
    uint32_t e[5] = {};
    if (!out || dci < 1 || dci > 31 || !readPhys(out + uint64_t(ctxSize()) * dci, e, 20)) {LOG("xhci: slot %u dci %u %s: no context", slot, dci, why); return;}
    const uint64_t deq = e[2] | uint64_t(e[3]) << 32;
    if (slot <= 64) gEpType[slot][dci] = uint8_t((e[1] >> 3) & 7u);
    LOG("xhci: slot %u dci %u %s: %s state %u MPS %u burst %u mult %u interval %u CErr %u avgTRB %u maxESIT %u deq %llx DCS %u", slot, dci, why,
        kType[(e[1] >> 3) & 7u], e[0] & 7u, e[1] >> 16, (e[1] >> 8) & 0xffu, (e[0] >> 8) & 3u, (e[0] >> 16) & 0xffu, (e[1] >> 1) & 3u,
        e[4] & 0xffffu, (e[0] >> 24) << 16 | e[4] >> 16, deq & ~0xfull, unsigned(deq & 1u));
}
// Transfer completions per (slot, DCI) on every interrupter: success, short packet, other (with the last other code). Cleared for a
// slot when an Enable Slot or Disable Slot command completes for it (v117l: a replug's transaction errors, code 4 on every pending
// interrupt IN, stayed in the counts of the slot's next device).
struct EpCounts {uint8_t slot, ep, lastCode, used; uint32_t ok, shortPkt, other;};
EpCounts gEp[48];
void epCount(unsigned slot, unsigned ep, unsigned code) {
    EpCounts *e = nullptr;
    for (EpCounts &c : gEp) {if (c.used && c.slot == slot && c.ep == ep) {e = &c; break;} if (!c.used && !e) e = &c;}
    if (!e) return;
    if (!e->used) {e->ok = e->shortPkt = e->other = 0; e->lastCode = 0; e->slot = uint8_t(slot); e->ep = uint8_t(ep); e->used = 1;}
    if (code == 1) ++e->ok; else if (code == 13) ++e->shortPkt; else {++e->other; e->lastCode = uint8_t(code);}
}
// The first event of each (slot, DCI, completion code) other than success and short packet: logged once with its contexts.
struct FirstSeen {uint8_t slot, dci, code;};
FirstSeen gSeen[64];
unsigned gSeenCount;
bool firstOf(unsigned slot, unsigned dci, unsigned code) {
    for (unsigned i = 0; i < gSeenCount; ++i) if (gSeen[i].slot == slot && gSeen[i].dci == dci && gSeen[i].code == code) return false;
    if (gSeenCount >= 64) return false;
    gSeen[gSeenCount++] = {uint8_t(slot), uint8_t(dci), uint8_t(code)};
    return true;
}
void slotReset(unsigned slot) {
    for (EpCounts &c : gEp) if (c.used && c.slot == slot) c.used = 0;
    unsigned kept = 0;
    for (unsigned i = 0; i < gSeenCount; ++i) if (gSeen[i].slot != slot) gSeen[kept++] = gSeen[i];
    gSeenCount = kept;
}
// A failed transfer's first occurrence: the event, the endpoint and the slot as the controller holds them now.
void firstError(unsigned intr, const uint32_t (&t)[4]) {
    const unsigned slot = t[3] >> 24, dci = (t[3] >> 16) & 31u, code = t[2] >> 24;
    if (!firstOf(slot, dci, code)) return;
    LOG("xhci: i%u slot %u dci %u code %u (first) residual %u TRB %08x%08x", intr, slot, dci, code, t[2] & 0xffffffu, t[1], t[0]);
    epLine(slot, dci, "at the error");
    slotLine(slot, "at the error");
}
// The event TRBs an interrupter's handler consumed since the last look (from the previous ERDP to the new one, across the end of
// its single ERST segment), at most 256 a look; each one given to fn(at, trb).
template <typename F> void newEvents(uint64_t erstba, uint64_t deq, uint64_t &last, F &&fn) {
    deq &= ~0xfull;
    if (!deq || deq == last) return;
    uint32_t erst[4] = {};
    if (!readPhys(erstba & ~0x3full, erst, 16)) {last = deq; return;}
    const uint64_t base = (erst[0] | uint64_t(erst[1]) << 32) & ~0x3full, end = base + (erst[2] & 0xffffu) * 16ull;
    if (deq < base || deq > end) {last = deq; return;}
    auto run = [&](uint64_t from, uint64_t to) {
        if (to - from > 256 * 16) from = to - 256 * 16;
        for (uint64_t at = from; at < to; at += 16) {
            uint32_t t[4] = {};
            if (!readPhys(at, t, 16)) break;
            fn(at, t);
        }
    };
    if (last < base || last > end) run(deq - base > 4 * 16 ? deq - 4 * 16 : base, deq);   // the first look: the last few only
    else if (last < deq) run(last, deq);
    else {run(last, end); run(base, deq);}
    last = deq;
}
// Event TRBs of interrupter 0 (commands, port changes, and the transfer events without an Interrupter Target: ring under/overrun).
// Type (dword 3 bits 15:10), completion code (dword 2 bits 31:24), slot (dword 3 bits 31:24), endpoint (bits 20:16), the TRB pointer.
// Types: 32 transfer, 33 command completion, 34 port status change; codes: 1 success, 4 USB transaction error, 5 TRB error, 6 stall,
// 13 short packet, 14/15 ring under/overrun, 17 parameter error, 19 context state error, 21 event ring full, 23 missed service,
// 26 stopped. The ERST entry (segment base, size) is logged once.
unsigned gOkLogs, gI0Lines;
void i0Event(uint64_t at, const uint32_t (&t)[4]) {
    const unsigned type = (t[3] >> 10) & 63u, code = t[2] >> 24, slot = t[3] >> 24, dci = (t[3] >> 16) & 31u;
    const bool failed = type == 32 && code != 1 && code != 13;
    if (type == 32) {
        epCount(slot, dci, code);
        ++gXferEvents[0];
        if (slot <= 64 && (gEpType[slot][dci] == 1 || gEpType[slot][dci] == 5)) gIsoSeenUs = usNow();   // isoch OUT / IN
    }
    if (type == 32 && (code == 14 || code == 15 || code == 23)) {
        gIsoSeenUs = usNow();
        if (code == 14) ++gIsoUnderruns; else if (code == 15) ++gIsoOverruns; else ++gIsoMissed;
    }
    const bool first = failed && firstOf(slot, dci, code);
    // Default: commands and port changes (at most 400 lines a boot) and a failed transfer's first occurrence; gts8-usb-v=2 every event.
    // (type 39, MFINDEX wrap, comes every 2 s: only with gts8-usb-v=2)
    if ((gVerbose & 2) || first || (type != 32 && type != 39 && gI0Lines < 400)) {
        if (type != 32) ++gI0Lines;
        LOG("xhci: event @%llx: type %u code %u slot %u ep %u ptr %08x%08x param %06x C %u", at, type, code, slot, dci, t[1], t[0], t[2] & 0xffffffu,
            t[3] & 1u);
    }
    if (type == 33 && code == 1) {
        uint32_t c[4] = {};
        const uint64_t cmdAt = (t[0] | uint64_t(t[1]) << 32) & ~0xfull;
        const unsigned ctype = readPhys(cmdAt, c, 16) ? (c[3] >> 10) & 63u : 0;
        // Enable Slot (9) / Disable Slot (10): the slot's counts and first-error marks start again.
        if (ctype == 9 || ctype == 10) slotReset(slot);
        // Address Device (11), Configure Endpoint (12), Evaluate Context (13): the slot context and each endpoint context the command
        // added (Input Control Context add flags, bit n = DCI n), one line each, from the output device context; gts8-usb-v=2 also
        // the whole input and output contexts as dwords.
        if (ctype == 11 || ctype == 12 || ctype == 13) {
            const unsigned ctx = ctxSize(), cslot = c[3] >> 24;
            const uint64_t input = (c[0] | uint64_t(c[1]) << 32) & ~0xfull;
            uint32_t icc[2] = {};
            const uint32_t add = readPhys(input, icc, 8) ? icc[1] : 0;
            // Endpoint types for the isochronous detection, whether or not the lines below are logged.
            if (cslot <= 64) if (const uint64_t out = outputCtx(cslot))
                for (unsigned d = 1; d < 32; ++d) {
                    uint32_t e1[2] = {};
                    if ((add & (1u << d)) && readPhys(out + uint64_t(ctx) * d, e1, 8)) gEpType[cslot][d] = uint8_t((e1[1] >> 3) & 7u);
                }
            static const char *const kCmd[3] = {"Address Device", "Configure Endpoint", "Evaluate Context"};
            if (gI0Lines < 400 || (gVerbose & 2)) {
                ++gI0Lines;
                slotLine(cslot, kCmd[ctype - 11]);
                for (unsigned d = 1; d < 32; ++d) if (add & (1u << d)) epLine(cslot, d, kCmd[ctype - 11]);
            }
            if (gVerbose & 2) {
                LOG("xhci: command @%llx type %u slot %u: %08x %08x %08x %08x; input context %llx (contexts %u bytes)", cmdAt, ctype, cslot, c[0],
                    c[1], c[2], c[3], input, ctx);
                dumpContexts("input", input, 3, ctx);
                if (const uint64_t output = outputCtx(cslot)) {
                    LOG("xhci: DCBAA[%u] = %llx", cslot, output);
                    dumpContexts("output", output, 2, ctx);
                }
            }
        }
    }
    if (failed && (first || (gVerbose & 2))) {
        // The SMMU context's and the global fault state, the transfer ring around the TRB it stopped at, and the port.
        if (first) {epLine(slot, dci, "at the error"); slotLine(slot, "at the error");}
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
        const vm_offset_t op = xhciRegs + (rd(xhciRegs, 0) & 0xffu);
        LOG("xhci: at the stop: PORTSC %08x/%08x (PLS %u/%u)", rd(op, 0x400), rd(op, 0x410), (rd(op, 0x400) >> 5) & 15u, (rd(op, 0x410) >> 5) & 15u);
    }
    if (type == 32 && !failed && (gVerbose & 4) && gOkLogs < 200) {
        ++gOkLogs;
        LOG("xhci: transfer ok slot %u ep %u code %u residual %u", slot, dci, code, t[2] & 0xffffffu);
    }
}
void dumpEvents(uint64_t erstba, uint64_t erdp) {
    static bool erstLogged;
    static uint64_t lastDeq;
    if (!erstLogged) {
        uint32_t erst[4] = {};
        if (readPhys(erstba & ~0x3full, erst, 16)) {
            erstLogged = true;
            const uint64_t base = erst[0] | uint64_t(erst[1]) << 32, deq = erdp & ~0xfull;
            const uint32_t count = erst[2] & 0xffff;
            LOG("xhci: ERST %llx entry 0: segment %llx, %u TRBs; ERDP %llx %s", erstba, base, count, erdp,
                deq >= base && deq < base + count * 16ull ? "inside" : "OUTSIDE the segment");
        }
    }
    newEvents(erstba, erdp, lastDeq, [](uint64_t at, const uint32_t (&t)[4]) {i0Event(at, t);});
}
// Interrupters 1 and up (HCSPARAMS1 MaxIntrs, 3 here: Apple's transfer completions go to 1, some isochronous ones to 2): every
// transfer event counted; a failed one's first occurrence logged with its contexts; gts8-usb-v=1 every event and each EP0 request
// it ended (from the nearest Setup TRB before it; v98: the hub's class requests, e.g. SET_FEATURE PORT_SUSPEND = 23 03 0002 <port>).
void otherEvents(uint32_t rts) {
    static uint64_t last[4];
    static unsigned lines;
    const unsigned intrs = (rd(xhciRegs, 4) >> 8) & 0x7ffu;
    for (unsigned i = 1; i < intrs && i < 4 && rts + 0x20 + 32 * i + 0x20 <= 0x8000; ++i) {
        const uint32_t b = rts + 0x20 + 32 * i;
        const uint64_t erstba = rd(xhciRegs, b + 0x10) | uint64_t(rd(xhciRegs, b + 0x14)) << 32;
        const uint64_t erdp = rd(xhciRegs, b + 0x18) | uint64_t(rd(xhciRegs, b + 0x1c)) << 32;
        if (!erstba) continue;
        newEvents(erstba, erdp, last[i], [i](uint64_t at, const uint32_t (&t)[4]) {
            const unsigned type = (t[3] >> 10) & 63u, code = t[2] >> 24;
            if (type == 32) {
                epCount(t[3] >> 24, (t[3] >> 16) & 31u, code);
                if (i < 3) ++gXferEvents[i];
                if (i == 2 || code == 14 || code == 15 || code == 23) gIsoSeenUs = usNow();
                if (code == 14) ++gIsoUnderruns; else if (code == 15) ++gIsoOverruns; else if (code == 23) ++gIsoMissed;
                if (code != 1 && code != 13) firstError(i, t);
            }
            if (!(gVerbose & 1) || lines >= 1500) return;
            ++lines;
            LOG("xhci: i%u event @%llx: type %u code %u slot %u ep %u residual %u ptr %08x%08x", i, at, type, code, t[3] >> 24, (t[3] >> 16) & 31u,
                t[2] & 0xffffffu, t[1], t[0]);
            if (type == 32 && ((t[3] >> 16) & 31u) == 1) {
                const uint64_t trbAt = (t[0] | uint64_t(t[1]) << 32) & ~0xfull;
                for (unsigned back = 0; back <= 4 && trbAt >= 16 * back; ++back) {
                    uint32_t q[4] = {};
                    if (!readPhys(trbAt - 16 * back, q, 16)) break;
                    if (((q[3] >> 10) & 63u) == 2) {
                        LOG("xhci: i%u   slot %u request %02x %02x wValue %04x wIndex %04x wLength %u -> code %u", i, t[3] >> 24, q[0] & 0xff,
                            (q[0] >> 8) & 0xff, q[0] >> 16, q[1] & 0xffff, q[1] >> 16, code);
                        break;
                    }
                }
            }
        });
    }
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
// The xHCI slot holding USB address addr (the output slot context's USB Device Address; the DWC3 gives slot n address n), 0 if none.
unsigned slotForAddress(unsigned addr, unsigned *speed = nullptr) {
    if (!addr) return 0;
    const unsigned slots = rd(xhciRegs, 4) & 0xffu;
    for (unsigned slot = 1; slot <= slots && slot <= 64; ++slot) {
        const uint64_t out = outputCtx(slot);
        uint32_t s[4] = {};
        if (!out || !readPhys(out, s, 16) || (s[3] & 0xffu) != addr || (s[3] >> 27) < 2) continue;
        if (speed) *speed = (s[0] >> 20) & 15u;
        return slot;
    }
    return 0;
}
const char *speedName(unsigned speed) {return speed == 1 ? "FS" : speed == 2 ? "LS" : speed == 3 ? "HS" : speed == 4 ? "SS" : "?";}
unsigned numProp(IORegistryEntry *e, const char *key, const char *alt = nullptr) {
    OSNumber *n = e ? OSDynamicCast(OSNumber, e->getProperty(key)) : nullptr;
    if (!n && alt && e) n = OSDynamicCast(OSNumber, e->getProperty(alt));
    return n ? n->unsigned32BitValue() : 0;
}
// Which slot is which device ("slots: <slot>=<vid:pid> <speed> <name>"), for the endpoints line: on change and every 60 s.
void slotMap(uint64_t now) {
    static uint32_t lastHash;
    static uint64_t lastPrint;
    char line[400] = {};
    unsigned used = 0;
    uint32_t hash = 0;
    OSDictionary *m = IOService::serviceMatching("IOUSBHostDevice");
    OSIterator *it = m ? IOService::getMatchingServices(m) : nullptr;
    while (OSObject *o = it ? it->getNextObject() : nullptr) {
        IOService *dev = OSDynamicCast(IOService, o);
        if (!dev) continue;
        unsigned speed = 0;
        const unsigned addr = numProp(dev, "kUSBAddress", "USB Address"), slot = slotForAddress(addr, &speed);
        const unsigned vid = numProp(dev, "idVendor"), pid = numProp(dev, "idProduct");
        hash = hash * 31 + (slot << 24 | addr << 16) + (vid << 16 | pid);
        if (used < sizeof line)
            used += snprintf(line + used, sizeof line - used, " %u=%04x:%04x %s %.20s;", slot, vid, pid, speedName(speed), dev->getName());
    }
    OSSafeReleaseNULL(it); OSSafeReleaseNULL(m);
    if (hash == lastHash && (!used || now - lastPrint < 60000)) return;
    lastHash = hash; lastPrint = now;
    LOG("slots:%s", used ? line : " none");
}
// A registry entry's properties as "storage: props <class> <name>: key=value ..." lines (numbers, booleans, strings, data lengths,
// one level of dictionaries as key={k=v ...}); budget counts the lines left.
void propLines(IORegistryEntry *e, unsigned &budget) {
    OSDictionary *props = e ? e->dictionaryWithProperties() : nullptr;
    OSCollectionIterator *ki = props ? OSCollectionIterator::withCollection(props) : nullptr;
    char line[232];
    snprintf(line, sizeof line, "%s %s:", e ? e->getMetaClass()->getClassName() : "?", e ? e->getName() : "?");
    auto value = [](OSObject *v, char *out, size_t n) {
        if (OSNumber *num = OSDynamicCast(OSNumber, v)) snprintf(out, n, "%llu", num->unsigned64BitValue());
        else if (OSBoolean *b = OSDynamicCast(OSBoolean, v)) snprintf(out, n, "%s", b->isTrue() ? "yes" : "no");
        else if (OSString *str = OSDynamicCast(OSString, v)) snprintf(out, n, "%s", str->getCStringNoCopy());
        else if (OSData *d = OSDynamicCast(OSData, v)) snprintf(out, n, "<%u bytes>", d->getLength());
        else if (OSArray *a = OSDynamicCast(OSArray, v)) snprintf(out, n, "[%u]", a->getCount());
        else snprintf(out, n, "?");
    };
    auto emit = [&](const char *item) {
        if (strlen(line) + strlen(item) >= sizeof line - 1) {
            if (budget) {--budget; LOG("storage: props %s", line);}
            snprintf(line, sizeof line, "  ...");
        }
        strlcat(line, item, sizeof line);
    };
    while (OSSymbol *k = ki ? OSDynamicCast(OSSymbol, ki->getNextObject()) : nullptr) {
        OSObject *v = props->getObject(k);
        char item[200];
        if (OSDictionary *sub = OSDynamicCast(OSDictionary, v)) {
            snprintf(item, sizeof item, " %s={", k->getCStringNoCopy());
            emit(item);
            OSCollectionIterator *si = OSCollectionIterator::withCollection(sub);
            while (OSSymbol *sk = si ? OSDynamicCast(OSSymbol, si->getNextObject()) : nullptr) {
                char val[96];
                value(sub->getObject(sk), val, sizeof val);
                snprintf(item, sizeof item, " %s=%s", sk->getCStringNoCopy(), val);
                emit(item);
            }
            OSSafeReleaseNULL(si);
            emit(" }");
            continue;
        }
        char val[128];
        value(v, val, sizeof val);
        snprintf(item, sizeof item, " %s=%s", k->getCStringNoCopy(), val);
        emit(item);
    }
    if (budget) {--budget; LOG("storage: props %s", line);}
    OSSafeReleaseNULL(ki); OSSafeReleaseNULL(props);
}
// The registry's busy services: from the root, every child with a non-zero busy count is followed down to the busy services none
// of whose children are busy (the ones holding the count up), at most 8, with their class, name, state and busy count. Logged
// when that set changes and every 60 s while the root is busy (IOKit publishes hidden media and considers kext unloads only once
// the root goes quiet).
void registryBusy(uint64_t now) {
    IOService *root = IOService::getServiceRoot();
    if (!root) return;
    char line[460] = {};
    unsigned used = 0, leaves = 0;
    IOService *stack[64];
    unsigned depth = 0;
    stack[depth++] = root;
    while (depth && leaves < 8) {
        IOService *svc = stack[--depth];
        bool busyChild = false;
        if (OSIterator *kids = svc->getChildIterator(gIOServicePlane)) {
            while (OSObject *o = kids->getNextObject()) {
                IOService *k = OSDynamicCast(IOService, o);
                if (k && k->getBusyState() && depth < 64) {stack[depth++] = k; busyChild = true;}
            }
            kids->release();
        }
        if (!busyChild && svc != root && used < sizeof line) {
            ++leaves;
            used += snprintf(line + used, sizeof line - used, " %s %.24s:%x/%u;", svc->getMetaClass()->getClassName(), svc->getName(),
                             unsigned(svc->getState()), unsigned(svc->getBusyState()));
        }
    }
    const unsigned busy = unsigned(root->getBusyState());
    static uint32_t lastHash = 0xffffffffu;
    static uint64_t lastPrint;
    uint32_t hash = busy;
    for (unsigned i = 0; i < used && i < sizeof line; ++i) hash = hash * 31 + uint8_t(line[i]);
    if (hash == lastHash && (!busy || now - lastPrint < 60000)) return;
    lastHash = hash; lastPrint = now;
    LOG("registry busy: root %u, busy leaves (class name:state/busy):%s", busy, used ? line : " none");
}
// File system processes (DiskArbitration, FSKit, the msdos / exFAT modules, fsck, mount), each name with its pid, logged when the
// set changes (from the 10 s pass): a probe that never starts or never ends shows here.
void fsProcs() {
    static const char *const kNames[] = {"diskarbitrationd", "fskit", "msdos", "exfat", "fsck", "mount", "extensionkit", "DiskManagement",
                                         "Disk Utility", "storagekit", "lifs", "userfs", "FSKit", "com.apple.fskit"};
    char line[400] = {};
    unsigned used = 0;
    for (int pid = 1; pid < 8000; ++pid) {
        proc_t p = proc_find(pid);
        if (!p) continue;
        char name[64] = {};
        proc_name(pid, name, sizeof name);
        proc_rele(p);
        bool match = false;
        for (const char *k : kNames) {
            const size_t kl = strlen(k);
            for (const char *c = name; *c && !match; ++c) match = !strncmp(c, k, kl);
        }
        if (match && used < sizeof line) used += snprintf(line + used, sizeof line - used, " %s[%d]", name, pid);
    }
    static uint32_t lastHash = 0xffffffffu;
    uint32_t hash = 0;
    for (unsigned i = 0; i < used && i < sizeof line; ++i) hash = hash * 31 + uint8_t(line[i]);
    if (hash != lastHash) {lastHash = hash; LOG("storage: fs processes:%s", used ? line : " none");}
}
// Every mass storage interface (class 8): its slot, address, speed, subclass and protocol (0x50 BOT, 0x62 UAS, 0x00/0x01 CBI), the
// driver chain below it (first child at each level, e.g. IOUSBMassStorageInterfaceNub > IOUSBMassStorageDriverNub >
// IOUSBMassStorageDriver > ... > IOMedia), the BOT / UAS drivers, block storage drivers and IOMedia anywhere below it (with their BSD
// names), and the slot's transfer counts per DCI. Logged on change (the counts aside) and every 60 s; on change also the slot's
// endpoint contexts. Registry walks, not getMatchingServices: a driver that never called registerService() is counted too.
void storageStats(uint64_t now) {
    static uint32_t lastHash;
    static uint64_t lastPrint;
    static char lines[4][460];
    bzero(lines, sizeof lines);
    unsigned slotsOf[4] = {}, n = 0;
    uint32_t hash = 0;
    bool hidden = false;
    OSDictionary *m = IOService::serviceMatching("IOUSBHostInterface");
    OSIterator *it = m ? IOService::getMatchingServices(m) : nullptr;
    while (OSObject *o = it ? it->getNextObject() : nullptr) {
        IOService *intf = OSDynamicCast(IOService, o);
        if (!intf || numProp(intf, "bInterfaceClass") != 8 || n >= 4) continue;
        const unsigned sub = numProp(intf, "bInterfaceSubClass"), proto = numProp(intf, "bInterfaceProtocol"), ifn = numProp(intf, "bInterfaceNumber");
        IOService *dev = intf->getProvider();
        unsigned speed = 0;
        const unsigned addr = numProp(dev, "kUSBAddress", "USB Address"), slot = slotForAddress(addr, &speed);
        char chain[200] = {};
        unsigned cu = 0, depth = 0;
        for (IORegistryEntry *e = intf->getChildEntry(gIOServicePlane); e && depth < 12 && cu < sizeof chain; e = e->getChildEntry(gIOServicePlane), ++depth)
            cu += snprintf(chain + cu, sizeof chain - cu, "%s%s", depth ? ">" : "", e->getMetaClass()->getClassName());
        unsigned bot = 0, uas = 0, block = 0, media = 0;
        char bsd[120] = {};
        unsigned bu = 0;
        if (IORegistryIterator *ri = IORegistryIterator::iterateOver(intf, gIOServicePlane, kIORegistryIterateRecursively)) {
            while (IORegistryEntry *e = ri->getNextObject()) {
                if (e->metaCast("IOUSBMassStorageUASDriver")) ++uas;
                else if (e->metaCast("IOUSBMassStorageDriver")) ++bot;
                if (e->metaCast("IOBlockStorageDriver")) ++block;
                if (e->metaCast("IOMedia")) {
                    ++media;
                    OSString *name = OSDynamicCast(OSString, e->getProperty("BSD Name"));
                    IOService *svc = OSDynamicCast(IOService, e);
                    if (svc && (svc->getState() & kIOServiceReservedMatchState)) hidden = true;
                    if (bu < sizeof bsd)
                        bu += snprintf(bsd + bu, sizeof bsd - bu, " %s%s[s=%x b=%u]", name ? name->getCStringNoCopy() : "(no BSD name)",
                                       svc && svc->isOpen() ? "(open)" : "", svc ? unsigned(svc->getState()) : 0, svc ? unsigned(svc->getBusyState()) : 0);
                }
            }
            ri->release();
        }
        // The first time a disk shows up below the interface: every registry entry from the interface down, with its properties
        // (DiskArbitration reads IOMedia's Whole / Leaf / Removable / Ejectable / Writable / Content and, from the parents,
        // Protocol Characteristics / Device Characteristics), at most 80 lines a disk.
        if (media) {
            static const void *dumped[16];
            const void *key = nullptr;
            if (IORegistryIterator *ri = IORegistryIterator::iterateOver(intf, gIOServicePlane, kIORegistryIterateRecursively)) {
                while (IORegistryEntry *e = ri->getNextObject()) if (e->metaCast("IOMedia")) {key = e; break;}
                ri->release();
            }
            bool seen = false;
            for (const void *d : dumped) seen = seen || d == key;
            static uint64_t lastProps;
            if (key && (!seen || now - lastProps >= 300000)) {
                static unsigned next;
                if (!seen) dumped[next++ % 16] = key;
                lastProps = now;
                unsigned budget = 80;
                propLines(intf, budget);
                if (IORegistryIterator *ri = IORegistryIterator::iterateOver(intf, gIOServicePlane, kIORegistryIterateRecursively)) {
                    while (IORegistryEntry *e = ri->getNextObject()) propLines(e, budget);
                    ri->release();
                }
            }
        }
        // IOKit state of every node from the USB device down (s = IOService::getState(): 1 inactive, 2 registered, 4 matched, 8 first
        // publish, 0x10 first match; b = getBusyState(), which stays non-zero while some node below is still matching or starting and
        // holds back the matched notifications DiskArbitration waits for), and, to compare, the internal disk0's IOMedia.
        {
            char st[440] = {};
            unsigned su = 0;
            auto add = [&](IORegistryEntry *e) {
                IOService *svc = OSDynamicCast(IOService, e);
                if (!svc || su >= sizeof st) return;
                OSString *bn = OSDynamicCast(OSString, e->getProperty("BSD Name"));
                su += snprintf(st + su, sizeof st - su, " %s%s%s:%x/%u", e->getMetaClass()->getClassName(), bn ? "=" : "",
                               bn ? bn->getCStringNoCopy() : "", unsigned(svc->getState()), unsigned(svc->getBusyState()));
            };
            add(dev);
            add(intf);
            if (IORegistryIterator *ri = IORegistryIterator::iterateOver(intf, gIOServicePlane, kIORegistryIterateRecursively)) {
                while (IORegistryEntry *e = ri->getNextObject()) add(e);
                ri->release();
            }
            OSDictionary *bm = IOService::serviceMatching("IOMedia");
            OSIterator *mi = bm ? IOService::getMatchingServices(bm) : nullptr;
            while (OSObject *o = mi ? mi->getNextObject() : nullptr) {
                IOService *svc = OSDynamicCast(IOService, o);
                OSString *bn = svc ? OSDynamicCast(OSString, svc->getProperty("BSD Name")) : nullptr;
                if (bn && bn->isEqualTo("disk0")) {
                    if (su < sizeof st) su += snprintf(st + su, sizeof st - su, " | internal disk0:%x/%u", unsigned(svc->getState()), unsigned(svc->getBusyState()));
                    break;
                }
            }
            OSSafeReleaseNULL(mi); OSSafeReleaseNULL(bm);
            static uint32_t lastSt;
            static uint64_t lastStPrint;
            uint32_t h = 0;
            for (unsigned i = 0; i < su && i < sizeof st; ++i) h = h * 31 + uint8_t(st[i]);
            if (h != lastSt || now - lastStPrint >= 60000) {
                lastSt = h; lastStPrint = now;
                LOG("storage: state (class=bsd:state/busy):%s", st);
            }
        }
        const char *pname = proto == 0x50 ? "BOT" : proto == 0x62 ? "UAS" : proto <= 1 ? "CBI" : "?";
        snprintf(lines[n], sizeof lines[n], "slot %u address %u %04x:%04x %s interface %u subclass %02x protocol %02x (%s) | BOT %u UAS %u block %u "
                 "IOMedia %u%s | %s", slot, addr, numProp(dev, "idVendor"), numProp(dev, "idProduct"), speedName(speed), ifn, sub, proto, pname,
                 bot, uas, block, media, bsd, cu ? chain : "no driver attached");
        for (const char *c = lines[n]; *c; ++c) hash = hash * 31 + uint8_t(*c);
        slotsOf[n++] = slot;
    }
    OSSafeReleaseNULL(it); OSSafeReleaseNULL(m);
    // v120: the stick's IOMedia carried state 0x8000001e, the internal disk0 0x1e. Bit 31 is kIOServiceUserInvisibleMatchState:
    // IOService::doServiceMatch sets it on an IOMedia that is not below the root disk's block storage driver while
    // gIOServiceHideIOMedia is set, and passiveMatch then fails every user-space matching notification for it (DiskArbitration's
    // IOMedia notification included: diskutil list never had disk8, and the media had no IOGeneralInterest). The hiding is lifted
    // by IOService::publishHiddenMedia(NULL) when the whole registry first goes quiet (IOService::adjustBusy on gIOServiceRoot),
    // which on this board never happens (see "registry busy"). So: with gts8-usb-unhide (default 1), a hidden USB IOMedia makes
    // us call publishHiddenMedia(NULL) ourselves, as the quiet registry would have: every hidden IOMedia gets its first-publish,
    // matched and first-match notifications, and later media are not hidden. At most once every 10 s.
    if (hidden) {
        static unsigned unhide = 2;
        static uint64_t lastUnhide;
        if (unhide == 2) {unhide = 1; PE_parse_boot_argn("gts8-usb-unhide", &unhide, sizeof unhide);}
        IOService *root = IOService::getServiceRoot();
        if (unhide && now - lastUnhide >= 10000) {
            lastUnhide = now;
            LOG("storage: USB IOMedia hidden from user space (registry root busy %u, never quiet): IOService::publishHiddenMedia(NULL)",
                root ? unsigned(root->getBusyState()) : 0);
            IOService::publishHiddenMedia(nullptr);
        } else if (!unhide && now - lastUnhide >= 60000) {
            lastUnhide = now;
            LOG("storage: USB IOMedia hidden from user space (registry root busy %u); gts8-usb-unhide=0 leaves it", root ? unsigned(root->getBusyState()) : 0);
        }
    }
    const bool changed = hash != lastHash;
    if (!changed && (!n || now - lastPrint < 60000)) return;
    lastHash = hash; lastPrint = now;
    if (!n) {LOG("storage: no mass storage interface (class 8)"); return;}
    for (unsigned i = 0; i < n; ++i) {
        char eps[160] = {};
        unsigned eu = 0;
        for (const EpCounts &c : gEp)
            if (c.used && c.slot == slotsOf[i] && eu < sizeof eps)
                eu += snprintf(eps + eu, sizeof eps - eu, " %u:%u/%u/%u(%u)", c.ep, c.ok, c.shortPkt, c.other, c.lastCode);
        LOG("storage: msc %s | dci:ok/short/other(code)%s", lines[i], eu ? eps : " none");
        if (changed && slotsOf[i]) {
            const uint64_t out = outputCtx(slotsOf[i]);
            uint32_t sc[1] = {};
            const unsigned entries = out && readPhys(out, sc, 4) ? sc[0] >> 27 : 0;
            slotLine(slotsOf[i], "msc");
            for (unsigned d = 1; d <= entries && d < 32; ++d) {
                uint32_t e[1] = {};
                if (readPhys(out + uint64_t(ctxSize()) * d, e, 4) && (e[0] & 7u)) epLine(slotsOf[i], d, "msc");
            }
        }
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
            // Logged when USBCMD or USBSTS (EINT and PCD aside) changes; with gts8-usb-v=2 also whenever IMAN0 or ERDP0 moves (v117l:
            // every 2 s, 4 lines each, for as long as anything ran).
            if (cmd != lastCmd || (sts & ~0x18u) != (lastSts & ~0x18u) || ((gVerbose & 2) && (iman != lastIman || uint32_t(erdp) != lastErdp))) {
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
    {
        const uint64_t now = msNow();
        slotMap(now);
        storageStats(now);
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
// The per-endpoint counts, sorted by slot and DCI: every 10 s when they changed, else every 60 s (so that a late log still has them).
void epSummary(uint64_t now) {
    static uint32_t lastHash;
    static uint64_t lastPrint;
    EpCounts sorted[sizeof gEp / sizeof gEp[0]];
    unsigned n = 0;
    uint32_t hash = 0;
    for (const EpCounts &c : gEp) {
        if (!c.used) continue;
        unsigned at = n++;
        while (at && (sorted[at - 1].slot > c.slot || (sorted[at - 1].slot == c.slot && sorted[at - 1].ep > c.ep))) {sorted[at] = sorted[at - 1]; --at;}
        sorted[at] = c;
        hash = hash * 31 + (c.slot << 24 | c.ep << 16 | c.lastCode) + c.ok * 7 + c.shortPkt * 13 + c.other * 17;
    }
    if (hash == lastHash && now - lastPrint < 60000) return;
    lastHash = hash; lastPrint = now;
    char line[256] = {};
    unsigned used = 0;
    for (unsigned i = 0; i < n; ++i) {
        const EpCounts &c = sorted[i];
        used += snprintf(line + used, used < sizeof line ? sizeof line - used : 0, " %u/%u:%u/%u/%u(%u)", c.slot, c.ep, c.ok, c.shortPkt, c.other,
                         c.lastCode);
        if (used >= sizeof line - 24) {LOG("endpoints:%s", line); used = 0; line[0] = 0;}
    }
    if (used) LOG("endpoints (slot/dci: ok/short/other(last code)):%s", line);
    LOG("int0: gts8-usb-int0 patched %s; transfer events so far i0 %u i1 %u i2 %u; watch kicks %u", gInt0Mode == 3 ? "io+isochronous" :
        gInt0Mode == 1 ? "io only" : gInt0Mode == 2 ? "isochronous only" : "nothing", gXferEvents[0], gXferEvents[1], gXferEvents[2],
        gts8_usb_stats[55]);
}
constexpr uint32_t kPortRO = 1u << 0 | 1u << 3 | 0xfu << 10 | 1u << 30, kPortRWS = 0xfu << 5 | 1u << 9 | 3u << 14 | 7u << 25;
void portWrite(vm_offset_t reg, uint32_t pls) {
    const uint32_t v = rd(reg, 0);
    const uint32_t keep = ((v & kPortRO) | (v & kPortRWS) | (1u << 16)) & ~(0xfu << 5);
    wr(reg, 0, keep | ((pls & 15u) << 5));   // LWS with the new PLS; no RW1C bit set
}
// Isochronous fast mode (v121: the SSL 2 Mk II's playback lost whole stretches, 993 ring underruns on its isoch OUT in a few
// minutes). AppleUSBAudio refills an isochronous ring from the completions of its earlier frame lists, which reach it only
// through (1) this watch noticing interrupter 2's IMAN.IP (no interrupt line), (2) the kick running Apple's filter, which
// signals the controller's work loop thread, and (3) that thread, and later coreaudiod's IO thread, getting a core: a thread
// made runnable for an idle core waits for that core's next idle poll (idlepoll, 2000 us), as no IPI can wake it. While an
// isochronous event was seen in the last 500 ms:
//  - gts8-usb-isowatch=<us> (default 250, 0 off): this watch runs every that many us instead of every usbwatch ms;
//  - gts8-usb-isoidle=<us> (default 250, 0 off): idle cores poll at most that far ahead (gts8_idle_fast(), XNU
//    gts8-idle-poll.patch), restored when the stream stops.
// Every 10 s while it is on: "isoch:" with the watch's real loop period (average and maximum), the longest wait from IMAN.IP
// seen to ERDP moved per interrupter, the kicks, and the ring underruns / overruns / missed services since the last line.
uint64_t gWaitSince[4], gConsumeMaxUs[4];
uint32_t gWaitErdp[4];
// gts8-usb-isotimer=<us> (default 125 since v128: no dropout on the SSL 2 Mk II; 0 = off; 50-1000): while an isochronous stream runs, a timer call looks at interrupters 1 and 2
// every that many us and, when one has IMAN.IP set, sets SPI 133 pending in the GIC distributor (GICD_ISPENDR) once. The real
// interrupt path then runs (ArmCpu's dispatch on the boot core, Gts8UsbNub::primary(), every enabled source's handler, as for
// interrupter 0), and primary() clears the software pending state first (GICD_ICPENDR). The timer only reads two registers and
// writes one; its next deadline is always taken after its own work. (e095d0d; the v124/v125 "resets" were the twrp-app
// shortcut relaunched by window restore, not this. v127 baseline with the 1 ms watch: 300-430 underruns per 10 s, IP-to-ERDP
// on interrupter 2 up to 3-6 ms.)
struct timer_call *gIsoTimer;
volatile bool gIsoTimerOn;
uint64_t gIsoTimerAbs;
volatile uint32_t gIsoTimerKicks, gIsoTimerRuns;
void isoTimerFire(void *, void *) {
    if (!gIsoTimerOn) return;
    gIsoTimerRuns = gIsoTimerRuns + 1;
    const uint32_t rts = rd(xhciRegs, 0x18) & ~0x1fu;
    bool pending = false;
    for (unsigned i = 1; i < 3 && rts && rts + 0x20 + 32 * i + 0x20 <= 0x8000; ++i) pending = pending || (rd(xhciRegs, rts + 0x20 + 32 * i) & 1u);
    if (pending && !gSwPend && gGicd) {
        gSwPend = 1;
        *reinterpret_cast<volatile uint32_t *>(gGicd + 0x200 + kGicdWord) = kGicdBit;
        barrier();
        gIsoTimerKicks = gIsoTimerKicks + 1;
    }
    if (gIsoTimerOn) timer_call_enter(gIsoTimer, mach_absolute_time() + gIsoTimerAbs, TIMEOUT_URGENCY_SYS_CRITICAL | TIMEOUT_URGENCY_FIRST_AVAIL);
}
unsigned isoFast(unsigned watchMs) {
    static unsigned isoWatch = 0xffffffffu, isoIdle = 0xffffffffu, isoTimer = 125;
    if (isoWatch == 0xffffffffu) {
        isoWatch = 0; isoIdle = 250;
        PE_parse_boot_argn("gts8-usb-isowatch", &isoWatch, sizeof isoWatch);
        PE_parse_boot_argn("gts8-usb-isoidle", &isoIdle, sizeof isoIdle);
        PE_parse_boot_argn("gts8-usb-isotimer", &isoTimer, sizeof isoTimer);
        if (isoWatch && isoWatch < 50) isoWatch = 50;
        if (isoTimer && isoTimer < 50) isoTimer = 50;
        if (isoTimer > 1000) isoTimer = 1000;
        if (isoTimer && !(gGicd = ml_io_map(0x17100000, 0x1000))) isoTimer = 0;
        if (isoTimer) {
            nanoseconds_to_absolutetime(uint64_t(isoTimer) * 1000, &gIsoTimerAbs);
            gIsoTimer = timer_call_alloc(isoTimerFire, nullptr);
        }
    }
    static bool on;
    static uint64_t lastLoop, loopSum, loopMax, loops, lastLine, kicks0;
    static uint32_t under0, over0, missed0;
    const uint64_t now = usNow();
    const bool active = gIsoSeenUs && now - gIsoSeenUs < 500000;
    if (active != on) {
        on = active;
        if (gts8_idle_fast && isoIdle) gts8_idle_fast(on ? isoIdle : 0);
        if (gIsoTimer) {
            gIsoTimerOn = on;
            if (on) timer_call_enter(gIsoTimer, mach_absolute_time() + gIsoTimerAbs, TIMEOUT_URGENCY_SYS_CRITICAL | TIMEOUT_URGENCY_FIRST_AVAIL);
            else timer_call_cancel(gIsoTimer);
        }
        LOG("isoch: stream %s: transfer events on interrupter %s, SPI pend timer every %u us, port watch every %u us, idle poll bound %u us "
            "(gts8-usb-isotimer, gts8-usb-isowatch, gts8-usb-isoidle)%s", on ? "active" : "stopped",
            gInt0Mode == 3 ? "0 (gts8-usb-int0)" : "1-2", on && gIsoTimer ? isoTimer : 0, on && isoWatch ? isoWatch : watchMs * 1000,
            on ? isoIdle : 0, gts8_idle_fast ? "" : "; no gts8_idle_fast in this kernel");
        lastLoop = 0; loopSum = loopMax = loops = 0; lastLine = now;
        kicks0 = gts8_usb_stats[55]; under0 = gIsoUnderruns; over0 = gIsoOverruns; missed0 = gIsoMissed;
        for (uint64_t &m : gConsumeMaxUs) m = 0;
    }
    if (on) {
        if (lastLoop) {const uint64_t d = now - lastLoop; loopSum += d; ++loops; if (d > loopMax) loopMax = d;}
        lastLoop = now;
        if (now - lastLine >= 10000000) {
            static uint32_t ev0[3], tRuns0, tKicks0;
            LOG("isoch: watch loop avg %llu us max %llu us; IP-to-ERDP max i1 %llu i2 %llu us; watch kicks %u, timer runs %u pends %u; "
                "transfer events i0 %u i1 %u i2 %u; underruns %u overruns %u missed %u", loops ? loopSum / loops : 0, loopMax,
                gConsumeMaxUs[1], gConsumeMaxUs[2], gts8_usb_stats[55] - unsigned(kicks0), gIsoTimerRuns - tRuns0, gIsoTimerKicks - tKicks0,
                gXferEvents[0] - ev0[0], gXferEvents[1] - ev0[1], gXferEvents[2] - ev0[2], gIsoUnderruns - under0, gIsoOverruns - over0,
                gIsoMissed - missed0);
            tRuns0 = gIsoTimerRuns; tKicks0 = gIsoTimerKicks;
            for (unsigned k = 0; k < 3; ++k) ev0[k] = gXferEvents[k];
            lastLine = now; loopSum = loopMax = loops = 0;
            kicks0 = gts8_usb_stats[55]; under0 = gIsoUnderruns; over0 = gIsoOverruns; missed0 = gIsoMissed;
            for (uint64_t &m : gConsumeMaxUs) m = 0;
        }
    }
    return on ? isoWatch : 0;
}
void portThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "gts8-usb-port");
    unsigned u0 = 1;
    PE_parse_boot_argn("gts8-usb-u0", &u0, sizeof u0);
    LOG("port: watch every 1 ms (20 ms while nothing is connected; usbwatch=<ms> fixes it), U3 resume %s (gts8-usb-u0), xHCI log bits %u (gts8-usb-v: 1 events of interrupters 1-2, 2 interrupter 0 "
        "in full, 4 successful transfers)", u0 ? "on" : "off", gVerbose);
    uint32_t last[2] = {0xffffffffu, 0xffffffffu};
    uint64_t lastResume[2] = {};
    unsigned lines = 0;
    uint64_t busyAt = msNow();   // the last round with something connected, a device, or a port change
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
            if (v != last[p] || (v & 1u) || gts8_usb_stats[13]) busyAt = msNow();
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
            // A storm-masked SPI 133: logged, the handlers run from here once (as the interrupt would), unmasked after 10 ms.
            const uint64_t masked = gStormMasked;
            if (masked) {
                uint64_t ns = 0;
                absolutetime_to_nanoseconds(mach_absolute_time() - masked, &ns);
                if (ns >= 10000000ull) {
                    const uint32_t rts0 = rd(xhciRegs, 0x18) & ~0x1fu;
                    LOG("irq: SPI 133 storm: more than %u dispatches in 100 ms (trip %u), masked 10 ms; IMAN0 %08x IMOD0 %08x ERDP0 %08x",
                        gStormLimit, gStormTrips, rts0 ? rd(xhciRegs, rts0 + 0x20) : 0, rts0 ? rd(xhciRegs, rts0 + 0x24) : 0,
                        rts0 ? rd(xhciRegs, rts0 + 0x38) : 0);
                    for (int i = 0; i < 3; ++i) Gts8UsbNub::kick(i);
                    gStormMasked = 0;
                    Gts8UsbNub::stormRelease();
                }
            }
            // With every transfer event on interrupter 0 (gts8-usb-int0), its moderation interval bounds the interrupt rate:
            // gts8-usb-imod=<us> (default 250, 0 leaves Apple's 80 us) is kept in IMOD0's IMODI (250 ns units).
            static unsigned imodUs = 0xffffffffu;
            if (imodUs == 0xffffffffu) {imodUs = 250; PE_parse_boot_argn("gts8-usb-imod", &imodUs, sizeof imodUs); if (imodUs > 16000) imodUs = 16000;}
            const uint32_t rtsI = rd(xhciRegs, 0x18) & ~0x1fu;
            if (gInt0Mode && imodUs && rtsI && rtsI + 0x28 <= 0x8000) {
                const uint32_t imod = rd(xhciRegs, rtsI + 0x24), want = (imod & 0xffff0000u) | (imodUs * 4);
                if (imod != want) {
                    static unsigned said;
                    if (said++ < 4) LOG("irq: IMOD0 %08x -> %08x (gts8-usb-imod=%u us)", imod, want, imodUs);
                    wr(xhciRegs, rtsI + 0x24, want);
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
                // How long Apple takes to consume what it was kicked for: from the first look that finds IMAN.IP set to the first
                // look that finds ERDP moved (its work loop ran), in us; the maximum per 10 s goes into the isoch line.
                {
                    const uint32_t erdp = rd(xhciRegs, rts + 0x20 + 32 * i + 0x18);
                    if (gWaitSince[i] && erdp != gWaitErdp[i]) {
                        const uint64_t lat = usNow() - gWaitSince[i];
                        if (lat > gConsumeMaxUs[i]) gConsumeMaxUs[i] = lat;
                        gWaitSince[i] = 0;
                    }
                    if ((iman & 1u) && !gWaitSince[i]) {gWaitSince[i] = usNow(); gWaitErdp[i] = erdp;}
                }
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
            if (rts && rts + 0x40 <= 0x8000) otherEvents(rts);
        }
        {
            static uint64_t lastSummary;
            const uint64_t now = msNow();
            if (now - lastSummary >= 10000) {lastSummary = now; epSummary(now);}
        }
        // The port watch and interrupter 1-3 service interval: 1 ms, or 20 ms once both ports have been empty and unchanged for 5 s
        // (v144: 1000 rounds a second for 40 minutes with nothing connected). usbwatch=<ms> is that interval always. While an
        // isochronous stream runs, isoFast() gives the interval in us instead.
        static unsigned fixedMs = ~0u;
        if (fixedMs == ~0u) {unsigned v = 0; fixedMs = PE_parse_boot_argn("usbwatch", &v, sizeof v) && v ? (v > 100 ? 100 : v) : 0;}
        const unsigned watchMs = fixedMs ? fixedMs : msNow() - busyAt < 5000 ? 1 : 20;
        const unsigned fastUs = isoFast(watchMs);
        if (fastUs) {
            static char wake;
            assert_wait_timeout(&wake, THREAD_UNINT, fastUs, NSEC_PER_USEC);
            thread_block(THREAD_CONTINUE_NULL);
        } else {
            IOSleep(watchMs);
        }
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
        if (gts8_usb_stats[0] == 12 && !(n++ % 10)) {midiStats(); fsProcs(); registryBusy(msNow());}
        IOSleep(1000);
    }
}
// The publication thread: the power source once the late static initialisers ran and the gauge answered, then every 5 s (at
// once when the input, the charging state or the percentage changes).
void battThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "gts8-battery");
    Gts8Battery *ps = nullptr;
    BattSnap last = {}, s = {};
    unsigned since = 0, waited = 0, published = 0, beat = 0;
    bool told = false;
    for (;;) {
        IOSleep(1000);
        IOLockLock(gBattLock);
        s = gBatt;
        IOLockUnlock(gBattLock);
        if (!s.seq || !s.fgOk) continue;
        if (!ps) {
            if (!gStaticDone) {
                if (++waited == 120 && !told) {told = true; BLOG("no power source for macOS: the late static initialisers did not run (USB host start failed)");}
                continue;
            }
            ps = OSTypeAlloc(Gts8Battery);
            if (!ps || !ps->init() || !ps->attach(IOService::getPlatform())) {
                BLOG("power source could not be created");
                OSSafeReleaseNULL(ps);
                IOSleep(60000);
                continue;
            }
            ps->publish(s);
            ps->registerService();
            last = s;
            since = 0;
            BLOG("power source published (Gts8Battery, an IOPMPowerSource): %d%% %s%s", (s.socX10 + 5) / 10,
                s.input ? "on power" : "on battery", s.charging ? ", charging" : "");
            continue;
        }
        const bool now = s.input != last.input || s.charging != last.charging || s.full != last.full ||
                         (s.socX10 + 5) / 10 != (last.socX10 + 5) / 10;
        if (now || ++since >= 5) {
            ps->publish(s);
            last = s;
            since = 0;
            ++published;
        }
        // Once a minute: the thread is alive, how often it announced, and what the registry holds against the gauge.
        if (++beat >= 60) {
            beat = 0;
            BLOG("ps: %u updates in 60 s, registry CurrentCapacity %u%%, gauge %d.%d%%, %s%s", published, ps->registryPercent(),
                 s.socX10 / 10, s.socX10 % 10, s.input ? "on power" : "on battery", s.charging ? ", charging" : "");
            published = 0;
        }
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
    // The battery (gts8-batt=0 turns it off): the ADC, the publication thread; battTick runs in the loop below every 2 s.
    PE_parse_boot_argn("gts8-batt", &gBattOn, sizeof gBattOn);
    PE_parse_boot_argn("gts8-chg", &gChgMode, sizeof gChgMode);
    PE_parse_boot_argn("gts8-chg-guard", &gGuardOn, sizeof gGuardOn);
    PE_parse_boot_argn("gts8-chg-normal", &gNormalOn, sizeof gNormalOn);
    if (gChgMode > 3) gChgMode = 1;
    gChgPrio = gChgMode >= 3;
    if (i2c == 1 && gBattOn && (gBattLock = IOLockAlloc())) {
        const bool adc = adcInit();
        BLOG("start: gts8-chg=%u (0 normal 5 V, 1 adaptive fast 5 V, 2 also 9 V PD, 3 charge priority: 9 V, ignore board heat), gts8-chg-normal=%u, gts8-chg-guard=%u, thermistors %s", gChgMode, gNormalOn, gGuardOn,
             adc ? "on the PMK8350 ADC" : "NOT readable (no guard, no faster charging)");
        thread_t bt = THREAD_NULL;
        if (kernel_thread_start(battThread, nullptr, &bt) == KERN_SUCCESS) thread_deallocate(bt);
    } else if (i2c == 1) {
        gBattOn = 0;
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
                gStaticDone = true;
                stage(11);
                {
                    unsigned storm = 4000;
                    PE_parse_boot_argn("gts8-usb-storm", &storm, sizeof storm);
                    uint64_t abs = 0;
                    nanoseconds_to_absolutetime(100000000ull, &abs);
                    gStorm100ms = abs;
                    gStormLimit = storm ? storm : 0xffffffffu;
                }
                gInt0Mode = xhciInt0();
                const bool started = publishHost();
                stage(started ? 12 : -11);
                PE_parse_boot_argn("gts8-usb-v", &gVerbose, sizeof gVerbose);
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
    unsigned battPolls = 0;
    for (;;) {
        if (i2c == 1) vbusPoll();
        if (i2c == 1 && gBattOn && !(++battPolls % 4)) battTick();
        // ap_therm every round (about 0.5 s) for the thermal governor (LegacyDisplayProbe27.cpp, gts8-therm:); the ADC is only used
        // from this thread.
        if (i2c == 1 && gBattOn) gts8_ap_therm_x10 = thmRead(gThmAp);
        // hostStats runs on its own thread (statsThread): v106/v107 stopped here for good inside it (the power-tree pass's
        // addPowerChild / removePowerChild never returned), which also stopped the CC watch and the boost.
        // ccwatch=<ms> (default 20): the CC / source watch interval; the VBUS and battery polls stay every 25 rounds.
        static unsigned ccMs = 0;
        if (!ccMs) {unsigned v = 20; PE_parse_boot_argn("ccwatch", &v, sizeof v); ccMs = v < 5 ? 5 : v > 200 ? 200 : v;}
        for (unsigned i = 0; i < 500 / ccMs; ++i) {
            if (i2c == 1) sourceWatch();
            IOSleep(ccMs);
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
