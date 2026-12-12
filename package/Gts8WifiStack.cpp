// SPDX-License-Identifier: BSD-2-Clause-Patent
// Galaxy Tab S8 (SM-X700) Wi-Fi, gts8-wifi=5: the driver (Linux ath11k + mac80211 + cfg80211, drivers/Ath11kWifi on UniXNU's Ath12kWifi module)
// on the PCIe link Gts8WifiProbe.cpp has brought up. The module boots the chip itself (MHI, QRTR, QMI, WMI); this file gives it the registers,
// the configuration space, device memory, the firmware files, a clock and a log, and runs its worker.
//
// Device memory: the low DRAM window of Gts8WifiProbe.cpp (the chip takes 32-bit addresses), write-combined (Normal, not cached): nothing to flush.
// Interrupts: none yet. The chip's MSI writes land in the window's first page, the module looks at every ring once a millisecond.
// macOS: once the radio is registered, en0 (Gts8Ethernet.cpp) carries its frames and answers the system's Wi-Fi requests (Gts8WifiNet.cpp). Passwords
// and keys are handled by wpa_supplicant (org.unixnu.wifi.supplicant, started by launchd), which talks to the driver through the kernel control
// "org.unixnu.wifi.control" below; nothing of what passes there is logged.
// Scan test (gts8-wifi-scan=1, instead of all that): this file plays the service's part for a scan of all channels (a probe request without a name
// and listening) every 40 s, at most five times, and logs what was heard. Network names are logged as their first two letters and length only,
// addresses not at all.
#include <stdint.h>
#include <string.h>
#include <stdarg.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/kern_control.h>
#include <sys/kpi_mbuf.h>
#include "nw_abi.h"
#include "nw_control_endpoint.h"

extern "C" int gts8_wifi_file_read(const char *name, uint8_t **data, size_t *size);
extern "C" volatile uint32_t gts8_wifi_stats[40];
extern "C" void thread_yield_to_preemption(void);
extern "C" void _disable_preemption(void);
extern "C" void _enable_preemption(void);
extern "C" void sheng_wifi_net_start(const uint8_t mac[6]);   // Gts8WifiNet.cpp
extern "C" void sheng_wifi_wake(void);
struct ifnet;
extern "C" struct ifnet *sheng_ethernet_ifnet(void);   // Gts8Ethernet.cpp
extern "C" void native_wifi_logf(int level, const char *fmt, ...);
extern "C" int sheng_wifi_file(const char *name, const uint8_t **data, size_t *size);
extern "C" int boot_kthread_report(const char *name, char *out, unsigned size);
extern "C" unsigned boot_cpu_kick(char *out, unsigned size);
extern "C" void gts8_wifi_stack_run(vm_offset_t bar, uint32_t barBytes, vm_offset_t cfg, uint8_t *window, uint64_t windowPa, uint32_t windowBytes);

#define LOG(fmt, ...) printf("gts8-wifi: " fmt "\n", ##__VA_ARGS__)

