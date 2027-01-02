// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real IONetworkingFamily IOEthernetController + IOEthernetInterface subclass (en0) for
// TB-Q706F macOS 27.3 (26C5035r), bridging BSD/IONetworkInterface TX/RX, link state, and
// Apple80211 IOUserClient / ioctl requests (PipaAirport) to PipaWifiPcie (QCA6390 ath11k).
//
// Preserves IOBuiltin=true and IOMACAddress at early boot so IOTimeSyncClockManager derives
// its TimeSync clock ID without blocking WindowServer, while declaring IOClassNameOverride =
// "IO80211Controller" + IFNET_SUBFAMILY_WIFI + expanded NativeSandboxGrantProcess so configd,
// airportd, networksetup, ControlCenter, and System Settings bind en0 as native Wi-Fi.
// Zero __attribute__((weak_import)) declarations for arm64e XnuPrelink safety.
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOUserClient.h>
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

#include "wireless/PipaAirport.h"

static_assert(sizeof(IOEthernetController) == Q706F_ETHERNET_CONTROLLER_SIZE,
              "IOEthernetController size mismatch against 26C5035r IONetworkingFamily");
static_assert(sizeof(IOEthernetInterface) == Q706F_ETHERNET_INTERFACE_SIZE,
              "IOEthernetInterface size mismatch against 26C5035r IONetworkingFamily");

extern "C" {
#include <net/kpi_interface.h>
#include <sys/errno.h>
#include <sys/kpi_mbuf.h>
#include "wireless/PipaWifiPcie.h"
}

extern kmod_info_t g_kernel_kmod_info;
extern "C" void q706f_ethernet_static_init(void) __asm__("__GLOBAL__sub_I_Q706fEthernet.cpp");
extern "C" void boot_progress_stage(const char *text);

// Set true once PipaWifiPcie Stage 5 brings up the QCA6390 radio and calls pipa_eth_set_link().
static volatile bool gRadio = false;

#ifdef __clang__
#pragma clang attribute push(__attribute__((minsize)), apply_to = function)
#endif
class PipaWifiUserClient : public IOUserClient {
    OSDeclareDefaultStructors(PipaWifiUserClient)
    enum { kDataAt = 8, kDataMax = 0x3c00, kLargeDataMax = 0x3c000 };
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
    IOReturn request(uint32_t selector, IOExternalMethodArguments *args, uint32_t dataMax) {
        if (!gRadio) return ENXIO;
        const uint32_t requestAt = kDataAt + dataMax;
        const uint32_t inputSize = requestAt + 40u;
        uint8_t *input = static_cast<uint8_t *>(IOMallocData(inputSize));
        if (!input) return kIOReturnNoMemory;
        IOReturn result = kIOReturnBadArgument;
        bool have = false;
        uint32_t inLen = 0;
        if (IOMemoryDescriptor *in = args->structureInputDescriptor) {
            inLen = static_cast<uint32_t>(in->getLength());
            if (inLen >= inputSize && in->prepare() == kIOReturnSuccess) {
                have = in->readBytes(0, input, inputSize) == inputSize;
                in->complete();
            }
        } else if (args->structureInput) {
            inLen = args->structureInputSize;
            if (inLen >= inputSize) {
                memcpy(input, args->structureInput, inputSize);
                have = true;
            }
        }
        uint32_t code = 0, sent = 0, length = 0, room = 0;
        int32_t reqType = -1;
        if (have) {
            memcpy(&code, input, 4);
            memcpy(&sent, input + 4, 4);
            memcpy(&reqType, input + requestAt + 16, 4);
            memcpy(&length, input + requestAt + 24, 4);
            const bool set = code == PIPA_SIOCSA80211;
            room = args->structureOutputDescriptor ? args->structureOutputDescriptorSize : args->structureOutputSize;
            if (!length) {
                if (set) length = sent;
                else if (sent) length = sent < room ? sent : room;
                else if (room == 3 || room > 4) length = room < dataMax ? room : dataMax;
                memcpy(input + requestAt + 24, &length, 4);
            }
            if ((set || code == PIPA_SIOCGA80211) && length <= dataMax && sent <= dataMax) {
                if (set && !administrator) {
                    result = kIOReturnNotPrivileged;
                } else {
                    if (sent < length) memset(input + kDataAt + sent, 0, length - sent);
                    result = static_cast<IOReturn>(pipa_airport_request(code, input + requestAt, input + kDataAt, length));
                    if (!result && !set) {
                        uint32_t value = 0;
                        memcpy(&value, input + requestAt + 20, 4);
                        memcpy(&length, input + requestAt + 24, 4);
                        if (length > dataMax) length = dataMax;
                        const void *from = length ? static_cast<const void *>(input + kDataAt) : &value;
                        const uint32_t bytes = length ? length : 4;
                        if (IOMemoryDescriptor *out = args->structureOutputDescriptor) {
                            const uint32_t n = bytes < args->structureOutputDescriptorSize ? bytes : args->structureOutputDescriptorSize;
                            if (out->prepare() != kIOReturnSuccess) {
                                result = kIOReturnVMError;
                            } else {
                                if (out->writeBytes(0, from, n) != n) result = kIOReturnVMError;
                                else args->structureOutputDescriptorSize = n;
                                out->complete();
                            }
                        } else if (args->structureOutput) {
                            const uint32_t n = bytes < args->structureOutputSize ? bytes : args->structureOutputSize;
                            memcpy(args->structureOutput, from, n);
                            args->structureOutputSize = n;
                        }
                    }
                }
            }
        }
        if (!have || result == kIOReturnBadArgument || result == kIOReturnNotPrivileged || result == kIOReturnVMError) {
            static unsigned rejected;
            if (rejected++ < 24) {
                IOLog("Q706fEthernet: uc reject sel=%u have=%d in=%u/%u code=0x%x type=%d sent=%u len=%u room=%u admin=%d rc=0x%x\n",
                      selector, have ? 1 : 0, inLen, inputSize, code, reqType, sent, length, room, administrator ? 1 : 0, result);
            }
        }
        IOFreeData(input, inputSize);
        return result;
    }
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *, OSObject *, void *) override {
        switch (selector) {
        case 0: return request(selector, args, kDataMax);
        case 1: return answerByte(args, 1);
        case 5: case 7: return answerByte(args, 0);
        case 6: return request(selector, args, kLargeDataMax);
        default: {
            static unsigned unsupported;
            if (unsupported++ < 24) IOLog("Q706fEthernet: uc unsupported sel=%u\n", selector);
            return kIOReturnUnsupported;
        }
        }
    }
};

