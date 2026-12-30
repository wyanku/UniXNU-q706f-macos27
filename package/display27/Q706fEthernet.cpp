// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB-Q706F macOS 27.3 (26C5035r): standalone built-in IOEthernetController (en0)
// with IOBuiltin=true, IOPrimaryInterface=true, and deterministic IOMACAddress so
// IOTimeSyncClockManager derives its TimeSync clock ID and never stalls WindowServer.
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOWorkLoop.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSKext.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <string.h>

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-anon-enum-enum-conversion"
#define __PRIVATE_SPI__
#include <IOKit/network/IOEthernetController.h>
#include <IOKit/network/IOEthernetInterface.h>
#include <IOKit/network/IONetworkMedium.h>
#pragma clang diagnostic pop

static_assert(sizeof(IOEthernetController) == Q706F_ETHERNET_CONTROLLER_SIZE,
              "IOEthernetController size mismatch against 26C5035r IONetworkingFamily");
static_assert(sizeof(IOEthernetInterface) == Q706F_ETHERNET_INTERFACE_SIZE,
              "IOEthernetInterface size mismatch against 26C5035r IONetworkingFamily");

extern "C" {
#include <sys/errno.h>
#include <sys/kpi_mbuf.h>
}

extern kmod_info_t g_kernel_kmod_info;
extern "C" void q706f_ethernet_static_init(void) __asm__("__GLOBAL__sub_I_Q706fEthernet.cpp");

class Q706fEthernetController : public IOEthernetController {
    OSDeclareDefaultStructors(Q706fEthernetController)
private:
    IOWorkLoop *fWorkLoop;
    IONetworkInterface *fIface;
    const IONetworkMedium *fMedium;
public:
    bool createWorkLoop() override;
    IOWorkLoop *getWorkLoop() const override;
    bool start(IOService *provider) override;
    void free() override;
    UInt32 getFeatures() const override { return kIONetworkFeatureNoBSDWait; }
    UInt32 outputPacket(__mbuf *m, void *param) override;
    const OSString *newVendorString() const override;
    const OSString *newModelString() const override;
    IOReturn enable(IONetworkInterface *netif) override;
    IOReturn disable(IONetworkInterface *netif) override;
    IOReturn getHardwareAddress(IOEthernetAddress *addrP) override;
    IOReturn setMulticastMode(bool active) override;
    IOReturn setMulticastList(IOEthernetAddress *addrs, UInt32 count) override;
    IOReturn setPromiscuousMode(bool active) override;
};

OSDefineMetaClassAndStructors(Q706fEthernetController, IOEthernetController)

namespace {
// Locally administered deterministic MAC ("Q706F")
constexpr uint8_t kQ706fMac[6] = { 0x02, 0x51, 0x37, 0x30, 0x36, 0x46 };
}  // namespace

bool Q706fEthernetController::createWorkLoop() {
    if (!fWorkLoop) fWorkLoop = IOWorkLoop::workLoop();
    return fWorkLoop != nullptr;
}

IOWorkLoop *Q706fEthernetController::getWorkLoop() const {
    return fWorkLoop;
}

bool Q706fEthernetController::start(IOService *provider) {
    if (!IOEthernetController::start(provider)) {
        IOLog("Q706fEthernet: IOEthernetController::start failed\n");
        return false;
    }
    setProperty("IOBuiltin", kOSBooleanTrue);
    setProperty("IOPrimaryInterface", kOSBooleanTrue);
    if (OSData *macData = OSData::withBytes(kQ706fMac, sizeof(kQ706fMac))) {
        setProperty("IOMACAddress", macData);
        macData->release();
    }
    if (OSDictionary *media = OSDictionary::withCapacity(1)) {
        IONetworkMedium *gig = IONetworkMedium::medium(
            IOMediumType(kIOMediumEthernet1000BaseT | kIOMediumOptionFullDuplex),
            1000ULL * 1000 * 1000);
        if (gig && IONetworkMedium::addMedium(media, gig) && publishMediumDictionary(media)) {
            fMedium = IONetworkMedium::getMediumWithType(getMediumDictionary(), gig->getType());
        }
        OSSafeReleaseNULL(gig);
        media->release();
    }
    if (!fMedium || !setSelectedMedium(fMedium)) {
        IOLog("Q706fEthernet: failed to select Ethernet medium\n");
        return false;
    }
    if (!attachInterface(&fIface, false) || !fIface) {
        IOLog("Q706fEthernet: attachInterface failed\n");
        return false;
    }
    fIface->setProperty("IOBuiltin", kOSBooleanTrue);
    fIface->setProperty("IOPrimaryInterface", kOSBooleanTrue);
    fIface->registerService();
    registerService();
    IOLog("Q706fEthernet: attached built-in en0 %p (MAC %02x:%02x:%02x:%02x:%02x:%02x)\n",
          fIface, kQ706fMac[0], kQ706fMac[1], kQ706fMac[2], kQ706fMac[3], kQ706fMac[4], kQ706fMac[5]);
    return true;
}