namespace {
volatile uint32_t *gCfg;
uint32_t gPcieCap, gMsiCap;

// ---- device memory: blocks in address order; a request is aligned to its size rounded up to a power of two (from 4 KiB on), as an IOMMU-backed
// allocator hands them out and the chip's boot loader wants them. The first page takes the chip's MSI writes.
// Only the worker thread allocates and frees here, sometimes with preemption off: no lock.
struct Block { uint32_t off, size; bool used; };
constexpr unsigned kBlocks = 16384;
struct { uint8_t *va; uint64_t pa; uint32_t bytes; Block *blocks; unsigned count; uint32_t used, peak, failures; } gMem;

bool memInit(uint8_t *va, uint64_t pa, uint32_t bytes) {
  gMem.blocks = static_cast<Block *>(IOMallocData(kBlocks * sizeof(Block)));
  if (!gMem.blocks) return false;
  gMem.va = va; gMem.pa = pa; gMem.bytes = bytes;
  gMem.blocks[0] = {4096, bytes - 4096, false};
  gMem.count = 1;
  bzero(va, 4096);
  return true;
}
void *memAlloc(size_t want, uint64_t *bus) {
  if (!want || want > gMem.bytes) return nullptr;
  uint32_t n = (uint32_t(want) + 63) & ~63u, align = 64;
  if (n >= 4096) { n = (n + 4095) & ~4095u; align = 4096; while (align < n) align <<= 1; }
  for (unsigned i = 0; i < gMem.count; ++i) {
    const Block b = gMem.blocks[i];
    if (b.used) continue;
    const uint32_t start = (b.off + align - 1) & ~(align - 1), pad = start - b.off;
    if (pad > b.size || b.size - pad < n) continue;
    const uint32_t tail = b.size - pad - n;
    const unsigned extra = (pad ? 1 : 0) + (tail ? 1 : 0);
    if (gMem.count + extra > kBlocks) break;
    memmove(&gMem.blocks[i + extra], &gMem.blocks[i], (gMem.count - i) * sizeof(Block));
    gMem.count += extra;
    unsigned at = i;
    if (pad) gMem.blocks[at++] = {b.off, pad, false};
    gMem.blocks[at] = {start, n, true};
    if (tail) gMem.blocks[at + 1] = {start + n, tail, false};
    gMem.used += n;
    if (gMem.used > gMem.peak) gMem.peak = gMem.used;
    bzero(gMem.va + start, n);
    if (bus) *bus = gMem.pa + start;
    return gMem.va + start;
  }
  const uint32_t failures = ++gMem.failures;
  if (failures <= 8) LOG("drv: device memory full: %zu bytes wanted, %u of %u used", want, gMem.used, gMem.bytes);
  return nullptr;
}
void memFree(size_t, void *p, uint64_t) {
  uint8_t *q = static_cast<uint8_t *>(p);
  if (!q || q < gMem.va || q >= gMem.va + gMem.bytes) return;
  const uint32_t off = uint32_t(q - gMem.va);
  unsigned low = 0, high = gMem.count;
  while (low < high) { const unsigned mid = (low + high) / 2; if (gMem.blocks[mid].off < off) low = mid + 1; else high = mid; }
  if (low < gMem.count && gMem.blocks[low].off == off && gMem.blocks[low].used) {
    Block *b = gMem.blocks;
    unsigned i = low;
    gMem.used -= b[i].size;
    b[i].used = false;
    if (i + 1 < gMem.count && !b[i + 1].used) {
      b[i].size += b[i + 1].size;
      memmove(&b[i + 1], &b[i + 2], (gMem.count - i - 2) * sizeof(Block));
      --gMem.count;
    }
    if (i && !b[i - 1].used) {
      b[i - 1].size += b[i].size;
      memmove(&b[i], &b[i + 1], (gMem.count - i - 1) * sizeof(Block));
      --gMem.count;
    }
  }
}
uint64_t memMap(void *p, size_t, int) {
  uint8_t *q = static_cast<uint8_t *>(p);
  return q >= gMem.va && q < gMem.va + gMem.bytes ? gMem.pa + uint64_t(q - gMem.va) : 0;
}
void memSync(uint64_t, size_t, int) { __asm__ volatile("dsb sy" ::: "memory"); }

// ---- the rest of the platform
uint64_t nowNs() { uint64_t ns = 0; absolutetime_to_nanoseconds(mach_absolute_time(), &ns); return ns; }
uint64_t bootNs() { uint64_t ns = 0; absolutetime_to_nanoseconds(mach_continuous_time(), &ns); return ns; }
uint64_t nowMs() { return nowNs() / 1000000; }
void sleepMs(unsigned ms) { IOSleep(ms); }
void busyUs(unsigned us) { IODelay(us); }
// ---- the endpoint's MSIs as a real interrupt (ported from UniXNU-sheng; the Tab S8 is the same SM8450 PCIe, so SPI 141 and the
//      DBI at 0x60000000 are identical) ----
// The DesignWare root complex's own MSI receiver: an inbound write to MSI_ADDR (the arena's first page 'gMem.pa', which the endpoint
// already targets through msiTarget) is taken by the controller instead of memory, sets a bit of status 0 and raises PCIe's msi0 line
// (SPI 141, level). The handler clears the status (write-one-to-clear) and wakes the worker, which then sleeps until the next MSI
// instead of looking every millisecond. gts8-wifi-irq=0 keeps the old polling; a storm of empty interrupts falls back to polling by itself.
extern "C" int armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *) __attribute__((weak_import));
constexpr uint64_t kDbi = 0x60000000;
constexpr uint32_t kMsiAddrLo = 0x820, kMsiAddrHi = 0x824, kMsiEnable0 = 0x828, kMsiMask0 = 0x82c, kMsiStatus0 = 0x830, kMsiSpi = 141;
struct Window { IOMemoryMap *map; volatile uint32_t *va; };
bool mapWindow(Window &w, uint64_t base, uint64_t size) {
  IODeviceMemory *memory = IODeviceMemory::withRange(base, size);
  w.map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (memory) memory->release();
  w.va = w.map ? reinterpret_cast<volatile uint32_t *>(w.map->getVirtualAddress()) : nullptr;
  return w.va != nullptr;
}
Window gMsiDbi;
volatile uint32_t gMsiCount, gMsiBits, gMsiPending, gMsiWake;
bool gMsiAttached;
void msiIrq(void *) {
  const uint32_t status = gMsiDbi.va[kMsiStatus0 / 4];
  if (status) gMsiDbi.va[kMsiStatus0 / 4] = status;   // write-one-to-clear: the level line drops before the end of interrupt
  gMsiCount = gMsiCount + 1;
  gMsiBits = gMsiBits | status;
  __atomic_fetch_or(&gMsiPending, status, __ATOMIC_RELEASE);
  static uint32_t empty;
  empty = status ? 0 : empty + 1;
  if (empty > 100000) { gMsiDbi.va[kMsiEnable0 / 4] = 0; gMsiAttached = false; }   // a line with nothing to clear would storm: poll again
  __atomic_store_n(&gMsiWake, 1u, __ATOMIC_RELEASE);
  thread_wakeup(event_t(&gMsiWake));
}
int msiAttach() {
  if (!armcpu_spi_attach) return -78;
  if (!gMsiDbi.va && !mapWindow(gMsiDbi, kDbi, 0x1000)) return -12;
  gMsiDbi.va[kMsiAddrLo / 4] = uint32_t(gMem.pa);
  gMsiDbi.va[kMsiAddrHi / 4] = uint32_t(gMem.pa >> 32);
  gMsiDbi.va[kMsiMask0 / 4] = 0;
  gMsiDbi.va[kMsiEnable0 / 4] = 0xffffffffu;
  const int rc = armcpu_spi_attach(32 + kMsiSpi, false, msiIrq, nullptr, nullptr, nullptr);
  gMsiAttached = rc == 0;
  return rc;
}
// Sleeps until an MSI, a queued frame (sheng_wifi_wake) or ms milliseconds; returns at once if one came since the last wait.
void msiWait(unsigned ms) {
  if (__atomic_exchange_n(&gMsiWake, 0u, __ATOMIC_ACQ_REL)) return;
  assert_wait_timeout(event_t(&gMsiWake), THREAD_UNINT, ms, NSEC_PER_MSEC);
  if (__atomic_exchange_n(&gMsiWake, 0u, __ATOMIC_ACQ_REL)) { clear_wait(current_thread(), THREAD_AWAKENED); return; }
  thread_block(THREAD_CONTINUE_NULL);
  __atomic_store_n(&gMsiWake, 0u, __ATOMIC_RELEASE);
}
void poll() {
  nw_wifi_irq_mode(gMsiAttached);
  const uint32_t pending = __atomic_exchange_n(&gMsiPending, 0u, __ATOMIC_ACQ_REL);
  if (pending) nw_wifi_irq_pending(pending);
  nw_wifi_poll();
}
void halt() { LOG("drv: the driver stopped itself (the line above says where)"); for (;;) IOSleep(10000); }
void *heapAlloc(size_t n) {
  uint8_t *p = static_cast<uint8_t *>(IOMallocData(n + 16));
  if (!p) return nullptr;
  *reinterpret_cast<size_t *>(p) = n + 16;
  return p + 16;
}
void heapFree(void *q) {
  if (!q) return;
  uint8_t *p = static_cast<uint8_t *>(q) - 16;
  IOFreeData(p, *reinterpret_cast<size_t *>(p));
}
// A line equal to one of the last sixteen is left out; at most 4000 lines a boot.
void logLine(int level, const char *line) {
  static uint32_t recent[16], lines;
  uint32_t h = 2166136261u ^ uint32_t(level);
  for (const char *c = line; *c; ++c) h = (h ^ uint8_t(*c)) * 16777619u;
  for (const uint32_t r : recent) if (r == h) return;
  memmove(&recent[1], &recent[0], sizeof recent - sizeof recent[0]);
  recent[0] = h;
  if (++lines > 4000) return;
  LOG("drv%d: %s", level, line);
}

