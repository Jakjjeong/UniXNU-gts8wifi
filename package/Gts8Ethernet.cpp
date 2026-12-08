// SPDX-License-Identifier: BSD-2-Clause-Patent
// macOS (gts8wifi): the board's network interface en0, an IOEthernetController of the original IONetworkingFamily (SDK headers;
// scripts/build-gop-legacy-display-27.py checks its vtable against the collection's, net-ether-<build>.json). UniXNU-sheng's
// package/ShengEthernet.cpp without the Wi-Fi module: a plain Ethernet controller whose link is reported up while the interface
// is enabled. With an Android phone in USB tethering (Remote NDIS, for which macOS has no driver) behind the USB host, en0's frames go
// to the phone and the phone's come in; without one, transmitted frames are dropped (counted as output drops) and nothing is received.
//
// USB tethering (rndis=0 turns it off): a thread looks every 2 s for an IOUSBHostInterface of the RNDIS control classes and the data
// interface (class 10) of the same device, opens both, starts RNDIS and then reads bulk transfers until one fails (unplugged, tethering off);
// a second thread sends and a third reads the control interface's notifications, as every host does (a phone stopped taking data after 10
// to 15 s when nobody read them and en0 kept its own address, v156/v158a; which of the two it was is not known). en0 takes the address the
// phone gives its host. Nothing is sent in the first 4 s. Often the phone still took exactly 14 frames and then nothing (v156, v158a, v169), while
// other sessions with it ran for gigabytes; starting RNDIS again did not help, plugging it in again did. So when sending times out three times
// in a row the data interface is set up anew, and the second time the phone is reset and enumerated again. All transfers are synchronous calls of the original IOUSBHostFamily, by address (usb-client-<build>.json: no
// header of that family is needed). en0's link goes down and up when a phone comes or goes, so that macOS asks for an address again.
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
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOUserClient.h>
#include <sys/errno.h>
#include <libkern/c++/OSNumber.h>
#include <sys/kpi_mbuf.h>
#include <net/kpi_interface.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSArray.h>
#include <IOKit/IOCatalogue.h>
#include "Gts8Rndis.h"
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

// Functions of the collection, as methods with the object first. Stubs by scripts/build-gop-legacy-display-27.py.
struct Gts8UsbRequest {uint8_t type, request; uint16_t value, index, length;} __attribute__((packed));
extern "C" {
const uint8_t *gts8_usb_configuration(IOService *interface);
OSObject *gts8_usb_copy_pipe(IOService *interface, uint8_t address);
IOReturn gts8_usb_request(IOService *interface, Gts8UsbRequest *request, void *data, uint32_t *done, uint32_t timeoutMs);
IOReturn gts8_usb_io(OSObject *pipe, IOMemoryDescriptor *data, uint32_t length, uint32_t *done, uint32_t timeoutMs);
IOReturn gts8_usb_abort(OSObject *pipe, IOOptionBits options, IOReturn error, IOService *client);
IOReturn gts8_usb_clear_stall(OSObject *pipe, bool withRequest);
IOReturn gts8_usb_select(IOService *interface, uint8_t setting);      // SET_INTERFACE; the pipes are made anew
IOReturn gts8_usb_reset(IOService *device);                           // the device is terminated and enumerated again
UInt32 gts8_net_input(IONetworkInterface *interface, mbuf_t packet, UInt32 length, IOOptionBits options, void *param);
void thread_set_thread_name(thread_t, const char *);
}
#define RLOG(fmt, ...) printf("gts8-rndis: " fmt "\n", ##__VA_ARGS__)

