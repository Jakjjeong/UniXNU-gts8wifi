// SPDX-License-Identifier: BSD-2-Clause-Patent
// gts8wifi macOS 27.3 (26C5035r): starts the touch screen's HID device (drivers/ShengHidInput NativeHidInput.cpp, compiled against the
// public IOHIDFamily headers and bound to the collection's original IOHIDDevice by scripts/build-gop-legacy-display-27.py). After
// UniXNU-sheng's package/HidInputProbe.cpp (macOS: offline-hid-input=1 offline-hid-home=1 touch-hid=1); the iPadOS 17 build keeps
// package/HidInputProbe.cpp.
//
// WindowServer pairs a touch screen with the display whose UUID is the digitizer's "displayUUID" (WSHIDDisplayEventListener::
// handle_digitizer_added); the framebuffer publishes that UUID as IOMFBUUID (NativeLegacyDisplay.cpp containerID). It is made here the
// same way and set on the device, its event service and the service's interface.
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSKext.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <mach/kmod.h>
extern kmod_info_t g_kernel_kmod_info;
extern "C" void native_hid_static_init(void) __asm__("__GLOBAL__sub_I_NativeHidInput.cpp");
extern "C" IOService *native_hid_input_allocate(void);
extern "C" IOService *native_hid_buttons_allocate(void);
extern "C" {
extern kern_return_t OSKextLoadKextWithIdentifier(const char *);
volatile uint32_t native_hid_stage, native_hid_resource_found;
volatile int native_hid_load_status = -1;
volatile int native_hid_matching_load_status = -1;
volatile uint32_t native_hid_class_sizes[5];
volatile int native_hid_input_meta_status = -1;
volatile uint64_t native_hid_input_object;
volatile uint32_t native_hid_input_events[8];
volatile int native_hid_input_results[8] = {-1, -1, -1, -1, -1, -1, -1, -1};
// Read by the touch probe's diagnostic (Gts8TouchProbe.cpp): no separate touch-only device on macOS.
volatile uint32_t native_hid_touch_status;
// 1: displayUUID published on the event service.
volatile uint32_t native_hid_display_uuid_published;

// No scripted Home presses on this board.
bool native_hid_input_requested(void) { return false; }

void native_hid_input_observed(unsigned event, int result) {
    if (event < 8) { native_hid_input_events[event] = native_hid_input_events[event] + 1; native_hid_input_results[event] = result; }
}

// The framebuffer's IOMFBUUID: FNV-1a of /chosen/unique-chip-id, then of the label, name-based UUID (NativeLegacyDisplay.cpp containerID).
static void displayUuid(char text[37]) {
    uint64_t seed = 0;
    if (IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane)) {
        OSData *id = OSDynamicCast(OSData, chosen->getProperty("unique-chip-id"));
        if (id && id->getLength() >= sizeof(seed)) memcpy(&seed, id->getBytesNoCopy(), sizeof(seed));
        chosen->release();
    }
    static const char label[] = "builtin-display-container";
    uint8_t u[16];
    uint64_t h = 0xcbf29ce484222325ull;
    for (unsigned i = 0; i < 8; ++i) h = (h ^ ((seed >> (8 * i)) & 0xff)) * 0x100000001b3ull;
    for (unsigned half = 0; half < 2; ++half) {
        for (const char *c = label; *c; ++c) h = (h ^ (uint8_t)*c) * 0x100000001b3ull;
        h = (h ^ half) * 0x100000001b3ull;
        for (unsigned i = 0; i < 8; ++i) u[half * 8 + i] = (uint8_t)(h >> (8 * i));
    }
    u[6] = (uint8_t)((u[6] & 0x0f) | 0x50); u[8] = (uint8_t)((u[8] & 0x3f) | 0x80);
    snprintf(text, 37, "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X", u[0], u[1], u[2], u[3], u[4], u[5], u[6],
             u[7], u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
}

static IORegistryEntry *findEventDriver(IORegistryEntry *parent, unsigned depth) {
    if (!depth) return nullptr;
    OSIterator *it = parent->getChildIterator(gIOServicePlane);
    if (!it) return nullptr;
    IORegistryEntry *found = nullptr;
    while (OSObject *child = it->getNextObject()) {
        IORegistryEntry *entry = OSDynamicCast(IORegistryEntry, child);
        if (!entry) continue;
        if (entry->metaCast("IOHIDEventDriver")) { found = entry; break; }
        if ((found = findEventDriver(entry, depth - 1))) break;
    }
    it->release();
    return found;
}
static bool hasDigitizerPair(IORegistryEntry *driver) {
    OSObject *pageValue = driver->copyProperty("PrimaryUsagePage");
    OSObject *usageValue = driver->copyProperty("PrimaryUsage");
    OSNumber *page = OSDynamicCast(OSNumber, pageValue);
    OSNumber *usage = OSDynamicCast(OSNumber, usageValue);
    bool paired = page && usage && page->unsigned32BitValue() == 0x0d && usage->unsigned32BitValue() == 4;
    OSSafeReleaseNULL(usageValue);
    OSSafeReleaseNULL(pageValue);
    return paired;
}
// The event service (and its interface) as a built-in touch screen of the display: Digitizer/Touch Screen usage pair, Built-In,
// DisplayIntegrated, and the display's UUID.
// touch-pointer=1 (NativeHidInput.cpp): the device is a Generic Desktop/Mouse first; its usage pair stays the driver's own and only the
// display's UUID is added.
static bool pointerMode(void) {
    unsigned pointer = 0;
    return PE_parse_boot_argn("touch-pointer", &pointer, sizeof(pointer)) && pointer == 1;
}
static void publishDigitizer(IORegistryEntry *driver) {
    char uuid[37];
    displayUuid(uuid);
    IORegistryEntry *entries[2] = {driver, driver->getParentEntry(gIOServicePlane)};
    const bool pointer = pointerMode();
    for (IORegistryEntry *entry : entries) {
        if (!entry) continue;
        if (pointer) { entry->setProperty("displayUUID", uuid); continue; }
        entry->setProperty("Built-In", kOSBooleanTrue);
        entry->setProperty("DisplayIntegrated", kOSBooleanTrue);
        entry->setProperty("PrimaryUsagePage", (unsigned long long)0x0d, 32);
        entry->setProperty("PrimaryUsage", (unsigned long long)4, 32);
        entry->setProperty("displayUUID", uuid);
    }
    native_hid_display_uuid_published = 1;
}
// The event driver publishes its own usage pair after it starts; the window server caches what it sees first. Checked every 2 ms until
// the service has been registered for 10 s, at most 180 s (sheng's digitizerPairGuard).
static void digitizerPairGuard(void *context, wait_result_t) {
    IORegistryEntry *device = static_cast<IORegistryEntry *>(context);
    unsigned stopAt = 180000;
    for (unsigned ms = 0; ms < stopAt; ms += 2) {
        if (IORegistryEntry *driver = findEventDriver(device, 4)) {
            if (device->getProperty("Built-In") && ((!pointerMode() && !hasDigitizerPair(driver)) || !driver->getProperty("displayUUID"))) {
                publishDigitizer(driver);
                IOLog("[hid] digitizer usage pair and displayUUID published at +%u ms\n", ms);
            }
            IOService *service = OSDynamicCast(IOService, driver);
            if (stopAt == 180000 && service && (service->getState() & kIOServiceRegisteredState) && ms + 10000 < stopAt) stopAt = ms + 10000;
        }
        IOSleep(2);
    }
    device->release();
    thread_terminate(current_thread());
}
// NativeHidInput's once-a-second tick, with its event driver (or the device while none has attached).
void native_hid_live_checkpoint(IORegistryEntry *entry) {
    if (!entry) return;
    IORegistryEntry *driver = entry->metaCast("IOHIDEventDriver") ? entry : findEventDriver(entry, 4);
    static IORegistryEntry *publishedFor;
    if (driver && (publishedFor != driver || (!pointerMode() && !hasDigitizerPair(driver)))) {
        publishedFor = driver;
        publishDigitizer(driver);
    }
}

// From native_legacy_display_late_probe (LegacyDisplayProbe27.cpp): offline-hid-input=1 and offline-hid-home=1 start the device;
// touch-hid=1 gives it the ten-finger touch screen collection fed by the touch probe (native-touch=1).
int native_hid_input_probe(void) {
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("offline-hid-input", &enabled, sizeof(enabled)) || enabled != 1) return 1;
    if (native_hid_stage) return 1;
    native_hid_stage = 1;
    native_hid_load_status = OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDFamily");
    if (!native_hid_load_status)
        native_hid_matching_load_status = OSKext::loadKextWithIdentifier("com.apple.iokit.IOHIDEventDriver", true, false, kOSKextExcludeNone,
                                                                         kOSKextExcludeNone, nullptr);
    native_hid_stage = 2;
    const char *names[] = {"IOHIDUserDevice", "IOHIDEventDriver", "IOHIDEventService", "IOHIDResourceDeviceUserClient", "IOHIDDevice"};
    for (unsigned i = 0; i < 5; ++i) {
        const OSSymbol *name = OSSymbol::withCString(names[i]);
        const OSMetaClass *meta = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
        if (meta) native_hid_class_sizes[i] = meta->getClassSize();
        OSSafeReleaseNULL(name);
    }
    int result = 2;
    if (native_hid_load_status == 0) {
        OSDictionary *match = IOService::serviceMatching("IOHIDResource");
        IOService *resource = match ? IOService::waitForMatchingService(match, 5000000000ULL) : nullptr;
        native_hid_resource_found = resource != nullptr;
        unsigned home = 0;
        PE_parse_boot_argn("offline-hid-home", &home, sizeof(home));
        // 208: the original IOHIDDevice instance size of the 26C5035r collection (hid-device-26C5035r.json), the size the build checks.
        if (resource && home == 1 && native_hid_class_sizes[4] == 208) {
            void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
            if (handle) {
                native_hid_static_init();
                native_hid_input_meta_status = OSMetaClass::postModLoad(handle);
                if (!native_hid_input_meta_status) {
                    IOService *device = native_hid_input_allocate();
                    native_hid_input_object = (uintptr_t)device;
                    bool valid = device && device->metaCast("IOHIDDevice") && device->init();
                    if (valid) {
                        char uuid[37];
                        displayUuid(uuid);
                        device->setProperty("displayUUID", uuid);
                    }
                    native_hid_input_observed(0, valid ? 0 : kIOReturnError);
                    bool attached = valid && device->attach(resource);
                    native_hid_input_observed(1, attached ? 0 : kIOReturnError);
                    bool started = attached && device->start(resource);
                    if (!started) {
                        native_hid_input_observed(7, kIOReturnError);
                        if (attached) device->detach(resource);
                        OSSafeReleaseNULL(device);
                        native_hid_input_object = 0;
                        result = 4;
                    } else {
                        device->retain();
                        thread_t guard = nullptr;
                        if (kernel_thread_start(digitizerPairGuard, device, &guard) == KERN_SUCCESS) thread_deallocate(guard);
                        else device->release();
                        result = 0;
                    }
                    // The hardware buttons (Gts8Keys.cpp, gts8-keys=0 turns them off): their own keyboard + consumer device, because the
                    // touch-pointer device above has no consumer collection.
                    unsigned keys = 1;
                    PE_parse_boot_argn("gts8-keys", &keys, sizeof(keys));
                    if (keys) {
                        IOService *buttons = native_hid_buttons_allocate();
                        const bool valid = buttons && buttons->init();
                        const bool attached = valid && buttons->attach(resource);
                        const bool started = attached && buttons->start(resource);
                        if (!started) {
                            if (attached) buttons->detach(resource);
                            OSSafeReleaseNULL(buttons);
                        }
                        IOLog("gts8-keys: buttons HID device (consumer keys + keyboard for the lock shortcut; consumer only with gts8-keys-lock=0) %s\n", started ? "started" : valid ? "NOT started" : "NOT created");
                    }
                } else result = 3;
            }
        }
        OSSafeReleaseNULL(resource);
        OSSafeReleaseNULL(match);
    }
    native_hid_stage = 3;
    IOLog("[hid] macOS HID device: load %d/%d resource %u size %u meta %d result %d\n", native_hid_load_status,
          native_hid_matching_load_status, native_hid_resource_found, native_hid_class_sizes[4], native_hid_input_meta_status, result);
    return result;
}
}