// Firmware by the driver's name for it: the tablet's own vendor files (Gts8WifiFile.c), read once and kept.
struct File { char name[24]; uint8_t *data; size_t size; } gFiles[8];
int macFile(const uint8_t **data, size_t *size) {
  // The address when the firmware gives none: locally administered, made from the device's ID, the same at every boot.
  static char text[40];
  static size_t length;
  if (!length) {
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    OSData *id = chosen ? OSDynamicCast(OSData, chosen->getProperty("unique-chip-id")) : nullptr;
    uint64_t seed = 0;
    if (id && id->getLength() >= sizeof seed) memcpy(&seed, id->getBytesNoCopy(), sizeof seed);
    OSSafeReleaseNULL(chosen);
    if (!seed) return -1;
    uint64_t h = 0xcbf29ce484222325ull;
    for (unsigned i = 0; i < 8; ++i) h = (h ^ ((seed >> (8 * i)) & 0xff)) * 0x100000001b3ull;
    uint8_t m[6];
    for (unsigned i = 0; i < 6; ++i) m[i] = uint8_t(h >> (8 * i));
    m[0] = uint8_t((m[0] & 0xfe) | 0x02);
    length = size_t(snprintf(text, sizeof text, "address=%02x%02x%02x%02x%02x%02x\n", m[0], m[1], m[2], m[3], m[4], m[5]));
  }
  *data = reinterpret_cast<const uint8_t *>(text);
  *size = length;
  return 0;
}
int fileGet(const char *path, const uint8_t **data, size_t *size) {
  const char *base = path;
  for (const char *c = path; *c; ++c) if (*c == '/') base = c + 1;
  if (!strcmp(base, "wlan_mac.bin")) return macFile(data, size);
  static const char *const kNames[][2] = {{"amss.bin", "amss20.bin"}, {"m3.bin", "m3.bin"}, {"board.bin", "bdwlan.elf"},
                                          {"boardg.bin", "bdwlang.elf"}, {"regdb.bin", "regdb.bin"}};
  const char *want = nullptr;
  for (const auto &n : kNames) if (!strcmp(base, n[0])) want = n[1];
  if (!want) return -1;   // board-2.bin, firmware-2.bin, caldata: not on this tablet
  for (File &f : gFiles) {
    if (f.data && strcmp(f.name, want)) continue;
    if (!f.data) {
      if (gts8_wifi_file_read(want, &f.data, &f.size)) { f.data = nullptr; LOG("drv: no %s", want); return -1; }
      strlcpy(f.name, want, sizeof f.name);
      LOG("drv: %s = %s, %zu bytes", base, want, f.size);
    }
    *data = f.data;
    *size = f.size;
    return 0;
  }
  return -1;
}

