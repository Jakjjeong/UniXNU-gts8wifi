// SPDX-License-Identifier: BSD-2-Clause-Patent
// Galaxy Tab S8 (SM-X700, waipio) audio DSP: boot and GLINK (gts8-aud bit 16, off by default). Ported from UniXNU-sheng's AdspProbe.cpp
// (SM8550, where the same sequence plays the speakers), with the SM8450 values of the vendor DT (gts8wifi-rev8):
//   remoteproc-adsp (qcom,waipio-adsp-pas): PAS id 1, one image (no separate DSP devicetree image on waipio), carve-out adsp_region
//     0x84500000 + 0x3b00000 (the image is relocatable and spans exactly that), proxy rails cx = lcx.lvl and mx = lmx.lvl at level 384,
//     AOSS load_state "adsp";
//   SMEM 0x80900000 + 0x200000, TCSR mutex 3 (syscon 0x1f40000, stride 0x1000); SMP2P items 443 (in) / 429 (out), remote pid 2,
//     master-kernel (bit 0 stop) / slave-kernel (fatal 0, ready 1, handover 2, stop ack 3);
//   IPCC 0xed18000 (SPI 229; waipio's apps IPCC, not SM8550's 0x408000): LPASS client 3 with signal 0 GLINK and 2 SMP2P, AOP client 0
//     signal 0; AOSS QMP message RAM 0xc300000 + 0x400; GLINK items 478 (descriptor), 479 (our FIFO), 480 (the DSP's FIFO);
//   apps RSC DRV 2 at 0x17a20000 (TCS block +0xd00); active TCS 0 here (Wi-Fi uses 1, the USB host 2), polled, no RSC interrupt;
//     cmd-db 0x80860000.
// The firmware is the tablet's own adsp.mdt/adsp.bNN, read in place from its NON-HLOS partition (Gts8AdspFirmware.c).
//
// Every block this board has not touched before is announced first (gts8_audio_announce: the line is on disk before the access):
// the TCSR mutex and SMEM writes, IPCC, the AOSS QMP, RSC TCS 0, the carve-out, the PAS start. A failed step undoes what it can (PAS
// shutdown, votes off) and the thread ends; the rest of the system does not depend on it.
//
// Design (as sheng's): one kernel thread owns every step and all protocol state. The IPCC interrupt handler only acknowledges, records
// which doorbell rang and wakes the thread; the thread waits on that event with a deadline per step. Clients (Gts8Adsp.h) register
// GLINK channels and queue sends from any thread; their callbacks run on this thread.
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include <sys/errno.h>
#include <pexpert/pexpert.h>
#include <string.h>
extern "C" {
#include "QcomGlink.h"
#include "QcomMdt.h"
#include "QcomQmp.h"
#include "QcomRpmh.h"
#include "QcomScm.h"
#include "QcomSmem.h"
#include "QcomSmp2p.h"
#include "Gts8Adsp.h"
int gts8_fw_open(const char *path, void **handle, uint64_t *size);
int gts8_fw_read(void *handle, uint64_t offset, void *to, size_t length);
void gts8_fw_close(void *handle);
void gts8_audio_announce(const char *what);
void thread_set_thread_name(thread_t, const char *);
}

extern "C" int armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *) __attribute__((weak_import));
// [0] stage (see Stage; negative: the step that failed), [1] last error, [2] IPCC interrupts, [3] the DSP's slave-kernel bits (-1 no
// item), [4] items (bit 0 SMP2P in 443, 1 out 429, 2 GLINK 478, 3 479, 4 480, 8 our partition, 9 global partition), [5] QMP state | AOSS
// link bits << 8, [6] RSC DRV id, [7] adsp image KiB, [8] ms from the start call to "ready", [9] GLINK messages in, [10] out, [11]
// channels up (bit per client) | version agreed << 14 | link broken << 15, [12] channel opens nobody serves, [13] last SCM x0, [14] its
// x1, [15] votes: lcx index | lmx index << 8 | bit 15 the TCS did not report done
extern "C" {volatile int32_t gts8_adsp_stats[16]; char gts8_adsp_text[96];}

#define LOG(fmt, ...) printf("gts8-audio: adsp: " fmt "\n", ##__VA_ARGS__)