namespace {
constexpr IOReturn kPipeStalled = IOReturn(0xe000404f);
constexpr IOReturn kTimedOut = kIOReturnTimeout;
constexpr unsigned kQueue = 256;             // frames waiting for the sending thread
constexpr uint32_t kSendBytes = RNDIS_HEADER + RNDIS_FRAME_MAX + 1;

uint32_t number(IOService *s, const char *key) {
    OSNumber *n = OSDynamicCast(OSNumber, s->getProperty(key));
    return n ? n->unsigned32BitValue() : 0xffffffffu;
}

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

// ---- Wi-Fi (gts8-wifi=5, from UniXNU-sheng's ShengEthernet.cpp): en0 is a Wi-Fi interface and carries the driver's frames (Gts8WifiNet.cpp). The
// system takes it for one by the property IOClassNameOverride = "IO80211Controller", its subfamily and its media type. Tethering is off then.
static bool gWifi;
static int (*volatile gWifiOutput)(mbuf_t);
static int (*volatile gWifiRequest)(unsigned long, void *);
static int (*volatile gWifiKernelRequest)(unsigned long, void *, void *, uint32_t);
static volatile bool gWifiLink;
#define SHENG_SIOCSA80211 0x802869c8UL   // _IOW('i', 200, struct apple80211req)
#define SHENG_SIOCGA80211 0xc02869c9UL   // _IOWR('i', 201, struct apple80211req)

// The wireless framework's connection to the interface (IOServiceOpen type 0), the transport it uses before it falls back to ioctls;
// only this one returns the request's own result, which the framework's scan needs to find the end of the result list. Methods, as
// the framework calls them (IOConnectCallStructMethod):
//   0  an Apple80211 request: input {request code, data length, data[0x3c00], the 40-byte request}, output the request's data
//      (4 bytes holding the value for a request without data); the result is the request's errno. The framework fills the
//      request's name, type and value only: the length of a set's data is the data length in front, that of a get's answer the
//      output's size.
//   1  one byte: requests go through this connection
//   5  one byte: events come through this connection's event pipe (no: the framework then listens on the kernel event socket)
//   7  one byte: the driver is a DriverKit one (no)
// A set needs the administrator privilege, as the wireless daemon has.
// The original sandbox profiles of the wireless daemons allow the class IO80211APIUserClient only (IO80211Family's, which is in the
// collection, so the name cannot be taken here); the interface names those daemons in NativeSandboxGrantProcess, the kernel's grant
// in place of the profile's verdict (IOUserClient.cpp, native_sandbox_grant).
class ShengWifiUserClient : public IOUserClient {
    OSDeclareDefaultStructors(ShengWifiUserClient)
    enum { kInputSize = 0x3c30, kRequestAt = 0x3c08, kDataAt = 8, kDataMax = 0x3c00 };
    bool administrator = false;
public:
    bool initWithTask(task_t owningTask, void *securityID, UInt32 type) override {
        if (!IOUserClient::initWithTask(owningTask, securityID, type)) return false;
        administrator = clientHasPrivilege(securityID, kIOClientPrivilegeAdministrator) == kIOReturnSuccess;
        return true;
    }
    IOReturn clientClose() override { terminate(); return kIOReturnSuccess; }
    static IOReturn answerByte(IOExternalMethodArguments *args, uint8_t value) {
        if (!args->structureOutput || args->structureOutputSize < 1) return kIOReturnBadArgument;
        *static_cast<uint8_t *>(args->structureOutput) = value;
        args->structureOutputSize = 1;
        return kIOReturnSuccess;
    }
    IOReturn request(IOExternalMethodArguments *args) {
        int (*handler)(unsigned long, void *, void *, uint32_t) = gWifiKernelRequest;
        if (!handler) return ENXIO;
        uint8_t *input = static_cast<uint8_t *>(IOMallocData(kInputSize));
        if (!input) return kIOReturnNoMemory;
        IOReturn result = kIOReturnBadArgument;
        bool have = false;
        if (IOMemoryDescriptor *in = args->structureInputDescriptor) {
            // The caller's pages are wired for the copy (readBytes of an unprepared descriptor panics).
            if (in->getLength() == kInputSize && in->prepare() == kIOReturnSuccess) {
                have = in->readBytes(0, input, kInputSize) == kInputSize;
                in->complete();
            }
        } else if (args->structureInput && args->structureInputSize == kInputSize) {
            memcpy(input, args->structureInput, kInputSize); have = true;
        }
        if (have) {
            uint32_t code, sent, length;
            memcpy(&code, input, 4); memcpy(&sent, input + 4, 4); memcpy(&length, input + kRequestAt + 24, 4);
            const bool set = code == SHENG_SIOCSA80211;
            // The request's own length field is not filled. A set's payload has the length sent in front of it; a get that brings
            // an output buffer has that buffer's size (4 bytes: the value alone).
            const uint32_t room = args->structureOutputDescriptor ? args->structureOutputDescriptorSize : args->structureOutputSize;
            if (!length) {
                if (set) length = sent;
                // 4 bytes are a value without data; any other size is a buffer. The country code comes with 3 bytes: taken for a value too, it was refused
                // each time (v184), and airportd never asked for a scan.
                else if (room && room != 4) length = room < kDataMax ? room : static_cast<uint32_t>(kDataMax);
                memcpy(input + kRequestAt + 24, &length, 4);
            }
            if ((set || code == SHENG_SIOCGA80211) && length <= kDataMax && sent <= kDataMax) {
                if (set && !administrator) result = kIOReturnNotPrivileged;
                else {
                    if (sent < length) memset(input + kDataAt + sent, 0, length - sent);   // what the caller did not send is zero
                    result = static_cast<IOReturn>(handler(code, input + kRequestAt, input + kDataAt, length));
                    if (!result && !set) {
                        uint32_t value; memcpy(&value, input + kRequestAt + 20, 4);
                        memcpy(&length, input + kRequestAt + 24, 4);
                        if (length > kDataMax) length = kDataMax;
                        const void *from = length ? static_cast<const void *>(input + kDataAt) : &value;
                        const uint32_t bytes = length ? length : 4;
                        if (IOMemoryDescriptor *out = args->structureOutputDescriptor) {
                            const uint32_t n = bytes < args->structureOutputDescriptorSize ? bytes : args->structureOutputDescriptorSize;
                            if (out->prepare() != kIOReturnSuccess) result = kIOReturnVMError;
                            else {
                                if (out->writeBytes(0, from, n) != n) result = kIOReturnVMError;
                                else args->structureOutputDescriptorSize = n;
                                out->complete();
                            }
                        } else if (args->structureOutput) {
                            const uint32_t n = bytes < args->structureOutputSize ? bytes : args->structureOutputSize;
                            memcpy(args->structureOutput, from, n); args->structureOutputSize = n;
                        }
                    }
                }
            }
        }
        IOFreeData(input, kInputSize);
        return result;
    }
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *, OSObject *, void *) override {
        switch (selector) {
        case 0: return request(args);
        case 1: return answerByte(args, 1);
        case 5: case 7: return answerByte(args, 0);
        default: return kIOReturnUnsupported;
        }
    }
};

