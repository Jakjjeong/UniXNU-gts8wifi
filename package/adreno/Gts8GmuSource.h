/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Galaxy Tab S8 (SM8450, Adreno 730 = gen7_0_1) GMU inputs for Gts8Gmu.c (sheng's ShengGmu.c, Sm8550Platform kit, retargeted).
 * Register dword offsets from Linux v6.12 drivers/gpu/drm/msm/registers/adreno/a6xx.xml and a6xx_gmu.xml (GMU registers are
 * relative to the GMU block, so core byte offset = dword * 4 and the core/GPU delta is 0 here; sheng's newer XML rebases them into
 * the GPU space). The RSC/PDC setup is a6xx_gmu_rpmh_init for an a7xx that is not in the a740 family: HIDDEN_TCS_CMD0_DATA + 4 is
 * 0x80000000 and the sequencer goes to RSCC_SEQ_MEM_0_DRV0 (dword 0x180), with the PDC in AOP. Windows are the stock X700 device
 * tree's: gmu 0x3d68000 (Linux's gmu window 0x3d6a000 is used), kgsl "rscc" 0x3d50000, gmu "gmu_pdc" 0xb290000, kgsl
 * "kgsl_3d0_reg_memory" 0x3d00000, kgsl "cx_misc" 0x3d9e000. GMU chip id: a6xx_gmu_fw_start's repacking of 0x07030001 (the
 * catalog has no gmu_chipid for the A730). Firmware: the X700's /vendor/firmware/gmu_gen70000.bin (not in Git). */
#include <stdint.h>
#include <stddef.h>
#define REG_GMU_CM3_ITCM_START UINT32_C(0xc00)
#define REG_GMU_CM3_DTCM_START UINT32_C(0x1c00)
#define REG_GMU_CM3_SYSRESET UINT32_C(0x5000)
#define REG_GMU_CM3_BOOT_CONFIG UINT32_C(0x5001)
#define REG_GMU_CM3_FW_INIT_RESULT UINT32_C(0x501c)
#define REG_GMU_CM3_CFG UINT32_C(0x502d)
#define REG_GMU_HFI_QTBL_ADDR UINT32_C(0x5185)
#define REG_GMU_HFI_QTBL_INFO UINT32_C(0x5184)
#define REG_GMU_HFI_CTRL_INIT UINT32_C(0x5186)
#define REG_GMU_HFI_CTRL_STATUS UINT32_C(0x5180)
#define REG_GMU_HOST2GMU_INTR_SET UINT32_C(0x5194)
#define REG_GMU_SYS_BUS_CONFIG UINT32_C(0x4c0f)
#define REG_GMU_ICACHE_CONFIG UINT32_C(0x4c00)
#define REG_GMU_DCACHE_CONFIG UINT32_C(0x4c01)
#define REG_GMU_AHB_FENCE_RANGE_0 UINT32_C(0x9311)
#define REG_GMU_GMU2HOST_INTR_INFO UINT32_C(0x5192)
#define REG_GMU_AO_HOST_INTERRUPT_STATUS UINT32_C(0x9305)
#define REG_GPU_GMU_CX_GMU_CX_FALNEXT_INTF UINT32_C(0x50f1)
#define REG_GPU_GMU_CX_GMU_CX_FAL_INTF UINT32_C(0x50f0)
#define REG_GMU_GENERAL_8 UINT32_C(0x51cd)
#define REG_GMU_GENERAL_9 UINT32_C(0x51ce)
#define REG_GMU_GENERAL_10 UINT32_C(0x51cf)
#define REG_GPU_RSCC_RSC_STATUS0_DRV0 UINT32_C(0x4)
#define REG_RSCC_SEQ_BUSY_DRV0 UINT32_C(0x101)
#define REG_CX_MISC_TCM_RET_CNTL UINT32_C(0x39)
#define REG_GBIF_QSB_SIDE0 UINT32_C(0x3c03)
#define SHENG_GMU_CHIP_ID UINT32_C(0x07030001)
#define SHENG_GMU_FW_CHIP_ID UINT32_C(0x07030100)
#define SHENG_GMU_CORE_GPU_DELTA 0x0u
#define SHENG_GMU_FIRMWARE_BYTES 57272u
#define SHENG_GMU_AO_FATAL_MASK 0x29u
#define SHENG_GMU_CM3_FATAL_MASK 0x800000u
static const uint8_t sheng_gmu_firmware_sha256[32]={
    0xb2,0xd3,0xf0,0xe2,0xa9,0x8f,0xd6,0x25,0x9a,0xb9,0xff,0xef,0x16,0xdf,0x63,0x26,
    0x55,0x42,0xe6,0xcc,0x9a,0x97,0x0d,0x53,0xd4,0x76,0xe8,0x23,0xd4,0x32,0x04,0x2a};
static const uint64_t sheng_gmu_window_physical[5]={0x3d6a000,0x3d50000,0xb290000,0x3d00000,0x3d9e000};
static const size_t sheng_gmu_window_bytes[5]={0x35000,0x10000,0x10000,0x40000,0x1000};
typedef struct {unsigned window;size_t byte_offset;uint32_t value;} ShengGmuSetupWrite;
#define SHENG_GMU_RSC_SETUP_COUNT 19u
static const ShengGmuSetupWrite sheng_gmu_rsc_setup[19]={
    {1,0x4*4,1u<<24},          /* GPU_RSCC_RSC_STATUS0_DRV0: disable SDE clock gating */
    {1,0xb*4,1},               /* RSCC_PDC_SLAVE_ID_DRV0 */
    {1,0xe*4,0},{1,0xd*4,0},   /* HIDDEN_TCS_CMD0_DATA / ADDR */
    {1,0x10*4,0},{1,0xf*4,0},  /* + 2 */
    {1,0x12*4,0x80000000u},{1,0x11*4,0},   /* + 4 (A730: not the a740 family's 0x80000021) */
    {1,0x100*4,0},             /* RSCC_OVERRIDE_START_ADDR */
    {1,0x8*4,0x4520},          /* RSCC_PDC_SEQ_START_ADDR */
    {1,0x9*4,0x4510},          /* RSCC_PDC_MATCH_VALUE_LO */
    {1,0xa*4,0x4514},          /* RSCC_PDC_MATCH_VALUE_HI */
    {1,0x180*4,0xeaaae5a0u},{1,0x181*4,0xe1a1ebabu},{1,0x182*4,0xa2e0a581u},{1,0x183*4,0xecac82e2u},
    {1,0x184*4,0x0020edadu},   /* RSCC_SEQ_MEM_0_DRV0 .. + 4 */
    {2,0x1148*4,0},            /* PDC_GPU_SEQ_START_ADDR */
    {2,0x1140*4,0x80000001u},  /* PDC_GPU_ENABLE_PDC */
};
