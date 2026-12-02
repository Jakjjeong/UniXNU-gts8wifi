#!/usr/bin/env python3
"""Definitions for weak_import hooks no selected component defines (CONFIG_XNU_EXTRA_LD_ARCHIVES).

The drivers test these hooks against NULL before calling them, but the static kernel link refuses to leave a
weak_import undefined, and an absolute-zero definition breaks the direct branch (out of range). Each hook is
therefore a real function whose answer takes the same path as the hook being absent:

  ml_static_mfree_prepare          RamBlock; only the macOS 27 profile's XNU patches define it. false = not
                                   prepared, so RamBlock keeps the seed pages.
  unixnu_armcpu_spi_mask_refuse    ShengUfs; not in this ArmCpu revision. kIOReturnUnsupported = UFS stays on
                                   completion polling (the interrupt enable is undone).
  touchProbeStart, native_gpu_probe, alioth_pcie_init   LegacyDisplayProbe.cpp: no touch kit, GPU or PCIe here yet.
  native_legacy_surface_stride     the IOSurface stride wrapper the display archive expects (alioth).
  (native_keystore_probe comes from KeyStoreProbe.o in the display archive.)
"""
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
SOURCE = r'''
#include <stdbool.h>
#include <stdint.h>
typedef int kern_return_t;
bool ml_static_mfree_prepare(uintptr_t address, uintptr_t size) { (void)address; (void)size; return false; }
kern_return_t unixnu_armcpu_spi_mask_refuse(uint32_t irq, bool masked) { (void)irq; (void)masked; return (kern_return_t)0xe00002c7; }
/* Display path (LegacyDisplayProbe.cpp, from alioth): board parts this tablet does not have yet. */
bool gts8_touch_probe_start(void) __asm__("__Z15touchProbeStartv");
bool gts8_touch_probe_start(void) { return false; }
void native_gpu_probe(void) { }
void alioth_pcie_init(void) { }
/* Display archive (LegacyDisplayProbe, NativeHidInput, ButtonProbe, from alioth/sheng): optional board parts this
 * tablet has none of yet: touch core, Wi-Fi, USB debug console, boot-diag page, DPU window. Each answers "absent":
 * zero counters, empty stage name, no-op calls. */
volatile unsigned native_touch_app_id, native_touch_crc_expected, native_touch_crc_received, native_touch_data0,
    native_touch_data1, native_touch_data2, native_touch_hdr0, native_touch_hdr1, native_touch_hdr2, native_touch_hdr3,
    native_touch_ready, native_touch_ready_ms, native_touch_stage_total, native_touch_stage_value;
volatile unsigned native_touch_app_rc[3], native_touch_pin_cfg[3], native_touch_pin_want[3], native_touch_tlmm_probe[3];
volatile uint32_t native_touch_fail_step, native_touch_seq, native_touch_count, native_touch_hid_reports;
volatile int native_touch_stage_result;
volatile int native_touch_xs[12], native_touch_ys[12], native_touch_ids[12];
char native_touch_stage_name[32];
void native_touch_set_sink(void (*sink)(void *), void *context) { (void)sink; (void)context; }
bool native_hid_input_requested(void) { return false; }
void native_hid_input_observed(unsigned code, int value) { (void)code; (void)value; }
void alioth_wifi_start(void) { }
void boot_diag_ls_reset(void) { }
uintptr_t native_ufs_smmu_base(void) { return 0; }
int native_ufs_dpu_window_build(uintptr_t base) { (void)base; return -1; }
int qcom_usb_debug_register_framebuffer(const void *fb) { (void)fb; return -1; }
unsigned long qcom_usb_debug_write(const void *data, unsigned long size) { (void)data; return size; }
/* The compositor's IOSurface may report its stride in pixels; take it as pixels when the allocation and the row
 * count prove it (alioth's LinkStubs.c; the display archive binds native_legacy_surface_stride_raw). */
extern unsigned long long native_legacy_surface_stride_raw(void *);
extern unsigned long long native_legacy_surface_allocation(void *);
extern unsigned long long native_legacy_surface_height(void *);
unsigned long long native_legacy_surface_stride(void *surface)
{
    unsigned long long stride = native_legacy_surface_stride_raw(surface);
    unsigned long long allocation = native_legacy_surface_allocation(surface);
    unsigned long long height = native_legacy_surface_height(surface);
    if (stride && allocation && height && stride <= allocation / height / 4) return stride * 4;
    return stride;
}
'''
out = ROOT / 'build/link-stubs'
out.mkdir(parents=True, exist_ok=True)
source = out / 'LinkStubs.c'
source.write_text(SOURCE)
obj = out / 'LinkStubs.o'
subprocess.run(['xcrun', 'clang', '-target', 'arm64-apple-ios17.0', '-ffreestanding', '-fno-stack-protector',
                '-mkernel', '-Os', '-Wall', '-Werror', '-c', source, '-o', obj], check=True)
archive = out / 'libLinkStubs.a'
archive.unlink(missing_ok=True)
subprocess.run(['xcrun', 'ar', 'rcs', archive, obj], check=True)
print(archive)