OSDefineMetaClassAndStructors(ShengWifiUserClient, IOUserClient)

class ShengWifiInterface : public IOEthernetInterface {
    OSDeclareDefaultStructors(ShengWifiInterface)
public:
    // The interface's ioctls arrive here (IONetworkInterface's if_ioctl: arg0 the ifnet, arg1 the request). Before the module
    // attached there is no radio to ask: ENXIO, as for a device that is not there.
    SInt32 performCommand(IONetworkController *controller, unsigned long cmd, void *arg0, void *arg1) override {
        if (cmd == SHENG_SIOCSA80211 || cmd == SHENG_SIOCGA80211) {
            int (*request)(unsigned long, void *) = gWifiRequest;
            return request && arg1 ? request(cmd, arg1) : ENXIO;
        }
        return IOEthernetInterface::performCommand(controller, cmd, arg0, arg1);
    }
    // Type 0 is the wireless framework's connection; the family's own types stay the family's.
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler) override {
        if (type != 0) return IOEthernetInterface::newUserClient(owningTask, securityID, type, handler);
        if (!gWifiKernelRequest) return kIOReturnNotReady;
        ShengWifiUserClient *client = OSTypeAlloc(ShengWifiUserClient);
        if (!client || !client->initWithTask(owningTask, securityID, type)) { OSSafeReleaseNULL(client); return kIOReturnNoMemory; }
        if (!client->attach(this)) { client->release(); return kIOReturnError; }
        if (!client->start(this)) { client->detach(this); client->release(); return kIOReturnError; }
        *handler = client;
        return kIOReturnSuccess;
    }
    // The interface's subfamily is Wi-Fi (the wireless framework lists the Ethernet-family interfaces whose SIOCGIFTYPE answer
    // says so); the family takes it between init and the attach. Named once the network stack attached it: the framework
    // looks the service up by that property.
    IOReturn attachToDataLinkLayer(IOOptionBits options, void *parameter) override {
        setInterfaceSubType(IFNET_SUBFAMILY_WIFI);
        const IOReturn result = IOEthernetInterface::attachToDataLinkLayer(options, parameter);
        if (result == kIOReturnSuccess) {
            char name[16];
            snprintf(name, sizeof name, "%s%u", getNamePrefix(), getUnitNumber());
            setProperty("IOInterfaceName", name);
        }
        return result;
    }
};

OSDefineMetaClassAndStructors(ShengWifiInterface, IOEthernetInterface)

