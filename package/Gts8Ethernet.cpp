// SPDX-License-Identifier: BSD-2-Clause-Patent
// macOS (gts8wifi): the board's network interface en0, an IOEthernetController of the original IONetworkingFamily (SDK headers;
// scripts/build-gop-legacy-display-27.py checks its vtable against the collection's, net-ether-<build>.json). UniXNU-sheng's
// package/ShengEthernet.cpp without the Wi-Fi module: a plain Ethernet controller whose link is reported up while the interface
// is enabled and whose transmitted frames are dropped (counted as output drops). Nothing is ever received.
//
// Why macOS needs it: IOTimeSyncFamily makes the TimeSync clock identifier from the MAC of an IOEthernetInterface or
// IO80211Interface; without one clocksyncd never gets a clock, and WindowServer (QuartzCore's TimeSync clock,
// +[TSSyncEntityManager sharedSyncEntityManager]) waits on clocksyncd, and loginwindow on WindowServer.
//
// The address is locally administered and unicast, made from /chosen/unique-chip-id (FNV-1a, as sheng's WifiProbe.cpp does).
#include <IOKit/IOLib.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/OSKextLib.h>
#include <pexpert/pexpert.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <kern/thread.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-anon-enum-enum-conversion"   // the family's headers mix anonymous enums
#define __PRIVATE_SPI__   // the shipped family uses IONetworkController's reserved slots 2-5 (outputStart ... networkInterfaceNotification)
#include <IOKit/network/IOEthernetController.h>
#include <IOKit/network/IOEthernetInterface.h>
#include <IOKit/network/IONetworkMedium.h>
#include <IOKit/network/IOOutputQueue.h>   // kIOReturnOutputDropped
#pragma clang diagnostic pop

// The subclass below is allocated with the size these headers give; the build passes the collection's.
static_assert(sizeof(IOEthernetController) == GTS8_ETHERNET_CONTROLLER_SIZE, "IOEthernetController as the collection has it");
static_assert(sizeof(IOEthernetInterface) == GTS8_ETHERNET_INTERFACE_SIZE, "IOEthernetInterface as the collection has it");

extern kmod_info_t g_kernel_kmod_info;
extern "C" void gts8_ethernet_static_init(void) __asm__("__GLOBAL__sub_I_Gts8Ethernet.cpp");
// Result of the probe: 0 not run, 1 started, negative: the step that failed.
extern "C" volatile int gts8_ethernet_state = 0;

namespace {

// FNV-1a of /chosen/unique-chip-id, locally administered, unicast.
bool boardAddress(uint8_t m[6]) {
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    OSData *id = chosen ? OSDynamicCast(OSData, chosen->getProperty("unique-chip-id")) : nullptr;
    uint64_t seed = 0;
    if (id && id->getLength() >= sizeof seed) memcpy(&seed, id->getBytesNoCopy(), sizeof seed);
    OSSafeReleaseNULL(chosen);
    // No chip id: a fixed seed still gives a valid, stable locally administered address.
    if (!seed) seed = 0x67747338ull;   // "gts8"
    uint64_t h = 0xcbf29ce484222325ull;
    for (unsigned i = 0; i < 8; ++i) h = (h ^ ((seed >> (8 * i)) & 0xff)) * 0x100000001b3ull;
    for (unsigned i = 0; i < 6; ++i) m[i] = (uint8_t)(h >> (8 * i));
    m[0] = (uint8_t)((m[0] & 0xfe) | 0x02);
    return true;
}

}  // namespace