// ---- configuration space of the chip: 32-bit accesses; an offset with bit 31 set is inside the PCI Express capability
uint32_t cfgOffset(int off) { const uint32_t o = uint32_t(off); return o & 0x80000000u ? gPcieCap + (o & 0x7fffffffu) : o; }
int cfgRead(int off, int size, uint32_t *v) {
  const uint32_t o = cfgOffset(off), w = gCfg[(o & 0xffcu) / 4];
  *v = size == 4 ? w : size == 2 ? (w >> ((o & 2) * 8)) & 0xffff : (w >> ((o & 3) * 8)) & 0xff;
  return 0;
}
int cfgWrite(int off, int size, uint32_t v) {
  const uint32_t o = cfgOffset(off), at = (o & 0xffcu) / 4;
  if (size != 4) {
    const unsigned shift = (size == 2 ? (o & 2) : (o & 3)) * 8;
    const uint32_t mask = (size == 2 ? 0xffffu : 0xffu) << shift;
    v = (gCfg[at] & ~mask) | ((v << shift) & mask);
  }
  gCfg[at] = v;
  __asm__ volatile("dsb sy" ::: "memory");
  return 0;
}
bool findCaps() {
  uint32_t cap = gCfg[0x34 / 4] & 0xfc;
  for (unsigned guard = 0; cap >= 0x40 && guard < 48; ++guard) {
    const uint32_t w = gCfg[cap / 4];
    if ((w & 0xff) == 0x10) gPcieCap = cap;
    if ((w & 0xff) == 0x05) gMsiCap = cap;
    cap = (w >> 8) & 0xfc;
  }
  return gPcieCap && gMsiCap;
}
int msiTarget(uint32_t *lo, uint32_t *hi, uint32_t *data) { *lo = uint32_t(gMem.pa); *hi = uint32_t(gMem.pa >> 32); *data = 0; return 0; }