OSDefineMetaClassAndStructors(PipaWifiUserClient, IOUserClient)

class PipaWifiInterface : public IOEthernetInterface {
    OSDeclareDefaultStructors(PipaWifiInterface)
public:
    SInt32 performCommand(IONetworkController *controller, unsigned long cmd, void *arg0, void *arg1) override {
        if (cmd == PIPA_SIOCSA80211 || cmd == PIPA_SIOCGA80211) {
            return (gRadio && arg1) ? pipa_airport_ioctl(cmd, arg1) : ENXIO;
        }
        return IOEthernetInterface::performCommand(controller, cmd, arg0, arg1);
    }
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler) override {
        if (type != 0) return IOEthernetInterface::newUserClient(owningTask, securityID, type, handler);
        if (!gRadio) return kIOReturnNotReady;
        PipaWifiUserClient *client = OSTypeAlloc(PipaWifiUserClient);
        if (!client || !client->initWithTask(owningTask, securityID, type)) {
            OSSafeReleaseNULL(client);
            return kIOReturnNoMemory;
        }
        if (!client->attach(this)) {
            client->release();
            return kIOReturnError;
        }
        if (!client->start(this)) {
            client->detach(this);
            client->release();
            return kIOReturnError;
        }
        *handler = client;
        return kIOReturnSuccess;
    }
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

OSDefineMetaClassAndStructors(PipaWifiInterface, IOEthernetInterface)
#ifdef __clang__
#pragma clang attribute pop
#endif

class Q706fEthernetController : public IOEthernetController {
    OSDeclareDefaultStructors(Q706fEthernetController)
private:
    IOWorkLoop *fWorkLoop;
    IONetworkInterface *fIface;
    bool fEnabled;
    bool fWifiLinkUp;
    UInt64 fWifiSpeedBps;
    const IONetworkMedium *fMedium;
public:
    IONetworkInterface *createInterface() override;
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