namespace {
enum Stage {
    StMapped = 1, StSurveyed = 2, StFirmware = 3, StSmp2p = 4, StDoorbells = 5, StLoadState = 6, StRails = 7, StLoaded = 9,
    StStarted = 10, StReady = 11, StGlink = 12, StChannel = 13,
};
const char *stageName(int s) {
    switch (s < 0 ? -s : s) {
    case StMapped: return "map"; case StSurveyed: return "survey"; case StFirmware: return "firmware"; case StSmp2p: return "smp2p";
    case StDoorbells: return "ipcc"; case StLoadState: return "aoss load_state"; case StRails: return "rails"; case StLoaded: return "load";
    case StStarted: return "auth_and_reset"; case StReady: return "ready"; case StGlink: return "glink"; case StChannel: return "channel";
    default: return "?";
    }
}
constexpr uint64_t kSmem = 0x80900000, kSmemSize = 0x200000, kMutex = 0x1f40000 + 3 * 0x1000, kIpcc = 0xed18000, kAoss = 0xc300000;
constexpr uint64_t kRscDrv = 0x17a20000, kRscTcs = 0xd00, kCmdDb = 0x80860000, kCmdDbSize = 0x20000;
constexpr uint64_t kAdspBase = 0x84500000, kAdspSize = 0x3b00000;
constexpr uint32_t kPasAdsp = 1, kRemotePid = 2, kItemIn = 443, kItemOut = 429, kItemCrash = 423;
constexpr uint32_t kItemGlinkDesc = 478, kItemGlinkTx = 479, kItemGlinkRx = 480, kGlinkFifo = 0x4000;
constexpr uint32_t kSpiIpcc = 229, kRailLevel = 384;   // vendor cx-uV-uA / mx-uV-uA <0x180 0>: RPMH_REGULATOR_LEVEL_TURBO
constexpr unsigned kTcs = 0;
constexpr uint32_t kFatal = 1u << 0, kReady = 1u << 1, kHandover = 1u << 2;
constexpr uint32_t kEvSmp2p = 1, kEvGlink = 2, kEvAop = 4, kEvSend = 16;
constexpr unsigned kClients = 4, kQueue = 8;

struct Window {IOMemoryMap *map; volatile uint8_t *va;};
bool mapWindow(Window &w, uint64_t base, uint64_t size, IOOptionBits cache = kIOMapInhibitCache) {
    IODeviceMemory *memory = IODeviceMemory::withRange(base, size);
    w.map = memory ? memory->map(kIOMapAnywhere | cache) : nullptr;
    if (memory) memory->release();
    w.va = w.map ? reinterpret_cast<volatile uint8_t *>(w.map->getVirtualAddress()) : nullptr;
    return w.va != nullptr;
}
void unmap(Window &w) {if (w.map) w.map->release(); w = {};}
uint32_t rd(const Window &w, uint64_t at) {return *reinterpret_cast<volatile uint32_t *>(w.va + at);}
void wr(const Window &w, uint64_t at, uint32_t value) {*reinterpret_cast<volatile uint32_t *>(w.va + at) = value; __asm__ volatile("dsb sy" ::: "memory");}
void fail(int step, int error) {
    gts8_adsp_stats[1] = error; gts8_adsp_stats[0] = -step;
    LOG("FAILED at %s: error %d (scm %d/%x)", stageName(step), error, gts8_adsp_stats[13], gts8_adsp_stats[14]);
}
void stage(int value) {gts8_adsp_stats[0] = value; LOG("stage %d %s", value, stageName(value));}
void note(const char *prefix, const char *text) {
    size_t at = 0;
    for (; prefix[at] && at < sizeof gts8_adsp_text - 1; ++at) gts8_adsp_text[at] = prefix[at];
    for (size_t i = 0; text[i] && at < sizeof gts8_adsp_text - 1; ++i) gts8_adsp_text[at++] = text[i];
    gts8_adsp_text[at] = 0;
    LOG("%s", gts8_adsp_text);
}

Window gSmemW, gMutex, gIpcc, gAoss, gRsc;
QcomSmem gSmem;
QcomSmemPartition gPart;
QcomSmp2p gP2p;
int gStopEntry = -1;
QcomQmp gQmp;
QcomGlink gGlink;
bool gGlinkStarted;
QcomRscLayout gLayout;
volatile uint32_t gPending;

// ---- clients ----
struct Message {uint32_t length; uint8_t data[GTS8_ADSP_MAX_MESSAGE];};
}  // namespace
extern "C" {volatile int32_t gts8_adsp_audio[8];}
struct Gts8AdspChannel {
    char name[QCOM_GLINK_NAME];
    uint32_t intent_size, intent_count;
    int initiator;
    Gts8AdspClient client;
    void *context;
    uint8_t *storage;
    QcomGlinkChannel *glink;
    Message *queue;  // kQueue slots
    uint32_t head, count;
};
namespace {
Gts8AdspChannel gClients[kClients];
uint32_t gClientCount;
IOLock *gClientLock;

void wake(uint32_t bits) {
    __atomic_fetch_or(&gPending, bits, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&gPending);
}

// ---- the IPCC interrupt: acknowledge, record, wake ----
void ipccIrq(void *) {
    uint32_t bits = 0;
    for (unsigned n = 0; n < 32; ++n) {
        const uint32_t id = rd(gIpcc, QCOM_IPCC_RECV_ID);
        if (id == QCOM_IPCC_NONE) break;
        wr(gIpcc, QCOM_IPCC_RECV_CLEAR, id);
        if (id == qcom_ipcc_id(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_SMP2P)) bits |= kEvSmp2p;
        else if (id == qcom_ipcc_id(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_GLINK_QMP)) bits |= kEvGlink;
        else if (id == qcom_ipcc_id(QCOM_IPCC_CLIENT_AOP, QCOM_IPCC_SIGNAL_GLINK_QMP)) bits |= kEvAop;
    }
    gts8_adsp_stats[2] = gts8_adsp_stats[2] + 1;
    if (bits) wake(bits);
}

// Waits for an event up to ms milliseconds; returns the event bits (0: the deadline passed).
uint32_t waitEvents(uint32_t ms) {
    uint32_t bits = __atomic_exchange_n(&gPending, 0, __ATOMIC_ACQ_REL);
    if (bits) return bits;
    assert_wait_timeout((event_t)&gPending, THREAD_UNINT, ms, kMillisecondScale);
    bits = __atomic_exchange_n(&gPending, 0, __ATOMIC_ACQ_REL);
    if (bits) {clear_wait(current_thread(), THREAD_AWAKENED); return bits;}
    thread_block(THREAD_CONTINUE_NULL);
    return __atomic_exchange_n(&gPending, 0, __ATOMIC_ACQ_REL);
}

void ring(uint32_t client, uint32_t signal) {wr(gIpcc, QCOM_IPCC_SEND, qcom_ipcc_id(client, signal));}
void kickAop(void *) {ring(QCOM_IPCC_CLIENT_AOP, QCOM_IPCC_SIGNAL_GLINK_QMP);}
void kickGlink(void *) {ring(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_GLINK_QMP);}
void kickSmp2p() {ring(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_SMP2P);}

// ---- SMEM helpers (allocation under the TCSR hardware mutex) ----
bool lockSmem() {
    for (unsigned i = 0; i < 1000; ++i) {
        wr(gMutex, 0, 1);
        if (rd(gMutex, 0) == 1) return true;
        IODelay(10);
    }
    return false;
}
void unlockSmem() {wr(gMutex, 0, 0);}
int allocItem(uint16_t item, uint32_t size) {
    if (!lockSmem()) return -16;
    const int rc = qcom_smem_alloc(&gSmem, &gPart, item, size);
    unlockSmem();
    return rc == QcomSmemExists ? 0 : rc;
}
volatile uint8_t *item(uint16_t id, uint32_t *size) {
    uint32_t at = 0, bytes = 0;
    if (qcom_smem_find(&gSmem, &gPart, id, &at, &bytes)) return nullptr;
    if (size) *size = bytes;
    return gSmemW.va + at;
}

void readCrashReason() {
    QcomSmemPartition global;
    uint32_t at = 0, size = 0;
    if (qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &global) ||
        qcom_smem_find(&gSmem, &global, kItemCrash, &at, &size) || !size)
        return;
    char text[80];
    size_t n = 0;
    for (; n < sizeof text - 1 && n < size; ++n) {const char c = (char)gSmemW.va[at + n]; if (!c) break; text[n] = c >= 32 && c < 127 ? c : '.';}
    text[n] = 0;
    if (n) note("crash: ", text);
}