// ---- the scan test, in the place of the Wi-Fi service: INFO (its answer carries the connection generation), then SCAN
uint64_t gSession, gGeneration;
volatile bool gInfo, gScanDone;
int controlSend(void *, uint64_t, const void *bytes, size_t length) {
  nw_control_view view;
  if (nw_control_decode(bytes, length, &view)) return NW_CONTROL_SEND_OK;
  const nw_control_header &h = view.header;
  if (h.kind == NW_CONTROL_REPLY) {
    LOG("scan: request %u answered %d", h.operation, h.status);
    gGeneration = h.generation;
    if (h.operation == NW_CONTROL_INFO && !h.status) gInfo = true;
  }
  return NW_CONTROL_SEND_OK;
}
void controlWake(void *) {}
struct Message { const uint8_t *bytes; };
int readMessage(void *context, void *destination, size_t length) { memcpy(destination, static_cast<Message *>(context)->bytes, length); return 0; }
int request(unsigned operation, bool scan) {
  static uint32_t sequence;
  uint8_t bytes[256];
  nw_control_builder b;
  if (nw_control_begin(&b, bytes, sizeof bytes, NW_CONTROL_REQUEST, operation, ++sequence, gSession, gGeneration, 0)) return -1;
  static const uint8_t anyName[33] = {};
  if (scan && nw_control_put(&b, NW_CONTROL_ATTR_SCAN_SSIDS, anyName, sizeof anyName)) return -1;
  Message m = {bytes};
  return nw_wifi_control_receive(gSession, b.length, readMessage, &m);
}
void scanDone() { gScanDone = true; }
void report() {
  const int count = nw_wifi_bss_count();
  gts8_wifi_stats[33] = uint32_t(count);
  LOG("scan: %d networks heard", count);
  auto *info = static_cast<nw_bss_info *>(IOMallocData(sizeof(nw_bss_info)));
  for (int i = 0; info && i < count && i < 40; ++i) {
    if (nw_wifi_bss_get(i, info)) continue;
    char first[3] = {'-', 0, 0};
    for (unsigned k = 0; k < 2 && k < info->ssid_len; ++k) first[k] = info->ssid[k] > 32 && info->ssid[k] < 127 ? char(info->ssid[k]) : '?';
    LOG("scan: %u MHz %d dBm name %s.. (%u bytes)", info->freq_mhz, info->signal_dbm, first, info->ssid_len);
  }
  if (info) IOFreeData(info, sizeof(nw_bss_info));
}
void scanTest() {
  static unsigned scans, step;
  static uint64_t next, started;
  const uint64_t now = nowMs();
  if (now < next || scans >= 5) return;
  switch (step) {
  case 0: {
    const int r = nw_wifi_control_attach(&gSession);
    if (r) { LOG("scan: not attached: %d", r); next = now + 5000; return; }
    LOG("scan: asking the driver, request %d", request(NW_CONTROL_INFO, false));
    step = 1;
    started = now;
    return;
  }
  case 1:
    if (!gInfo) { if (now - started > 30000) { LOG("scan: no answer from the driver"); scans = 5; } return; }
    gScanDone = false;
    LOG("scan: %u of 5 starts: %d", scans + 1, request(NW_CONTROL_SCAN, true));
    step = 2;
    started = now;
    return;
  default:
    if (!gScanDone && now - started < 40000) return;
    LOG("scan: %s after %llu ms", gScanDone ? "finished" : "NOT finished", (unsigned long long)(now - started));
    if (gScanDone) report();
    ++scans;
    step = 1;
    next = now + 40000;
  }
}