    void deliverRxMbuf(__mbuf *m, UInt32 len);
    void flushRx();
    void updateWifiLink(bool up, UInt64 speedBps);
    void updateMacProperty(const uint8_t mac[6]);
    IONetworkInterface *iface() const { return fIface; }
};

OSDefineMetaClassAndStructors(Q706fEthernetController, IOEthernetController)

namespace {
Q706fEthernetController *gEthCtrl = nullptr;
uint8_t gEthMac[6] = { 0x02, 0x51, 0x37, 0x30, 0x36, 0x46 };
volatile uint32_t gEthRxEnqueued = 0;
volatile uint32_t gEthRxDropped = 0;
}  // namespace

bool Q706fEthernetController::createWorkLoop() {
    if (!fWorkLoop) fWorkLoop = IOWorkLoop::workLoop();
    return fWorkLoop != nullptr;
}

IONetworkInterface *Q706fEthernetController::createInterface() {
    PipaWifiInterface *made = OSTypeAlloc(PipaWifiInterface);
    if (made && !made->init(this)) OSSafeReleaseNULL(made);
    return made;
}

IOWorkLoop *Q706fEthernetController::getWorkLoop() const {
    return fWorkLoop;
}

#ifdef __clang__
#pragma clang attribute push(__attribute__((minsize)), apply_to = function)
#endif
bool Q706fEthernetController::start(IOService *provider) {
    if (!IOEthernetController::start(provider)) {
        IOLog("Q706fEthernet: IOEthernetController::start failed\n");
        return false;
    }
    uint8_t wifiMac[6];
    if (pipa_wifi_get_mac(wifiMac) == 0) {
        memcpy(gEthMac, wifiMac, sizeof gEthMac);
    }
    setProperty("IOBuiltin", kOSBooleanTrue);
    setProperty("IOPrimaryInterface", kOSBooleanTrue);
    updateMacProperty(gEthMac);
    setProperty("IOClassNameOverride", "IO80211Controller");
    if (OSDictionary *media = OSDictionary::withCapacity(1)) {
        IONetworkMedium *any = IONetworkMedium::medium(IOMediumType(kIOMediumIEEE80211Auto), 1000ULL * 1000 * 1000);
        if (any && IONetworkMedium::addMedium(media, any) && publishMediumDictionary(media)) {
            fMedium = IONetworkMedium::getMediumWithType(getMediumDictionary(), any->getType());
        }
        OSSafeReleaseNULL(any);
        media->release();
    }
    if (!fMedium || !setSelectedMedium(fMedium)) {
        IOLog("Q706fEthernet: failed to select IEEE 802.11 medium\n");
        return false;
    }
    if (!attachInterface(&fIface, false) || !fIface) {
        IOLog("Q706fEthernet: attachInterface failed\n");
        return false;
    }
    fIface->setProperty("IOBuiltin", kOSBooleanTrue);
    fIface->setProperty("IOPrimaryInterface", kOSBooleanTrue);
    fIface->setProperty("IO80211InterfaceRole", "Infrastructure");
    // Grant IOServiceOpen(PipaWifiUserClient) to all macOS 27 wireless & SystemConfiguration clients
    // whose stock sandbox profiles restrict IOUserClient opens to IO80211APIUserClient.
    fIface->setProperty(
        "NativeSandboxGrantProcess",
        "airportd,configd,networksetup,ControlCenter,SystemUIServer,System Settings,WiFiAgent,sharingd,wifivelocityd,wifip2pd,rapportd");
    fIface->registerService();
    registerService();
    gEthCtrl = this;
    IOLog("Q706fEthernet: attached Wi-Fi IOEthernetInterface %p (MAC %02x:%02x:%02x:%02x:%02x:%02x, IOBuiltin=true)\n",
          fIface, gEthMac[0], gEthMac[1], gEthMac[2], gEthMac[3], gEthMac[4], gEthMac[5]);
    return true;
}
#ifdef __clang__
#pragma clang attribute pop
#endif

void Q706fEthernetController::free() {
    if (gEthCtrl == this) gEthCtrl = nullptr;
    OSSafeReleaseNULL(fIface);
    OSSafeReleaseNULL(fWorkLoop);
    IOEthernetController::free();
}