// ---- the survey: SMEM reads only (Gts8Audio.cpp bit 2 already showed these are safe) ----
void survey() {
    int32_t bits = 0;
    if (!qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_APPS, kRemotePid, &gPart)) {
        bits |= 1 << 8;
        const uint16_t ids[5] = {kItemIn, kItemOut, kItemGlinkDesc, kItemGlinkTx, kItemGlinkRx};
        for (unsigned i = 0; i < 5; ++i) if (item(ids[i], nullptr)) bits |= 1 << i;
    }
    QcomSmemPartition global;
    if (!qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &global)) bits |= 1 << 9;
    gts8_adsp_stats[4] = bits;
    gts8_adsp_stats[3] = -1;
    if (volatile uint8_t *in = item(kItemIn, nullptr)) {
        QcomSmp2p view = {};
        view.in = reinterpret_cast<volatile uint32_t *>(in);
        view.local_pid = 0; view.remote_pid = kRemotePid;
        const int index = qcom_smp2p_check_in(view.in, 0, kRemotePid) ? -1 : qcom_smp2p_find_in(&view, "slave-kernel");
        if (index >= 0) gts8_adsp_stats[3] = (int32_t)qcom_smp2p_in_value(&view, index);
    }
    LOG("survey: items %x (bit 0 443, 1 429, 2-4 GLINK, 8 partition, 9 global), slave-kernel %d", bits, gts8_adsp_stats[3]);
    readCrashReason();
}

void service(uint32_t bits);

// ---- RPMh proxy votes: active TCS 0, polled (the Wi-Fi and USB probes' way; no RSC interrupt is attached) ----
QcomRpmhResource gLcx, gLmx;
int vote(uint32_t lcx, uint32_t lmx) {
    const uint32_t addresses[2] = {gLcx.address, gLmx.address}, values[2] = {lcx, lmx};
    QcomRpmhWrite writes[16];
    const unsigned n = qcom_rpmh_active_request(&gLayout, kTcs, addresses, values, 2, writes, 16);
    if (!n) return -22;
    wr(gRsc, kRscTcs + gLayout.irq_clear, 1u << kTcs);
    for (unsigned i = 0; i < n; ++i) wr(gRsc, kRscTcs + writes[i].offset, writes[i].value);
    bool done = false;
    for (unsigned i = 0; i < 50 && !done; ++i) {IOSleep(1); done = rd(gRsc, kRscTcs + gLayout.irq_status) & (1u << kTcs);}
    const unsigned m = qcom_rpmh_finish(&gLayout, kTcs, writes, 16);
    for (unsigned i = 0; i < m; ++i) wr(gRsc, kRscTcs + writes[i].offset, writes[i].value);
    wr(gRsc, kRscTcs + gLayout.irq_clear, 1u << kTcs);
    gts8_adsp_stats[15] = (int32_t)(lcx | lmx << 8 | (done ? 0 : 1u << 15));
    LOG("rails: lcx %u lmx %u voted through TCS %u (%s)", lcx, lmx, kTcs, done ? "done" : "no done seen");
    return 0;
}