// ---- the kernel control wpa_supplicant connects to (from UniXNU-sheng's WifiProbe.cpp); one client at a time, root only
struct Client { uint64_t session; uint32_t unit; };
kern_ctl_ref gControl;
IOLock *gClientLock;
Client *gClient;
errno_t controlError(int status) {
  switch (status) {
  case NW_CONTROL_OK: return 0;
  case NW_CONTROL_INVALID: return EINVAL;
  case NW_CONTROL_BUSY: return EWOULDBLOCK;
  case NW_CONTROL_NOT_READY: return ENXIO;
  case NW_CONTROL_AUTH_FAILED: return EACCES;
  case NW_CONTROL_TIMED_OUT: return ETIMEDOUT;
  case NW_CONTROL_UNSUPPORTED: return EOPNOTSUPP;
  case NW_CONTROL_NO_MEMORY: return ENOBUFS;
  case NW_CONTROL_NOT_FOUND: return ENOENT;
  case NW_CONTROL_STALE: return ESTALE;
  default: return EIO;
  }
}
errno_t serviceConnect(kern_ctl_ref, sockaddr_ctl *address, void **information) {
  auto *owner = static_cast<Client *>(IOMallocData(sizeof(Client)));
  if (!owner) return ENOMEM;
  const int status = nw_wifi_control_attach(&owner->session);
  if (status) { IOFreeData(owner, sizeof *owner); return controlError(status); }
  owner->unit = address->sc_unit;
  IOLockLock(gClientLock); gClient = owner; IOLockUnlock(gClientLock);
  *information = owner;
  LOG("net: the Wi-Fi service connected");
  return 0;
}
errno_t serviceDisconnect(kern_ctl_ref, uint32_t, void *information) {
  if (!information) return 0;   // after a refused connect
  auto *owner = static_cast<Client *>(information);
  nw_wifi_control_detach(owner->session);
  IOLockLock(gClientLock); if (gClient == owner) gClient = nullptr; IOLockUnlock(gClientLock);
  IOFreeData(owner, sizeof *owner);
  LOG("net: the Wi-Fi service went away");
  return 0;
}
int readPacket(void *source, void *destination, size_t length) { return mbuf_copydata(static_cast<mbuf_t>(source), 0, length, destination); }
errno_t serviceRequest(kern_ctl_ref, uint32_t, void *information, mbuf_t packet, int) {
  const int status = nw_wifi_control_receive(static_cast<Client *>(information)->session, mbuf_pkthdr_len(packet), readPacket, packet);
  mbuf_freem(packet);
  return controlError(status);
}
void serviceRead(kern_ctl_ref, uint32_t, void *information, int) { nw_wifi_control_writable(static_cast<Client *>(information)->session); }
errno_t serviceOption(kern_ctl_ref, uint32_t, void *information, int option, void *bytes, size_t *length) {
  if (option != NW_CONTROL_GET_SESSION) return ENOPROTOOPT;
  if (!length) return EINVAL;
  const uint64_t session = static_cast<Client *>(information)->session;
  if (!bytes || *length < sizeof session) { *length = sizeof session; return EMSGSIZE; }
  memcpy(bytes, &session, sizeof session);
  *length = sizeof session;
  return 0;
}
int serviceSend(void *, uint64_t session, const void *bytes, size_t length) {
  IOLockLock(gClientLock);
  const bool active = gClient && gClient->session == session;
  const uint32_t unit = active ? gClient->unit : 0;
  IOLockUnlock(gClientLock);
  if (!active) return NW_CONTROL_SEND_CLOSED;
  const errno_t e = ctl_enqueuedata(gControl, unit, const_cast<void *>(bytes), length, CTL_DATA_EOR);
  return !e ? NW_CONTROL_SEND_OK : e == ENOBUFS || e == EWOULDBLOCK ? NW_CONTROL_SEND_AGAIN : NW_CONTROL_SEND_CLOSED;
}
void serviceWake(void *) { sheng_wifi_wake(); }
int serviceStart() {
  gClientLock = IOLockAlloc();
  if (!gClientLock) return ENOMEM;
  kern_ctl_reg registration = {};
  strlcpy(registration.ctl_name, NW_CONTROL_NAME, sizeof registration.ctl_name);
  registration.ctl_flags = CTL_FLAG_PRIVILEGED | CTL_FLAG_REG_EXTENDED;
  registration.ctl_sendsize = 256 * 1024;
  registration.ctl_recvsize = 512 * 1024;
  registration.ctl_connect = serviceConnect;
  registration.ctl_disconnect = serviceDisconnect;
  registration.ctl_send = serviceRequest;
  registration.ctl_getopt = serviceOption;
  registration.ctl_rcvd = serviceRead;
  static const nw_control_transport transport = {nullptr, serviceSend, serviceWake};
  const int status = nw_wifi_control_transport_set(&transport);
  return status ? controlError(status) : ctl_register(&registration, &gControl);
}
volatile uint32_t gWake;

// The address where macOS looks for the radio's (its Wi-Fi service makes each network's private address from it).
void publishAddress(const uint8_t mac[6]) {
  if (IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane)) {
    if (!chosen->getProperty("mac-address-wifi0")) chosen->setProperty("mac-address-wifi0", const_cast<uint8_t *>(mac), 6);
    chosen->release();
  }
  if (IORegistryEntry *wlan = IORegistryEntry::fromPath("/arm-io/wlan", gIODTPlane)) {
    if (!wlan->getProperty("local-mac-address")) wlan->setProperty("local-mac-address", const_cast<uint8_t *>(mac), 6);
    wlan->release();
  }
}