class Gts8Ethernet : public IOEthernetController {
    OSDeclareDefaultStructors(Gts8Ethernet)
    IOEthernetInterface *interface = nullptr;
    const IONetworkMedium *medium = nullptr;
    uint8_t address[6] = {};
    // USB tethering. lock guards the queue, live and sending.
    IOLock *lock = nullptr;
    mbuf_t queue[kQueue] = {};
    unsigned head = 0, count = 0;
    volatile bool enabled = false, live = false, sending = false;
    OSObject *outPipe = nullptr, *readPipe = nullptr, *notifyPipe = nullptr;
    volatile bool notifying = false;
    uint32_t notifyBytes = 0, notified = 0;
    IOBufferMemoryDescriptor *notifyBuffer = nullptr;
    uint32_t usbPacket = 0, requestId = 0;
    IOBufferMemoryDescriptor *inBuffer = nullptr, *outBuffer = nullptr;
    uint8_t *control = nullptr;
    uint64_t inFrames = 0, inBytes = 0, outFrames = 0, outBytes = 0, dropped = 0;
    volatile bool txOpen = false;            // frames are taken for the phone: from 4 s after the start of a session
    volatile unsigned stalls = 0;            // sessions in a row in which the phone stopped taking data; 0 again after 100 frames

    void showLink(bool up) {
        if (up) setLinkStatus(kIONetworkLinkValid | kIONetworkLinkActive, medium, 1000ULL * 1000 * 1000);
        else setLinkStatus(kIONetworkLinkValid, nullptr);
    }
    void link(bool up) { showLink(up && (!gWifi || gWifiLink)); }
    void bounceLink(bool starting = false) {
        if (enabled) link(false);
        IOSleep(starting ? 4000 : 1500);
        if (starting && live) txOpen = true;
        if (enabled) link(true);
    }
    bool command(IOService *port, uint32_t length, uint32_t type, uint32_t id, uint32_t *answered);
    bool findPhone(IOService **port, IOService **data);
    void session(IOService *port, IOService *data);
    void receive(OSObject *pipe, IOService *data);
    void takeAddress(const uint8_t given[6]);
    static void notifyThread(void *self, wait_result_t);
    void send();
    static void phoneThread(void *self, wait_result_t);
    static void sendThread(void *self, wait_result_t);
public:
    ifnet_t bsdIfnet() const { return interface ? interface->getIfnet() : nullptr; }
    void wifiLink() { if (enabled) link(true); }
    IONetworkInterface *createInterface() override {
        if (!gWifi) return IOEthernetController::createInterface();
        ShengWifiInterface *made = OSTypeAlloc(ShengWifiInterface);
        if (made && !made->init(this)) OSSafeReleaseNULL(made);
        return made;
    }
    void startTethering();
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
        enabled = true;
        link(true);
        return kIOReturnSuccess;
    }
    IOReturn disable(IONetworkInterface *) override {
        enabled = false;
        link(false);
        return kIOReturnSuccess;
    }
    // To the sending thread; without a phone (or with a full queue) the frame is consumed and counted as dropped.
    UInt32 outputPacket(mbuf_t packet, void *) override {
        if (int (*output)(mbuf_t) = gWifiOutput) { output(packet); return kIOReturnOutputSuccess; }   // the driver takes the frame in every case
        if (live && txOpen) {
            IOLockLock(lock);
            const bool taken = live && count < kQueue;
            if (taken) {
                queue[(head + count++) % kQueue] = packet;
                IOLockWakeup(lock, &count, true);
            }
            IOLockUnlock(lock);
            if (taken) return kIOReturnOutputSuccess;
            ++dropped;
        }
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
    IONetworkMedium *auto1g = IONetworkMedium::medium(gWifi ? IOMediumType(kIOMediumIEEE80211Auto) : IOMediumType(kIOMediumEthernetAuto), 1000ULL * 1000 * 1000);
    bool ok = media && auto1g && IONetworkMedium::addMedium(media, auto1g) && publishMediumDictionary(media);
    medium = ok ? IONetworkMedium::getMediumWithType(getMediumDictionary(), auto1g->getType()) : nullptr;
    OSSafeReleaseNULL(auto1g);
    OSSafeReleaseNULL(media);
    if (!ok || !medium) return false;
    setProperty("IOBuiltin", true);
    if (gWifi) setProperty("IOClassNameOverride", "IO80211Controller");
    if (!attachInterface(reinterpret_cast<IONetworkInterface **>(&interface), false)) return false;
    if (gWifi) {
        interface->setProperty("IO80211InterfaceRole", "Infrastructure");
        // The daemons whose profiles allow the original Wi-Fi user client and that open this one.
        interface->setProperty("NativeSandboxGrantProcess", "airportd,sharingd,wifivelocityd");
    }
    interface->registerService();
    return true;
}