// ---- secure world calls (the GPU zap shader already makes PAS calls on this board) ----
struct ScmResult {int64_t x0; uint64_t x1;};
ScmResult scm(uint32_t command, uint32_t arginfo, uint64_t a, uint64_t b, uint64_t c) {
    ScmResult result = {-1, 0};
    for (unsigned busy = 0; busy < 20; ++busy) {
        uint64_t function = qcom_scm_fn(QCOM_SCM_SVC_PIL, command), session = 0;
        unsigned resumes = 0;
        for (;;) {
            register uint64_t x0 __asm__("x0") = function, x1 __asm__("x1") = arginfo, x2 __asm__("x2") = a, x3 __asm__("x3") = b,
                              x4 __asm__("x4") = c, x5 __asm__("x5") = 0, x6 __asm__("x6") = session, x7 __asm__("x7") = 0;
            __asm__ volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
                             :: "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
            result = {(int64_t)x0, x1};
            if ((int64_t)x0 != QCOM_SCM_INTERRUPTED || ++resumes > 100000) break;
            function = QCOM_SCM_INTERRUPTED;  // resume the interrupted call in its session
            session = x6;
        }
        if (result.x0 != QCOM_SCM_V2_EBUSY) break;
        IOSleep(30);
    }
    gts8_adsp_stats[13] = (int32_t)result.x0;
    gts8_adsp_stats[14] = (int32_t)result.x1;
    LOG("scm: PAS command %u -> %lld/%llx", command, (long long)result.x0, (unsigned long long)result.x1);
    return result;
}
bool scmOk(const ScmResult &r) {return r.x0 == 0 && r.x1 == 0;}

void cleanToPoc(const void *start, size_t length) {
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t line = static_cast<uintptr_t>(4) << ((ctr >> 16) & 15);
    for (uintptr_t a = reinterpret_cast<uintptr_t>(start) & ~(line - 1); a < reinterpret_cast<uintptr_t>(start) + length; a += line)
        __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

// ---- the firmware image: parsed from its file, metadata handed over, segments written into the carve-out ----
struct Image {
    void *file;
    uint64_t size;
    QcomMdtImage mdt;
    IOBufferMemoryDescriptor *meta;
};
Image gAdspImage;
int fileRead(void *context, uint64_t offset, void *to, size_t length) {return gts8_fw_read(context, offset, to, length);}
void release(Image &image) {
    if (image.file) gts8_fw_close(image.file);
    if (image.meta) image.meta->release();
    image.file = nullptr; image.meta = nullptr;
}
int openImage(Image &image, const char *path) {
    int rc = gts8_fw_open(path, &image.file, &image.size);
    if (rc) {image.file = nullptr; return rc;}
    rc = qcom_mdt_parse(&image.mdt, image.size, fileRead, image.file);
    if (rc) {release(image); return 1000 - rc;}
    return 0;
}
int authenticateHeader(Image &image, uint32_t pas, uint64_t base) {
    const uint64_t bytes = qcom_mdt_metadata_size(&image.mdt);
    image.meta = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryPhysicallyContiguous, bytes,
                                                                 0xfffffffffffff000ull);
    if (!image.meta || image.meta->prepare() != kIOReturnSuccess) return -12;
    uint8_t *va = static_cast<uint8_t *>(image.meta->getBytesNoCopy());
    if (qcom_mdt_metadata(&image.mdt, fileRead, image.file, va, bytes)) return -5;
    cleanToPoc(va, bytes);
    const uint64_t phys = image.meta->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
    if (!scmOk(scm(QCOM_SCM_PAS_INIT_IMAGE, qcom_scm_args(2, QCOM_SCM_VAL, QCOM_SCM_RW, 0), pas, phys, 0))) return -1;
    if (image.mdt.relocatable &&
        !scmOk(scm(QCOM_SCM_PAS_MEM_SETUP, qcom_scm_args(3, 0, 0, 0), pas, base, qcom_mdt_span(&image.mdt))))
        return -2;
    return 0;
}
int loadSegments(Image &image, uint64_t base, uint64_t size) {
    Window region = {};
    if (!mapWindow(region, base, size, kIOMapWriteCombineCache)) return -12;
    constexpr size_t kChunk = 256 * 1024;
    uint8_t *bounce = static_cast<uint8_t *>(IOMallocData(kChunk));
    int rc = bounce ? 0 : -12;
    for (unsigned i = 0; !rc && i < image.mdt.count; ++i) {
        const QcomMdtSegment &s = image.mdt.segment[i];
        uint64_t at = 0;
        if (!s.load) continue;
        if (qcom_mdt_place(&image.mdt, i, base, size, &at)) {rc = -7; break;}
        uint8_t *to = const_cast<uint8_t *>(region.va) + at;
        for (uint64_t done = 0; !rc && done < s.file_size;) {
            const size_t n = s.file_size - done < kChunk ? (size_t)(s.file_size - done) : kChunk;
            if (gts8_fw_read(image.file, s.file_offset + done, bounce, n)) {rc = -5; break;}
            memcpy(to + done, bounce, n);
            done += n;
        }
        if (!rc && s.memory_size > s.file_size) bzero(to + s.file_size, (size_t)(s.memory_size - s.file_size));
    }
    __asm__ volatile("dsb sy" ::: "memory");
    if (bounce) IOFreeData(bounce, kChunk);
    unmap(region);
    return rc;
}