// gts8-wifi-oslog=1, debugging only: what macOS's Wi-Fi service says. A launchd job of the test addon writes its log lines to
// /private/var/db/gts8-wifi/airportd.log for 20 minutes; new lines are copied to the kernel log, anything in quotes left out (network names).
void serviceLog(void *, wait_result_t) {
  size_t done = 0;
  unsigned lines = 0;
  for (unsigned round = 0; round < 260 && lines < 5000; ++round) {
    IOSleep(5000);
    uint8_t *data = nullptr;
    size_t size = 0;
    if (gts8_wifi_file_read("airportd.log", &data, &size)) continue;
    if (size < done) done = 0;   // written anew
    while (done < size && lines < 5000) {
      size_t end = done;
      while (end < size && data[end] != '\n') ++end;
      if (end == size) break;   // the last line is not complete yet
      char line[360];
      size_t n = 0;
      char quote = 0;
      for (size_t i = done; i < end && n + 2 < sizeof line; ++i) {
        const char c = char(data[i]);
        if (quote) { if (c == quote) { line[n++] = c; quote = 0; } continue; }
        if (c == '"' || (c == '\'' && (i == done || data[i - 1] < '0'))) quote = c;
        line[n++] = c >= 32 && c < 127 ? c : '?';
      }
      line[n] = 0;
      LOG("os: %s", line);
      ++lines;
      done = end + 1;
    }
    IOFreeData(data, size);
  }
  thread_terminate(current_thread());
}
}  // namespace

// What Gts8WifiNet.cpp asks of the board.
extern "C" void sheng_wifi_wake(void) { gWake = 1; __atomic_store_n(&gMsiWake, 1u, __ATOMIC_RELEASE); thread_wakeup(event_t(&gMsiWake)); }   // wake the worker now
extern "C" void native_wifi_logf(int level, const char *fmt, ...) {
  char line[200];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  LOG("net%d: %s", level, line);
}
extern "C" int sheng_wifi_file(const char *name, const uint8_t **data, size_t *size) { return fileGet(name, data, size); }
extern "C" int boot_kthread_report(const char *, char *out, unsigned size) { if (size) out[0] = 0; return -1; }
extern "C" unsigned boot_cpu_kick(char *out, unsigned size) { if (size) out[0] = 0; return 0; }