// Sends the message in control and reads until its answer is there. The phone has no answer ready at first and stalls the request.
bool Gts8Ethernet::command(IOService *port, uint32_t length, uint32_t type, uint32_t id, uint32_t *answered)
{
    const uint16_t index = uint16_t(number(port, "bInterfaceNumber"));
    Gts8UsbRequest out = {0x21, 0, 0, index, uint16_t(length)};
    uint32_t done = 0;
    IOReturn e = gts8_usb_request(port, &out, control, &done, 5000);
    if (e) {RLOG("message %u not sent: %x", type, e); return false;}
    for (unsigned i = 0; i < 50 && !port->isInactive(); ++i) {
        IOSleep(i < 5 ? 10 : 40);
        Gts8UsbRequest in = {0xa1, 1, 0, index, RNDIS_CONTROL_BYTES};
        done = 0;
        bzero(control, RNDIS_CONTROL_BYTES);
        e = gts8_usb_request(port, &in, control, &done, 5000);
        if (e || !done || done > RNDIS_CONTROL_BYTES) continue;
        const int r = rndis_answer(control, done, type, id);
        if (r == 0) {*answered = done; return true;}
        if (r < 0) {RLOG("message %u refused: %u bytes, type %x status %x", type, done, rndis_get(control), rndis_get(control + 12)); return false;}
    }
    RLOG("message %u not answered (last error %x)", type, e);
    return false;
}

// Both interfaces of a tethering phone, retained.
bool Gts8Ethernet::findPhone(IOService **port, IOService **data)
{
    *port = *data = nullptr;
    OSDictionary *match = IOService::serviceMatching("IOUSBHostInterface");
    OSIterator *all = match ? IOService::getMatchingServices(match) : nullptr;
    for (unsigned pass = 0; pass < 2 && all; ++pass) {
        all->reset();
        while (OSObject *o = all->getNextObject()) {
            IOService *s = OSDynamicCast(IOService, o);
            if (!s || s->isInactive()) continue;
            const uint32_t kind = number(s, "bInterfaceClass") << 16 | number(s, "bInterfaceSubClass") << 8 | number(s, "bInterfaceProtocol");
            if (!pass && !*port && (kind == 0xe00103 || kind == 0x0202ff || kind == 0xef0401)) {*port = s; s->retain();}
            if (pass && *port && !*data && kind >> 16 == 10 && s->getProvider() == (*port)->getProvider() &&
                number(s, "bInterfaceNumber") == number(*port, "bInterfaceNumber") + 1) {*data = s; s->retain();}
        }
    }
    OSSafeReleaseNULL(all);
    OSSafeReleaseNULL(match);
    if (*port && *data) return true;
    OSSafeReleaseNULL(*port);
    return false;
}

void Gts8Ethernet::receive(OSObject *pipe, IOService *data)
{
    const uint8_t *bytes = static_cast<const uint8_t *>(inBuffer->getBytesNoCopy());
    unsigned errors = 0, malformed = 0;
    while (!data->isInactive()) {
        uint32_t done = 0;
        const IOReturn e = gts8_usb_io(pipe, inBuffer, RNDIS_TRANSFER, &done, 0);
        if (e) {
            if (e != kPipeStalled || ++errors > 5) {RLOG("reading ended: %x", e); return;}
            gts8_usb_clear_stall(pipe, true);
            continue;
        }
        errors = 0;
        if (done > RNDIS_TRANSFER) return;
        uint32_t at = 0, frame = 0, length = 0;
        int r;
        while ((r = rndis_next(bytes, done, &at, &frame, &length)) == 1) {
            mbuf_t m = enabled ? allocatePacket(length + 2) : nullptr;   // two bytes in front align the IP header
            if (!m) {++dropped; continue;}
            if (mbuf_copyback(m, 2, length, bytes + frame, MBUF_DONTWAIT)) {freePacket(m); ++dropped; continue;}
            mbuf_adj(m, 2);
            ++inFrames;
            inBytes += length;
            gts8_net_input(interface, m, 0, 0, nullptr);       // the packet is length bytes already; handed on at once
        }
        if (r < 0 && malformed++ < 5) RLOG("a malformed transfer of %u bytes at %u", done, at);
    }
}

// The phone's address for its host on en0 (the address the registry shows, and TimeSync's clock made from it, stay).
void Gts8Ethernet::takeAddress(const uint8_t given[6])
{
    OSString *name = OSDynamicCast(OSString, interface->getProperty("BSD Name"));
    ifnet_t ifp = nullptr;
    int e = name ? ifnet_find_by_name(name->getCStringNoCopy(), &ifp) : -1;
    if (!e) {
        e = ifnet_set_lladdr(ifp, given, 6);
        ifnet_release(ifp);
    }
    RLOG("address %02x:%02x:..:%02x from the phone: %s (%d)", given[0], given[1], given[5], e ? "NOT taken" : "taken", e);
}