// ---- events ----
uint32_t gSlave;
bool gHandedOver;
void serviceSmp2p() {
    if (!gP2p.in) {
        if (volatile uint8_t *in = item(kItemIn, nullptr)) gP2p.in = reinterpret_cast<volatile uint32_t *>(in);
        else return;
    }
    uint32_t value = 0, changed = 0;
    if (qcom_smp2p_service(&gP2p, "slave-kernel", &value, &changed)) kickSmp2p();
    if (value != gSlave) LOG("slave-kernel %x -> %x", gSlave, value);
    gSlave = value;
    gts8_adsp_stats[3] = (int32_t)value;
    if ((changed & value & kFatal)) readCrashReason();
    if ((value & kHandover) && !gHandedOver) {
        gHandedOver = true;
        vote(0, 0);  // the DSP holds its own votes now
    }
}

void applyClients();
void pumpSends();
int32_t gLastLink = -1;
uint32_t gLastUnknown;
void serviceGlink() {
    if (!gGlinkStarted) return;
    if (!gGlink.rx.data) {
        uint32_t size = 0;
        if (volatile uint8_t *rx = item(kItemGlinkRx, &size)) qcom_glink_set_rx(&gGlink, rx, size);
    }
    qcom_glink_poll(&gGlink);
    pumpSends();
    uint32_t up = 0;
    for (unsigned i = 0; i < gClientCount; ++i) if (gClients[i].glink && gClients[i].glink->up) up |= 1u << i;
    gts8_adsp_stats[9] = (int32_t)gGlink.rx_messages;
    gts8_adsp_stats[10] = (int32_t)gGlink.tx_messages;
    gts8_adsp_stats[11] = (int32_t)(up | (uint32_t)gGlink.version_agreed << 14 | (uint32_t)gGlink.broken << 15);
    gts8_adsp_stats[12] = (int32_t)gGlink.unknown_opens;
    if (gts8_adsp_stats[11] != gLastLink || gGlink.unknown_opens != gLastUnknown) {
        gLastLink = gts8_adsp_stats[11];
        gLastUnknown = gGlink.unknown_opens;
        LOG("glink: version %s%s, in %u out %u, clients up %x, DSP opened %u channel(s) nobody serves: %s",
            gGlink.version_agreed ? "agreed" : "pending", gGlink.broken ? " (LINK BROKEN)" : "", gGlink.rx_messages, gGlink.tx_messages,
            up, gGlink.unknown_opens, gGlink.unknown_names[0] ? gGlink.unknown_names : "-");
    }
    if (gGlink.version_agreed && gts8_adsp_stats[0] >= StReady && gts8_adsp_stats[0] < StGlink) stage(StGlink);
    if (up && gts8_adsp_stats[0] >= StGlink && gts8_adsp_stats[0] < StChannel) stage(StChannel);
}
void service(uint32_t bits) {
    if (bits & kEvAop) qcom_qmp_step(&gQmp);
    if (bits & (kEvSmp2p | kEvGlink)) serviceSmp2p();
    if (bits & (kEvGlink | kEvSend)) {applyClients(); serviceGlink();}
}
template <typename F> bool waitUntil(uint32_t ms, F done) {
    uint64_t deadline;
    clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
    while (!done()) {
        const uint64_t now = mach_absolute_time();
        if (now >= deadline) return done();
        uint64_t left = 0;
        absolutetime_to_nanoseconds(deadline - now, &left);
        service(waitEvents((uint32_t)(left / 1000000) + 1));
    }
    return true;
}

