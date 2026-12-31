// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB-Q706F macOS 27.3 HID input registration probe (loads IOHIDFamily and starts Q706fMacHidInput).
// Zero __attribute__((weak_import)) declarations for arm64e XnuPrelink safety.
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include <mach/kmod.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" void native_hid_static_init(void) __asm__("__GLOBAL__sub_I_Q706fMacHidInput.cpp");
extern "C" IOService *native_hid_input_allocate(void);
extern "C" IOService *native_hid_touch_allocate(void);

extern "C" {
extern kern_return_t OSKextLoadKextWithIdentifier(const char *);
volatile uint32_t native_hid_stage;
volatile int native_hid_load_status = -1;
volatile int native_hid_input_meta_status = -1;
volatile uint64_t native_hid_input_object;
volatile uint32_t native_hid_input_events[8];
volatile int native_hid_input_results[8] = {-1, -1, -1, -1, -1, -1, -1, -1};

void native_hid_input_observed(unsigned slot, int result) {
    if (slot >= 8u) return;
    native_hid_input_events[slot] = native_hid_input_events[slot] + 1u;
    native_hid_input_results[slot] = result;
}

void q706f_hid_input_probe(void) {
    if (native_hid_stage) return;
    unsigned enabled = 1u;  // Default ON; kill-switch via offline-hid-input=0
    (void)PE_parse_boot_argn("offline-hid-input", &enabled, sizeof(enabled));
    if (!enabled) return;

    native_hid_stage = 1;
    native_hid_load_status = OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDFamily");
    (void)OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDEventDriver");
    if (native_hid_load_status != 0) {
        IOLog("Q706fHid: IOHIDFamily load failed rc=0x%x\n", (unsigned)native_hid_load_status);
        return;
    }

    const OSSymbol *hidSym = OSSymbol::withCString("IOHIDDevice");
    const OSMetaClass *hidMeta = hidSym ? OSMetaClass::getMetaClassWithName(hidSym) : nullptr;
    const uint32_t hidSize = hidMeta ? hidMeta->getClassSize() : 0u;
    OSSafeReleaseNULL(hidSym);
    if (hidSize != 0xd0u) {
        IOLog("Q706fHid: unexpected IOHIDDevice size=%u (expected 208)\n", hidSize);
        return;
    }

    OSDictionary *match = IOService::serviceMatching("IOResources");
    IOService *resource = match ? IOService::waitForMatchingService(match, 5000000000ULL) : nullptr;
    OSSafeReleaseNULL(match);
    if (!resource) {
        IOLog("Q706fHid: IOResources not found\n");
        return;
    }

    native_hid_stage = 2;
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (handle) {
        native_hid_static_init();
        native_hid_input_meta_status = OSMetaClass::postModLoad(handle);
        if (!native_hid_input_meta_status) {
            IOService *device = native_hid_input_allocate();
            native_hid_input_object = reinterpret_cast<uintptr_t>(device);
            bool valid = device && device->metaCast("IOHIDDevice") && device->init();
            native_hid_input_observed(0, valid ? 0 : kIOReturnError);
            bool attached = valid && device->attach(resource);
            native_hid_input_observed(1, attached ? 0 : kIOReturnError);
            bool started = attached && device->start(resource);
            if (!started) {
                native_hid_input_observed(7, kIOReturnError);
                if (attached) device->detach(resource);
                OSSafeReleaseNULL(device);
                native_hid_input_object = 0;
            } else if (enabled >= 2u) {
                IOService *touch = native_hid_touch_allocate();
                bool tStarted = touch && touch->metaCast("IOHIDDevice") && touch->init() && touch->attach(resource) && touch->start(resource);
                if (!tStarted && touch) {
                    touch->detach(resource);
                    OSSafeReleaseNULL(touch);
                }
            }
            IOLog("Q706fHid: probe done mode=%u started=%d meta=%d\n", enabled, started ? 1 : 0, native_hid_input_meta_status);
        }
    }
    OSSafeReleaseNULL(resource);
    native_hid_stage = 3;
}
}
