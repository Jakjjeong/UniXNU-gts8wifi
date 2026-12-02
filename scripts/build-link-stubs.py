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
void native_gpu_probe(void) { }
/* NativeAdrenoMemory.cpp (A730 bring-up archive): the pmap walk for a page's user mappings is a sheng XNU patch; none here. */
/* NativeAdreno (A730 bring-up archive) hooks this board has no provider for, answered as absent: no boot log export, no
 * device-pager close notification (an XNU patch of the iPadOS 27 profile; the pool keeps such views untracked), no GPU DCVS. */
int boot_log_export_put(uint32_t generation, uint32_t total, uint32_t offset, const void *data, uint32_t size) { (void)generation; (void)total; (void)offset; (void)data; (void)size; return -1; }
int iokit_physical_descriptor_close_notify(void *descriptor, void (*handler)(void *), void *context) { (void)descriptor; (void)handler; (void)context; return 5; }
volatile uint32_t native_gpu_dcvs[15];
unsigned int native_pmap_user_mappings(unsigned int ppn, void **pmap, uint64_t *va, char *name) { (void)ppn; (void)pmap; (void)va; (void)name; return 0; }
void alioth_pcie_init(void) { }
/* Display archive (LegacyDisplayProbe, NativeHidInput, ButtonProbe, from alioth/sheng): optional board parts this
 * tablet has none of yet: touch core, Wi-Fi, USB debug console, boot-diag page, DPU window. Each answers "absent":
 * zero counters, empty stage name, no-op calls. */
/* (the touch state and native_touch_set_sink now come from package/Gts8TouchProbe.cpp) */
bool native_hid_input_requested(void) { return false; }
/* NativeHidInput's progress reports (code 6 = a touch report and handleReport's result), kept for the touch
 * diagnostic panic (package/Gts8TouchProbe.cpp, gts8-touch-diag=2). */
volatile unsigned gts8_hid_obs_count[8];
volatile int gts8_hid_obs_last[8];
void native_hid_input_observed(unsigned code, int value) { if (code < 8) { gts8_hid_obs_count[code]++; gts8_hid_obs_last[code] = value; } }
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