// ---- client glue (DSP thread side) ----
void clientState(void *context, QcomGlinkChannel *, int up) {
    Gts8AdspChannel *c = static_cast<Gts8AdspChannel *>(context);
    LOG("channel %s %s", c->name, up ? "up" : "down");
    if (c->client.state) c->client.state(c->context, up);
}
void clientReceive(void *context, QcomGlinkChannel *, const uint8_t *data, uint32_t length) {
    Gts8AdspChannel *c = static_cast<Gts8AdspChannel *>(context);
    if (c->client.receive) c->client.receive(c->context, data, length);
}
void applyClients() {
    if (!gGlinkStarted) return;
    const QcomGlinkClient glue = {clientState, clientReceive};
    IOLockLock(gClientLock);
    for (unsigned i = 0; i < gClientCount; ++i) {
        Gts8AdspChannel &c = gClients[i];
        if (!c.glink) c.glink = qcom_glink_channel(&gGlink, c.name, c.intent_size, c.intent_count, c.storage, &glue, &c, c.initiator);
    }
    IOLockUnlock(gClientLock);
}
// The audio channel's send state: [0] sent, [1] deferred, [2] refused, [3] queued now, [4] intent asked, [5] valid remote intents,
// [6] the largest remote intent, [7] the last deferred length
void noteChannel(const Gts8AdspChannel &c, int rc, uint32_t length) {
    if (strcmp(c.name, "adsp_apps")) return;
    if (rc == QcomGlinkOk) gts8_adsp_audio[0] = gts8_adsp_audio[0] + 1;
    else if (rc == QcomGlinkAgain) {gts8_adsp_audio[1] = gts8_adsp_audio[1] + 1; gts8_adsp_audio[7] = (int32_t)length;}
    else gts8_adsp_audio[2] = gts8_adsp_audio[2] + 1;
    gts8_adsp_audio[3] = (int32_t)c.count;
    gts8_adsp_audio[4] = c.glink->intent_asked;
    int32_t valid = 0, largest = 0;
    for (unsigned k = 0; k < QCOM_GLINK_MAX_REMOTE_INTENTS; ++k)
        if (c.glink->remote[k].valid) {++valid; if ((int32_t)c.glink->remote[k].size > largest) largest = (int32_t)c.glink->remote[k].size;}
    gts8_adsp_audio[5] = valid;
    gts8_adsp_audio[6] = largest;
}
void pumpSends() {
    for (unsigned i = 0; i < gClientCount; ++i) {
        Gts8AdspChannel &c = gClients[i];
        if (!c.glink || !c.glink->up) continue;
        for (;;) {
            IOLockLock(gClientLock);
            if (!c.count) {IOLockUnlock(gClientLock); break;}
            Message *m = &c.queue[c.head];
            IOLockUnlock(gClientLock);
            const int rc = qcom_glink_send(&gGlink, c.glink, m->data, m->length);
            noteChannel(c, rc, m->length);
            if (rc != QcomGlinkOk) break;
            IOLockLock(gClientLock);
            c.head = (c.head + 1) % kQueue;
            c.count--;
            IOLockUnlock(gClientLock);
        }
    }
}

// ---- the bring-up ----
bool attachIrqs() {
    if (!armcpu_spi_attach) {fail(StDoorbells, -78); return false;}
    int rc = 0;
    for (unsigned tries = 0;; ++tries) {
        rc = armcpu_spi_attach(32 + kSpiIpcc, false, ipccIrq, nullptr, nullptr, nullptr);
        if (rc != kIOReturnNotReady || tries == 240) break;
        IOSleep(250);
    }
    if (rc) {fail(StDoorbells, rc); return false;}
    const uint32_t enable[3] = {qcom_ipcc_id(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_SMP2P),
                                qcom_ipcc_id(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_GLINK_QMP),
                                qcom_ipcc_id(QCOM_IPCC_CLIENT_AOP, QCOM_IPCC_SIGNAL_GLINK_QMP)};
    for (uint32_t id : enable) wr(gIpcc, QCOM_IPCC_RECV_ENABLE, id);
    return true;
}

// The firmware: "modem:adsp" (the tablet's NON-HLOS partition, in place) or, with gts8-adsp-fw=PATH, a joined adsp.mbn on a mounted
// volume. The UFS driver may not be up yet: a few tries with growing pauses (about two minutes in all).
int openFirmware(Image &adsp, const char *path) {
    static const uint32_t pauses[] = {1, 2, 4, 8, 16, 30, 30, 30};
    int rc = 0;
    for (unsigned i = 0;; ++i) {
        rc = openImage(adsp, path);
        if (!rc || (rc != ENOENT && rc != ENXIO && rc != EIO)) return rc;
        if (i == sizeof pauses / sizeof pauses[0]) return rc;
        IOSleep(pauses[i] * 1000);
    }
}

void shutdownDsp() {scm(QCOM_SCM_PAS_SHUTDOWN, qcom_scm_args(1, 0, 0, 0), kPasAdsp, 0, 0);}