UInt32 Q706fEthernetController::outputPacket(__mbuf *m, void *param) {
    (void)param;
    if (!m) return 0;
    if (pipa_wifi_tx_active()) {
        int rc = pipa_wifi_tx_mbuf(m);
        if (rc == 0) return 0;
        freePacket(m, 0);
        return static_cast<UInt32>(rc < 0 ? -rc : ENOBUFS);
    }
    freePacket(m, 0);
    return ENOBUFS;
}

const OSString *Q706fEthernetController::newVendorString() const {
    return OSString::withCString("Lenovo");
}

const OSString *Q706fEthernetController::newModelString() const {
    return OSString::withCString("Lenovo TB-Q706F QCA6390 Wi-Fi 6");
}

IOReturn Q706fEthernetController::enable(IONetworkInterface *netif) {
    (void)netif;
    fEnabled = true;
    if (!gRadio) setLinkStatus(kIONetworkLinkValid | kIONetworkLinkActive, fMedium, 1000000000ULL, nullptr);
    else updateWifiLink(fWifiLinkUp, fWifiSpeedBps);
    return kIOReturnSuccess;
}

IOReturn Q706fEthernetController::disable(IONetworkInterface *netif) {
    (void)netif;
    fEnabled = false;
    setLinkStatus(kIONetworkLinkValid, nullptr, 0, nullptr);
    return kIOReturnSuccess;
}