void Gts8Ethernet::notifyThread(void *object, wait_result_t)
{
    thread_set_thread_name(current_thread(), "gts8-rndis-int");
    Gts8Ethernet *self = static_cast<Gts8Ethernet *>(object);
    for (;;) {
        uint32_t done = 0;
        const IOReturn e = gts8_usb_io(self->notifyPipe, self->notifyBuffer, self->notifyBytes, &done, 0);   // ends when the session aborts it
        if (e) break;
        ++self->notified;
        IOSleep(1);
    }
    __atomic_store_n(&self->notifying, false, __ATOMIC_RELEASE);
    thread_terminate(current_thread());
}

void Gts8Ethernet::session(IOService *port, IOService *data)
{
    const uint8_t *c = gts8_usb_configuration(data);
    uint8_t in = 0, out = 0;
    uint16_t packet = 0;
    const uint8_t n = uint8_t(number(data, "bInterfaceNumber"));
    if (!c || !rndis_endpoints(c, uint32_t(c[2] | c[3] << 8), n, &in, &out, &packet)) {RLOG("no bulk endpoints in interface %u", n); return;}
    txOpen = false;
    if (stalls) {
        // After a stall: no packets wanted, then the data interface set up anew, before its pipes are taken.
        uint32_t ignored = 0;
        const uint32_t off = ++requestId;
        const bool told = command(port, rndis_make_set(control, off, RNDIS_OID_FILTER, 0), RNDIS_SET, off, &ignored);
        const IOReturn e = gts8_usb_select(data, 0);
        RLOG("after a stall: filter off %s, data interface set up anew: %x", told ? "taken" : "NOT taken", e);
        IOSleep(500);
    }
    OSObject *inPipe = gts8_usb_copy_pipe(data, in), *outP = gts8_usb_copy_pipe(data, out);
    RLOG("phone found: control interface %u, data %u, endpoints %02x %02x of %u bytes%s", number(port, "bInterfaceNumber"), n, in, out, packet,
         inPipe && outP ? "" : ", NO PIPES");
    uint16_t notifyPacket = 0;
    const uint8_t notify = rndis_notify(c, uint32_t(c[2] | c[3] << 8), uint8_t(number(port, "bInterfaceNumber")), &notifyPacket);
    notifyPipe = notify && notifyPacket && notifyPacket <= 1024 ? gts8_usb_copy_pipe(port, notify) : nullptr;
    notifyBytes = notifyPacket;
    notified = 0;
    if (notifyPipe) {
        thread_t t = nullptr;
        notifying = true;
        if (kernel_thread_start(notifyThread, this, &t) == KERN_SUCCESS) thread_deallocate(t);
        else notifying = false;
    }
    RLOG("notifications: endpoint %02x of %u bytes, %s", notify, notifyPacket, notifying ? "read" : "NOT read");
    uint32_t got = 0, id = ++requestId;
    if (inPipe && outP && command(port, rndis_make_initialize(control, id), RNDIS_INITIALIZE, id, &got)) {
        const uint32_t most = rndis_max_transfer(control, got);
        id = ++requestId;
        if (most < kSendBytes) RLOG("the phone takes only %u bytes in a transfer", most);
        else if (command(port, rndis_make_set(control, id, RNDIS_OID_FILTER, RNDIS_FILTER), RNDIS_SET, id, &got)) {
            uint8_t given[6];
            id = ++requestId;
            if (command(port, rndis_make_query(control, id, RNDIS_OID_ADDRESS), RNDIS_QUERY, id, &got) && rndis_address(control, got, given)) takeAddress(given);
            IOLockLock(lock);
            outPipe = outP;
            readPipe = inPipe;
            usbPacket = packet;
            live = true;
            IOLockUnlock(lock);
            inFrames = inBytes = outFrames = outBytes = dropped = 0;
            RLOG("tethering on (the phone takes %u bytes in a transfer)", most);
            thread_t t = nullptr;                              // the link goes down and up while this thread already reads
            retain();
            if (kernel_thread_start([](void *self, wait_result_t) {
                    static_cast<Gts8Ethernet *>(self)->bounceLink(true);
                    static_cast<Gts8Ethernet *>(self)->release();
                    thread_terminate(current_thread());
                }, this, &t) == KERN_SUCCESS) thread_deallocate(t);
            else {release(); txOpen = true;}
            receive(inPipe, data);
            IOLockLock(lock);
            live = false;
            txOpen = false;
            while (count) {freePacket(queue[head]); head = (head + 1) % kQueue; --count;}
            IOLockUnlock(lock);
            gts8_usb_abort(outP, 1, kIOReturnAborted, nullptr);
            for (;;) {                                         // the sending thread is done with the pipe (its transfers end after 2 s at most)
                IOLockLock(lock);
                const bool busy = sending;
                if (!busy) outPipe = readPipe = nullptr;
                IOLockUnlock(lock);
                if (!busy) break;
                IOSleep(10);
            }
            RLOG("tethering off: in %llu frames %llu bytes, out %llu frames %llu bytes, %llu dropped, %u notifications", (unsigned long long)inFrames,
                 (unsigned long long)inBytes, (unsigned long long)outFrames, (unsigned long long)outBytes, (unsigned long long)dropped, notified);
            bounceLink();                                      // the phone's address is gone with it
        }
    }
    if (notifyPipe) {
        while (__atomic_load_n(&notifying, __ATOMIC_ACQUIRE)) {
            gts8_usb_abort(notifyPipe, 1, kIOReturnAborted, nullptr);
            IOSleep(10);
        }
        OSSafeReleaseNULL(notifyPipe);
    }
    OSSafeReleaseNULL(inPipe);
    OSSafeReleaseNULL(outP);
}