bool start() {
    char path[80] = "modem:adsp";
    PE_parse_boot_argn("gts8-adsp-fw", path, sizeof path);
    Image &adsp = gAdspImage;
    int rc = openFirmware(adsp, path);
    if (rc) {note("fw: ", path); fail(StFirmware, rc); return false;}
    gts8_adsp_stats[7] = (int32_t)(adsp.size >> 10);
    LOG("firmware %s: %llu KiB, %u segments, hash %d, %s, span %llx (carve-out %llx)", path, (unsigned long long)(adsp.size >> 10),
        adsp.mdt.count, adsp.mdt.hash, adsp.mdt.relocatable ? "relocatable" : "fixed", (unsigned long long)qcom_mdt_span(&adsp.mdt),
        (unsigned long long)kAdspSize);
    if (qcom_mdt_span(&adsp.mdt) > kAdspSize) {fail(StFirmware, -27); release(adsp); return false;}
    stage(StFirmware);
    if (gts8_adsp_stats[3] > 0) {fail(StFirmware, -114); release(adsp); return false;}  // running already: left alone

    // Our SMP2P item, before the DSP starts (it looks for it at boot).
    gts8_audio_announce("TCSR mutex 3 (0x1f43000) and an SMEM allocation (SMP2P item 429)");
    if ((rc = allocItem(kItemOut, QCOM_SMP2P_ITEM_BYTES))) {fail(StSmp2p, rc); release(adsp); return false;}
    qcom_smp2p_init_out(&gP2p, reinterpret_cast<volatile uint32_t *>(item(kItemOut, nullptr)), 0, kRemotePid);
    gStopEntry = qcom_smp2p_add_entry(&gP2p, "master-kernel");
    stage(StSmp2p);
    gts8_audio_announce("IPCC 0xed18000 (doorbells, SPI 229)");
    if (!mapWindow(gIpcc, kIpcc, 0x1000)) {fail(StDoorbells, -12); release(adsp); return false;}
    if (!attachIrqs()) {release(adsp); return false;}
    kickSmp2p();
    stage(StDoorbells);

    gts8_audio_announce("AOSS QMP 0xc300000 (load_state adsp on)");
    if (!mapWindow(gAoss, kAoss, 0x1000)) {fail(StLoadState, -12); release(adsp); return false;}
    qcom_qmp_init(&gQmp, reinterpret_cast<volatile uint32_t *>(gAoss.va), 0x400, kickAop, nullptr);
    for (int phase = 0; phase < 4 && qcom_qmp_step(&gQmp) > 0 && gQmp.state != QcomQmpOpen; ++phase)
        waitUntil(1000, [] {return qcom_qmp_step(&gQmp) == QcomQmpOpen || gQmp.state < 0;});
    gts8_adsp_stats[5] = (gts8_adsp_stats[5] & ~0xff) | (gQmp.state & 0xff);
    LOG("qmp: state %d", gQmp.state);
    if (gQmp.state != QcomQmpOpen) {fail(StLoadState, gQmp.state); release(adsp); return false;}
    qcom_qmp_send(&gQmp, "{class: image, res: load_state, name: adsp, val: on}");
    if (!waitUntil(1000, [] {return qcom_qmp_step(&gQmp) == QcomQmpOpen;})) {
        qcom_qmp_abandon(&gQmp);
        fail(StLoadState, -60); release(adsp); return false;
    }
    stage(StLoadState);

    // A copy of the command database, held only while the levels are looked up.
    gts8_audio_announce("RSC DRV 2 active TCS 0 (lcx/lmx proxy votes)");
    struct CmdDbCopy {uint8_t *bytes = static_cast<uint8_t *>(IOMallocData(kCmdDbSize)); ~CmdDbCopy() {if (bytes) IOFreeData(bytes, kCmdDbSize);}} copy;
    uint8_t *const db = copy.bytes;
    uint32_t lcx = 0, lmx = 0;
    Window dbw = {};
    bool dbOk = db && mapWindow(dbw, kCmdDb, kCmdDbSize);
    if (dbOk) {for (uint64_t i = 0; i < kCmdDbSize; i += 4) {const uint32_t w = rd(dbw, i); memcpy(db + i, &w, 4);} unmap(dbw);}
    if (!dbOk || !mapWindow(gRsc, kRscDrv, 0x10000) || qcom_cmd_db_find(db, kCmdDbSize, "lcx.lvl", &gLcx) ||
        qcom_cmd_db_find(db, kCmdDbSize, "lmx.lvl", &gLmx) || qcom_rpmh_level_index(&gLcx, kRailLevel, &lcx) ||
        qcom_rpmh_level_index(&gLmx, kRailLevel, &lmx)) {
        fail(StRails, -2); release(adsp); return false;
    }
    gLayout = qcom_rsc_layout(rd(gRsc, 0));
    gts8_adsp_stats[6] = (int32_t)rd(gRsc, 0);
    if ((rc = vote(lcx, lmx))) {fail(StRails, rc); release(adsp); return false;}
    stage(StRails);

    gts8_audio_announce("the ADSP carve-out 0x84500000 (+0x3b00000, writes) and PAS init_image/mem_setup");
    if ((rc = authenticateHeader(adsp, kPasAdsp, kAdspBase)) || (rc = loadSegments(adsp, kAdspBase, kAdspSize))) {
        fail(StLoaded, rc); shutdownDsp(); vote(0, 0); release(adsp); return false;
    }
    stage(StLoaded);
    gts8_audio_announce("the ADSP start (PAS auth_and_reset)");
    const uint64_t began = mach_absolute_time();
    if (!scmOk(scm(QCOM_SCM_PAS_AUTH_AND_RESET, qcom_scm_args(1, 0, 0, 0), kPasAdsp, 0, 0))) {
        fail(StStarted, -3); shutdownDsp(); vote(0, 0); release(adsp); return false;
    }
    stage(StStarted);
    const bool ready = waitUntil(5000, [] {return (gSlave & (kReady | kFatal)) != 0;});
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
    gts8_adsp_stats[8] = (int32_t)(ns / 1000000);
    release(adsp);  // the metadata may go once the image is authenticated
    LOG("start: %s after %d ms, slave-kernel %x, IPCC interrupts %d", ready ? "answered" : "no answer", gts8_adsp_stats[8], gSlave,
        gts8_adsp_stats[2]);
    if (!ready || (gSlave & kFatal)) {
        readCrashReason();
        fail(StReady, ready ? -5 : -60);
        shutdownDsp();
        if (!gHandedOver) vote(0, 0);
        return false;
    }
    stage(StReady);
    return true;
}

