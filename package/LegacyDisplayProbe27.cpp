// SPDX-License-Identifier: BSD-2-Clause-Patent
// Bounded offline original lifecycle instrument; no desktop claim.
// gts8wifi macOS 27.3 (26C5035r): UniXNU-sheng's package/LegacyDisplayProbe.cpp (the macOS/iPadOS 27 board half of the GOP Legacy
// display) with the sheng board drivers removed. The display is the UEFI GOP framebuffer (1600 x 2560 portrait), CPU copies only;
// built by scripts/build-gop-legacy-display-27.py. The iPadOS 17 build keeps package/LegacyDisplayProbe.cpp.
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSerialize.h>
#include <libkern/c++/OSData.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <sys/proc.h>
#include <pexpert/pexpert.h>
#include <mach/kmod.h>
#include <machine/machine_routines.h>
extern "C" kmod_info_t g_kernel_kmod_info;
extern "C" void native_legacy_display_static_init(void) __asm__("__GLOBAL__sub_I_NativeLegacyDisplay.cpp");
extern "C" IOService *native_legacy_display_allocate(void);
extern "C" void native_gop_presenter_static_init(void) __asm__("__GLOBAL__sub_I_NativeGOPPresenter.cpp");
extern "C" IOService *native_gop_presenter_create(void);
static IOService *pendingLegacyDisplay;
static IOService *activeGOPPresenter,*activeGOPNub;
// GPU hand-off presenter (fb-gpu=1, phase 4): lives beside the display driver, which offers it frames instead of copying them.
static IOService *gpuHandoffPresenter;
extern "C" bool native_gop_gpu_offer(IOService *,void *display,IOMemoryDescriptor *,uint64_t stride,uint32_t width,uint32_t height,uint32_t format);
extern "C" void native_gop_presenter_set_source(IOService *presenter,IOService *nub);
volatile uint32_t native_legacy_gpu_fallbacks,native_legacy_gpu_last_status;
static IOService *activeLegacyDisplay;
// Keep one diagnostic mapping alive until reboot, even after backend stop.
// The pulse is permanently closed before any system-frame copy.
static IOMemoryMap *diagnosticAnchorMapping;
extern "C" int boot_progress_pulse_anchor(uintptr_t,uint64_t,unsigned,unsigned,unsigned) __attribute__((weak_import));
static IORegistryEntry *unitScaleChosen;
static bool unitScaleAdded,unitRotationAdded;
static void finishUnitScalePolicy(bool keep) {
    if(unitScaleChosen && !keep) {
        if(unitScaleAdded)unitScaleChosen->removeProperty("display-scale");
        if(unitRotationAdded)unitScaleChosen->removeProperty("display-rotation");
    }
    OSSafeReleaseNULL(unitScaleChosen);unitScaleAdded=false;unitRotationAdded=false;
}
static bool publishOrMatchWord(IORegistryEntry *entry,const char *key,uint32_t value,bool &added) {
    OSObject *previous=entry->getProperty(key);
    if(previous) {
        OSData *data=OSDynamicCast(OSData,previous);uint32_t word=0;
        if(!data || data->getLength()!=sizeof(word))return false;
        memcpy(&word,data->getBytesNoCopy(),sizeof(word));return word==value;
    }
    OSData *data=OSData::withBytes(&value,sizeof(value));
    bool result=data && entry->setProperty(key,data);OSSafeReleaseNULL(data);added=result;return result;
}
extern "C" {
volatile uint32_t native_legacy_stage;
volatile int native_legacy_meta_status=-1;
volatile uint32_t native_legacy_init_result,native_legacy_start_result,native_legacy_probe_match;
volatile uint32_t native_legacy_parent_match,native_legacy_object_size,native_legacy_released;
volatile uint64_t native_legacy_object,native_legacy_nub,native_legacy_workloop;
volatile uint32_t native_legacy_guard_slot;
volatile uint64_t native_legacy_guard_object,native_legacy_guard_caller;
volatile int native_legacy_surface_status=-1;
volatile uint32_t native_legacy_surface_found;
volatile uint64_t native_legacy_video_base,native_legacy_video_bytes;
volatile uint64_t native_legacy_gop_map,native_legacy_gop_virtual,native_legacy_gop_physical,native_legacy_gop_bytes;
volatile uint32_t native_legacy_gop_width,native_legacy_gop_height;
volatile uint32_t native_legacy_registration_calls,native_legacy_properties_length;
volatile uint32_t native_legacy_dt_attached;
volatile int native_legacy_unit_scale_status=-1;
volatile uint32_t native_legacy_unit_scale_calls,native_legacy_chosen_scale,native_legacy_chosen_rotation;
volatile uint32_t native_legacy_pm_stage,native_legacy_pm_calls,native_legacy_pm_callbacks,native_legacy_pm_ordinal;
volatile int native_legacy_pm_status=-1;
volatile uint32_t native_legacy_swap_validation_calls,native_legacy_swap_validation_result,native_legacy_swap_validation_reason;
volatile uint64_t native_legacy_swap_request,native_legacy_swap_surface;
volatile uint32_t native_legacy_transfer_calls;
extern "C" volatile uint32_t native_gpu_dcvs[15] __attribute__((weak_import));   // Gts8GpuProbe.cpp: [1] the level voted per GPU job
static uint32_t gGpuBusyLevel;   // the thermal governor's dynamic GPU clock (gpu-pin, gpu-dyn)
volatile int native_legacy_transfer_status=-1;
volatile uint64_t native_legacy_transfer_bytes,native_legacy_transfer_request;
volatile uint32_t native_legacy_retirement_calls,native_legacy_retired_generation,native_legacy_presented_generation,native_legacy_retired_frames;
volatile uint64_t native_legacy_retired_current,native_legacy_retired_pending;
char native_legacy_properties[4096];
volatile uint32_t native_legacy_client_calls,native_legacy_client_type;
volatile int native_legacy_client_pid,native_legacy_client_status=-1;
volatile uint64_t native_legacy_client_task,native_legacy_client_object;
char native_legacy_client_class[64];
extern kern_return_t OSKextLoadKextWithIdentifier(const char *);
extern int boot_progress_prepare_scanout(void) __attribute__((weak_import));
extern void boot_progress_cancel_scanout(void) __attribute__((weak_import));
extern void boot_progress_stage(const char *) __attribute__((weak_import));
volatile uint32_t native_legacy_prepare_calls,native_legacy_prepare_reason,native_legacy_prepare_attempts;
volatile uint32_t native_legacy_prepare_failures,native_legacy_prepare_retried,native_legacy_prepare_max_attempts;
volatile uint64_t native_legacy_prepare_wait_us;
static uint64_t probeNowUs(void) {uint64_t ns;absolutetime_to_nanoseconds(mach_absolute_time(),&ns);return ns/1000;}
bool native_legacy_prepare_scanout(void) {
    native_legacy_prepare_calls=native_legacy_prepare_calls+1;native_legacy_prepare_reason=0;native_legacy_prepare_attempts=0;
    if (!boot_progress_prepare_scanout) return true;
    if (ml_at_interrupt_context()) {native_legacy_prepare_reason=1;return false;}
    if (!ml_get_interrupts_enabled()) {native_legacy_prepare_reason=2;return false;}
    // Yield to any in-flight diagnostic writer; never spin on a preempted
    // holder or claim a frame that the console can still overwrite.
    const uint64_t began=probeNowUs();
    for (unsigned attempt=0;attempt<100;++attempt) {
        native_legacy_prepare_attempts=attempt+1;
        if (boot_progress_prepare_scanout()) {
            if(attempt) {
                native_legacy_prepare_retried=native_legacy_prepare_retried+1;native_legacy_prepare_wait_us=native_legacy_prepare_wait_us+(probeNowUs()-began);
                if(attempt+1>native_legacy_prepare_max_attempts)native_legacy_prepare_max_attempts=attempt+1;
            }
            return true;
        }
        IOSleep(1);
    }
    native_legacy_prepare_failures=native_legacy_prepare_failures+1;native_legacy_prepare_wait_us=native_legacy_prepare_wait_us+(probeNowUs()-began);
    native_legacy_prepare_reason=3;
    if(boot_progress_cancel_scanout)boot_progress_cancel_scanout();
    return false;
}
// Every exit of the display probes passes here. A probe that did not publish the display (stage 10) says where it stopped, once
// per exit: without the display the OS finds no framebuffer, and the stage is otherwise visible only in memory.
__attribute__((noinline)) void native_legacy_display_checkpoint(void) {
    __asm__ volatile("" ::: "memory");
    if(native_legacy_stage==10)return;
    IOLog("NativeLegacyDisplay: not published: stage %u meta %d init %u surface %d/%u probe %u start %u dt %u scale %d\n",
          native_legacy_stage,native_legacy_meta_status,native_legacy_init_result,native_legacy_surface_status,
          native_legacy_surface_found,native_legacy_probe_match,native_legacy_start_result,native_legacy_dt_attached,
          native_legacy_unit_scale_status);
}
__attribute__((noinline)) void native_legacy_gop_mapping_checkpoint(void) {__asm__ volatile("" ::: "memory");}
__attribute__((noinline)) void native_legacy_client_checkpoint(void) {__asm__ volatile("" ::: "memory");}
void native_legacy_pm_observed(unsigned stage,IOReturn status,unsigned long ordinal) {
    native_legacy_pm_stage=stage;native_legacy_pm_status=status;native_legacy_pm_ordinal=(uint32_t)ordinal;
    native_legacy_pm_calls=native_legacy_pm_calls+1;
    if(stage==3)native_legacy_pm_callbacks=native_legacy_pm_callbacks+1;
}
__attribute__((noinline)) void native_legacy_swap_validation_checkpoint(bool,unsigned,const void *,const void *) {__asm__ volatile("" ::: "memory");}
// Last rejected swap request, copied from the original request layout the validator reads (offsets
// qualified in NativeLegacyDisplay::validateSwap). Observation only; nothing here changes the verdict.
volatile uint32_t native_legacy_swap_accepted_count,native_legacy_swap_rejected_count,native_legacy_rej_reason;
volatile uint64_t native_legacy_rej_surfaces[4];
volatile uint32_t native_legacy_rej_state[3],native_legacy_rej_options[3],native_legacy_rej_size[2],native_legacy_rej_rects[2][4];
char native_legacy_rej_class[32];
volatile uint64_t native_legacy_rej_surface[7];   // width, height, format, planes, stride, allocation, descriptor bytes of the last rejected surface
void native_legacy_surface_rejected(uint64_t width,uint64_t height,uint32_t format,uint32_t planes,uint64_t stride,uint64_t allocation,uint64_t bytes) {
    native_legacy_rej_surface[0]=width;native_legacy_rej_surface[1]=height;native_legacy_rej_surface[2]=format;native_legacy_rej_surface[3]=planes;
    native_legacy_rej_surface[4]=stride;native_legacy_rej_surface[5]=allocation;native_legacy_rej_surface[6]=bytes;
}
// The display's request layout (rectangles, masks, options, dimensions, surfaces); the iPadOS 17 one when the display has none.
extern "C" const unsigned native_legacy_request_layout[6] __attribute__((weak_import));
static void recordRejectedSwap(unsigned reason,const void *request,const void *surface) {
    const unsigned char *bytes=reinterpret_cast<const unsigned char *>(request);
    if(!bytes)return;
    static const unsigned ios17[6]={17,81,792,804,816,2624};
    const unsigned *layout=&native_legacy_request_layout?native_legacy_request_layout:ios17;
    native_legacy_rej_reason=reason;
    uint64_t surfaces[4]={};memcpy(surfaces,bytes+layout[5],sizeof(surfaces));
    for(unsigned i=0;i<4;++i)native_legacy_rej_surfaces[i]=surfaces[i];
    for(unsigned i=0;i<3;++i){uint32_t a=0,b=0;memcpy(&a,bytes+layout[2]+4*i,4);memcpy(&b,bytes+layout[3]+4*i,4);
        native_legacy_rej_state[i]=a;native_legacy_rej_options[i]=b;}
    uint32_t w=0,h=0;memcpy(&w,bytes+layout[4],4);memcpy(&h,bytes+layout[4]+4,4);native_legacy_rej_size[0]=w;native_legacy_rej_size[1]=h;
    const unsigned rectOffsets[2]={layout[0],layout[1]};
    for(unsigned r=0;r<2;++r){uint32_t rect[4]={};memcpy(rect,bytes+rectOffsets[r],sizeof(rect));
        for(unsigned i=0;i<4;++i)native_legacy_rej_rects[r][i]=rect[i];}
    char name[32]={};
    if(surface){const OSObject *object=reinterpret_cast<const OSObject *>(surface);
        const OSMetaClass *meta=object->getMetaClass();const char *cls=meta?meta->getClassName():nullptr;
        if(cls)strlcpy(name,cls,sizeof(name));}
    memcpy(native_legacy_rej_class,name,sizeof(name));
}
// Content statistics of presented frames (copy = kind 0, blank fill = kind 1): the first 32 are kept, with the time
// in seconds since the first frame. A per-frame record shows the animation cadence and when the OS blanks the panel.
#define NATIVE_LEGACY_FRAMES 32
volatile uint32_t native_legacy_frame_count;
volatile uint32_t native_legacy_frame_kind[NATIVE_LEGACY_FRAMES];
volatile uint32_t native_legacy_frame_time[NATIVE_LEGACY_FRAMES];
volatile uint64_t native_legacy_frame_stats[NATIVE_LEGACY_FRAMES][5];
static uint64_t frameEpoch;
void native_legacy_frame_observed(unsigned kind,uint64_t count,uint64_t minx,uint64_t miny,uint64_t maxx,uint64_t maxy) {
    uint32_t n=native_legacy_frame_count;
    uint64_t now,frequency;
    __asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(now));__asm__ volatile("mrs %0, cntfrq_el0":"=r"(frequency));
    if(!frameEpoch)frameEpoch=now;
    if(n<NATIVE_LEGACY_FRAMES) {
        native_legacy_frame_kind[n]=kind;
        native_legacy_frame_time[n]=frequency?(uint32_t)((now-frameEpoch)/frequency):0;
        native_legacy_frame_stats[n][0]=count;native_legacy_frame_stats[n][1]=minx;native_legacy_frame_stats[n][2]=miny;
        native_legacy_frame_stats[n][3]=maxx;native_legacy_frame_stats[n][4]=maxy;
    }
    native_legacy_frame_count=n+1;
    if(n<NATIVE_LEGACY_FRAMES)
        printf("gts8-fb: frame %u kind %u: %llu lit pixels in (%llu,%llu)-(%llu,%llu)\n",n,kind,count,minx,miny,maxx,maxy);
}
volatile uint32_t native_legacy_frame_colors[8][4];
volatile uint64_t native_legacy_frame_color_counts[8][4],native_legacy_frame_color_other[8];
// Called right after the matching native_legacy_frame_observed(); fills slot count-1 (or the blank slot).
void native_legacy_frame_colors_observed(const uint32_t *colors,const uint64_t *counts,uint64_t other) {
    uint32_t n=native_legacy_frame_count;
    if(!n || n>8)return;   // dominant colours are kept for the first eight frames only
    n-=1;
    for(unsigned i=0;i<4;++i){native_legacy_frame_colors[n][i]=colors[i];native_legacy_frame_color_counts[n][i]=counts[i];}
    native_legacy_frame_color_other[n]=other;
}
// The life of every accepted swap, from the kernel's side: validated (the client submitted it), offered to the GPU copy (or started on the CPU),
// and retired. Times are microseconds since boot; the last 64 are kept.
struct SwapEvent {uint64_t submitted,offered,done;uint32_t number;};
static SwapEvent swapEvents[64];static uint32_t swapEventCount;
extern "C" void native_legacy_swap_stage(unsigned stage) {
    const uint64_t now=probeNowUs();
    uint32_t total=swapEventCount;
    if(stage==0) {
        SwapEvent &e=swapEvents[total%64];e={now,0,0,total+1};swapEventCount=total+1;return;
    }
    uint32_t first=total>64?total-64:0;
    for(uint32_t i=first;i<total;++i) {
        SwapEvent &e=swapEvents[i%64];
        if(stage==1 && !e.offered && !e.done){e.offered=now;return;}
        if(stage==2 && !e.done){e.done=now;if(!e.offered)e.offered=now;return;}
    }
}
extern "C" unsigned native_legacy_swap_timeline(char *out,unsigned cap) {
    unsigned at=0;out[0]=0;
    uint32_t total=swapEventCount,first=total>40?total-40:0;
    for(uint32_t i=first;i<total && at+90<cap;++i) {
        const SwapEvent &e=swapEvents[i%64];
        uint64_t previous=i>first?swapEvents[(i-1)%64].submitted:e.submitted;
        at+=snprintf(out+at,cap-at,"W%u t=%llu.%03llus +%llums offer=%lldms done=%lldms\n",e.number,(unsigned long long)(e.submitted/1000000),
            (unsigned long long)((e.submitted/1000)%1000),(unsigned long long)((e.submitted-previous)/1000),
            e.offered?(long long)((e.offered-e.submitted)/1000):-1LL,e.done?(long long)((e.done-e.submitted)/1000):-1LL);
    }
    return at;
}
// The display refresh tick (NativeLegacyDisplay, vsync): vsync messages sent, arms, idle stops, late ticks, starts, refresh
// properties reported at that rate, and the rate.
static volatile uint64_t vsyncEvents[6];
static volatile unsigned vsyncHz;
// Each tick event while the diagnostic export holds a ring (BootDiagExport.c kernel.vsync.bin): (mach time << 3) | event, events as above
// (0 armed, 1 sent, 2 idle stop, 3 late, 4 started, 5 refresh reported). native_legacy_vsync_count counts every one.
extern "C" {uint64_t *native_legacy_vsync_ring;volatile uint32_t native_legacy_vsync_count;}
void native_legacy_vsync_observed(unsigned event,unsigned hz) {
    if(event<6)vsyncEvents[event]=vsyncEvents[event]+1;
    vsyncHz=hz;
    if(uint64_t *ring=native_legacy_vsync_ring) {
        const uint32_t n=__atomic_fetch_add(&native_legacy_vsync_count,1u,__ATOMIC_RELAXED);
        ring[n&65535]=(mach_absolute_time()<<3)|(event&7);
    }
}
// What the compositor presents and where each frame goes (NativeLegacyDisplay.cpp native_legacy_formats).
extern "C" volatile uint32_t native_legacy_formats[10] __attribute__((weak_import));
// The scanout report: the prepare counters, the refresh tick (sent stays 0 while no client asks for vsync messages: the macOS render server
// paces itself with its own display timer at the published refresh interval), then the formats: swaps accepted as BGRA/compressed BGRA/half
// float, refused for their format with the last such format, and the frames' paths: fetched by the display pipes, copied by the GPU client
// (8-bit/half float), converted by the CPU (8-bit/half float).
extern "C" unsigned native_legacy_prepare_report(char *out,unsigned cap) {
    unsigned at=(unsigned)snprintf(out,cap,"prepare calls=%u failures=%u retried=%u max_attempts=%u waited_ms=%llu vsync hz=%u sent=%llu arms=%llu idle=%llu late=%llu start=%llu refresh=%llu",
        native_legacy_prepare_calls,native_legacy_prepare_failures,native_legacy_prepare_retried,native_legacy_prepare_max_attempts,
        (unsigned long long)(native_legacy_prepare_wait_us/1000),vsyncHz,(unsigned long long)vsyncEvents[1],(unsigned long long)vsyncEvents[0],
        (unsigned long long)vsyncEvents[2],(unsigned long long)vsyncEvents[3],(unsigned long long)vsyncEvents[4],(unsigned long long)vsyncEvents[5]);
    if(&native_legacy_formats && at<cap) {
        const volatile uint32_t *f=native_legacy_formats;
        at+=(unsigned)snprintf(out+at,cap-at," fmt %u/%u/%u no %u:%08x direct %u gpu %u/%u cpu %u/%u",f[0],f[1],f[2],f[3],f[4],f[5],f[6],f[7],f[8],f[9]);
    }
    return at;
}
void native_legacy_swap_validation_observed(bool accepted,unsigned reason,const void *request,const void *surface) {
    if(accepted)native_legacy_swap_stage(0);
    if(accepted)native_legacy_swap_accepted_count=native_legacy_swap_accepted_count+1;
    else {native_legacy_swap_rejected_count=native_legacy_swap_rejected_count+1;recordRejectedSwap(reason,request,surface);}
    native_legacy_swap_validation_calls=native_legacy_swap_validation_calls+1;
    native_legacy_swap_validation_result=accepted;native_legacy_swap_validation_reason=reason;
    native_legacy_swap_request=(uintptr_t)request;native_legacy_swap_surface=(uintptr_t)surface;
    native_legacy_swap_validation_checkpoint(accepted,reason,request,surface);
}
// Time of the pixel copy into the scanout buffer (counter ticks): swaps completed, last/maximum/sum, for the banner.
volatile uint64_t native_legacy_copy_n,native_legacy_copy_last,native_legacy_copy_max,native_legacy_copy_sum,native_legacy_copy_bytes_last,native_legacy_copy_bytes_sum;
void native_legacy_copy_timing_observed(uint64_t ticks,uint64_t bytes) {
    native_legacy_copy_bytes_last=bytes;native_legacy_copy_bytes_sum=native_legacy_copy_bytes_sum+bytes;
    native_legacy_copy_n=native_legacy_copy_n+1;native_legacy_copy_last=ticks;native_legacy_copy_sum=native_legacy_copy_sum+ticks;
    if(ticks>native_legacy_copy_max)native_legacy_copy_max=ticks;
    if(native_legacy_copy_n<=32) {
        uint64_t frequency;__asm__ volatile("mrs %0, cntfrq_el0":"=r"(frequency));
        printf("gts8-fb: copy %u: %llu bytes in %llu us\n",(unsigned)native_legacy_copy_n,bytes,frequency?ticks*1000000/frequency:0);
    }
}
__attribute__((noinline)) void native_legacy_transfer_observed(IOReturn status,const void *request,uint64_t bytes) {
    native_legacy_transfer_calls=native_legacy_transfer_calls+1;
    if(status==kIOReturnSuccess)native_legacy_swap_stage(2);
    native_legacy_transfer_status=status;native_legacy_transfer_request=(uintptr_t)request;native_legacy_transfer_bytes=bytes;
    if(status!=kIOReturnSuccess && boot_progress_stage) {
        char message[120];snprintf(message,sizeof(message),"DISPLAY COPY FAILED status=%08x prepare=%u tries=%u",
          (unsigned)status,native_legacy_prepare_reason,native_legacy_prepare_attempts);
        boot_progress_stage(message);
    }
}
bool native_legacy_gpu_offer(void *display,IOMemoryDescriptor *memory,uint64_t stride,uint32_t width,uint32_t height,uint32_t format) {
    return gpuHandoffPresenter && native_gop_gpu_offer(gpuHandoffPresenter,display,memory,stride,width,height,format);
}
void native_legacy_gpu_fallback_observed(int status) {
    native_legacy_gpu_last_status=(uint32_t)status;native_legacy_gpu_fallbacks=native_legacy_gpu_fallbacks+1;
}
__attribute__((noinline)) void native_legacy_retirement_observed(IOService *display) {
    const unsigned char *bytes=reinterpret_cast<const unsigned char *>(display);
    uint64_t current=0,pending=0;uint32_t completed=0,presented=0,frames=0;
    memcpy(&current,bytes+5472,8);memcpy(&pending,bytes+5480,8);
    memcpy(&completed,bytes+5820,4);memcpy(&presented,bytes+5824,4);memcpy(&frames,bytes+252,4);
    native_legacy_retired_current=current;native_legacy_retired_pending=pending;
    native_legacy_retired_generation=completed;native_legacy_presented_generation=presented;native_legacy_retired_frames=frames;
    native_legacy_retirement_calls=native_legacy_retirement_calls+1;
}
// The display object's properties as they are now (the registration copy above predates setDisplayRefreshProperties and the rest): for the
// UFS log. Returns the bytes written (NUL-terminated).
extern "C" unsigned native_legacy_properties_now(char *out,unsigned cap) {
    if(!out || !cap)return 0;
    out[0]=0;
    IOService *display=reinterpret_cast<IOService *>(native_legacy_object);
    if(!display)return 0;
    OSSerialize *xml=OSSerialize::withCapacity(8192);
    unsigned size=0;
    if(xml && display->serializeProperties(xml)) {
        size=xml->getLength();if(size>=cap)size=cap-1;
        memcpy(out,xml->text(),size);out[size]=0;
    }
    OSSafeReleaseNULL(xml);
    return size;
}
void native_legacy_registration_observed(IOService *display) {
    native_legacy_registration_calls=native_legacy_registration_calls+1;
    OSSerialize *xml=OSSerialize::withCapacity(2048);
    if(xml && display->serializeProperties(xml)) {
        unsigned size=xml->getLength();if(size>=sizeof(native_legacy_properties))size=sizeof(native_legacy_properties)-1;
        memcpy(native_legacy_properties,xml->text(),size);native_legacy_properties[size]=0;native_legacy_properties_length=size;
    }
    OSSafeReleaseNULL(xml);
}
void native_legacy_client_enter(task_t task,uint32_t type) {
    native_legacy_client_calls=native_legacy_client_calls+1;native_legacy_client_task=(uintptr_t)task;
    native_legacy_client_type=type;native_legacy_client_pid=task?proc_pid((proc_t)get_bsdtask_info(task)):0;
}
// Every framebuffer user client seen (object, pid), with what it does: the original client's vtable is copied and two entries (externalMethod, slot 168,
// and registerNotificationPort(port,type,refCon), slot 175) are pointed at wrappers that count and forward to the original function. The original code
// is not touched; only this object's vptr names the copy. XNU's ARM64 vptr points at slot 0 (the original code dispatches with ldr x8,[vptr,#slot*8]).
enum {kSeenClients=8,kSelectors=96,kRegEvents=8,kVtableSlots=256};
struct ClientStat {
    uintptr_t object;int pid;uint32_t calls,fails;uint32_t selector_calls[kSelectors],selector_fails[kSelectors],selector_status[kSelectors];
    unsigned regs;struct {uint32_t type;uint64_t port;uint32_t ref,status;} reg[kRegEvents];
    uint64_t sel6_first[3],sel6_last[3];uint32_t sel6_distinct;uint64_t sel6_seen[8][3];uint32_t sel6_calls[8],sel6_fails[8],sel6_status[8];
    uint32_t seq_count;struct {uint32_t a,b,c,status,done,presented;} seq[24];
    uintptr_t original_external,original_register;
};
static ClientStat seenClients[kSeenClients];static unsigned seenClientCount;
typedef IOReturn (*ExternalFn)(IOUserClient *,uint32_t,IOExternalMethodArguments *,IOExternalMethodDispatch *,OSObject *,void *);
typedef IOReturn (*RegisterFn)(IOUserClient *,mach_port_t,UInt32,UInt32);
static ClientStat *statFor(IOUserClient *client) {
    for(unsigned i=0;i<seenClientCount;++i)if(seenClients[i].object==(uintptr_t)client)return &seenClients[i];
    return nullptr;
}
static IOReturn wrappedExternal(IOUserClient *client,uint32_t selector,IOExternalMethodArguments *args,IOExternalMethodDispatch *dispatch,OSObject *target,void *ref) {
    ClientStat *stat=statFor(client);
    IOReturn status=stat?reinterpret_cast<ExternalFn>(stat->original_external)(client,selector,args,dispatch,target,ref):kIOReturnNotAttached;
    if(stat) {
        if(selector==6 && args && args->scalarInput && args->scalarInputCount>=3) {
            const uint64_t *in=args->scalarInput;
            if(!stat->sel6_distinct && !stat->sel6_first[0] && !stat->sel6_first[1])memcpy(stat->sel6_first,in,sizeof stat->sel6_first);
            memcpy(stat->sel6_last,in,sizeof stat->sel6_last);
            int at=-1;
            for(unsigned k=0;k<stat->sel6_distinct && k<8;++k)if(!memcmp(stat->sel6_seen[k],in,24))at=(int)k;
            if(at<0 && stat->sel6_distinct<8){at=(int)stat->sel6_distinct++;memcpy(stat->sel6_seen[at],in,24);}
            if(stat->seq_count<24){
                auto &e=stat->seq[stat->seq_count++];e.a=(uint32_t)in[0];e.b=(uint32_t)in[1];e.c=(uint32_t)in[2];e.status=(uint32_t)status;
                const unsigned char *object=reinterpret_cast<const unsigned char *>(native_legacy_object);
                e.done=e.presented=0;if(object){memcpy(&e.done,object+5820,4);memcpy(&e.presented,object+5824,4);}
            }
            if(at>=0){++stat->sel6_calls[at];if(status)++stat->sel6_fails[at];stat->sel6_status[at]=(uint32_t)status;}
        }
        ++stat->calls;if(status)++stat->fails;
        if(selector<kSelectors){++stat->selector_calls[selector];if(status)++stat->selector_fails[selector];stat->selector_status[selector]=(uint32_t)status;}
    }
    return status;
}
static IOReturn wrappedRegister(IOUserClient *client,mach_port_t port,UInt32 type,UInt32 refCon) {
    ClientStat *stat=statFor(client);
    IOReturn status=stat?reinterpret_cast<RegisterFn>(stat->original_register)(client,port,type,refCon):kIOReturnNotAttached;
    if(stat && stat->regs<kRegEvents){auto &e=stat->reg[stat->regs++];e.type=type;e.port=(uint64_t)(uintptr_t)port;e.ref=refCon;e.status=(uint32_t)status;}
    return status;
}
static void interpose(IOUserClient *client,int pid) {
#if __has_feature(ptrauth_calls)
    // The vtable pointer and its entries are signed: a copied vtable would not authenticate. Clients are not interposed.
    (void)client;(void)pid;return;
#endif
    if(seenClientCount>=kSeenClients)return;
    ClientStat &stat=seenClients[seenClientCount];
    memset(&stat,0,sizeof stat);
    uintptr_t *vtable=*reinterpret_cast<uintptr_t **>(client);
    uintptr_t *copy=static_cast<uintptr_t *>(IOMalloc(kVtableSlots*sizeof(uintptr_t)));
    if(!copy)return;
    memcpy(copy,vtable,kVtableSlots*sizeof(uintptr_t));
    stat.object=(uintptr_t)client;stat.pid=pid;stat.original_external=copy[168];stat.original_register=copy[175];
    copy[168]=(uintptr_t)&wrappedExternal;copy[175]=(uintptr_t)&wrappedRegister;
    ++seenClientCount;
    *reinterpret_cast<uintptr_t **>(client)=copy;
}
// The display object's state words the original wait selector tests (offsets 5832..5864, as dwords), for the log.
extern "C" unsigned native_legacy_state_words(char *out,unsigned cap) {
    out[0]=0;
    const unsigned char *object=reinterpret_cast<const unsigned char *>(native_legacy_object);
    if(!object)return 0;
    unsigned at=snprintf(out,cap,"d+5808:");
    for(unsigned o=5808;o<5872 && at+16<cap;o+=4){uint32_t v;memcpy(&v,object+o,4);at+=snprintf(out+at,cap-at," %x",v);}
    return at;
}
extern "C" unsigned native_legacy_clients_dump(char *out,unsigned cap) {
    unsigned at=0;out[0]=0;
    for(unsigned c=0;c<seenClientCount && at+120<cap;++c) {
        const ClientStat &s=seenClients[c];
        at+=snprintf(out+at,cap-at,"C%u pid=%d calls=%u fails=%u regs=%u",c,s.pid,s.calls,s.fails,s.regs);
        for(unsigned r=0;r<s.regs && r<kRegEvents && at+60<cap;++r)
            at+=snprintf(out+at,cap-at," reg(t%u,p%llx,r%x)=%x",s.reg[r].type,(unsigned long long)s.reg[r].port,s.reg[r].ref,s.reg[r].status);
        at+=snprintf(out+at,cap-at,"\n");
        for(unsigned k=0;k<s.sel6_distinct && k<8 && at+100<cap;++k)
            at+=snprintf(out+at,cap-at,"  sel6 args %llx %llx %llx: %u calls %u fails last %x\n",(unsigned long long)s.sel6_seen[k][0],(unsigned long long)s.sel6_seen[k][1],(unsigned long long)s.sel6_seen[k][2],s.sel6_calls[k],s.sel6_fails[k],s.sel6_status[k]);
        for(unsigned k=0;k<s.seq_count && at+90<cap;++k)
            at+=snprintf(out+at,cap-at,"  s6#%u %x %x %x -> %x [5820]=%x [5824]=%x\n",k,s.seq[k].a,s.seq[k].b,s.seq[k].c,s.seq[k].status,s.seq[k].done,s.seq[k].presented);
        unsigned n=0;
        for(unsigned sel=0;sel<kSelectors && at+40<cap;++sel) {
            if(!s.selector_calls[sel])continue;
            if(!n)at+=snprintf(out+at,cap-at,"  sel");
            at+=snprintf(out+at,cap-at," %u:%u/%u/%x",sel,s.selector_calls[sel],s.selector_fails[sel],s.selector_status[sel]);
            if(++n%6==0)at+=snprintf(out+at,cap-at,"\n  sel");
        }
        if(n)at+=snprintf(out+at,cap-at,"\n");
    }
    return at;
}
void native_legacy_client_observed(IOReturn status,IOUserClient *client) {
    if(client && !status)interpose(client,native_legacy_client_pid);
    native_legacy_client_status=status;native_legacy_client_object=(uintptr_t)client;
    if(client)strlcpy(native_legacy_client_class,client->getMetaClass()->getClassName(),sizeof(native_legacy_client_class));
    native_legacy_client_checkpoint();
}
__attribute__((noinline)) bool native_legacy_gop_mapping_observed(IOService *object,IOMemoryMap *mapping,uint32_t width,uint32_t height) {
    if((uintptr_t)object!=native_legacy_object)panic("NativeLegacyDisplay: wrong mapping owner");
    native_legacy_gop_map=(uintptr_t)mapping;native_legacy_gop_virtual=mapping->getVirtualAddress();
    native_legacy_gop_physical=mapping->getPhysicalAddress();native_legacy_gop_bytes=mapping->getLength();
    native_legacy_gop_width=width;native_legacy_gop_height=height;
    if(boot_progress_pulse_anchor && !diagnosticAnchorMapping) {
        PE_Video anchorVideo={};
        if(!PE_current_console(&anchorVideo) && anchorVideo.v_depth==32 &&
           anchorVideo.v_rowBytes<=65536 &&
           anchorVideo.v_width==width && anchorVideo.v_height==height &&
           anchorVideo.v_baseAddr==mapping->getPhysicalAddress() && !anchorVideo.v_rotate) {
            mapping->retain();
            if(boot_progress_pulse_anchor(mapping->getVirtualAddress(),mapping->getLength(),width,height,
                (unsigned)anchorVideo.v_rowBytes))diagnosticAnchorMapping=mapping;
            else mapping->release();
        }
    }
    native_legacy_gop_mapping_checkpoint();
    unsigned enabled=0;PE_parse_boot_argn("offline-legacy-unit-scale",&enabled,sizeof(enabled));
    if(!enabled)return true;
    native_legacy_unit_scale_calls=native_legacy_unit_scale_calls+1;native_legacy_unit_scale_status=1;
    unsigned phase=0;PE_parse_boot_argn("offline-legacy-phase",&phase,sizeof(phase));
    PE_Video video={};
    // The value is the UI scale: logical points = actual scanout pixels / scale (1..3). It changes
    // only the published display-scale; the scanout copy still moves one actual pixel per pixel.
    if(enabled<1 || enabled>3 || phase!=4 || unitScaleChosen || PE_current_console(&video) ||
       video.v_width!=width || video.v_height!=height || video.v_rotate ||
       mapping->getPhysicalAddress()!=video.v_baseAddr)return false;
    // Explicit offline UI policy: `enabled` actual GOP scanout pixels per logical
    // point in each direction (1 = native pixels). This is not physical pixel density,
    // panel timing, an Apple device identity or a synthesized mode list.
    unitScaleChosen=IORegistryEntry::fromPath("/chosen",gIODTPlane);
    if(!unitScaleChosen || !publishOrMatchWord(unitScaleChosen,"display-scale",enabled,unitScaleAdded) ||
       !publishOrMatchWord(unitScaleChosen,"display-rotation",video.v_rotate,unitRotationAdded)) {
        finishUnitScalePolicy(false);return false;
    }
    OSData *scale=OSDynamicCast(OSData,unitScaleChosen->getProperty("display-scale"));
    OSData *rotation=OSDynamicCast(OSData,unitScaleChosen->getProperty("display-rotation"));
    uint32_t actualScale=0,actualRotation=0;
    if(!scale || !rotation || scale->getLength()!=4 || rotation->getLength()!=4) {
        finishUnitScalePolicy(false);return false;
    }
    memcpy(&actualScale,scale->getBytesNoCopy(),4);memcpy(&actualRotation,rotation->getBytesNoCopy(),4);
    native_legacy_chosen_scale=actualScale;native_legacy_chosen_rotation=actualRotation;
    native_legacy_unit_scale_status=actualScale==enabled && actualRotation==video.v_rotate?0:2;
    if(native_legacy_unit_scale_status){finishUnitScalePolicy(false);return false;}
    return true;
}
__attribute__((noreturn,noinline)) void native_legacy_backend_guard(unsigned slot,void *object,void *caller) {
    native_legacy_guard_slot=slot;native_legacy_guard_object=(uintptr_t)object;native_legacy_guard_caller=(uintptr_t)caller;
    panic("NativeLegacyDisplay: leaf=%u caller=%llx stage=%u PM=%u swap=%u/%u copy=%08x bytes=%llu retire=%u handoff=%u/%u",
      slot,(uint64_t)(uintptr_t)caller,native_legacy_stage,native_legacy_pm_stage,
      native_legacy_swap_validation_result,native_legacy_swap_validation_reason,
      (unsigned)native_legacy_transfer_status,native_legacy_transfer_bytes,native_legacy_retirement_calls,
      native_legacy_prepare_reason,native_legacy_prepare_attempts);
}
void native_legacy_display_probe(void);
void native_legacy_display_probe(void) {
    // The registration path and optional original-userclient inspection both
    // reach this boot-thread entry. Run class constructors only once; a second
    // postModLoad would attempt to register the same metaclasses again.
    if(native_legacy_stage)return;
    native_legacy_stage=1;void *handle=OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if(!handle){native_legacy_display_checkpoint();return;}
    native_legacy_display_static_init();native_gop_presenter_static_init();native_legacy_meta_status=OSMetaClass::postModLoad(handle);
    if(native_legacy_meta_status){native_legacy_display_checkpoint();return;}
    PE_Video video={};native_legacy_stage=2;
    if(PE_current_console(&video) || !video.v_baseAddr || !video.v_width || !video.v_height || video.v_depth!=32
        || video.v_rotate || video.v_width>16384 || video.v_height>16384 || video.v_rowBytes<video.v_width*4
        || video.v_rowBytes>UINT64_MAX/video.v_height){native_legacy_display_checkpoint();return;}
    IOService *display=native_legacy_display_allocate();native_legacy_object=(uintptr_t)display;
    if(!display){native_legacy_display_checkpoint();return;}
    native_legacy_object_size=display->getMetaClass()->getClassSize();
    native_legacy_parent_match=(display->metaCast("IOMobileFramebufferLegacy") && display->metaCast("IOMobileFramebuffer") && display->metaCast("IOService"));
    native_legacy_stage=3;native_legacy_init_result=display->init();
    unsigned phase=1;PE_parse_boot_argn("offline-legacy-phase",&phase,sizeof(phase));
    if(native_legacy_init_result && (phase==2 || phase==3 || phase==4)) {
        // IOSurface matches the real IOBSD resource, published by bsd_autoconf.
        // Retain this actual object until that normal lifecycle boundary.
        pendingLegacyDisplay=display;return;
    }
    native_legacy_stage=7;display->release();native_legacy_released=1;native_legacy_stage=8;
    native_legacy_display_checkpoint();
}