void Q706fEthernetController::free() {
    OSSafeReleaseNULL(fIface);
    OSSafeReleaseNULL(fWorkLoop);
    IOEthernetController::free();
}

UInt32 Q706fEthernetController::outputPacket(__mbuf *m, void *param) {
    (void)param;
    if (m) freePacket(m, 0);
    return 0;  // kIOReturnOutputSuccess
}

const OSString *Q706fEthernetController::newVendorString() const {
    return OSString::withCString("Lenovo");
}

const OSString *Q706fEthernetController::newModelString() const {
    return OSString::withCString("TB-Q706F Virtual Built-in Ethernet");
}

IOReturn Q706fEthernetController::enable(IONetworkInterface *netif) {
    (void)netif;
    setLinkStatus(kIONetworkLinkValid | kIONetworkLinkActive, fMedium, 1000000000ULL, nullptr);
    return kIOReturnSuccess;
}

IOReturn Q706fEthernetController::disable(IONetworkInterface *netif) {
    (void)netif;
    setLinkStatus(kIONetworkLinkValid, nullptr, 0, nullptr);
    return kIOReturnSuccess;
}

IOReturn Q706fEthernetController::getHardwareAddress(IOEthernetAddress *addrP) {
    if (!addrP) return kIOReturnBadArgument;
    memcpy(addrP->bytes, kQ706fMac, sizeof(kQ706fMac));
    return kIOReturnSuccess;
}

IOReturn Q706fEthernetController::setMulticastMode(bool active) {
    (void)active;
    return kIOReturnSuccess;
}

IOReturn Q706fEthernetController::setMulticastList(IOEthernetAddress *addrs, UInt32 count) {
    (void)addrs;
    (void)count;
    return kIOReturnSuccess;
}

IOReturn Q706fEthernetController::setPromiscuousMode(bool active) {
    (void)active;
    return kIOReturnSuccess;
}

extern "C" void q706f_ethernet_probe(void) {
    static bool started = false;
    if (started) return;
    started = true;
    const kern_return_t kext = OSKextLoadKextWithIdentifier("com.apple.iokit.IONetworkingFamily");
    if (kext) {
        IOLog("Q706fEthernet: IONetworkingFamily load failed: 0x%x\n", (unsigned)kext);
        return;
    }
    const OSSymbol *sym = OSSymbol::withCString("IOEthernetController");
    const OSMetaClass *parent = sym ? OSMetaClass::getMetaClassWithName(sym) : nullptr;
    OSSafeReleaseNULL(sym);
    if (!parent || parent->getClassSize() != Q706F_ETHERNET_CONTROLLER_SIZE) {
        IOLog("Q706fEthernet: IOEthernetController missing or size mismatch (%u)\n",
              parent ? (unsigned)parent->getClassSize() : 0u);
        return;
    }
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        IOLog("Q706fEthernet: preModLoad failed\n");
        return;
    }
    q706f_ethernet_static_init();
    const IOReturn loaded = OSMetaClass::postModLoad(handle);
    if (loaded) {
        IOLog("Q706fEthernet: postModLoad failed: 0x%x\n", (unsigned)loaded);
        return;
    }
    Q706fEthernetController *ctrl = new Q706fEthernetController;
    if (!ctrl || !ctrl->init(nullptr)) {
        OSSafeReleaseNULL(ctrl);
        IOLog("Q706fEthernet: alloc/init failed\n");
        return;
    }
    IOService *platform = IOService::getPlatform();
    if (!platform || !ctrl->attach(platform)) {
        ctrl->release();
        IOLog("Q706fEthernet: attach failed\n");
        return;
    }
    if (!ctrl->start(platform)) {
        ctrl->detach(platform);
        ctrl->release();
        IOLog("Q706fEthernet: start failed\n");
        return;
    }
    IOLog("Q706fEthernet: en0 started cleanly\n");
}
