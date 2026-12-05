// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8450 PCIe0 (pcie@1c00000) facts for the Galaxy Tab S8 (SM-X700) Wi-Fi: the QCA6490 / WCN6855 hw2.1 endpoint on PCIe0, one lane.
//
// QMP PHY (0x1c06000, gen3x1, qcom,pcie-phy-ver 0x69): the init values are the vendor devicetree's qcom,phy-sequence of
// qcom,pcie@1c00000 (gts8wifi-rev8.dts), as (offset from the PHY base, value), in its order; every delay of that list is 0. The
// layout is QMP v5 PCIe (phy-qcom-qmp-pcie.c qmp_pcie_offsets_v5): serdes 0x0, pcs 0x200, pcs_misc 0x600, tx 0xe00, rx 0x1000.
// The serdes part matches mainline's sm8450_qmp_gen3_pcie_serdes_tbl value for value. The list starts with POWER_DOWN_CONTROL
// (0x240) = 3 and ends with SW_RESET (0x200) = 0 and START_CONTROL (0x244) = 3; the probe writes those two itself after it has moved
// the pipe clock mux to the PHY.
#pragma once
#include <stdint.h>

namespace gts8_wifi_phy {
struct Init {uint16_t offset; uint8_t value;};
constexpr uint32_t kSwReset = 0x200, kPcsStatus1 = 0x214, kPowerDownControl = 0x240, kStartControl = 0x244;
constexpr Init kSequence[] = {
    {0x0240, 0x03}, {0x0094, 0x08}, {0x0154, 0x34}, {0x016c, 0x08}, {0x0058, 0x0f}, {0x00a4, 0x42}, {0x0110, 0x24}, {0x011c, 0x03},
    {0x0118, 0xb4}, {0x010c, 0x02}, {0x01bc, 0x11}, {0x00bc, 0x82}, {0x00d4, 0x03}, {0x00d0, 0x55}, {0x00cc, 0x55}, {0x00b0, 0x1a},
    {0x00ac, 0x0a}, {0x00c4, 0x68}, {0x00e0, 0x02}, {0x00dc, 0xaa}, {0x00d8, 0xab}, {0x00b8, 0x34}, {0x00b4, 0x14}, {0x0158, 0x01},
    {0x0074, 0x06}, {0x007c, 0x16}, {0x0084, 0x36}, {0x0078, 0x06}, {0x0080, 0x16}, {0x0088, 0x36}, {0x01b0, 0x1e}, {0x01ac, 0xca},
    {0x01b8, 0x18}, {0x01b4, 0xa2}, {0x0050, 0x07}, {0x0010, 0x01}, {0x001c, 0x31}, {0x0020, 0x01}, {0x0024, 0xde}, {0x0028, 0x07},
    {0x0030, 0x4c}, {0x0034, 0x06}, {0x0ee4, 0x20}, {0x0e84, 0x75}, {0x0e90, 0x3f}, {0x115c, 0x7f}, {0x1160, 0xff}, {0x1164, 0xbf},
    {0x1168, 0x3f}, {0x116c, 0xd8}, {0x1170, 0xdc}, {0x1174, 0xdc}, {0x1178, 0x5c}, {0x117c, 0x34}, {0x1180, 0xa6}, {0x1190, 0x34},
    {0x1194, 0x38}, {0x10d8, 0x0f}, {0x0e3c, 0x12}, {0x0e40, 0x01}, {0x10dc, 0x00}, {0x104c, 0x08}, {0x1050, 0x08}, {0x1044, 0xf0},
    {0x11a4, 0x38}, {0x10cc, 0xf0}, {0x10f4, 0x07}, {0x1008, 0x09}, {0x1014, 0x05}, {0x0694, 0x00}, {0x0654, 0x00}, {0x06a8, 0x0f},
    {0x0048, 0x90}, {0x0620, 0xc1}, {0x0388, 0x77}, {0x0398, 0x0b}, {0x02dc, 0x05},
};
}  // namespace gts8_wifi_phy