IOReturn Q706fEthernetController::getHardwareAddress(IOEthernetAddress *addrP) {
    if (!addrP) return kIOReturnBadArgument;
    memcpy(addrP->bytes, gEthMac, sizeof gEthMac);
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

void Q706fEthernetController::deliverRxMbuf(__mbuf *m, UInt32 len) {
    if (!m) return;
    if (!fEnabled || !fIface) {
        mbuf_freem(m);
        __atomic_fetch_add(&gEthRxDropped, 1u, __ATOMIC_RELAXED);
        return;
    }
    (void)fIface->inputPacket(m, len, IONetworkInterface::kInputOptionQueuePacket);
    __atomic_fetch_add(&gEthRxEnqueued, 1u, __ATOMIC_RELAXED);
}

void Q706fEthernetController::flushRx() {
    if (fEnabled && fIface) (void)fIface->flushInputQueue();
}

static int applyLinkAddress(void);

void Q706fEthernetController::updateWifiLink(bool up, UInt64 speedBps) {
    if (up) applyLinkAddress();
    fWifiLinkUp = up;
    fWifiSpeedBps = speedBps;
    if (!fEnabled) return;
    UInt32 flags = up ? 0x3u : 0x1u;
    setLinkStatus(flags, fMedium, up ? (speedBps ? speedBps : 150000000ULL) : 0ULL, nullptr);
}

void Q706fEthernetController::updateMacProperty(const uint8_t mac[6]) {
    if (OSData *macData = OSData::withBytes(mac, 6u)) {
        setProperty("IOMACAddress", macData);
        macData->release();
    }
}

extern "C" void pipa_eth_rx_frame(const uint8_t *eth, size_t len) {
    Q706fEthernetController *ctrl = gEthCtrl;
    if (!ctrl || !eth || len < 14u || len > 2048u) return;
    mbuf_t m = nullptr;
    unsigned int maxchunks = 1u;
    if (mbuf_allocpacket(MBUF_DONTWAIT, len, &maxchunks, &m) != 0 || !m) {
        __atomic_fetch_add(&gEthRxDropped, 1u, __ATOMIC_RELAXED);
        return;
    }
    if (mbuf_copyback(m, 0, len, eth, MBUF_DONTWAIT) != 0) {
        mbuf_freem(m);
        __atomic_fetch_add(&gEthRxDropped, 1u, __ATOMIC_RELAXED);
        return;
    }
    mbuf_pkthdr_setlen(m, len);
    ctrl->deliverRxMbuf(m, static_cast<UInt32>(len));
}

extern "C" void pipa_eth_rx_packet(void *context, size_t length, pipa_wifi_pkt_reader_fn reader) {
    Q706fEthernetController *ctrl = gEthCtrl;
    if (!ctrl || !reader || length < 14u || length > 2048u) return;
    mbuf_t m = nullptr;
    unsigned int maxchunks = 1u;
    if (mbuf_allocpacket(MBUF_DONTWAIT, length, &maxchunks, &m) != 0 || !m) {
        __atomic_fetch_add(&gEthRxDropped, 1u, __ATOMIC_RELAXED);
        return;
    }
    void *dst = mbuf_data(m);
    if (!dst || reader(context, 0, dst, length) != 0) {
        mbuf_freem(m);
        __atomic_fetch_add(&gEthRxDropped, 1u, __ATOMIC_RELAXED);
        return;
    }
    mbuf_setlen(m, length);
    mbuf_pkthdr_setlen(m, length);
    ctrl->deliverRxMbuf(m, static_cast<UInt32>(length));
}

extern "C" void pipa_eth_rx_flush(void) {
    if (Q706fEthernetController *ctrl = gEthCtrl) ctrl->flushRx();
}

extern "C" int pipa_eth_ifname(char name[16]) {
    Q706fEthernetController *ctrl = gEthCtrl;
    ifnet_t ifp = ctrl && ctrl->iface() ? ctrl->iface()->getIfnet() : nullptr;
    if (!ifp) return 0;
    snprintf(name, 16, "%s%u", ifnet_name(ifp), (unsigned)ifnet_unit(ifp));
    return 1;
}

extern "C" void pipa_eth_set_link(int up, uint64_t speed_bps) {
    const bool firstReady = !__atomic_exchange_n(&gRadio, true, __ATOMIC_ACQ_REL);
    if (Q706fEthernetController *ctrl = gEthCtrl) {
        if (firstReady) {
            ctrl->updateMacProperty(gEthMac);
            (void)applyLinkAddress();
        }
        ctrl->updateWifiLink(up != 0, speed_bps);
    }
}

static uint8_t gEthApplied[6];
static bool gEthAppliedValid = false;

#ifdef __clang__
#pragma clang attribute push(__attribute__((minsize)), apply_to = function)
#endif
static int applyLinkAddress(void) {
    if (gEthAppliedValid && !memcmp(gEthApplied, gEthMac, sizeof gEthMac)) return 0;
    uint8_t mac[6];
    memcpy(mac, gEthMac, sizeof mac);
    const void *want = gEthCtrl ? static_cast<const void *>(gEthCtrl->iface()) : nullptr;
    ifnet_t *list = nullptr;
    u_int32_t count = 0;
    errno_t rc = ENXIO;
    char name[16] = "?";
    if (want && !ifnet_list_get(IFNET_FAMILY_ETHERNET, &list, &count)) {
        for (u_int32_t i = 0; i < count; ++i) {
            if (ifnet_softc(list[i]) != want) continue;
            snprintf(name, sizeof name, "%s%u", ifnet_name(list[i]), (unsigned)ifnet_unit(list[i]));
            rc = ifnet_set_lladdr(list[i], mac, sizeof mac);
            break;
        }
        ifnet_list_free(list);
    }
    static errno_t lastErr = 0;
    if (!rc) {
        memcpy(gEthApplied, mac, sizeof mac);
        gEthAppliedValid = true;
    }
    if (!rc || rc != lastErr) {
        lastErr = rc;
        IOLog("Q706fEthernet: %s link address -> %02x:%02x:%02x:%02x:%02x:%02x (rc=%d)\n",
              name, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], rc);
    }
    return rc == 0 ? 0 : -rc;
}

extern "C" int pipa_eth_apply_mac(void) {
    return gEthCtrl ? applyLinkAddress() : -ENXIO;
}

extern "C" void pipa_eth_set_mac(const uint8_t mac[6]) {
    if (!mac) return;
    if (memcmp(gEthMac, mac, sizeof gEthMac) == 0) return;
    memcpy(gEthMac, mac, sizeof gEthMac);
    Q706fEthernetController *ctrl = gEthCtrl;
    if (!ctrl) return;
    ctrl->updateMacProperty(gEthMac);
    applyLinkAddress();
}

extern "C" void q706f_ethernet_probe(void) {
    static bool started = false;
    if (started) return;
    started = true;
    boot_progress_stage("eth: kext-load");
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
    boot_progress_stage("eth: preModLoad");
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        IOLog("Q706fEthernet: preModLoad failed\n");
        return;
    }
    q706f_ethernet_static_init();
    const IOReturn loaded = OSMetaClass::postModLoad(handle);
    boot_progress_stage("eth: postModLoad");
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
    IOLog("Q706fEthernet: Wi-Fi en0 controller started cleanly\n");
}
#ifdef __clang__
#pragma clang attribute pop
#endif