// gts8wifi bring-up log (log=1): every 2 s the kernel message buffer (msgbuf=<bytes>, up to 1 MiB) goes to the 32 MiB diagnostic
// window at the end of userdata (ShengUfs native_ufs_log_*), block 0 a header ("GTS8LOG1", sequence, size, write index), then
// the ring from block 1. Read back from TWRP: the last 32 MiB of userdata.
extern "C" {
extern void *msgbufp;
extern int native_ufs_log_open(uint64_t *, uint64_t *, const char **) __attribute__((weak_import));
extern int native_ufs_log_write(uint64_t, uint32_t, const void *) __attribute__((weak_import));
extern int native_ufs_log_sync(void) __attribute__((weak_import));
volatile int gts8_log_state = -1;
volatile uint64_t gts8_log_sequence;
extern volatile unsigned int boot_log_state __attribute__((weak_import));
extern volatile unsigned int boot_log_rounds __attribute__((weak_import));
extern const char *volatile boot_log_open_refusal __attribute__((weak_import));
void gts8_log_start(void);
extern void gts8_sample_process(const char *) __attribute__((weak_import));
extern void gts8_gpu_text_dump(void) __attribute__((weak_import));
extern volatile unsigned native_touch_ready __attribute__((weak_import));
extern volatile uint32_t native_touch_seq __attribute__((weak_import));
extern volatile uint32_t native_touch_count __attribute__((weak_import));
extern volatile uint32_t native_touch_hid_reports __attribute__((weak_import));
extern volatile uint32_t native_touch_fail_step __attribute__((weak_import));
extern volatile int native_touch_xs[12] __attribute__((weak_import));
extern volatile int native_touch_ys[12] __attribute__((weak_import));
extern char native_touch_stage_name[32] __attribute__((weak_import));
extern volatile uint32_t native_hid_stage __attribute__((weak_import));
extern volatile uint32_t native_hid_touch_status __attribute__((weak_import));
extern volatile uint32_t gts8_usb_stats[61];   // Gts8UsbHost.cpp (gts8-usb=1)
void gts8_wifi_report(void) __attribute__((weak_import));   // Gts8WifiProbe.cpp (gts8-wifi=<n>)
void gts8_idle_report(void) __attribute__((weak_import));   // XNU gts8-idle-poll.patch (osfmk/arm64/cpu.c)
void gts8_thread_report(void) __attribute__((weak_import));   // XNU gts8-cpu-report.patch (osfmk/kern/thread.c)
extern uint64_t gts8_hot_tid[4] __attribute__((weak_import));      // XNU gts8-hot-sample.patch: the report's busy user threads
extern char gts8_hot_name[4][33] __attribute__((weak_import));
extern uint64_t gts8_sample_tid __attribute__((weak_import));
// ArmCpu.cpp: the boot core's GIC state read back after enabling (0 IGROUPR0, 1 ISENABLER0, 2 GICD_CTLR, 3 GICD_TYPER,
// 4 IGRPMODR0, 5 ICC_PMR, 6 ICC_IGRPEN1, 7 ICC_SRE), the IPI counters and the masked self-SGI probe.
extern volatile uint32_t armcpu_gic_boot[8] __attribute__((weak_import));
extern volatile uint64_t armcpu_ipi_sent __attribute__((weak_import));
extern volatile uint64_t armcpu_ipi_interrupts __attribute__((weak_import));
extern void armcpu_sgi_selfprobe(uint64_t *out) __attribute__((weak_import));
}
extern "C" int sync(proc_t, void *, int32_t *) __attribute__((weak_import));
extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
namespace {
// twrp-after=<seconds> / twrp-app=<process name>: restart into recovery (TWRP) that long after boot, or as soon as a process of
// that name is launched more than 180 s after boot (open the app to go to TWRP; see twrpAppRunning). Filesystems are synced and the log written first; then restart reason 1
// ("recovery", qcom-reboot-reason: PMK8350 SDAM 0x7100 + 0x48 bits 7:1) through the SPMI arbiter v7 write channel EE 0 owns for
// SID 0 peripheral 0x71, and PSCI SYSTEM_RESET (the iPadOS panic-twrp path, Gts8TouchProbe.cpp + xnu-panic-screen.c).
uint32_t twrpRd(vm_offset_t b, uint32_t o) { return *(volatile uint32_t *)(b + o); }
void twrpWr(vm_offset_t b, uint32_t o, uint32_t v) { *(volatile uint32_t *)(b + o) = v; __asm__ volatile("dsb sy" ::: "memory"); }
vm_offset_t twrpChannel()
{
    vm_offset_t core = ml_io_map(0x0c400000, 0x3000), cnfg = ml_io_map(0x0c42d000, 0x4000);
    if (!core || !cnfg || twrpRd(core, 0) < 0x70000000u) return 0;
    const uint32_t count = twrpRd(core, 4) & 0x7ff;
    for (uint32_t apid = 0; apid < count && 0x2000 + 4 * apid < 0x3000; ++apid) {
        if (((twrpRd(core, 0x2000 + 4 * apid) >> 8) & 0xfff) == 0x071 && (twrpRd(cnfg, 4 * apid) & 7) == 0)
            return ml_io_map(0x0c500000 + 0x1000ull * apid, 0x1000);
    }
    return 0;
}
// twrp-app only reacts to a fresh launch: a process of that name seen in the first 180 s after boot (macOS window restore
// relaunches the last session's apps at login, v124-v127) is remembered by pid and ignored for as long as it runs; after that a
// process of that name with any other pid triggers.
constexpr unsigned kTwrpAppGraceS = 180;
bool twrpAppRunning(const char *name, bool grace)
{
    static int ignored[8]; static unsigned nIgnored;
    char buf[64];
    for (int pid = 2; pid < 3000; ++pid) {
        proc_t p = proc_find(pid);
        if (!p) continue;
        proc_name(pid, buf, sizeof(buf));
        proc_rele(p);
        if (strncmp(buf, name, sizeof(buf)) != 0) continue;
        bool known = false;
        for (unsigned i = 0; i < nIgnored; ++i) known = known || ignored[i] == pid;
        if (known) continue;
        if (grace) {
            if (nIgnored < 8) ignored[nIgnored++] = pid;
            printf("gts8-twrp: %s[%d] running within the first %u s after boot (restored?): ignored\n", name, pid, kTwrpAppGraceS);
            continue;
        }
        return true;
    }
    return false;
}
// Called every 2 s by the log thread, after the log write. Returns only if it is not time yet.
void twrpCheck()
{
    static unsigned after = 0; static char app[32]; static bool parsed = false; static vm_offset_t ch = 0;
    if (!parsed) {
        parsed = true;
        PE_parse_boot_argn("twrp-after", &after, sizeof(after));
        if (!PE_parse_boot_argn("twrp-app", app, sizeof(app))) app[0] = 0;
        if (after || app[0]) ch = twrpChannel();
        printf("gts8-twrp: after=%u app=%s channel=%s\n", after, app[0] ? app : "-", ch ? "found" : "MISSING");
    }
    static int countdown = -1;
    if (!ch) return;
    if (countdown < 0) {
        uint64_t now = 0; absolutetime_to_nanoseconds(mach_absolute_time(), &now);
        const bool timeUp = after && now / 1000000000ull >= after;
        if (!timeUp && !(app[0] && twrpAppRunning(app, now / 1000000000ull < kTwrpAppGraceS))) return;
        printf("gts8-twrp: restarting into recovery (%s)\n", timeUp ? "timer" : app);
        if (sync) { int32_t r = 0; sync(nullptr, nullptr, &r); }
        countdown = 2;   // two more log rounds (4 s) reach userdata first
        return;
    }
    if (countdown-- > 0) return;
    if (sync) { int32_t r = 0; sync(nullptr, nullptr, &r); }
    IOSleep(1000);
    twrpWr(ch, 0x10, 0x02);    // WDATA0: reason 1 << 1
    twrpWr(ch, 0x00, 0x480);   // EXT_WRITEL, offset 0x48, one byte
    for (unsigned i = 0; i < 1000 && !(twrpRd(ch, 0x08) & 1u); ++i) IODelay(1);
    register uint64_t x0 __asm__("x0") = 0x84000009;   // PSCI SYSTEM_RESET
    __asm__ volatile("smc #0" : "+r"(x0) :: "memory");
}
}
extern "C" volatile int gts8_ap_therm_x10 __attribute__((weak_import));    // Gts8UsbHost.cpp, 0.1 C
extern "C" volatile int gts8_chg_therm_x10 __attribute__((weak_import));
extern "C" void thread_set_thread_name(thread_t, const char *);
// XNU: the scheduler's recommended-cores interface (osfmk/kern/sched_prim.c; reason 4 = REASON_CLPC_USER), its requested mask,
// and gts8-big-park.patch's record of the cores parked at start and the scheduler's actual recommended set.
extern "C" void sched_perfcontrol_update_recommended_cores_reason(uint64_t recommended, int reason, uint32_t flags);
extern "C" uint64_t sysctl_sched_recommended_cores __attribute__((weak_import));
extern "C" uint64_t gts8_big_parked_at_boot __attribute__((weak_import));
extern "C" uint64_t gts8_recommended_cores(void) __attribute__((weak_import));
extern "C" int gts8_steer_threads(const char *name, int cpu) __attribute__((weak_import));   // gts8-steer-thread.patch
extern "C" volatile uint32_t armcpu_smp_step[8] __attribute__((weak_import));   // ArmCpu.cpp: 7 = running
extern "C" volatile uint32_t armcpu_smp_mpidr[8] __attribute__((weak_import));
namespace {
// CPU frequency and the thermal governor (gts8-freq:, gts8-therm:). EPSS (vendor DT qcom,cpufreq-hw, "qcom,cpufreq-hw-epss") has
// three frequency domains: 0 cpu@0-300 (Cortex-A510, 0x17d91000), 1 cpu@400-600 (Cortex-A710, 0x17d92000), 2 cpu@700 (Cortex-X2,
// 0x17d93000). Registers as qcom-cpufreq-hw's epss data: 0x0 enable, 0x20 domain state (bits 7:0 the L value now, x 19.2 MHz),
// 0xb0 dcvs_ctrl (bit 0: one perf-state row per core), 0x100 the frequency LUT (4-byte rows: 31:30 source, 0 = GPLL0/2 300 MHz;
// 18:16 core count, 1 = turbo; 7:0 L value; the table ends at a repeated frequency), 0x200 the voltage LUT (11:0 mV), 0x320 perf
// state (the LUT row voted, + 4 per further core with per-core DCVS). Nothing else in macOS votes.
//
// The governor (thread gts8-therm, every 500 ms; therm=0 turns it off and leaves the boot-time caps) reads ap_therm (Gts8UsbHost.cpp,
// about every 0.5 s) and the CPU die sensors of TSENS0 (0x0c263000, vendor DT thermal zones: sensors 1-4 cpuss-0..3, the A510
// cluster; 5-13 cpu-1-0..8, the A710/X2 cores; TM_Sn_STATUS 0xa0 + 4 n: bits 11:0 the temperature in 0.1 C, bit 21 valid) and
// keeps each domain's vote at or below its ceiling: cpucap=<MHz> (A510, default 1200), bigcap / x2cap (default 1200; voted as
// soon as a core of the domain runs). Thresholds from thermhot=<C> (default 46 C on ap_therm, 49 C with bigfreq=1):
//   ap >= hot or big die >= 75 C        hot: every 500 ms one LUT row lower on the big domains, to their lowest row
//   ap >= hot+4 or die >= 85 C          critical: big domains at their lowest row at once, the A510 at 729 MHz or below
//   ap >= hot+9 (55 C at most) or die >= 95 C   emergency: every domain at its lowest row
//   ap < hot-2 and die < 70 C           cool: every 5 s one row higher, back up to the ceiling
// The A510 alone also moves between 729 MHz and its ceiling below critical (a510Step; thermback=0 turns this off): it used to come back only
// below hot-2, which the board never reached after a drop (v149 to v153a), so it stayed at 729 MHz for the rest of the boot.
//   ap < hot+2 for 30 s and die < 70 C  one row higher, at most one every 30 s
//   ap >= hot+3                         every 10 s one row lower, not below 729 MHz
// An unreadable ap_therm and die counts as hot. Every change of a vote and of the state is logged, and a summary every 30 s.
constexpr uint64_t kEpssBase = 0x17d91000, kTsens0 = 0x0c263000;
constexpr uint32_t kEpssXoKHz = 19200;
constexpr int kNoTemp = -10000;
struct EpssDomain {
    uintptr_t va;
    unsigned cores, rows, ceiling, minRow;
    uint32_t khz[40];
    bool turbo[40];
    int voted;
};
EpssDomain gDom[3];
uintptr_t gTsens;
unsigned gHotX10 = 460;
volatile int gThermState;                    // 0 normal, 1 hot, 2 critical, 3 emergency
// The governor's heartbeat and what it is doing, for the log thread's watchdog (gts8ThermWatch): a first access that never returns
// (v133: the log stopped 4 s after TSENS0 and EPSS domain 1 were both announced) shows up as a stage that stays.
volatile uint64_t gThermBeat;
const char *volatile gThermStage = "not started";
volatile int gBigDieX10 = kNoTemp, gLitDieX10 = kNoTemp;
const char *const kThermStateName[4] = {"normal", "hot", "critical", "EMERGENCY"};
uint32_t mmioRd(uintptr_t va, uint32_t reg) {return *reinterpret_cast<volatile uint32_t *>(va + reg);}
uintptr_t mapRange(uint64_t pa, uint64_t len) {
    IODeviceMemory *memory = IODeviceMemory::withRange(pa, len);
    IOMemoryMap *map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (memory) memory->release();
    return map ? uintptr_t(map->getVirtualAddress()) : 0;   // kept for the platform's lifetime
}
uint32_t epssNowKHz(const EpssDomain &d) {return (mmioRd(d.va, 0x20) & 0xff) * kEpssXoKHz;}
void tenths(char *b, size_t n, int v) {
    if (v <= kNoTemp) snprintf(b, n, "--");
    else snprintf(b, n, "%s%d.%d", v < 0 ? "-" : "", (v < 0 ? -v : v) / 10, (v < 0 ? -v : v) % 10);
}
// The LUT, its highest non-turbo row at or below capMHz (the ceiling) and its lowest row; logged once.
void epssLoad(unsigned i, unsigned capMHz) {
    EpssDomain &d = gDom[i];
    d.cores = i == 1 ? 3 : i == 0 ? 4 : 1;
    d.voted = -1;
    d.va = mapRange(kEpssBase + 0x1000 * i, 0x1000);
    if (!d.va) {printf("gts8-freq: d%u not mapped\n", i); return;}
    char line[700];
    int n = snprintf(line, sizeof line, "gts8-freq: d%u enable=%x state=%x (%u MHz) dcvs_ctrl=%x perf_state=%x/%x/%x/%x | LUT", i,
                     mmioRd(d.va, 0x0), mmioRd(d.va, 0x20), epssNowKHz(d) / 1000, mmioRd(d.va, 0xb0), mmioRd(d.va, 0x320),
                     mmioRd(d.va, 0x324), mmioRd(d.va, 0x328), mmioRd(d.va, 0x32c));
    uint32_t prev = 0;
    int best = -1;
    for (unsigned r = 0; r < 40; ++r) {
        const uint32_t row = mmioRd(d.va, 0x100 + 4 * r), khz = (row >> 30) ? kEpssXoKHz * (row & 0xff) : 300000;
        if (r > 0 && khz == prev) break;
        prev = khz;
        d.rows = r + 1;
        d.khz[r] = khz;
        d.turbo[r] = ((row >> 16) & 7) == 1;
        if (!d.turbo[r] && khz <= capMHz * 1000 && (best < 0 || khz >= d.khz[best])) best = int(r);
        if (n > 0 && n < int(sizeof line))
            n += snprintf(line + n, sizeof line - n, " %u:%u%s/%umV", r, khz / 1000, d.turbo[r] ? "t" : "", mmioRd(d.va, 0x200 + 4 * r) & 0xfff);
    }
    d.minRow = 0;
    for (unsigned r = 1; r < d.rows; ++r) if (d.khz[r] < d.khz[d.minRow]) d.minRow = r;
    d.ceiling = best < 0 ? d.minRow : unsigned(best);
    printf("%s | ceiling row %u (%u MHz)\n", line, d.ceiling, d.khz[d.ceiling] / 1000);
}
void epssVote(unsigned i, unsigned row, const char *why) {
    EpssDomain &d = gDom[i];
    if (!d.va || row >= d.rows || int(row) == d.voted) return;
    const bool perCore = mmioRd(gDom[0].va ? gDom[0].va : d.va, 0xb0) & 1;   // the same for all three; domains 1 and 2 are read as little as possible
    for (unsigned c = 0; c < (perCore ? d.cores : 1u); ++c) {
        *reinterpret_cast<volatile uint32_t *>(d.va + 0x320 + 4 * c) = row;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    char a[16], b[16], l[16];
    tenths(a, sizeof a, &gts8_ap_therm_x10 ? gts8_ap_therm_x10 : kNoTemp);
    tenths(b, sizeof b, gBigDieX10);
    tenths(l, sizeof l, gLitDieX10);
    printf("gts8-therm: d%u row %d -> %u (%u MHz, was %u MHz now) %s | ap %s big %s lit %s C\n", i, d.voted, row, d.khz[row] / 1000,
           epssNowKHz(d) / 1000, why, a, b, l);
    d.voted = int(row);
}
// One row lower or higher in frequency than the vote (the LUT ascends; turbo rows are skipped).
unsigned rowStep(const EpssDomain &d, int from, int dir, unsigned limit) {
    int r = from < 0 ? int(d.ceiling) : from;
    for (int t = r + dir; t >= 0 && t < int(d.rows); t += dir) {
        if (d.turbo[t]) continue;
        if (dir > 0 && d.khz[t] > d.khz[limit]) return unsigned(r);
        return unsigned(t);
    }
    return unsigned(r);
}
// The A510 below critical, called every 500 ms: +1 one row higher, -1 one row lower, 0 stay. hot and the temperatures in 0.1 C.
int a510Step(int ap, int die, int hot, int state, unsigned &coolFor, unsigned &warmFor) {
    const bool valid = ap > 0 && ap < 900;
    coolFor = state < 2 && valid && ap < hot + 20 && die < 700 ? coolFor + 1 : 0;   // an unread die (kNoTemp) does not count against it
    warmFor = state < 2 && valid && ap >= hot + 30 ? warmFor + 1 : 0;
    if (coolFor >= 60) {coolFor = 0; return 1;}
    if (warmFor >= 20) {warmFor = 0; return -1;}
    return 0;
}
int tsensMax(unsigned first, unsigned last) {
    int best = kNoTemp;
    for (unsigned s = first; s <= last && gTsens; ++s) {
        const uint32_t v = mmioRd(gTsens, 0xa0 + 4 * s);
        if (!(v & (1u << 21))) continue;
        int t = int(v & 0xfff);
        if (t & 0x800) t -= 0x1000;
        if (t > -400 && t < 1500 && t > best) best = t;
    }
    return best;
}
// Big cores (cpu@400-700) without frequency control: the scheduler may use them only while the board is cool. XNU
// gts8-big-park.patch takes each out of the recommended set before it starts; the governor puts them back through the
// perf-controller interface (as CLPC does) and takes them out again when hot. A parked core runs only its own bound threads and
// otherwise idles in WFI (idle poll); a thread running there when it is parked leaves at its next quantum (no IPI here).
//   parked -> recommended: a valid ap_therm <= bigon (default 42 C) held for 30 s; never with bigpark=1
//   recommended -> parked: ap >= bigoff (default 45 C) at once, ap >= bigoff-2 for 10 s, an invalid or missing ap_therm,
//                          or the log thread's watchdog finding the governor silent
// The X2 (cpu@700) stays parked unless x2on=1.
uint64_t gBigMask;            // logical CPUs of the big cores managed here
volatile bool gBigOn;         // recommended now
volatile bool gBigParkAll;    // bigpark=1
uint64_t gBigOnTicks, gBigOffTicks;
unsigned gBigTransitions;
void bigApply(bool on, int ap, const char *why)
{
    if (!gBigMask || on == gBigOn) return;
    const uint64_t now = &sysctl_sched_recommended_cores ? sysctl_sched_recommended_cores : ~0ULL;
    const uint64_t mask = on ? (now | gBigMask) : (now & ~gBigMask);
    sched_perfcontrol_update_recommended_cores_reason(mask, 4 /* REASON_CLPC_USER */, 0);
    gBigOn = on;
    ++gBigTransitions;
    char a[16];
    tenths(a, sizeof a, ap);
    printf("gts8-therm: big cores %s (ap %s C, %s) mask %llx -> %llx\n", on ? "recommended" : "parked", a, why,
           (unsigned long long)now, (unsigned long long)mask);
}
// ---- bigfreq=1: the big cores' frequency (gts8-big:) ----
// What was found out in TWRP (Linux in the same VM, 2026-12-09): domains 1 (A710) and 2 (X2) take votes, but the two share a rail and run as
// fast as the higher of the two votes allows: with the X2 left at its maximum an A710 asked for 633 MHz ran at 2342 MHz, with both lowered it ran at what was
// asked. Linux never reads a domain's enable register (0x0; the vendor DT has qcom,skip-enable-check), which is what this file read first when domain 1
// stalled the reading core (v133, v134b). Without that read it works in macOS too (v189a: an A710 at 2495 MHz as the boot loader left it, 1111 MHz with 1113
// voted; the X2 is never started, so its domain needs no vote). So here: only the registers Linux uses, a mapping with posted writes as Linux has, each first access
// announced and on disk before it is made, and all of it on a thread of its own, so that a stall leaves the governor running. The big cores
// stay parked until a loop timed on one of them shows that the cap holds.
volatile bool gBigCapped;
bool gBigFreqWanted;
extern "C" processor_t cpu_to_processor(int cpu);
extern "C" processor_t thread_bind(processor_t processor);
extern "C" int cpu_number(void);
void bigSay(const char *what) {
    printf("gts8-big: next: %s; if the log ends here or the watchdog speaks, that stopped the core\n", what);
    const uint64_t want = gts8_log_sequence + 2;
    for (unsigned i = 0; i < 100 && gts8_log_sequence < want; ++i) IOSleep(200);
}
// The clock of one big core from a loop of one cycle a round, in MHz; 0 when the thread did not get there.
unsigned bigMeasure(unsigned cpu) {
    const processor_t before = thread_bind(cpu_to_processor(int(cpu)));
    thread_block(THREAD_CONTINUE_NULL);
    unsigned best = 0;
    for (unsigned k = 0; k < 5; ++k) {
        uint64_t rounds = 20000000, ns = 0;
        if (cpu_number() != int(cpu)) break;
        const uint64_t t0 = mach_absolute_time();
        __asm__ volatile("1: subs %0, %0, #1\n b.ne 1b" : "+r"(rounds) :: "cc");
        absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
        const unsigned mhz = ns ? unsigned(20000000ull * 1000 / ns) : 0;
        if (mhz > best) best = mhz;   // an interrupt only makes a round look slower
        IOSleep(5);
    }
    thread_bind(before);
    thread_block(THREAD_CONTINUE_NULL);
    return best;
}
uintptr_t bigMap(unsigned i) {
    IODeviceMemory *memory = IODeviceMemory::withRange(kEpssBase + 0x1000 * i, 0x1000);
    IOMemoryMap *map = memory ? memory->map(kIOMapAnywhere | kIOMapPostedWrite) : nullptr;
    if (memory) memory->release();
    return map ? uintptr_t(map->getVirtualAddress()) : 0;
}
// Domain i's table and a vote for the highest row at or below capMHz (none: the lowest row). True with the vote written.
bool bigDomain(unsigned i, unsigned capMHz) {
    EpssDomain &d = gDom[i];
    char what[120];
    const uintptr_t va = bigMap(i);
    if (!va) {printf("gts8-big: d%u not mapped\n", i); return false;}
    snprintf(what, sizeof what, "reading d%u's vote (0x320)", i);
    bigSay(what);
    const uint32_t vote = mmioRd(va, 0x320);
    printf("gts8-big: d%u vote %x\n", i, vote);
    snprintf(what, sizeof what, "reading d%u's frequency table (0x100)", i);
    bigSay(what);
    char line[400];
    int n = snprintf(line, sizeof line, "gts8-big: d%u table", i);
    uint32_t prev = 0;
    int best = -1;
    unsigned rows = 0;
    for (unsigned k = 0; k < 40; ++k) {
        const uint32_t row = mmioRd(va, 0x100 + 4 * k), khz = (row >> 30) ? kEpssXoKHz * (row & 0xff) : 300000;
        if (k && khz == prev) break;
        prev = khz;
        rows = k + 1;
        d.khz[k] = khz;
        d.turbo[k] = ((row >> 16) & 7) == 1;
        if (!d.turbo[k] && khz <= capMHz * 1000 && (best < 0 || khz >= d.khz[best])) best = int(k);
        if (n > 0 && n < int(sizeof line)) n += snprintf(line + n, sizeof line - n, " %u", khz / 1000);
    }
    printf("%s\n", line);
    if (rows < 8 || d.khz[0] < 300000 || d.khz[0] > 1000000) {printf("gts8-big: d%u: not a table: left alone\n", i); return false;}
    for (unsigned k = 1; k < rows; ++k) if (d.khz[k] <= d.khz[k - 1]) {printf("gts8-big: d%u: the table does not ascend: left alone\n", i); return false;}
    d.rows = rows;
    d.cores = i == 1 ? 3 : 1;
    d.minRow = 0;
    d.ceiling = best < 0 ? 0 : unsigned(best);
    snprintf(what, sizeof what, "voting d%u row %u (%u MHz)", i, d.ceiling, d.khz[d.ceiling] / 1000);
    bigSay(what);
    const bool perCore = gDom[0].va && (mmioRd(gDom[0].va, 0xb0) & 1);
    for (unsigned c = 0; c < (perCore ? d.cores : 1u); ++c) {
        *reinterpret_cast<volatile uint32_t *>(va + 0x320 + 4 * c) = d.ceiling;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    printf("gts8-big: d%u vote %x -> %x\n", i, vote, mmioRd(va, 0x320));
    d.voted = int(d.ceiling);
    __asm__ volatile("dmb ish" ::: "memory");
    d.va = va;   // the governor may move it from here on
    return true;
}
void bigThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "gts8-big");
    unsigned bigMHz = 1120;
    PE_parse_boot_argn("bigcap", &bigMHz, sizeof bigMHz);
    if (bigMHz > 2500) bigMHz = 2500;   // A710 tops out near 2496 MHz; the 52 C governor (bigfreq=1) still throttles the heat
    for (unsigned i = 0; i < 300 && !gBigMask; ++i) IOSleep(1000);
    IOSleep(40000);   // the boot's first rush
    if (!gBigMask) {printf("gts8-big: no big cores (cpus=)\n"); thread_terminate(current_thread()); return;}
    const unsigned cpu = unsigned(__builtin_ctzll(gBigMask));
    bigSay("timing a loop on the first big core as the boot loader left it");
    const unsigned before = bigMeasure(cpu);
    printf("gts8-big: cpu%u runs at about %u MHz before any vote\n", cpu, before);
    if (bigDomain(1, bigMHz)) {
        IOSleep(50);
        const unsigned alone = bigMeasure(cpu);
        printf("gts8-big: cpu%u at about %u MHz with only its own domain voted to %u MHz\n", cpu, alone, gDom[1].khz[gDom[1].ceiling] / 1000);
        unsigned now = alone;
        const unsigned limit = gDom[1].khz[gDom[1].ceiling] / 1000 * 115 / 100;
        if (!now || now > limit) {
            // the X2 is not used: its lowest row
            if (bigDomain(2, 0)) {IOSleep(50); now = bigMeasure(cpu); printf("gts8-big: cpu%u at about %u MHz with both domains voted\n", cpu, now);}
        }
        gBigCapped = now && now <= limit;
    }
    printf("gts8-big: %s\n", gBigCapped ? "the cap holds: the governor may use the big cores" : "no cap: the big cores stay parked");
    for (unsigned k = 0; gBigCapped && k < 120; ++k) {
        IOSleep(30000);
        if (gBigOn) printf("gts8-big: cpu%u about %u MHz, vote row %d (%u MHz)\n", cpu, bigMeasure(cpu), gDom[1].voted, gDom[1].khz[gDom[1].voted] / 1000);
    }
    thread_terminate(current_thread());
}
// While capped big cores run (gBigCapped && gBigOn), called every 500 ms with ap in 0.1 C: -1 one A710 row lower, +1 one higher, 0 stay. The board is held
// by speed, not by switching the cores: down every 4 s from 1 C below bigoff, up every 10 s below 2 C under it. From bigoff on they are parked.
int bigStep(int ap, int off, unsigned &coolFor, unsigned &warmFor) {
    warmFor = ap >= off - 10 ? warmFor + 1 : 0;
    coolFor = ap < off - 20 ? coolFor + 1 : 0;
    if (warmFor >= 8) {warmFor = 0; return -1;}
    if (coolFor >= 20) {coolFor = 0; return 1;}
    return 0;
}
void thermThread(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "gts8-therm");
    unsigned capMHz = 1200, bigMHz = 1200, x2MHz = 1200, hot = gBigFreqWanted ? 49 : 46;   // bigfreq=1: the A510 slow down from 52 C (hot+3)
    PE_parse_boot_argn("cpucap", &capMHz, sizeof capMHz);
    PE_parse_boot_argn("bigcap", &bigMHz, sizeof bigMHz);
    PE_parse_boot_argn("x2cap", &x2MHz, sizeof x2MHz);
    PE_parse_boot_argn("thermhot", &hot, sizeof hot);
    {
      unsigned pin = 0, dyn = 1;
      PE_parse_boot_argn("gpu-pin", &pin, sizeof pin);
      PE_parse_boot_argn("gpu-dyn", &dyn, sizeof dyn);
      gGpuBusyLevel = dyn && pin >= 2 && pin <= 12 ? pin : 0;
    }
    gHotX10 = (hot < 30 || hot > 70 ? 46 : hot) * 10;
    // v131: the first read of domain 1's window (0x17d92000) with its cores never started came back as an undefined-instruction
    // exception (the hypervisor's answer to the access) and panicked the boot. With log=1 a first access (now only TSENS0) waits
    // until the line announcing it has reached the log.
    // v134b: the first read of EPSS domain 1 (0x17d92000) with its A710 cores running stalled the reading core for good (the
    // governor never ticked again; v133 lost the log thread the same way). Domains 1 and 2 are never touched: the big cores
    // cannot be capped from this VM, so cpus>4 is unsupported (it runs them at the firmware's frequency, unthrottled). TSENS0 is
    // opt-in (tsens=1): never read on this board yet.
    unsigned cpus = 8, tsensOn = 0, logOn = 0;
    PE_parse_boot_argn("cpus", &cpus, sizeof cpus);
    PE_parse_boot_argn("tsens", &tsensOn, sizeof tsensOn);
    PE_parse_boot_argn("log", &logOn, sizeof logOn);
    const bool bigWanted = cpus > 4, tsensWanted = tsensOn == 1;
    epssLoad(0, capMHz ? capMHz : 100000);
    printf("gts8-therm: governor on: hot at ap %u.%u C, A510 ceiling %u MHz; big cores %s (bigcap %u, x2cap %u MHz), TSENS0 %s\n",
           gHotX10 / 10, gHotX10 % 10, gDom[0].va ? gDom[0].khz[gDom[0].ceiling] / 1000 : 0,
           gBigFreqWanted ? "configured with a cap (bigfreq=1, gts8-big:)" : bigWanted ? "configured: no frequency control, used only while cool"
                     : "off (cpus<=4)",
           bigMHz, x2MHz, tsensWanted ? "read once announced (tsens=1)" : "not read (tsens=1 to try)");
    // The A510 ceiling (cpucap=0: left where the boot loader put it).
    if (capMHz) epssVote(0, gDom[0].ceiling, "ceiling (cpucap)");
    unsigned tick = 0, coolTicks = 0, backTicks = 0, warmTicks = 0, thermBack = 1;
    PE_parse_boot_argn("thermback", &thermBack, sizeof thermBack);
    // bigfreq=1: on at 50 C for 10 s and at the lowest speed first, slower from 51 C, off at 52 C (the owner's limits, 2026-12-09; with 48 and 49 C they were at 633 MHz or off whenever there was work, v193), and the A510 at most littlecap= MHz while the big cores run: 1574 MHz needs
    // 812 mV, 1171 MHz 704 mV, and the A710 do the work for less heat.
    unsigned bigOnC = gBigFreqWanted ? 50 : 42, bigOffC = gBigFreqWanted ? 52 : 45, parkAll = 0, x2on = 0, littleMHz = 1200;
    PE_parse_boot_argn("littlecap", &littleMHz, sizeof littleMHz);
    unsigned littleRow = gDom[0].ceiling, bigUp = 0, bigDown = 0, bigWs = 1;
    PE_parse_boot_argn("bigws", &bigWs, sizeof bigWs);
    int wsCpu = -1;
    for (int k = int(gDom[0].ceiling); gDom[0].va && k >= 0; --k) if (!gDom[0].turbo[k] && gDom[0].khz[k] <= littleMHz * 1000) {littleRow = unsigned(k); break;}
    PE_parse_boot_argn("bigon", &bigOnC, sizeof bigOnC);
    PE_parse_boot_argn("bigoff", &bigOffC, sizeof bigOffC);
    PE_parse_boot_argn("bigpark", &parkAll, sizeof parkAll);
    PE_parse_boot_argn("x2on", &x2on, sizeof x2on);
    if (bigOffC < 35 || bigOffC > 60) bigOffC = 45;
    if (bigOnC < 30 || bigOnC + (gBigFreqWanted ? 1 : 2) > bigOffC) bigOnC = bigOffC - 3;
    gBigParkAll = parkAll == 1;
    {
        const ml_topology_info_t *topo = ml_get_topology_info();
        for (unsigned c = 0; topo && c < topo->num_cpus; ++c) {
            const uint32_t core = (topo->cpus[c].phys_id >> 8) & 0xff;
            if ((core >= 4 && core <= 6) || (core == 7 && x2on == 1)) gBigMask |= 1ULL << topo->cpus[c].cpu_id;
        }
        if (gBigMask)
            printf("gts8-therm: big cores %llx managed: start parked (parked at boot %llx), recommended at ap <= %u C for %u s, parked at "
                   ">= %u C (or >= %u C for 10 s)%s%s\n", (unsigned long long)gBigMask,
                   &gts8_big_parked_at_boot ? (unsigned long long)gts8_big_parked_at_boot : 0ull, bigOnC, gBigFreqWanted ? 10u : 30u, bigOffC, bigOffC - 2,
                   gBigParkAll ? "; bigpark=1: always parked" : "", x2on == 1 ? "; X2 included (x2on=1)" : "; X2 stays parked");
        // XNU parked them before they started; make the governor's view and the scheduler's agree (bigboot=1 started them recommended).
        gBigOn = true;
        bigApply(false, kNoTemp, "start");
    }
    unsigned bigCoolTicks = 0, bigWarmTicks = 0;
    uint64_t announcedAt[4] = {};   // log sequence of the announcing line: 0 TSENS, 1-2 domains; 0 = not announced
    unsigned announcedTick[4] = {};
    bool done[4] = {};
    // First accesses (TSENS0, domain 1, domain 2): announced, then made once the announcement is on disk (two log rounds).
    auto ready = [&](unsigned k, const char *what) -> bool {
        if (done[k]) return false;
        for (unsigned o = 0; o < 4; ++o)
            if (o != k && announcedAt[o] && !done[o]) return false;   // one first access at a time
        if (!announcedAt[k]) {
            printf("gts8-therm: first access to %s next; if the log ends here, that access stopped the board\n", what);
            announcedAt[k] = gts8_log_sequence + 1;
            announcedTick[k] = tick;
            return !logOn;
        }
        // A log that never writes (window refused) must not hold the big cores' ceiling back: 10 s at most.
        return !logOn || gts8_log_sequence >= announcedAt[k] + 2 || tick - announcedTick[k] >= 20;
    };
    for (;;) {
        gThermStage = "sleeping";
        IOSleep(500);
        ++tick;
        gThermBeat = tick;
        if (tsensWanted && ready(0, "TSENS0 (0x0c263000)")) {
            done[0] = true;
            gThermStage = "TSENS0 first read";
            gTsens = mapRange(kTsens0, 0x1000);
            char x[16], y[16];
            tenths(x, sizeof x, tsensMax(5, 13));
            tenths(y, sizeof y, tsensMax(1, 4));
            printf("gts8-therm: TSENS0 %s: big %s C, A510 %s C\n", gTsens ? "mapped" : "NOT mapped", x, y);
        }
        gThermStage = "governing";
        const int ap = &gts8_ap_therm_x10 ? gts8_ap_therm_x10 : kNoTemp;
        gBigDieX10 = tsensMax(5, 13);
        gLitDieX10 = tsensMax(1, 4);
        const int die = gBigDieX10 > gLitDieX10 ? gBigDieX10 : gLitDieX10;
        const int h = int(gHotX10);
        // A state is entered at its threshold and left only 1 C (ap) / 3 C (die) below it, one state at a time.
        const int apAt[4] = {0, h, h + 40, h + 90 < 550 ? h + 90 : 550}, dieAt[4] = {0, 750, 850, 950};
        int state = 0;
        for (int k = 3; k >= 1 && !state; --k)
            if ((ap != kNoTemp && ap >= apAt[k]) || die >= dieAt[k]) state = k;
        if (ap == kNoTemp && die == kNoTemp && state < 1) state = 1;
        if (state < gThermState) {
            const int k = gThermState;
            const bool below = (ap == kNoTemp || ap < apAt[k] - 10) && (die == kNoTemp || die < dieAt[k] - 30);
            state = below ? k - 1 : k;
        }
        // GPU clock by display activity (gpu-pin=<level> is the busy level; gpu-dyn=0 keeps it pinned): the level each GPU job is voted at
        // (native_gpu_dcvs[1], read per submission) goes to the busy level as soon as the window server sent a frame in the last tick and
        // back to level 1 (220 MHz) after 2 s without one, so an idle desktop stops warming the board that the big cores' limit watches.
        // Critical: 599 MHz at most.
        if (&native_gpu_dcvs && gGpuBusyLevel) {
            static uint32_t lastTransfer, idleTicks, busyTicks, ticks;
            const uint32_t x = native_legacy_transfer_calls;
            const bool active = x != lastTransfer;
            lastTransfer = x;
            idleTicks = active ? 0 : idleTicks + 1;
            uint32_t want = idleTicks < 4 ? gGpuBusyLevel : 1;
            if (state >= 2 && want > 8) want = 8;
            if (native_gpu_dcvs[1] != want) native_gpu_dcvs[1] = want;
            busyTicks += want > 1;
            if (++ticks == 120) {
                printf("gts8-gpu: dynamic clock: busy level %u for %u of the last 60 s\n", gGpuBusyLevel, busyTicks / 2);
                ticks = busyTicks = 0;
            }
        }
        const bool cool = state == 0 && ap != kNoTemp && ap < h - 20 && (die == kNoTemp || die < 700);
        if (state != gThermState) {
            char a[16], b[16], l[16];
            tenths(a, sizeof a, ap); tenths(b, sizeof b, gBigDieX10); tenths(l, sizeof l, gLitDieX10);
            printf("gts8-therm: %s -> %s | ap %s big %s lit %s C\n", kThermStateName[gThermState], kThermStateName[state], a, b, l);
            gThermState = state;
        }
        if (state == 3) {
            for (unsigned i = 0; i < 3; ++i) epssVote(i, gDom[i].minRow, "emergency");
        } else if (state == 2) {
            epssVote(1, gDom[1].minRow, "critical");
            epssVote(2, gDom[2].minRow, "critical");
            EpssDomain &d0 = gDom[0];
            if (d0.va && d0.voted >= 0 && d0.khz[d0.voted] > 729600) {
                unsigned r = d0.minRow;
                for (unsigned t = 0; t < d0.rows; ++t) if (!d0.turbo[t] && d0.khz[t] <= 729600 && d0.khz[t] >= d0.khz[r]) r = t;
                epssVote(0, r, "critical");
            }
        } else if (state == 1) {
            for (unsigned i = gBigCapped ? 2 : 1; i < 3; ++i)   // capped A710: bigStep below
                if (gDom[i].va) epssVote(i, rowStep(gDom[i], gDom[i].voted, -1, gDom[i].ceiling), "hot");
        }
        const bool sharing = gBigCapped && gBigOn;
        // Also while they are parked: at 1574 MHz the A510 alone kept the board at 47 to 48.6 C, so the big cores never came back (v190a, 58 s in 6 minutes).
        const unsigned d0Limit = gBigCapped && littleRow < gDom[0].ceiling ? littleRow : gDom[0].ceiling;
        if (gBigCapped && state < 2 && gDom[0].va && capMHz && gDom[0].voted > int(d0Limit)) epssVote(0, d0Limit, "big cores share the load");
        if (sharing && state < 2) {
            EpssDomain &d1 = gDom[1];
            const int step = bigStep(ap, int(bigOffC) * 10, bigUp, bigDown);
            if (step && d1.va && d1.voted >= 0) epssVote(1, rowStep(d1, d1.voted, step, d1.ceiling), step < 0 ? "bigoff-1 or more for 4 s" : "below bigoff-2 for 10 s");
        } else bigUp = bigDown = 0;
        if (thermBack && capMHz && gDom[0].va && gDom[0].voted >= 0) {
            EpssDomain &d0 = gDom[0];
            const int step = a510Step(ap, die, h, state, backTicks, warmTicks);
            if (step > 0 && d0.khz[d0.voted] < d0.khz[d0Limit]) epssVote(0, rowStep(d0, d0.voted, +1, d0Limit), "below hot+2 for 30 s");
            if (step < 0) {
                const unsigned r = rowStep(d0, d0.voted, -1, d0.ceiling);
                if (d0.khz[d0.voted] > 729600 && d0.khz[r] >= 729000) epssVote(0, r, "hot+3 or more for 10 s");
            }
        }
        coolTicks = cool ? coolTicks + 1 : 0;
        if (cool && coolTicks % 10 == 0) {
            for (unsigned i = 0; i < 3; ++i) {
                EpssDomain &d = gDom[i];
                const unsigned limit = i == 0 ? d0Limit : d.ceiling;
                if (!d.va || (i == 0 && !capMHz) || d.voted < 0 || d.khz[d.voted] >= d.khz[limit]) continue;
                epssVote(i, rowStep(d, d.voted, +1, limit), "cool");
            }
        }
        // Big cores: only on a valid, cool ap_therm.
        if (gBigMask) {
            const bool apValid = ap != kNoTemp && ap > 0 && ap < 900;
            bigCoolTicks = apValid && ap <= int(bigOnC) * 10 ? bigCoolTicks + 1 : 0;
            bigWarmTicks = apValid && ap >= int(bigOffC - 2) * 10 ? bigWarmTicks + 1 : 0;
            if (gBigOn) {
                if (!apValid) bigApply(false, ap, "no valid ap_therm");
                else if (ap >= int(bigOffC) * 10) bigApply(false, ap, "hot");
                else if (bigWarmTicks >= 20 && !gBigCapped) bigApply(false, ap, "warm for 10 s");   // capped ones slow down instead
                else if (gBigParkAll) bigApply(false, ap, "bigpark=1");
                else if (state >= 2) bigApply(false, ap, "critical");
            } else if (!gBigParkAll && state < 2 && bigCoolTicks >= (gBigFreqWanted ? 20u : 60u) && (!gBigFreqWanted || gBigCapped)) {
                if (gBigCapped) epssVote(1, gDom[1].minRow, "before the big cores start");   // and up from there (bigStep)
                bigApply(true, ap, gBigFreqWanted ? "cool for 10 s" : "cool for 30 s");
            }
            if (gBigOn) ++gBigOnTicks; else ++gBigOffTicks;
            // WindowServer's main thread draws every frame alone (27 ms each on an A510, v188): on the last of the big cores while they run.
            if (gBigFreqWanted && bigWs && &gts8_steer_threads) {
                const int cpu = gBigOn && gBigCapped ? 63 - __builtin_clzll(gBigMask) : -1;
                if (cpu != wsCpu || (cpu >= 0 && tick % 4 == 0)) {
                    const int placed = gts8_steer_threads("ws_main_thread", cpu);
                    if (cpu != wsCpu) printf("gts8-big: the render thread %s (%d)\n", cpu >= 0 ? "goes to a big core" : "is free again", placed);
                    wsCpu = cpu;
                } else if (cpu < 0 && tick % 4 == 0) gts8_steer_threads("ws_main_thread", -1);   // one that could not be freed the first time
            }
        }
        if (tick % 60 == 0) {
            char a[16], b[16], l[16];
            tenths(a, sizeof a, ap); tenths(b, sizeof b, gBigDieX10); tenths(l, sizeof l, gLitDieX10);
            char big[160] = "";
            if (gBigMask) {
                const uint64_t actual = &gts8_recommended_cores ? gts8_recommended_cores() & gBigMask : 0;
                snprintf(big, sizeof big, " | big %s (scheduler %llx of %llx) on %llu s off %llu s, %u changes",
                         gBigOn ? "recommended" : "parked", (unsigned long long)actual, (unsigned long long)gBigMask,
                         (unsigned long long)gBigOnTicks / 2, (unsigned long long)gBigOffTicks / 2, gBigTransitions);
            }
            printf("gts8-therm: %s | ap %s big %s lit %s C | d0 %u MHz (row %d)%s\n", kThermStateName[state], a, b, l,
                   gDom[0].va ? epssNowKHz(gDom[0]) / 1000 : 0, gDom[0].voted, big);
        }
    }
}
// Called by the log thread every 10 s: says so when the governor has not ticked for 5 s or more, with the stage it is in.
void gts8ThermWatch()
{
    static uint64_t lastBeat, sameSince;
    static bool said;
    const uint64_t beat = gThermBeat, now = gts8_log_sequence;
    if (gThermStage[0] == 'n') return;   // not started (therm=0)
    if (beat != lastBeat) {
        if (said) printf("gts8-therm: governor ticking again (%llu)\n", (unsigned long long)beat);
        lastBeat = beat; sameSince = now; said = false;
        return;
    }
    if (now - sameSince >= 3 && !said) {
        said = true;
        printf("gts8-therm: WATCHDOG: governor silent for about %llu s, stage \"%s\"\n", (unsigned long long)(now - sameSince) * 2, gThermStage);
        bigApply(false, kNoTemp, "governor silent (watchdog)");
    }
}
void gts8ThermStart()
{
    static bool started;
    if (started) return;
    started = true;
    unsigned on = 1;
    PE_parse_boot_argn("therm", &on, sizeof on);
    if (!on) {printf("gts8-therm: governor off (therm=0): the boot-time caps stay\n"); return;}
    thread_t thread = THREAD_NULL;
    unsigned bigFreq = 0;
    gBigFreqWanted = PE_parse_boot_argn("bigfreq", &bigFreq, sizeof bigFreq) && bigFreq == 1;
    if (kernel_thread_start(thermThread, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
    thread = THREAD_NULL;
    if (gBigFreqWanted && kernel_thread_start(bigThread, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
}
namespace {
// IPIs (gts8-ipi:), every 10 s: per core whether it takes IPIs (sig=on) or not (off: SIGPdisabled), how often it entered WFI,
// how many of those the idle poll bounded, how often its idle thread spun instead and the share of the time it spent in WFI
// (XNU gts8_idle_report). Once: the GIC as ArmCpu left it on the boot core and the IPI counters.
// gts8-ipi=1 (off by default; it may reset the board, as armcpu-self-ipi did): one self-SGI probe 30 s after boot with
// interrupts masked (ArmCpu armcpu_sgi_selfprobe: SGI 0 through ICC_SGI1R_EL1, then ICC_HPPIR1 polled; g1=1 means it arrived
// and was taken there, g1=0 that it never became pending). The line before it is written to the log first.
void gts8SpiProbe();   // below
void gts8IpiSteps();
void gts8IpiReport()
{
    if (gts8_idle_report) gts8_idle_report();
    gts8SpiProbe();
    gts8IpiSteps();
    if (&armcpu_ipi_sent && &armcpu_ipi_interrupts && armcpu_ipi_interrupts) {
        // Signals to a core that has one pending already become one: fewer taken than sent is normal, none taken is not.
        static uint64_t sent, taken;
        const uint64_t s = armcpu_ipi_sent, t = armcpu_ipi_interrupts;
        printf("gts8-ipi: in this report %llu sent, %llu taken (all: %llu, %llu)\n", (unsigned long long)(s - sent), (unsigned long long)(t - taken),
               (unsigned long long)s, (unsigned long long)t);
        sent = s;
        taken = t;
    }
    static bool shown;
    if (!shown && &armcpu_gic_boot && armcpu_gic_boot[3] != 0) {
        shown = true;
        const uint32_t *g = const_cast<const uint32_t *>(armcpu_gic_boot);
        printf("gts8-ipi: gic ctlr=%x typer=%x lines=%u igroupr0=%x isenabler0=%x igrpmodr0=%x pmr=%x igrpen1=%x sre=%x | ipi sent=%llu taken=%llu\n",
               g[2], g[3], ((g[3] & 31) + 1) * 32, g[0], g[1], g[4], g[5], g[6], g[7],
               &armcpu_ipi_sent ? (unsigned long long)armcpu_ipi_sent : 0ull,
               &armcpu_ipi_interrupts ? (unsigned long long)armcpu_ipi_interrupts : 0ull);
    }
    static int probe = -1;   // -1 not asked yet, 0 off, 1 announced, 2 done
    if (probe < 0) {
        unsigned want = 0;
        probe = (PE_parse_boot_argn("gts8-ipi", &want, sizeof want) && want == 1 && armcpu_sgi_selfprobe) ? 0 : 3;
    }
    if (probe == 0 && gts8_log_sequence >= 10) {
        printf("gts8-ipi: self-SGI probe in 10 s (gts8-ipi=1); if the log ends here, ICC_SGI1R_EL1 resets this board\n");
        probe = 1;
    } else if (probe == 1) {
        uint64_t o[10] = {};
        const boolean_t was = ml_set_interrupts_enabled(FALSE);   // the probe and its MPIDR on one core
        armcpu_sgi_selfprobe(o);
        ml_set_interrupts_enabled(was);
        probe = 2;
        printf("gts8-ipi: self-SGI probe mpidr=%llx g1=%llx g0=%llx pmr=%llx igrpen1=%llx sre=%llx ctlr=%llx rpr=%llx write=%llu ticks\n",
               o[0], o[1], o[2], o[3], o[4], o[5], o[6], o[7], o[8]);
    }
}
// gts8-ipi=2 (off by default): can a software-pended SPI interrupt another core here? USB audio's timer pends the USB controller's own SPI 133
// in the distributor and it arrives (v128 on), on the boot core. v119 reset with armcpu-spi-ipi=1 (INTIDs 1008-1015, which no device of this
// board's devicetree has) and armcpu-self-ipi=1 together. This takes one SPI of the devicetree that nothing uses (354, i2c@a84000, disabled), pends
// it for the boot core, then routed to core 1, then to the others, one step in every 10 s, each step written to the log before it is
// done. The handler only notes the core and the time; XNU's own cross-core signals are not touched.
extern "C" IOReturn armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *) __attribute__((weak_import));
extern "C" IOReturn armcpu_spi_mask(uint32_t, bool) __attribute__((weak_import));
constexpr uint32_t kProbeIntid = 32 + 354;
volatile uint64_t gProbeAt, gProbeCore, gProbeCount;
void gts8ProbeIrq(void *) {
    uint64_t core;
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(core));
    gProbeAt = mach_absolute_time();
    gProbeCore = core >> 8 & 0xff;
    __atomic_fetch_add(&gProbeCount, 1, __ATOMIC_RELEASE);
}
// One load or store with the address in a register: all the hypervisor decodes.
uint32_t gicRd(uintptr_t at) {uint32_t v; __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(at) : "memory"); return v;}
void gicWr(uintptr_t at, uint32_t v) {__asm__ volatile("str %w0, [%1]\n\tdsb sy" :: "r"(v), "r"(at) : "memory");}
void gts8SpiProbe() {
    static int step = -1;
    static uintptr_t gicd;
    static uint64_t boot;
    if (step == -1) {
        unsigned want = 0;
        step = PE_parse_boot_argn("gts8-ipi", &want, sizeof want) && want == 2 && &armcpu_spi_attach && &armcpu_spi_mask ? 0 : 100;
    }
    if (step >= 100 || (step == 0 && gts8_log_sequence < 45)) return;   // about 90 s after the log started
    const uint32_t word = kProbeIntid / 32 * 4, bit = 1u << kProbeIntid % 32;
    if (step == 0) {
        printf("gts8-ipi: spi: next: INTID %u attached (boot core); if the log ends at a \"next\" line, that step stopped the board\n", kProbeIntid);
    } else if (step == 1) {
        uint32_t readback = 0;
        gicd = mapRange(0x17100000, 0x10000);
        const IOReturn e = gicd ? armcpu_spi_attach(kProbeIntid, false, gts8ProbeIrq, nullptr, &readback, &boot) : kIOReturnNoMemory;
        printf("gts8-ipi: spi: attached: %x, readback %x router %llx, pending %u, count %llu\n", e, readback, (unsigned long long)boot,
               gicd && gicRd(gicd + 0x200 + word) & bit ? 1 : 0, (unsigned long long)gProbeCount);
        if (e) {step = 100; return;}
        printf("gts8-ipi: spi: next: pend it for the boot core\n");
    } else {
        const unsigned core = unsigned(step - 2);              // 0 the route as attached, then 1 .. 6
        uint64_t route = boot, back = 0;
        if (core) {
            route = (boot & ~0xff00ull) | uint64_t(core) << 8;
            armcpu_spi_mask(kProbeIntid, true);
            __asm__ volatile("str %0, [%1]\n\tdsb sy" :: "r"(route), "r"(gicd + 0x6000 + 8 * kProbeIntid) : "memory");
            armcpu_spi_mask(kProbeIntid, false);
        }
        __asm__ volatile("ldr %0, [%1]" : "=r"(back) : "r"(gicd + 0x6000 + 8 * kProbeIntid) : "memory");
        unsigned arrived = 0, right = 0;
        uint64_t worst = 0, sum = 0, last = 0;
        for (unsigned i = 0; i < 20; ++i) {
            const uint64_t before = gProbeCount, at = mach_absolute_time();
            gicWr(gicd + 0x200 + word, bit);
            for (unsigned w = 0; w < 200 && __atomic_load_n(&gProbeCount, __ATOMIC_ACQUIRE) == before; ++w) IODelay(100);
            if (__atomic_load_n(&gProbeCount, __ATOMIC_ACQUIRE) == before) {gicWr(gicd + 0x280 + word, bit); break;}
            uint64_t ns = 0;
            absolutetime_to_nanoseconds(gProbeAt > at ? gProbeAt - at : 0, &ns);
            ++arrived;
            last = gProbeCore;
            right += last == (route >> 8 & 0xff);
            sum += ns;
            if (ns > worst) worst = ns;
            IOSleep(5);
        }
        printf("gts8-ipi: spi: core %u (route %llx, reads %llx): %u of 20 arrived, %u on that core (last on %llu), mean %llu us, worst %llu us\n", core,
               (unsigned long long)route, (unsigned long long)back, arrived, right, (unsigned long long)last,
               (unsigned long long)(arrived ? sum / arrived / 1000 : 0), (unsigned long long)worst / 1000);
        if (arrived < 20 || core == 6) {
            armcpu_spi_mask(kProbeIntid, true);
            printf("gts8-ipi: spi: %s, line masked\n", arrived < 20 ? "STOPPED" : "DONE");
            step = 100;
            return;
        }
        printf("gts8-ipi: spi: next: route it to core %u and pend it\n", core + 1);
    }
    ++step;
}
// gts8-ipi=3 (off by default): XNU's own IPIs, turned on for one core at a time, every 20 s from about 90 s after the log started, each step
// written to the log before it is done. gts8-ipi-cores=<bits> chooses the cores (default f). Then, with every report, how many IPIs each core took.
extern "C" int armcpu_board_ipi_enable(uint32_t) __attribute__((weak_import));
extern "C" volatile uint32_t armcpu_core_sgi[8] __attribute__((weak_import));
void gts8IpiSteps() {
    static int step = -1;
    static unsigned cores = 0xf, on;
    static uint32_t last[8];
    if (step == -1) {
        unsigned want = 0;
        step = PE_parse_boot_argn("gts8-ipi", &want, sizeof want) && want == 3 && &armcpu_board_ipi_enable && &armcpu_core_sgi ? 0 : 1000;
        PE_parse_boot_argn("gts8-ipi-cores", &cores, sizeof cores);
    }
    if (step >= 1000 || (step == 0 && gts8_log_sequence < 45)) return;
    if (on) {
        char line[300] = {};
        unsigned used = 0;
        for (unsigned c = 0; c < 8 && used < sizeof line; ++c) {
            const uint32_t n = armcpu_core_sgi[c];
            if (on & 1u << c) used += unsigned(snprintf(line + used, sizeof line - used, " cpu%u %llu (+%llu)", c, (unsigned long long)n, (unsigned long long)uint32_t(n - last[c])));
            last[c] = n;
        }
        printf("gts8-ipi: step: taken so far:%s\n", line);
    }
    const unsigned core = unsigned(step / 2);
    if (core >= 8) return;
    if (!(cores & 1u << core)) {step += 2; return;}
    if (step % 2 == 0) printf("gts8-ipi: step: next: IPIs on for core %u; if the log ends soon after this, that core's are the problem\n", core);
    else {
        const int e = armcpu_board_ipi_enable(core);
        if (!e) on |= 1u << core;
        IOSleep(50);
        printf("gts8-ipi: step: core %u on: %d, it took %llu\n", core, e, (unsigned long long)armcpu_core_sgi[core]);
    }
    ++step;
}
// After each gts8-cpu report: the user stacks of the user threads that used a tenth of a core or more in it, three shots 150 ms apart
// (what a busy daemon calls; a shot is the thread's last kernel entry). At most 4 rounds for each process name and 12 names, so a
// long run does not fill the log. hotsample=0 turns it off, hotsample=<n> (2..200) allows n rounds for each name. Log only.
void gts8HotSample()
{
    if (!&gts8_hot_tid || !&gts8_hot_name || !&gts8_sample_tid || !gts8_sample_process) return;
    static int limit = -1;
    if (limit < 0) {unsigned v = 1; PE_parse_boot_argn("hotsample", &v, sizeof v); limit = v < 2 ? int(v) * 4 : v > 200 ? 200 : int(v);}
    if (!limit) return;
    static char names[12][33];
    static unsigned rounds[12];
    unsigned counted = 0;   // names already counted in this report (a process may have several busy threads)
    for (unsigned i = 0; i < 4 && gts8_hot_tid[i]; ++i) {
        unsigned k = 0;
        while (k < 12 && names[k][0] && strncmp(names[k], gts8_hot_name[i], sizeof names[k])) ++k;
        if (k == 12) continue;
        if (!names[k][0]) strlcpy(names[k], gts8_hot_name[i], sizeof names[k]);
        if (!(counted & 1u << k)) {
            if (rounds[k] >= unsigned(limit)) continue;
            ++rounds[k];
            counted |= 1u << k;
        }
        for (unsigned shot = 1; shot <= 3; ++shot) {
            printf("gts8-hot: %s tid=%llu round %u shot %u\n", names[k], (unsigned long long)gts8_hot_tid[i], rounds[k], shot);
            gts8_sample_tid = gts8_hot_tid[i];
            gts8_sample_process(names[k]);
            gts8_sample_tid = 0;
            IOSleep(150);
        }
    }
}
struct Gts8MsgBuf { int magic, size, bufx, bufr; char *bufc; };
void gts8LogThread(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "gts8-log");
    uint64_t first = 0, blocks = 0;
    const char *why = "absent";
    bool open = false;
    // Started from SourceStorage (boot_log_tick) as soon as UFS runs: the root layout may still be on its way.
    for (unsigned tries = 0; tries < 60 && native_ufs_log_open && native_ufs_log_write && native_ufs_log_sync; ++tries) {
        if ((open = native_ufs_log_open(&first, &blocks, &why))) break;
        if (strcmp(why, "no root layout")) break;
        IOSleep(500);
    }
    if (!open) {
        printf("gts8-log: log window refused: %s\n", why);
        gts8_log_state = 1;
        if (&boot_log_open_refusal) boot_log_open_refusal = why;
        if (&boot_log_state) boot_log_state = 3;
        return;
    }
    if (&boot_log_state) boot_log_state = 2;
    uint8_t *header = static_cast<uint8_t *>(IOMallocZero(4096));
    if (!header) { gts8_log_state = 2; return; }
    // Append mode (default; logring=1 restores the ring dump): block 0 is a GTS8LOG2 header (sequence, bytes appended in all,
    // stream capacity, time, rounds that lost text), blocks 1.. a stream that the new message-buffer text of each round is
    // appended to, wrapping only after (blocks - 1) * 4096 bytes (32 MiB: hours of log instead of the ring's last 1 MiB, about
    // 7 minutes on this board). Only the blocks that changed are written: a few KiB a round instead of the whole 1 MiB ring.
    unsigned ringMode = 0;
    PE_parse_boot_argn("logring", &ringMode, sizeof ringMode);
    const uint64_t streamCap = (blocks - 1) * 4096;
    uint8_t *stage = ringMode == 1 ? nullptr : static_cast<uint8_t *>(IOMallocZero(1024 * 1024 + 16384));
    uint64_t appended = 0, lost = 0;
    int32_t lastIndex = -1;
    printf("gts8-log: writing the message buffer to userdata block %llu (%llu blocks, %s)\n", first, blocks,
           stage ? "append" : "ring");
    gts8_log_state = 0;
    for (;;) {
        const Gts8MsgBuf *m = static_cast<const Gts8MsgBuf *>(msgbufp);
        if (stage && m && m->bufc && m->size > 0 && m->size <= 1024 * 1024) {
            const int32_t size = m->size, index = m->bufx;
            if (index >= 0 && index < size) {
                // New text since the last round: all of the ring in order the first time, then from the last write index on.
                // More than a whole ring between two rounds cannot be told apart from less; the ring is 1 MiB, a round 2 s.
                const uint32_t off = uint32_t(appended % 4096);
                memcpy(stage, stage + 1024 * 1024 + 12288, off);   // the stream's partial last block, kept from the last round
                uint32_t n = 0;
                if (lastIndex < 0) {
                    memcpy(stage + off, m->bufc + index, size_t(size - index));
                    memcpy(stage + off + (size - index), m->bufc, size_t(index));
                    n = uint32_t(size);
                } else if (index != lastIndex) {
                    if (index > lastIndex) {
                        n = uint32_t(index - lastIndex);
                        memcpy(stage + off, m->bufc + lastIndex, n);
                    } else {
                        const uint32_t tail = uint32_t(size - lastIndex);
                        memcpy(stage + off, m->bufc + lastIndex, tail);
                        memcpy(stage + off + tail, m->bufc, size_t(index));
                        n = tail + uint32_t(index);
                    }
                }
                lastIndex = index;
                // The first round's ring holds zero bytes where it was never written: dropped by the reader.
                uint64_t pos = appended - off;   // stream position of stage[0], block aligned
                uint32_t left = n ? off + n : 0, done = 0;
                bool ok = true;
                while (left && ok) {
                    const uint64_t at = pos % streamCap;
                    uint32_t chunk = left;
                    if (at + chunk > streamCap) chunk = uint32_t(streamCap - at);
                    const uint32_t count = (chunk + 4095) / 4096;
                    if ((chunk % 4096) != 0) memset(stage + done + chunk, 0, 4096 - chunk % 4096);
                    ok = native_ufs_log_write(1 + at / 4096, count, stage + done) != 0;
                    pos += chunk; done += chunk; left -= chunk;
                }
                if (!ok) lost++;   // that round's text is missing on disk; the stream goes on after it
                appended += n;
                if (n) memcpy(stage + 1024 * 1024 + 12288, stage + ((off + n) & ~4095u), (off + n) % 4096);
                uint64_t seq = gts8_log_sequence + 1, now = mach_absolute_time();
                gts8_log_sequence = seq;
                memset(header, 0, 4096);
                memcpy(header, "GTS8LOG2", 8);
                memcpy(header + 8, &seq, 8);
                memcpy(header + 16, &appended, 8);
                memcpy(header + 24, &streamCap, 8);
                memcpy(header + 32, &now, 8);
                memcpy(header + 40, &lost, 8);
                native_ufs_log_write(0, 1, header);
                native_ufs_log_sync();
                if (&boot_log_rounds) boot_log_rounds = boot_log_rounds + 1;
            }
        } else if (!stage && m && m->bufc && m->size > 0) {
            uint32_t size = static_cast<uint32_t>(m->size);
            uint32_t count = (size + 4095) / 4096;
            if (count > blocks - 1) count = static_cast<uint32_t>(blocks - 1);
            uint64_t seq = gts8_log_sequence + 1;
            gts8_log_sequence = seq;
            uint64_t now = mach_absolute_time();
            int32_t index = m->bufx;
            memset(header, 0, 4096);
            memcpy(header, "GTS8LOG1", 8);
            memcpy(header + 8, &seq, 8);
            memcpy(header + 16, &size, 4);
            memcpy(header + 20, &index, 4);
            memcpy(header + 24, &now, 8);
            if (size % 4096) {
                // The ring's last partial block goes through a full page.
                uint8_t *tail = static_cast<uint8_t *>(IOMallocZero(4096));
                if (tail) {
                    if (count > 1) native_ufs_log_write(1, count - 1, m->bufc);
                    memcpy(tail, m->bufc + (uint64_t)(count - 1) * 4096, size - (count - 1) * 4096);
                    native_ufs_log_write(count, 1, tail);
                    IOFree(tail, 4096);
                }
            } else {
                native_ufs_log_write(1, count, m->bufc);
            }
            native_ufs_log_write(0, 1, header);
            native_ufs_log_sync();
            if (&boot_log_rounds) boot_log_rounds = boot_log_rounds + 1;
        }
        twrpCheck();
        if (gts8_log_sequence % 5 == 0) {
            // Every 10 s: what the window server asked of the display.
            printf("gts8-fb: stage=%u pm=%u/%d client=%u type=%u pid=%d swap valid=%u res=%u why=%u ok=%u rej=%u rejwhy=%u "
                   "transfer=%u st=%d bytes=%llu presented=%u retired=%u prepare=%u why=%u fail=%u frames=%u copies=%llu vsync=%u "
                   "tick %uHz armed=%llu sent=%llu idle=%llu late=%llu started=%llu\n",
                   native_legacy_stage, native_legacy_pm_stage, native_legacy_pm_status, native_legacy_client_calls,
                   native_legacy_client_type, native_legacy_client_pid, native_legacy_swap_validation_calls,
                   native_legacy_swap_validation_result, native_legacy_swap_validation_reason, native_legacy_swap_accepted_count,
                   native_legacy_swap_rejected_count, native_legacy_rej_reason, native_legacy_transfer_calls,
                   native_legacy_transfer_status, (unsigned long long)native_legacy_transfer_bytes,
                   native_legacy_presented_generation, native_legacy_retired_frames, native_legacy_prepare_calls,
                   native_legacy_prepare_reason, native_legacy_prepare_failures, native_legacy_frame_count,
                   (unsigned long long)native_legacy_copy_n, native_legacy_vsync_count, vsyncHz,
                   (unsigned long long)vsyncEvents[0], (unsigned long long)vsyncEvents[1], (unsigned long long)vsyncEvents[2],
                   (unsigned long long)vsyncEvents[3], (unsigned long long)vsyncEvents[4]);
            {
                // The Metal accelerator WindowServer looks for (IOAccelerator with MetalPluginName).
                OSDictionary *match = IOService::serviceMatching("IOAccelerator");
                IOService *accel = match ? IOService::copyMatchingService(match) : nullptr;
                OSSafeReleaseNULL(match);
                OSString *plugin = accel ? OSDynamicCast(OSString, accel->getProperty("MetalPluginName")) : nullptr;
                printf("gts8-gpu: accelerator %s plugin %s\n", accel ? accel->getMetaClass()->getClassName() : "none",
                       plugin ? plugin->getCStringNoCopy() : "-");
                OSSafeReleaseNULL(accel);
            }
            if (&native_touch_seq) {
                printf("gts8-touch: ready=%u seq=%u fingers=%u reports=%u fail=%u stage=%.32s hid=%u/%u xy=%d,%d\n",
                       &native_touch_ready ? native_touch_ready : 0, native_touch_seq, &native_touch_count ? native_touch_count : 0,
                       &native_touch_hid_reports ? native_touch_hid_reports : 0, &native_touch_fail_step ? native_touch_fail_step : 0,
                       &native_touch_stage_name ? native_touch_stage_name : "-", &native_hid_stage ? native_hid_stage : 0,
                       &native_hid_touch_status ? native_hid_touch_status : 0,
                       &native_touch_xs ? native_touch_xs[0] : -1, &native_touch_ys ? native_touch_ys[0] : -1);
            }
            {
                // USB-C host (Gts8UsbHost.cpp): controller stage, xHCI state, the MAX77705's port and VBUS, and what enumerated.
                const volatile uint32_t *u = gts8_usb_stats;
                if (u[0] || u[16])
                    printf("gts8-usb: st=%d id=%x rails=%x gdsc=%x smmu=%x/%x eud=%x phy=%x xhci=%x irq=%u cmd=%x sts=%x port=%x/%x pm=%u "
                           "dev=%u last=%04x:%04x | i2c=%d id=%x cc=%x bc=%x mode=%x chgin=%x byp=%x ilim=%x prot=%x vbus=%u on=%u "
                           "refused=%u sw=%x wdt=%u err=%u qsmmu=%x cc1=%x ccctl=%x ccw=%u int=%x fw=%x srcerr=%u autovbus=%u caught=%u boost_s=%u vb=%x iman=%x erdp=%x stale=%u bus=%x shim=%u/%u/%u/%u src=%x kick=%u/%u msd=%x vbyp=%u pmtree=%u/%u\n",
                           (int)u[0], u[1], u[2], u[3], u[4], u[31], u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[15],
                           u[13], u[14] >> 16, u[14] & 0xffff, (int)u[16], u[27], u[17], u[18], u[19], u[20], u[21], u[34], u[35],
                           u[22], u[23], u[32], u[25], u[26], u[24], u[33], u[36], u[37], u[38], u[39], u[40], u[41], u[42], u[43], u[44], u[45], u[46], u[47], u[48], u[49], u[50], u[51], u[52], u[53], u[54], u[55], u[56], u[57], u[58], u[59], u[60]);
            }
            // Wi-Fi (Gts8WifiProbe.cpp): PCIe link, MHI, firmware, interface, scan results and association.
            if (gts8_wifi_report) gts8_wifi_report();
            gts8IpiReport();
            gts8ThermWatch();
            // Every 30 s: the threads that used the most CPU time (gts8-cpu:).
            if (gts8_thread_report && gts8_log_sequence % 15 == 0) {gts8_thread_report(); gts8HotSample();}
            if (gts8_gpu_text_dump) gts8_gpu_text_dump();
            // Thread samples (about 2 KiB each round): every 10 s for the first 2 minutes, then once a minute so a long run does
            // not fill the log with them (samplefast=1 keeps every 10 s).
            static int sampleFast = -1;
            if (sampleFast < 0) {unsigned v = 0; sampleFast = PE_parse_boot_argn("samplefast", &v, sizeof v) && v == 1;}
            if (gts8_sample_process && (sampleFast || gts8_log_sequence <= 60 || gts8_log_sequence % 30 == 0)) {
                gts8_sample_process("WindowServer");
                gts8_sample_process("loginwindow");
                static char extra[32]; static bool parsed;
                if (!parsed) { parsed = true; if (!PE_parse_boot_argn("gts8-sample", extra, sizeof(extra))) extra[0] = 0; }
                if (extra[0]) gts8_sample_process(extra);
            }
        }
        IOSleep(2000);
    }
}
}
extern "C" void gts8_log_start(void)
{
    static bool started;
    unsigned enabled = 0;
    if (started || !PE_parse_boot_argn("log", &enabled, sizeof enabled) || enabled != 1) return;
    started = true;
    thread_t thread = THREAD_NULL;
    if (kernel_thread_start(gts8LogThread, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
void native_legacy_display_late_probe(void);
// en0 (Gts8Ethernet.cpp, ethernet=1): the MAC TimeSync's clock identifier is made from; clocksyncd, and WindowServer behind it, wait for it.
extern "C" void gts8_ethernet_probe(void);
// The Adreno 730 (Gts8GpuProbe.cpp, gts8-gpu=<mode>): on iPadOS the touch start calls it; macOS has no touch probe, so it starts here.
extern "C" void gts8_gpu_probe(unsigned mode);
extern "C" void gts8_gpu_firmware_preload(void);
extern "C" volatile uint32_t armcpu_smp_running;   // ArmCpu.cpp
static unsigned gts8GpuMode;
extern "C" struct vnode *rootvnode;
extern "C" volatile uint32_t gts8_gpu_wait_root_ms;
volatile uint32_t gts8_gpu_wait_root_ms;
static void gts8GpuThread(void *, wait_result_t) {
    // gts8wifi macOS v28: started here in bsd_autoconf, the GPU bring-up overlapped the root media's publication and the root wait
    // timed out (Waiting on IOMedia ...). Start it once the root is mounted (at most 120 s), then 2 s later.
    for (unsigned i = 0; i < 1200 && !rootvnode; ++i) { IOSleep(100); gts8_gpu_wait_root_ms = (i + 1) * 100; }
    IOSleep(2000);
    // As on iPadOS (Gts8TouchProbe.cpp): with smp=1 the GMU cold start timed out while the secondary cores were still coming up;
    // wait for them (cpus-1, ArmCpu's count), at most 3 s.
    unsigned smp = 0;
    if (PE_parse_boot_argn("smp", &smp, sizeof(smp)) && smp) {
        unsigned cpus = 8;
        PE_parse_boot_argn("cpus", &cpus, sizeof(cpus));
        const unsigned want = cpus > 1 && cpus <= 8 ? cpus - 1 : 7;
        for (unsigned i = 0; i < 300 && armcpu_smp_running < want; ++i) IOSleep(10);
    }
    printf("gts8-gpu: bring-up mode %u (root after %u ms)\n", gts8GpuMode, gts8_gpu_wait_root_ms);
    gts8_gpu_probe(gts8GpuMode);
    printf("gts8-gpu: bring-up returned\n");
    thread_terminate(current_thread());
}
static void gts8GpuStart(void) {
    unsigned mode = 0;
    if (!PE_parse_boot_argn("gts8-gpu", &mode, sizeof(mode)) || !mode) return;
    // The firmware comes from the boot payload's GPU addon. boot-payload-release=1 returns the addon's memory to the VM at the Data
    // mount (payload-addon-release.patch, in load_init_program); this runs in bsd_init, before it, so the copy is taken now.
    gts8_gpu_firmware_preload();
    gts8GpuMode = mode;
    thread_t thread = THREAD_NULL;
    if (kernel_thread_start(gts8GpuThread, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
// Touch (macOS): the HID device (HidInputProbe27.cpp, offline-hid-input=1 offline-hid-home=1 touch-hid=1) and the NT36523 touch
// controller (Gts8TouchProbe.cpp, native-touch=1), on their own thread: the HID start waits up to 5 s for IOHIDResource.
int native_hid_input_probe(void);
extern "C++" bool touchProbeStart(void);
extern volatile uint32_t native_touch_fail_step;
extern "C" volatile uint32_t gts8_input_done;
volatile uint32_t gts8_input_done;
static void gts8InputThread(void *, wait_result_t) {
    const int hid = native_hid_input_probe();
    unsigned touch = 0;
    if (PE_parse_boot_argn("native-touch", &touch, sizeof(touch)) && touch == 1) {
        const bool started = touchProbeStart();
        IOLog("gts8 touch: hid %d, touch controller %s (step %u)\n", hid, started ? "started" : "not started", native_touch_fail_step);
    }
    __atomic_store_n(&gts8_input_done, 1u, __ATOMIC_RELEASE);
    thread_terminate(current_thread());
}
// Bluetooth M0 (Gts8BluetoothProbe.cpp, bluetooth=1): its firmware is copied from the addon now; the bring-up thread waits for
// gts8_input_done (the touch start configures the same apps SMMU stream table).
extern "C" void gts8_bluetooth_start(void);
// USB-C host (Gts8UsbHost.cpp, gts8-usb=1): its thread waits for gts8_input_done and the root mount.
extern "C" void gts8_usb_start(void);
// Wi-Fi (Gts8WifiProbe.cpp, gts8-wifi=<n>): its firmware is copied from the addon now; the bring-up thread waits for gts8_input_done.
extern "C" void gts8_wifi_start(void) __attribute__((weak_import));
// Camera tables (Gts8TouchProbe.cpp, gts8-cam=3): copied from the addon now, before boot-payload-release.
extern "C" void gts8_camera_preload(void) __attribute__((weak_import));
// Built-in speakers, step 1 (Gts8Audio.cpp, gts8-aud=<bits>): amplifier IDs and the ADSP state, on its own thread.
extern "C" void gts8_audio_start(void) __attribute__((weak_import));
// Panel brightness (Gts8Backlight.cpp, gts8-bl, on by default): the boot level over DSI and the CoreBrightness service.
extern "C" void gts8_backlight_start(void);
void native_legacy_display_late_probe(void) {
    gts8_log_start();
    gts8_backlight_start();
    gts8_ethernet_probe();
    gts8GpuStart();
    gts8ThermStart();   // before any board driver: the CPU frequency ceilings and the thermal governor
    gts8_bluetooth_start();
    gts8_usb_start();
    if (gts8_wifi_start) gts8_wifi_start();
    if (gts8_camera_preload) gts8_camera_preload();
    if (gts8_audio_start) gts8_audio_start();
    {thread_t thread = THREAD_NULL; if (kernel_thread_start(gts8InputThread, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);}
    // gts8wifi: no board drivers start here. The key store (native_keystore_probe) is published by BootWatchdogPolicy.c on macOS;
    // buttons, CPU frequency, Wi-Fi and audio are not built for macOS yet; Bluetooth is at M0 (bluetooth=1), USB host with gts8-usb=1.
    // gts8wifi: gts8-late-graphics=1 loads IOMobileGraphicsFamily and registers the display here, after the root media are published,
    // instead of in bsd_init (offline-mobile-graphics-load=1): loaded that early, the family's start-up left the UFS media unmatched
    // (IOMedia busy, the root wait timed out at stage=media publication, display stage 3).
    {
        unsigned late=0;PE_parse_boot_argn("gts8-late-graphics",&late,sizeof(late));
        if(late==1 && !pendingLegacyDisplay && !native_legacy_stage) {
            if(OSKextLoadKextWithIdentifier("com.apple.iokit.IOMobileGraphicsFamily")==KERN_SUCCESS)native_legacy_display_probe();
        }
    }
    IOService *display=pendingLegacyDisplay;if(!display){native_legacy_display_checkpoint();return;}pendingLegacyDisplay=nullptr;
    native_legacy_surface_status=OSKextLoadKextWithIdentifier("com.apple.iokit.IOSurface");
    // The IOSurface root service: iOS and iPadOS name it IOCoreSurfaceRoot; macOS leaves it unnamed, so its name is its class,
    // IOSurfaceRoot. IONameMatch takes either.
    OSDictionary *matching=OSDictionary::withCapacity(1);
    {
        const OSObject *names[]={OSString::withCString("IOCoreSurfaceRoot"),OSString::withCString("IOSurfaceRoot")};
        OSArray *list=names[0] && names[1]?OSArray::withObjects(names,2):nullptr;
        if(!matching || !list || !matching->setObject(gIONameMatchKey,list))OSSafeReleaseNULL(matching);
        OSSafeReleaseNULL(list);
        for(const OSObject *name:names)if(name)name->release();
    }
    IOService *surface=matching?IOService::waitForMatchingService(matching,5000000000ULL):nullptr;
    native_legacy_surface_found=surface!=nullptr;OSSafeReleaseNULL(surface);OSSafeReleaseNULL(matching);
    PE_Video video={};
    if(!native_legacy_surface_status && native_legacy_surface_found && !PE_current_console(&video)
        && video.v_baseAddr && video.v_width && video.v_height && video.v_depth==32
        && !video.v_rotate && video.v_width<=16384 && video.v_height<=16384
        && video.v_rowBytes>=video.v_width*4 && video.v_rowBytes<=UINT64_MAX/video.v_height) {
        native_legacy_video_base=video.v_baseAddr;native_legacy_video_bytes=video.v_rowBytes*video.v_height;
        // A real firmware framebuffer resource, with addresses and extent
        // obtained from the actual GOP handoff. It has no invented compatible,
        // display list, panel timing, GPU/fence completion or vendor registers.
        // A plain service: an IOPlatformDevice expects the platform expert as its provider (compareName calls it), not the resources.
        native_legacy_stage=4;IOService *nub=new IOService;
        native_legacy_nub=(uintptr_t)nub;bool nubAttached=false,nubStarted=false,attached=false,started=false;
        IORegistryEntry *displayTreeParent=nullptr;bool dtAttached=false;
        IOService *parent=IOService::getResourceService();
        IODeviceMemory *memory=IODeviceMemory::withRange(video.v_baseAddr,video.v_rowBytes*video.v_height);
        OSArray *ranges=OSArray::withCapacity(1);
        if(nub && memory && ranges && parent && nub->init()) {
            ranges->setObject(memory);nub->setDeviceMemory(ranges);nub->setName("NativeGOPFramebuffer");
            // macOS: the panel's density (Galaxy Tab S8, 11 inch, 1600 x 2560: 274 dots per inch), which the framebuffer reports as its
            // dot pitch and turns into the display's physical size. Without one WindowServer sees a 0 x 0 inch panel and makes the
            // unscaled mode the default (sheng macOS run40); with it the default is the 2x mode, 800 x 1280 points.
            {
                const uint32_t dotsPerInch=274;
                if(OSData *pitch=OSData::withBytes(&dotsPerInch,sizeof(dotsPerInch))){nub->setProperty("dot-pitch",pitch);pitch->release();}
            }
            nubAttached=nub->attach(parent);if(nubAttached)nubStarted=nub->start(parent);
            if(nubStarted) {
                unsigned phase=0;PE_parse_boot_argn("offline-legacy-phase",&phase,sizeof(phase));
                if(phase==4) {
                    // This is the actually implemented GOP display subsystem,
                    // attached to its real firmware framebuffer memory resource.
                    // No Apple/vendor compatible or panel timing is supplied.
                    displayTreeParent=IORegistryEntry::fromPath("/arm-io",gIODTPlane);
                    const char type[]="display-subsystem";OSData *data=OSData::withBytes(type,sizeof(type));
                    if(displayTreeParent && data && nub->setProperty("device_type",data)) {
                        nub->setName("gop-display",gIODTPlane);dtAttached=nub->attachToParent(displayTreeParent,gIODTPlane);
                    }
                    OSSafeReleaseNULL(data);native_legacy_dt_attached=dtAttached;
                }
                if(phase==3) {
                    IOService *presenter=native_gop_presenter_create();bool presenterAttached=false;
                    if(presenter && presenter->init() && (presenterAttached=presenter->attach(nub)) && presenter->start(nub)) {
                        // Explicit own transport service only. The incomplete
                        // original framebuffer backend is never published.
                        activeGOPPresenter=presenter;activeGOPNub=nub;nub=nullptr;nubAttached=false;nubStarted=false;
                    } else {if(presenterAttached)presenter->detach(nub);OSSafeReleaseNULL(presenter);}
                } else {
                    SInt32 score=0;native_legacy_probe_match=(phase!=4 || dtAttached) && display->probe(nub,&score)==display;
                    if(native_legacy_probe_match)attached=display->attach(nub);
                    if(attached){native_legacy_stage=5;started=display->start(nub);native_legacy_start_result=started;}
                    if(started && phase==4) {
                        activeLegacyDisplay=display;activeGOPNub=nub;native_legacy_stage=10;
                        {
                            // gts8wifi macOS: no touch or keyboard yet, so the system sees no input and the window server darkens the
                            // display (a blank swap) soon after the desktop shows. gts8-display-awake=1 holds a driver assertion that
                            // prevents display sleep, as caffeinate -d does.
                            unsigned awake=0;
                            if(PE_parse_boot_argn("gts8-display-awake",&awake,sizeof(awake)) && awake==1) {
                                IOPMrootDomain *root=IOService::getPMRootDomain();
                                IOPMDriverAssertionID id=root?root->createPMAssertion(kIOPMDriverAssertionPreventDisplaySleepBit,
                                    kIOPMDriverAssertionLevelOn,display,"gts8wifi: no input devices yet"):0;
                                printf("gts8-fb: display sleep assertion %llu\n",(unsigned long long)id);
                            }
                        }
                        {
                            unsigned gpu=0;PE_parse_boot_argn("fb-gpu",&gpu,sizeof gpu);
                            if(gpu==1) {
                                IOService *handoff=native_gop_presenter_create();
                                // Not a child of the display subsystem's node: the original display code enumerates that node's children (int-075/077:
                                // SpringBoard found no display and crashed with the presenter attached there, registered or not).
                                IOService *home=IOService::getResourceService();
                                bool handoffAttached=false;
                                if(handoff && home)native_gop_presenter_set_source(handoff,nub);
                                if(handoff && home && handoff->init() && (handoffAttached=handoff->attach(home)) && handoff->start(home))gpuHandoffPresenter=handoff;
                                else {if(handoffAttached)handoff->detach(home);OSSafeReleaseNULL(handoff);}
                            }
                        }
                        finishUnitScalePolicy(true);
                        OSSafeReleaseNULL(displayTreeParent);
                        native_legacy_display_checkpoint();return;
                    }
                }
            }
        }
        native_legacy_stage=6;finishUnitScalePolicy(false);
        if(started)display->stop(nub);if(attached)display->detach(nub);
        if(dtAttached)nub->detachFromParent(displayTreeParent,gIODTPlane);
        if(nubStarted)nub->stop(parent);if(nubAttached)nub->detach(parent);
        OSSafeReleaseNULL(ranges);OSSafeReleaseNULL(memory);OSSafeReleaseNULL(nub);
        OSSafeReleaseNULL(displayTreeParent);
    }
    native_legacy_stage=7;display->release();native_legacy_released=1;native_legacy_stage=8;
    native_legacy_display_checkpoint();
}
}