void Gts8Ethernet::phoneThread(void *object, wait_result_t)
{
    thread_set_thread_name(current_thread(), "gts8-rndis");
    Gts8Ethernet *self = static_cast<Gts8Ethernet *>(object);
    for (;;) {
        IOSleep(2000);
        IOService *port = nullptr, *data = nullptr;
        if (!self->findPhone(&port, &data)) continue;
        if (!port->open(self)) RLOG("the control interface is in use");
        else {
            if (!data->open(self)) RLOG("the data interface is in use");
            else {
                self->session(port, data);
                data->close(self);
            }
            port->close(self);
        }
        IOService *device = data->getProvider();
        if (self->stalls >= 2 && device && !device->isInactive()) {
            // What plugging the phone in again does. At most five times in a row, then only the gentler way.
            static unsigned resets;
            if (self->stalls == 2) resets = 0;
            if (resets < 5) {
                ++resets;
                device->retain();
                const IOReturn e = gts8_usb_reset(device);
                device->release();
                RLOG("%u stalls in a row: the phone is reset and enumerated again: %x", self->stalls, e);
            }
        }
        port->release();
        data->release();
        IOSleep(3000);
    }
}

void Gts8Ethernet::send()
{
    uint8_t *bytes = static_cast<uint8_t *>(outBuffer->getBytesNoCopy());
    unsigned errors = 0;
    for (;;) {
        IOLockLock(lock);
        sending = false;
        while (!live || !count) IOLockSleep(lock, &count, THREAD_UNINT);
        mbuf_t m = queue[head];
        head = (head + 1) % kQueue;
        --count;
        sending = true;
        OSObject *pipe = outPipe;
        IOLockUnlock(lock);
        const size_t length = mbuf_pkthdr_len(m);
        const bool good = length >= RNDIS_FRAME_MIN && length <= RNDIS_FRAME_MAX && !mbuf_copydata(m, 0, length, bytes + RNDIS_HEADER);
        freePacket(m);
        if (!good) {++dropped; continue;}
        uint32_t done = 0;
        const IOReturn e = gts8_usb_io(pipe, outBuffer, rndis_make_packet(bytes, uint32_t(length), usbPacket), &done, 2000);
        if (!e) {
            ++outFrames;
            outBytes += length;
            errors = 0;
            if (outFrames == 100) stalls = 0;
            continue;
        }
        ++dropped;
        if (errors++ < 5) RLOG("sending failed: %x (%u bytes, after %llu frames out and %llu in, %u notifications)", e, unsigned(length),
                               (unsigned long long)outFrames, (unsigned long long)inFrames, notified);
        if (e == kTimedOut && errors >= 3 && live) {
            stalls = stalls + 1;
            RLOG("the phone takes nothing any more (%u in a row): RNDIS starts again", stalls);
            errors = 0;
            live = false;
            gts8_usb_abort(readPipe, 1, kIOReturnAborted, nullptr);   // the reading thread ends the session; it waits for this one
        }
        if (e == kPipeStalled) gts8_usb_clear_stall(pipe, true);
        else IOSleep(20);
    }
}
void Gts8Ethernet::sendThread(void *self, wait_result_t)
{
    thread_set_thread_name(current_thread(), "gts8-rndis-out");
    static_cast<Gts8Ethernet *>(self)->send();
}