namespace gts8_wifi_soc {
// Register blocks (vendor DTS reg of qcom,pcie@1c00000: parf, phy, dm_core, elbi, iatu, conf; ranges: I/O 0x60200000, MEM 0x60300000
// for 0x3d00000 bytes, CPU and PCI addresses the same).
constexpr uint64_t kGcc = 0x00100000, kTlmm = 0x0f100000, kParf = 0x01c00000, kPhy = 0x01c06000, kDbi = 0x60000000, kAtu = 0x60001000,
                   kConfig = 0x60100000, kMemBase = 0x60300000, kMemSize = 0x3d00000, kSmmu = 0x15000000, kSpmiCore = 0x0c400000,
                   kSpmiObs = 0x0c440000, kRsc = 0x17a20000, kCmdDb = 0x80860000;
// gcc-sm8450.c: PCIe0 GDSC (bit 0 SW_COLLAPSE, bit 31 PWR_ON); branch votes in 0x62008 (slv_axi 0, mstr_axi 1, cfg_ahb 2, aux 3, pipe 4,
// slv_q2a 5) and 0x62000 (aggre_noc_pcie_0 12, ddrss_pcie_sf_tbu 19, phy_rchng 22); halt registers (bit 31 CLK_OFF); clkref_en at 0x9c004
// (enable and halt in the same register); the aux RCG (TCXO, 19.2 MHz) and the rchng RCG (GPLL0 main / 6 = 100 MHz); the pipe source
// mux (clk_regmap_phy_mux: 0 the PHY's pipe clock, 2 TCXO); block resets.
constexpr uint32_t kGdsc = 0x7b004, kVote8 = 0x62008, kVote0 = 0x62000, kClkref = 0x9c004, kAuxRcg = 0x7b064, kRchngRcg = 0x7b048,
                   kPipeMux = 0x7b060, kPcieBcr = 0x7b000, kPhyBcr = 0x7c01c;
// 0x62000 also carries aggre_noc_pcie_1 (bit 11): mainline's sm8450 pcie0 node takes GCC_AGGRE_NOC_PCIE_1_AXI_CLK too.
constexpr uint32_t kVote8Bits = 0x3f, kVote0Bits = 1u << 11 | 1u << 12 | 1u << 19 | 1u << 22;
// halt registers of: slv_axi, mstr_axi, cfg_ahb, aux, pipe, slv_q2a, aggre_noc_pcie_0, ddrss_pcie_sf_tbu, phy_rchng
constexpr uint32_t kBranches[] = {0x7b020, 0x7b028, 0x7b030, 0x7b034, 0x7b03c, 0x7b01c, 0x7b08c, 0x9d094, 0x7b044};
constexpr uint32_t kPipeBranch = 4;
// Pins (vendor DTS): WLAN_EN GPIO 80 (cnss wlan-en-gpio, active: output high, 16 mA, pull up), PERST# GPIO 94 (2 mA, pull down),
// CLKREQ# GPIO 95 (function pcie0_clkreqn = 1, pull up), WAKE# GPIO 96 (input, pull up), the XO clock request GPIO 204 (cnss
// qcom,xo-clk-gpio, raised around the WLAN_EN edge as the Bluetooth start does around BT_EN), BT_EN 81, SW_CTRL 82.
constexpr unsigned kWlanEn = 80, kBtEn = 81, kSwCtrl = 82, kPerst = 94, kClkReq = 95, kWake = 96, kXo = 204;
// pcie-qcom.c (2_7_0 init, 1_9_0 SID table, 2_3_2 LTSSM)
constexpr uint32_t kParfSysCtrl = 0x0, kParfPmCtrl = 0x20, kParfPhyCtrl = 0x40, kParfMhiClockReset = 0x174, kParfAxiHalt = 0x1a8,
                   kParfLtssm = 0x1b0, kParfDbiBase = 0x350, kParfDbiBaseHi = 0x354, kParfSlvSpace = 0x358, kParfSlvSpaceHi = 0x35c,
                   kParfAtuBase = 0x634, kParfAtuBaseHi = 0x638, kParfDeviceType = 0x1000, kParfBdfToSid = 0x2000,
                   kParfBdfToSidCfg = 0x2c00;
// pcie-designware.h
constexpr uint32_t kPortDebug0 = 0x728, kPortDebug1 = 0x72c, kBusNumbers = 0x18, kCommand = 0x4, kMemWindow = 0x20, kLinkStatus = 0x80;
// The apps SMMU streams (iommu-map <0x0 &apps_smmu 0x1c00 0x1>, <0x100 &apps_smmu 0x1c01 0x1>): the root port and the endpoint (bus 1).
constexpr uint16_t kStreamBase = 0x1c00, kEndpointStream = 0x1c01;
}  // namespace gts8_wifi_soc

namespace gts8_wifi_chip {
// ath11k (pci.h, pcic.h, mhi.c) for WCN6855 hw2.1: chip registers above 0x80000 are reached through the window register at
// BAR + 0x310c (0x40000000 | offset bits 24:19), then at BAR + 0x80000 + (offset & 0x7ffff).
constexpr uint32_t kWindowReg = 0x310c, kWindowEnable = 0x40000000u, kWindowStart = 0x80000, kWindowMask = 0x7ffff;
constexpr uint32_t kGlobalReset = 0x3008, kQ6Cookie = 0x1f80500, kWarmEntry = 0x1f80504, kResetCause = 0x1f8060c,
                   kQfpromPwrCtrl = 0x1f8031c, kLtssm = 0x1e081b0, kLtssmValue = 0x111, kHotReset = 0x1e402bc, kHotResetValue = 0x10,
                   kIntClear = 0x1e08228, kSocWake = 0x3004, kTcsrSocHwVersion = 0x224;
constexpr uint32_t kTxVecDb = 0x360, kTxVecStatus = 0x368, kRxVecDb = 0x394, kRxVecStatus = 0x39c;
// MHI (the BAR starts with the MHI registers)
constexpr uint32_t kMhiRegLen = 0x0, kMhiVer = 0x8, kMhiCfg = 0x10, kChdbOff = 0x18, kErdbOff = 0x20, kBhiOff = 0x28, kBhieOff = 0x2c,
                   kMhiCtrl = 0x38, kMhiStatus = 0x48;
}  // namespace gts8_wifi_chip