class Gts8Ethernet : public IOEthernetController {
    OSDeclareDefaultStructors(Gts8Ethernet)
    IOEthernetInterface *interface = nullptr;
    const IONetworkMedium *medium = nullptr;
    uint8_t address[6] = {};
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    // The family's start waits for IOBSD unless the controller says not to; that wait needs IOResources matched, which it is not while
    // this controller, attached to IOResources, is being started there (a random boot deadlock).
    UInt32 getFeatures() const override { return kIONetworkFeatureNoBSDWait; }
    IOReturn getHardwareAddress(IOEthernetAddress *out) override {
        if (!out) return kIOReturnBadArgument;
        memcpy(out->bytes, address, sizeof address);
        return kIOReturnSuccess;
    }
    IOReturn enable(IONetworkInterface *) override {
        setLinkStatus(kIONetworkLinkValid | kIONetworkLinkActive, medium, 1000ULL * 1000 * 1000);
        return kIOReturnSuccess;
    }
    IOReturn disable(IONetworkInterface *) override {
        setLinkStatus(kIONetworkLinkValid, nullptr);
        return kIOReturnSuccess;
    }
    // No carrier behind the link: every frame is consumed and counted as dropped.
    UInt32 outputPacket(mbuf_t packet, void *) override {
        freePacket(packet);
        return kIOReturnOutputDropped;
    }
    IOReturn setPromiscuousMode(bool) override { return kIOReturnSuccess; }
    IOReturn setMulticastMode(bool) override { return kIOReturnSuccess; }
    IOReturn setMulticastList(IOEthernetAddress *, UInt32) override { return kIOReturnSuccess; }
};

OSDefineMetaClassAndStructors(Gts8Ethernet, IOEthernetController)

bool Gts8Ethernet::start(IOService *provider)
{
    if (!boardAddress(address) || !IOEthernetController::start(provider)) return false;
    OSDictionary *media = OSDictionary::withCapacity(1);
    IONetworkMedium *auto1g = IONetworkMedium::medium(kIOMediumEthernetAuto, 1000ULL * 1000 * 1000);
    bool ok = media && auto1g && IONetworkMedium::addMedium(media, auto1g) && publishMediumDictionary(media);
    medium = ok ? IONetworkMedium::getMediumWithType(getMediumDictionary(), auto1g->getType()) : nullptr;
    OSSafeReleaseNULL(auto1g);
    OSSafeReleaseNULL(media);
    if (!ok || !medium) return false;
    setProperty("IOBuiltin", true);
    if (!attachInterface(reinterpret_cast<IONetworkInterface **>(&interface), false)) return false;
    interface->registerService();
    return true;
}

void Gts8Ethernet::stop(IOService *provider)
{
    if (interface) {detachInterface(interface); OSSafeReleaseNULL(interface);}
    IOEthernetController::stop(provider);
}

namespace {

void worker(void *, wait_result_t)
{
    // IONetworkingFamily has no personality on this board; loading it runs its constructors before this class registers.
    const OSReturn loaded = OSKextLoadKextWithIdentifier("com.apple.iokit.IONetworkingFamily");
    if (loaded != kOSReturnSuccess && loaded != kOSKextReturnStartStopError) {gts8_ethernet_state = -1; thread_terminate(current_thread());}
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {gts8_ethernet_state = -2; thread_terminate(current_thread());}
    gts8_ethernet_static_init();
    if (OSMetaClass::postModLoad(handle)) {gts8_ethernet_state = -3; thread_terminate(current_thread());}
    Gts8Ethernet *controller = OSTypeAlloc(Gts8Ethernet);
    IOService *parent = IOService::getResourceService();
    bool attached = false;
    if (!controller || !controller->init(nullptr) || !parent) gts8_ethernet_state = -4;
    else if (!(attached = controller->attach(parent))) gts8_ethernet_state = -5;
    else if (!controller->start(parent)) gts8_ethernet_state = -6;
    else {controller->registerService(); controller->retain(); gts8_ethernet_state = 1;}   // kept for the life of the system
    if (gts8_ethernet_state != 1) {
        if (attached) controller->detach(parent);
        IOLog("Gts8Ethernet: not started (%d)\n", gts8_ethernet_state);
    } else IOLog("Gts8Ethernet: en0 started\n");
    OSSafeReleaseNULL(controller);
    thread_terminate(current_thread());
}

}  // namespace

// The board entry (LegacyDisplayProbe27.cpp's late probe), macOS only: ethernet=1.
extern "C" void gts8_ethernet_probe(void)
{
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("ethernet", &enabled, sizeof enabled) || enabled != 1) return;
    thread_t thread = nullptr;
    if (kernel_thread_start(worker, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