// A Samsung phone with USB debugging on (04e8:685d) says device class 2 (communications). Apple's composite driver takes classes 0, 7, 17 and 239,
// so nothing chose a configuration: the phone saw no host and greyed its tethering switch out, and NCM tethering, for which macOS has a driver,
// never got that far (v171). One more personality for that driver, for this phone.
void addPhonePersonality()
{
    struct {const char *key; const char *text; unsigned number;} const entries[] = {
        {"CFBundleIdentifier", "com.apple.driver.usb.AppleUSBHostCompositeDevice", 0}, {"IOClass", "AppleUSBHostCompositeDevice", 0},
        {"IOProviderClass", "IOUSBHostDevice", 0}, {"idVendor", nullptr, 0x04e8}, {"idProduct", nullptr, 0x685d}};
    OSDictionary *personality = OSDictionary::withCapacity(8);
    OSArray *list = OSArray::withCapacity(1);
    bool ok = personality && list && gIOCatalogue;
    for (const auto &e : entries) {
        OSObject *value = e.text ? static_cast<OSObject *>(OSString::withCString(e.text)) : static_cast<OSObject *>(OSNumber::withNumber(e.number, 32));
        ok = ok && value && personality->setObject(e.key, value);
        OSSafeReleaseNULL(value);
    }
    ok = ok && list->setObject(personality) && gIOCatalogue->addDrivers(list, true);
    RLOG("composite driver for 04e8:685d %s", ok ? "added" : "NOT added");
    OSSafeReleaseNULL(list);
    OSSafeReleaseNULL(personality);
}

// Once, after start; the controller lives as long as the system.
void Gts8Ethernet::startTethering()
{
    unsigned on = 1;
    if (gWifi || (PE_parse_boot_argn("rndis", &on, sizeof on) && !on)) return;
    addPhonePersonality();
    lock = IOLockAlloc();
    control = static_cast<uint8_t *>(IOMallocData(RNDIS_CONTROL_BYTES));
    inBuffer = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut, RNDIS_TRANSFER, PAGE_SIZE);
    outBuffer = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut, kSendBytes, PAGE_SIZE);
    notifyBuffer = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut, 1024, PAGE_SIZE);
    thread_t a = nullptr, b = nullptr;
    if (!lock || !control || !inBuffer || !outBuffer || !notifyBuffer || kernel_thread_start(sendThread, this, &a) != KERN_SUCCESS) {RLOG("not started: no memory"); return;}
    thread_deallocate(a);
    if (kernel_thread_start(phoneThread, this, &b) != KERN_SUCCESS) {RLOG("not started: no thread"); return;}
    thread_deallocate(b);
    RLOG("waiting for a phone in USB tethering");
}

void Gts8Ethernet::stop(IOService *provider)
{
    if (interface) {detachInterface(interface); OSSafeReleaseNULL(interface);}
    IOEthernetController::stop(provider);
}

static Gts8Ethernet *volatile gController;   // the started controller (never stopped)

// The driver's side (Gts8WifiNet.cpp): its transmit function and its Apple80211 request handlers; the link follows its joins.
extern "C" bool sheng_ethernet_wifi_attach(int (*output)(mbuf_t), int (*request)(unsigned long, void *),
                                           int (*kernelRequest)(unsigned long, void *, void *, uint32_t))
{
    Gts8Ethernet *controller = gController;
    if (!gWifi || !controller || !output) return false;
    gWifiLink = false;
    gWifiRequest = request;
    gWifiKernelRequest = kernelRequest;
    gWifiOutput = output;
    controller->wifiLink();
    return true;
}
extern "C" void sheng_ethernet_wifi_link(bool up)
{
    gWifiLink = up;
    if (Gts8Ethernet *controller = gController) controller->wifiLink();
}
// None until the network configuration has named the interface.
extern "C" ifnet_t sheng_ethernet_ifnet(void)
{
    Gts8Ethernet *controller = gController;
    return controller ? controller->bsdIfnet() : nullptr;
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
    else {controller->registerService(); controller->retain(); gController = controller; controller->startTethering(); gts8_ethernet_state = 1;}   // kept for the life of the system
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
    unsigned wifi = 0;
    gWifi = PE_parse_boot_argn("gts8-wifi", &wifi, sizeof wifi) && wifi == 5;
    gWifiLink = gWifi;   // up until the driver attaches: without a link early on, macOS's clock service waits for it
    thread_t thread = nullptr;
    if (kernel_thread_start(worker, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