// Called on the probe's thread with the link up, BAR0 mapped and the window's SMMU streams open. Does not return when the driver starts.
extern "C" void gts8_wifi_stack_run(vm_offset_t bar, uint32_t barBytes, vm_offset_t cfg, uint8_t *window, uint64_t windowPa, uint32_t windowBytes) {
  gCfg = reinterpret_cast<volatile uint32_t *>(cfg);
  if (!memInit(window, windowPa, windowBytes) || !findCaps()) { LOG("drv: stop: memory or PCI capabilities (%x %x)", gPcieCap, gMsiCap); return; }
  static const lx_platform platform = {nowMs, sleepMs, poll, logLine, halt, heapAlloc, heapFree, memAlloc, memFree, memMap, memSync, fileGet,
                                       nowNs, bootNs, busyUs, _disable_preemption, _enable_preemption};
  static nw_board board;
  board.bar = reinterpret_cast<void *>(bar);
  board.bar_len = barBytes;
  board.device_id = uint16_t(gCfg[0] >> 16);
  board.msi_cap = uint16_t(gMsiCap);
  board.irq_base = 1000;
  board.cfg_read = cfgRead;
  board.cfg_write = cfgWrite;
  board.msi_target = msiTarget;
  uint32_t oslog = 0;
  if (PE_parse_boot_argn("gts8-wifi-oslog", &oslog, sizeof oslog) && oslog) {
    thread_t thread = nullptr;
    if (kernel_thread_start(serviceLog, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
  }
  uint32_t debug = 0;      // ath11k's debug classes (0x60: boot and QMI)
  PE_parse_boot_argn("gts8-wifi-debug", &debug, sizeof debug);
  board.diagnostics = debug;
  const uint8_t *image;
  size_t size = 0;
  for (unsigned i = 0; i < 120 && fileGet("amss.bin", &image, &size); ++i) IOSleep(500);
  if (!size) { LOG("drv: stop: no firmware"); return; }
  nw_wifi_set_platform(&platform);
  uint32_t scanOnly = 0;
  PE_parse_boot_argn("gts8-wifi-scan", &scanOnly, sizeof scanOnly);
  if (scanOnly) {
    static const nw_control_transport transport = {nullptr, controlSend, controlWake};
    LOG("drv: scan test, control %d", nw_wifi_control_transport_set(&transport));
    nw_wifi_events events = {};
    events.scan_done = scanDone;
    nw_wifi_set_events(&events);
  } else LOG("drv: control for the Wi-Fi service: %d", serviceStart());
  LOG("drv: start (ath11k, window %llx + %x, debug %x)", (unsigned long long)windowPa, windowBytes, debug);
  const int error = nw_wifi_start(&platform, &board);
  LOG("drv: started: %d, stage %u", error, nw_wifi_stats.stage);
  if (error) { gts8_wifi_stats[0] = uint32_t(-30); return; }
  gts8_wifi_stats[0] = 30;
  uint32_t irq = 1;
  PE_parse_boot_argn("gts8-wifi-irq", &irq, sizeof irq);
  if (irq) { const int rc = msiAttach(); LOG("drv: MSI interrupt (SPI %u): %s (%d)", kMsiSpi, gMsiAttached ? "on, the worker sleeps between interrupts" : "off, still polling", rc); }
  else LOG("drv: MSI interrupt off (gts8-wifi-irq=0): polling every 1 ms");
  uint32_t stage = nw_wifi_stats.stage;
  uint64_t slice = nowNs(), next = 0;
  bool net = false;
  for (;;) {
    const int busy = nw_wifi_step();
    if (nw_wifi_stats.stage != stage) {
      stage = nw_wifi_stats.stage;
      gts8_wifi_stats[0] = 30 + stage;
      LOG("drv: stage %u%s", stage, stage >= 4 ? ": the radio is registered" : "");
    }
    if (stage >= 4 && scanOnly) scanTest();
    // Once macOS has named en0: v183a attached before that and the tablet restarted seven seconds after the name came (one run; with the name there
    // first it ran on).
    else if (stage >= 4 && !net && sheng_ethernet_ifnet()) {
      net = true;
      nw_wifi_status status = {};
      nw_wifi_status_get(&status);
      publishAddress(status.mac);
      sheng_wifi_net_start(status.mac);
    }
    if (!busy) {
      if (gMsiAttached) { const unsigned wait = nw_wifi_wait_ms(1000); if (wait) msiWait(wait); }
      else if (!gWake) IOSleep(1);
      gWake = 0; slice = nowNs();
    }
    else if (nowNs() - slice >= 2000000) { thread_yield_to_preemption(); slice = nowNs(); }
    const uint64_t now = nowMs();
    if (now >= next) {
      next = now + 30000;
      static uint32_t lastMsi;
      const uint32_t msi = gMsiCount, d = msi - lastMsi; lastMsi = msi;
      LOG("drv: stage %u error %d, device memory %u KiB (peak %u, failures %u), MSI page %08x | irq %s %u total, %u in 30 s (%u/s), bits %08x", stage,
          nw_wifi_stats.last_err, gMem.used / 1024, gMem.peak / 1024, gMem.failures, *reinterpret_cast<volatile uint32_t *>(gMem.va),
          gMsiAttached ? "on" : "off", msi, d, d / 30, gMsiBits);
      // Over-time health: does the link degrade across a long session? Watch the frame rate falling, scans/beacons misbehaving, the
      // RSSI/TX rate dropping, or live DMA buffers piling up (a leak the device-memory counter wouldn't show).
      static uint32_t pFrames, pScans, pBeacons;
      nw_wifi_status st = {};
      nw_wifi_status_get(&st);
      nw_buffer_stats bs = {};
      nw_wifi_buffer_stats_get(&bs);
      const uint32_t fr = nw_wifi_stats.frames, sc = nw_wifi_stats.scans, bc = nw_wifi_stats.beacons;
      LOG("drv-diag: t=%llus state %u rssi %d dBm tx %u00kbps | rx +%u (%u/s) scans +%u beacons +%u bss %u | live_dma %llu KiB peak %llu KiB pool hit/miss %llu/%llu",
          (unsigned long long)(now / 1000), st.state, st.signal_dbm, st.tx_rate_100kbps,
          fr - pFrames, (fr - pFrames) / 30, sc - pScans, bc - pBeacons, nw_wifi_stats.bss_seen,
          (unsigned long long)(bs.live_dma / 1024), (unsigned long long)(bs.peak_dma / 1024),
          (unsigned long long)bs.pool_hits, (unsigned long long)bs.pool_misses);
      pFrames = fr; pScans = sc; pBeacons = bc;
    }
  }
}