bool startGlink() {
    int rc = allocItem(kItemGlinkDesc, 32);
    if (!rc) rc = allocItem(kItemGlinkTx, kGlinkFifo);
    uint32_t size = 0;
    volatile uint8_t *desc = item(kItemGlinkDesc, nullptr), *txf = item(kItemGlinkTx, &size);
    if (rc || !desc || !txf) {fail(StGlink, rc ? rc : -2); return false;}
    volatile uint32_t *d = reinterpret_cast<volatile uint32_t *>(desc);
    // Descriptor words: our FIFO's tail and head, then the DSP's FIFO's tail and head.
    const QcomGlinkFifo tx = {&d[1], &d[0], txf, size}, rx = {&d[3], &d[2], nullptr, 0};
    qcom_glink_init(&gGlink, tx, rx, kickGlink, nullptr);
    gGlinkStarted = true;
    LOG("glink: FIFO %u bytes, version sent", size);
    applyClients();
    serviceGlink();
    return true;
}

void adspThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "gts8-adsp");
    if (!mapWindow(gSmemW, kSmem, kSmemSize) || !mapWindow(gMutex, kMutex, 0x1000)) {fail(StMapped, -12); return;}
    gSmem = {gSmemW.va, (uint32_t)kSmemSize};
    stage(StMapped);
    survey();
    stage(StSurveyed);
    if (!start() || !startGlink()) return;
    // From here on the thread only answers doorbells and client sends. A summary line every 60 s for the first 10 minutes.
    uint64_t last = mach_absolute_time(), period;
    nanoseconds_to_absolutetime(60ull * 1000000000ull, &period);
    unsigned reports = 0;
    for (;;) {
        bool pending = false;
        for (unsigned i = 0; i < gClientCount; ++i) pending |= gClients[i].count != 0;
        service(waitEvents(pending ? 1000 : 10000) | (pending ? kEvSend : 0));
        if (gSlave & kFatal) {   // crashed while running: hold it in reset and stop; no restart
            fail(StChannel, -5);
            gGlinkStarted = false;
            shutdownDsp();
            if (!gHandedOver) vote(0, 0);
            return;
        }
        if (reports < 10 && mach_absolute_time() - last > period) {
            last = mach_absolute_time();
            ++reports;
            LOG("status: stage %d slave-kernel %x ipcc %d glink in %d out %d link %x unknown opens %d", gts8_adsp_stats[0], gSlave,
                gts8_adsp_stats[2], gts8_adsp_stats[9], gts8_adsp_stats[10], gts8_adsp_stats[11], gts8_adsp_stats[12]);
        }
    }
}
}  // namespace

extern "C" Gts8AdspChannel *gts8_adsp_channel(const char *name, uint32_t intent_size, uint32_t intent_count, int initiator,
                                              const Gts8AdspClient *client, void *context) {
    if (!gClientLock || !name || !client || !intent_size || !intent_count || intent_count > QCOM_GLINK_MAX_LOCAL_INTENTS) return nullptr;
    uint8_t *storage = static_cast<uint8_t *>(IOMallocData((vm_size_t)intent_size * intent_count));
    Message *queue = static_cast<Message *>(IOMallocData(sizeof(Message) * kQueue));
    IOLockLock(gClientLock);
    Gts8AdspChannel *c = gClientCount < kClients && storage && queue ? &gClients[gClientCount] : nullptr;
    if (c) {
        bzero(c, sizeof *c);
        strlcpy(c->name, name, sizeof c->name);
        c->intent_size = intent_size; c->intent_count = intent_count; c->initiator = initiator;
        c->client = *client; c->context = context; c->storage = storage; c->queue = queue;
        __atomic_store_n(&gClientCount, gClientCount + 1, __ATOMIC_RELEASE);
    }
    IOLockUnlock(gClientLock);
    if (!c) {
        if (storage) IOFreeData(storage, (vm_size_t)intent_size * intent_count);
        if (queue) IOFreeData(queue, sizeof(Message) * kQueue);
        return nullptr;
    }
    wake(kEvSend);
    return c;
}

extern "C" int gts8_adsp_send(Gts8AdspChannel *c, const void *data, uint32_t length) {
    if (!c || !data || !length) return -2;
    if (length > GTS8_ADSP_MAX_MESSAGE) return -1;
    IOLockLock(gClientLock);
    if (c->count == kQueue) {IOLockUnlock(gClientLock); return -1;}
    Message &m = c->queue[(c->head + c->count) % kQueue];
    memcpy(m.data, data, length);
    m.length = length;
    c->count++;
    IOLockUnlock(gClientLock);
    wake(kEvSend);
    return 0;
}

extern "C" int gts8_adsp_alive(void) {return gts8_adsp_stats[0] < 0 ? -1 : gts8_adsp_stats[0] >= StReady ? 1 : 0;}

// Gts8Audio.cpp's thread calls this with gts8-aud bit 16, after its own probes.
extern "C" void gts8_adsp_start(void) {
    static bool started;
    if (started) return;
    started = true;
    gClientLock = IOLockAlloc();
    thread_t thread = nullptr;
    if (!gClientLock || kernel_thread_start(adspThread, nullptr, &thread) != KERN_SUCCESS) {fail(StMapped, -7); return;}
    thread_deallocate(thread);
}
