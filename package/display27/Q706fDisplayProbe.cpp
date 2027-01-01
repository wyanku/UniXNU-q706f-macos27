// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB-Q706F (Lenovo Tab P12 Pro / Xiaoxin Pad Pro 12.6, SM8250-AC) macOS 27.3 Stage-2
// display lifecycle probe + SoftwareAES + AppleKeyStoreState + virtual en0 + USB Host bring-up.
// Zero __attribute__((weak_import)) declarations so arm64e ld64 emits zero undefined auth pointers.
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSerialize.h>
#include <libkern/c++/OSData.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <libkern/OSKextLib.h>
#include <sys/proc.h>
#include <pexpert/pexpert.h>
#include <mach/kmod.h>
#include <machine/machine_routines.h>

extern "C" kmod_info_t g_kernel_kmod_info;
extern "C" void native_legacy_display_static_init(void) __asm__("__GLOBAL__sub_I_NativeLegacyDisplay.cpp");
extern "C" IOService *native_legacy_display_allocate(void);
extern "C" void native_gop_presenter_static_init(void) __asm__("__GLOBAL__sub_I_NativeGOPPresenter.cpp");
extern "C" IOService *native_gop_presenter_create(void);
extern "C" bool native_gop_gpu_offer(IOService *, void *display, IOMemoryDescriptor *,
                                     uint64_t stride, uint32_t width, uint32_t height, uint32_t format);
extern "C" void native_gop_presenter_set_source(IOService *presenter, IOService *nub);
extern "C" IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *);
extern "C" uint64_t native_legacy_surface_width(OSObject *);
extern "C" uint64_t native_legacy_surface_height(OSObject *);
extern "C" uint64_t native_legacy_surface_stride(OSObject *);
extern "C" uint64_t native_legacy_surface_allocation(OSObject *);
extern "C" uint32_t native_legacy_surface_format(OSObject *);

static IOService *pendingLegacyDisplay;
static IOService *activeGOPPresenter, *activeGOPNub;
static IOService *gpuHandoffPresenter;
static IOService *activeLegacyDisplay;
static IORegistryEntry *unitScaleChosen;
static bool unitScaleAdded, unitRotationAdded;

static void finishUnitScalePolicy(bool keep) {
    if (unitScaleChosen && !keep) {
        if (unitScaleAdded) unitScaleChosen->removeProperty("display-scale");
        if (unitRotationAdded) unitScaleChosen->removeProperty("display-rotation");
    }
    OSSafeReleaseNULL(unitScaleChosen);
    unitScaleAdded = false;
    unitRotationAdded = false;
}

static bool publishOrMatchWord(IORegistryEntry *entry, const char *key, uint32_t value, bool &added) {
    OSObject *previous = entry->getProperty(key);
    if (previous) {
        OSData *data = OSDynamicCast(OSData, previous);
        uint32_t word = 0;
        if (!data || data->getLength() != sizeof(word)) return false;
        memcpy(&word, data->getBytesNoCopy(), sizeof(word));
        return word == value;
    }
    OSData *data = OSData::withBytes(&value, sizeof(value));
    bool result = data && entry->setProperty(key, data);
    OSSafeReleaseNULL(data);
    added = result;
    return result;
}

static void attachAppleDisplayObject(void *context, wait_result_t) {
    IOService *parent = static_cast<IOService *>(context);
    const OSReturn loaded = OSKextLoadKextWithIdentifier("com.apple.iokit.IOGraphicsFamily");
    OSObject *object = (loaded == kOSReturnSuccess || loaded == kOSKextReturnStartStopError)
                           ? OSMetaClass::allocClassWithName("AppleDisplay")
                           : nullptr;
    IOService *iodisp = OSDynamicCast(IOService, object);
    OSData *edid = OSDynamicCast(OSData, parent->getProperty("NativeDisplayEDID"));
    bool attached = false;
    if (iodisp && edid && edid->getLength() >= 12 && iodisp->init()) {
        const uint8_t *bytes = static_cast<const uint8_t *>(edid->getBytesNoCopy());
        iodisp->setProperty("IODisplayEDID", edid);
        iodisp->setProperty("DisplayVendorID", (unsigned long long)((bytes[8] << 8) | bytes[9]), 32);
        iodisp->setProperty("DisplayProductID", (unsigned long long)(bytes[10] | (bytes[11] << 8)), 32);
        iodisp->setName("NativeDisplay");
        attached = iodisp->attach(parent);
    }
    IOLog("Q706fDisplayProbe: AppleDisplay (IODisplay) %s (kext %d)\n",
          attached ? "attached" : "not attached", (int)loaded);
    OSSafeReleaseNULL(object);
    parent->release();
    thread_terminate(current_thread());
}

extern "C" {
volatile uint32_t native_legacy_stage;
volatile int native_legacy_meta_status = -1;
volatile uint32_t native_legacy_init_result, native_legacy_start_result, native_legacy_probe_match;
volatile uint32_t native_legacy_parent_match, native_legacy_object_size, native_legacy_released;
volatile uint64_t native_legacy_object, native_legacy_nub, native_legacy_workloop;
volatile uint32_t native_legacy_guard_slot;
volatile uint64_t native_legacy_guard_object, native_legacy_guard_caller;
volatile int native_legacy_surface_status = -1;
volatile uint32_t native_legacy_surface_found;
volatile uint64_t native_legacy_video_base, native_legacy_video_bytes;
volatile uint64_t native_legacy_gop_map, native_legacy_gop_virtual, native_legacy_gop_physical, native_legacy_gop_bytes;
volatile uint32_t native_legacy_gop_width, native_legacy_gop_height;
volatile uint32_t native_legacy_registration_calls, native_legacy_properties_length;
volatile uint32_t native_legacy_dt_attached;
volatile int native_legacy_unit_scale_status = -1;
volatile uint32_t native_legacy_unit_scale_calls, native_legacy_chosen_scale, native_legacy_chosen_rotation;
volatile uint32_t native_legacy_pm_stage, native_legacy_pm_calls, native_legacy_pm_callbacks, native_legacy_pm_ordinal;
volatile int native_legacy_pm_status = -1;
volatile uint32_t native_legacy_swap_validation_calls, native_legacy_swap_validation_result, native_legacy_swap_validation_reason;
volatile uint64_t native_legacy_swap_request, native_legacy_swap_surface;
volatile uint32_t native_legacy_transfer_calls;
volatile int native_legacy_transfer_status = -1;
volatile uint64_t native_legacy_transfer_bytes, native_legacy_transfer_request;
volatile uint32_t native_legacy_retirement_calls, native_legacy_retired_generation, native_legacy_presented_generation, native_legacy_retired_frames;
volatile uint64_t native_legacy_retired_current, native_legacy_retired_pending;
char native_legacy_properties[4096];
volatile uint32_t native_legacy_client_calls, native_legacy_client_type;
volatile int native_legacy_client_pid, native_legacy_client_status = -1;
volatile uint64_t native_legacy_client_task, native_legacy_client_object;
char native_legacy_client_class[64];
volatile uint32_t native_legacy_gpu_fallbacks, native_legacy_gpu_last_status;
volatile uint32_t native_legacy_prepare_calls, native_legacy_prepare_reason, native_legacy_prepare_attempts;
volatile uint32_t native_legacy_prepare_failures, native_legacy_prepare_retried, native_legacy_prepare_max_attempts;
volatile uint64_t native_legacy_prepare_wait_us;
volatile uint32_t native_legacy_swap_accepted_count, native_legacy_swap_rejected_count, native_legacy_rej_reason;
volatile uint64_t native_legacy_rej_surface[7];
volatile uint32_t native_legacy_frame_count;
volatile uint64_t native_legacy_copy_n, native_legacy_copy_last, native_legacy_copy_max, native_legacy_copy_sum;
volatile uint64_t native_legacy_copy_bytes_last, native_legacy_copy_bytes_sum;
volatile uint64_t q706f_swap_surf_pa0, q706f_swap_surf_pa_mid;
volatile uint64_t q706f_swap_surf_w, q706f_swap_surf_h, q706f_swap_surf_stride, q706f_swap_surf_alloc;
volatile uint32_t q706f_swap_surf_fmt;

extern void q706f_ramoops_start(void);
extern void q706f_power_control_install(void);
extern void j716f_usb_debug_probe(void);
extern void q706f_software_aes_probe(void);
extern void native_keystore_probe(void);
extern void q706f_ethernet_probe(void);
extern void pipa_thermal_probe(void);
extern void pipa_usb_host_probe(void);
extern void q706f_hid_input_probe(void);
extern void q706f_buttons_probe(void);
extern void q706f_touch_probe(void);
extern void native_gpu_probe(void);
extern void native_battery_probe(void);
extern void native_wifi_probe(void);
extern void pipa_bt_probe(void);

bool native_legacy_prepare_scanout(void) {
    native_legacy_prepare_calls = native_legacy_prepare_calls + 1;
    native_legacy_prepare_reason = 0;
    native_legacy_prepare_attempts = 1;
    return true;
}

__attribute__((noinline)) void native_legacy_display_checkpoint(void) { __asm__ volatile("" ::: "memory"); }
__attribute__((noinline)) void native_legacy_gop_mapping_checkpoint(void) { __asm__ volatile("" ::: "memory"); }
__attribute__((noinline)) void native_legacy_client_checkpoint(void) { __asm__ volatile("" ::: "memory"); }

static volatile uint32_t ws_fb_trace_count;

void native_legacy_pm_observed(unsigned stage, IOReturn status, unsigned long ordinal) {
    native_legacy_pm_stage = stage;
    native_legacy_pm_status = status;
    native_legacy_pm_ordinal = (uint32_t)ordinal;
    native_legacy_pm_calls = native_legacy_pm_calls + 1;
    if (stage == 3) native_legacy_pm_callbacks = native_legacy_pm_callbacks + 1;
    uint32_t n = __atomic_fetch_add(&ws_fb_trace_count, 1, __ATOMIC_RELAXED);
    if (n < 40) IOLog("[q706f-fb %u/40] pm stage=%u ord=%lu ret=0x%x\n", n + 1, stage, ordinal, (unsigned)status);
}

void native_legacy_surface_rejected(uint64_t width, uint64_t height, uint32_t format,
                                    uint32_t planes, uint64_t stride, uint64_t allocation, uint64_t bytes) {
    native_legacy_rej_surface[0] = width;
    native_legacy_rej_surface[1] = height;
    native_legacy_rej_surface[2] = format;
    native_legacy_rej_surface[3] = planes;
    native_legacy_rej_surface[4] = stride;
    native_legacy_rej_surface[5] = allocation;
    native_legacy_rej_surface[6] = bytes;
}

void native_legacy_frame_observed(unsigned kind, uint64_t count, uint64_t minx,
                                  uint64_t miny, uint64_t maxx, uint64_t maxy) {
    (void)kind; (void)count; (void)minx; (void)miny; (void)maxx; (void)maxy;
    native_legacy_frame_count = native_legacy_frame_count + 1;
}

void native_legacy_frame_colors_observed(const uint32_t *colors, const uint64_t *counts, uint64_t other) {
    (void)colors; (void)counts; (void)other;
}

void native_legacy_swap_stage(unsigned stage) {
    (void)stage;
}

static volatile uint64_t vsyncEvents[6];
static volatile unsigned vsyncHz;

void native_legacy_vsync_observed(unsigned event, unsigned hz) {
    if (event < 6) vsyncEvents[event] = vsyncEvents[event] + 1;
    vsyncHz = hz;
}

void native_legacy_swap_validation_observed(bool accepted, unsigned reason, const void *request, const void *surface) {
    if (accepted) native_legacy_swap_accepted_count = native_legacy_swap_accepted_count + 1;
    else {
        native_legacy_swap_rejected_count = native_legacy_swap_rejected_count + 1;
        native_legacy_rej_reason = reason;
    }
    native_legacy_swap_validation_calls = native_legacy_swap_validation_calls + 1;
    uint32_t n = __atomic_fetch_add(&ws_fb_trace_count, 1, __ATOMIC_RELAXED);
    if (n < 40) {
        IOLog("[q706f-fb %u/40] validateSwap accepted=%u reason=%u surf=%p\n",
              n + 1, accepted ? 1u : 0u, reason, surface);
    }
    native_legacy_swap_validation_result = accepted;
    native_legacy_swap_validation_reason = reason;
    native_legacy_swap_request = (uintptr_t)request;
    native_legacy_swap_surface = (uintptr_t)surface;
    if (accepted && surface) {
        OSObject *surf = const_cast<OSObject *>(reinterpret_cast<const OSObject *>(surface));
        q706f_swap_surf_w = native_legacy_surface_width(surf);
        q706f_swap_surf_h = native_legacy_surface_height(surf);
        q706f_swap_surf_stride = native_legacy_surface_stride(surf);
        q706f_swap_surf_alloc = native_legacy_surface_allocation(surf);
        q706f_swap_surf_fmt = native_legacy_surface_format(surf);
    }
}

void native_legacy_copy_timing_observed(uint64_t ticks, uint64_t bytes) {
    native_legacy_copy_bytes_last = bytes;
    native_legacy_copy_bytes_sum = native_legacy_copy_bytes_sum + bytes;
    native_legacy_copy_n = native_legacy_copy_n + 1;
    native_legacy_copy_last = ticks;
    native_legacy_copy_sum = native_legacy_copy_sum + ticks;
    if (ticks > native_legacy_copy_max) native_legacy_copy_max = ticks;
}

__attribute__((noinline)) void native_legacy_transfer_observed(IOReturn status, const void *request, uint64_t bytes) {
    native_legacy_transfer_calls = native_legacy_transfer_calls + 1;
    native_legacy_transfer_status = status;
    native_legacy_transfer_request = (uintptr_t)request;
    native_legacy_transfer_bytes = bytes;
    if (native_legacy_transfer_calls <= 20) {
        IOLog("[q706f-fb] transfer #%u st=0x%x bytes=%llu\n",
              (unsigned)native_legacy_transfer_calls, (unsigned)status, (unsigned long long)bytes);
    }
}

bool native_legacy_gpu_offer(void *display, IOMemoryDescriptor *memory, uint64_t stride,
                             uint32_t width, uint32_t height, uint32_t format) {
    return gpuHandoffPresenter && native_gop_gpu_offer(gpuHandoffPresenter, display, memory, stride, width, height, format);
}

void native_legacy_gpu_fallback_observed(int status) {
    native_legacy_gpu_last_status = (uint32_t)status;
    native_legacy_gpu_fallbacks = native_legacy_gpu_fallbacks + 1;
    if (native_legacy_gpu_fallbacks <= 10) {
        IOLog("[q706f-fb] gpu_fallback #%u st=0x%x\n",
              (unsigned)native_legacy_gpu_fallbacks, (unsigned)status);
    }
}

__attribute__((noinline)) void native_legacy_retirement_observed(IOService *display) {
    (void)display;
    native_legacy_retirement_calls = native_legacy_retirement_calls + 1;
}

void native_legacy_registration_observed(IOService *display) {
    native_legacy_registration_calls = native_legacy_registration_calls + 1;
    OSSerialize *xml = OSSerialize::withCapacity(2048);
    if (xml && display->serializeProperties(xml)) {
        unsigned size = xml->getLength();
        if (size >= sizeof(native_legacy_properties)) size = sizeof(native_legacy_properties) - 1;
        memcpy(native_legacy_properties, xml->text(), size);
        native_legacy_properties[size] = 0;
        native_legacy_properties_length = size;
    }
    OSSafeReleaseNULL(xml);
}

void native_legacy_client_enter(task_t task, uint32_t type) {
    native_legacy_client_calls = native_legacy_client_calls + 1;
    native_legacy_client_task = (uintptr_t)task;
    native_legacy_client_type = type;
    native_legacy_client_pid = task ? proc_pid((proc_t)get_bsdtask_info(task)) : 0;
    IOLog("Q706fDisplay: client open #%u pid=%d type=0x%x\n",
          (unsigned)native_legacy_client_calls, native_legacy_client_pid, (unsigned)type);
}

void native_legacy_client_observed(IOReturn status, IOUserClient *client) {
    native_legacy_client_status = status;
    native_legacy_client_object = (uintptr_t)client;
    if (client) strlcpy(native_legacy_client_class, client->getMetaClass()->getClassName(), sizeof(native_legacy_client_class));
    IOLog("Q706fDisplay: client #%u pid=%d -> status=0x%x class=%s\n",
          (unsigned)native_legacy_client_calls, native_legacy_client_pid, (unsigned)status,
          client ? native_legacy_client_class : "(null)");
    native_legacy_client_checkpoint();
}

__attribute__((noinline)) bool native_legacy_gop_mapping_observed(IOService *object, IOMemoryMap *mapping,
                                                                   uint32_t width, uint32_t height) {
    if ((uintptr_t)object != native_legacy_object) panic("NativeLegacyDisplay: wrong mapping owner");
    native_legacy_gop_map = (uintptr_t)mapping;
    native_legacy_gop_virtual = mapping->getVirtualAddress();
    native_legacy_gop_physical = mapping->getPhysicalAddress();
    native_legacy_gop_bytes = mapping->getLength();
    native_legacy_gop_width = width;
    native_legacy_gop_height = height;
    native_legacy_gop_mapping_checkpoint();

    unsigned enabled = 0;
    PE_parse_boot_argn("offline-legacy-unit-scale", &enabled, sizeof(enabled));
    if (!enabled) return true;
    native_legacy_unit_scale_calls = native_legacy_unit_scale_calls + 1;
    native_legacy_unit_scale_status = 1;
    unsigned phase = 0;
    PE_parse_boot_argn("offline-legacy-phase", &phase, sizeof(phase));
    PE_Video video = {};
    if (enabled < 1 || enabled > 3 || phase != 4 || unitScaleChosen || PE_current_console(&video) ||
        video.v_width != width || video.v_height != height || video.v_rotate ||
        mapping->getPhysicalAddress() != video.v_baseAddr) {
        return false;
    }
    uint32_t desiredRotation = 0u;
    unsigned rotArg = 0;
    if (PE_parse_boot_argn("q706f-rot", &rotArg, sizeof(rotArg))) {
        desiredRotation = (rotArg == 0u || rotArg == 90u || rotArg == 180u || rotArg == 270u) ? rotArg : 0u;
    }
    unitScaleChosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    if (!unitScaleChosen ||
        !publishOrMatchWord(unitScaleChosen, "display-scale", enabled, unitScaleAdded) ||
        !publishOrMatchWord(unitScaleChosen, "display-rotation", desiredRotation, unitRotationAdded)) {
        finishUnitScalePolicy(false);
        return false;
    }
    OSData *scale = OSDynamicCast(OSData, unitScaleChosen->getProperty("display-scale"));
    OSData *rotation = OSDynamicCast(OSData, unitScaleChosen->getProperty("display-rotation"));
    uint32_t actualScale = 0, actualRotation = 0;
    if (!scale || !rotation || scale->getLength() != 4 || rotation->getLength() != 4) {
        finishUnitScalePolicy(false);
        return false;
    }
    memcpy(&actualScale, scale->getBytesNoCopy(), 4);
    memcpy(&actualRotation, rotation->getBytesNoCopy(), 4);
    native_legacy_chosen_scale = actualScale;
    native_legacy_chosen_rotation = actualRotation;
    native_legacy_unit_scale_status = (actualScale == enabled && actualRotation == desiredRotation) ? 0 : 2;
    IOLog("Q706fDisplayProbe: display-scale=%u display-rotation=%u\n", actualScale, actualRotation);
    if (native_legacy_unit_scale_status) {
        finishUnitScalePolicy(false);
        return false;
    }
    return true;
}

__attribute__((noreturn, noinline)) void native_legacy_backend_guard(unsigned slot, void *object, void *caller) {
    native_legacy_guard_slot = slot;
    native_legacy_guard_object = (uintptr_t)object;
    native_legacy_guard_caller = (uintptr_t)caller;
    panic("NativeLegacyDisplay: leaf=%u caller=%llx stage=%u PM=%u swap=%u/%u copy=%08x bytes=%llu retire=%u",
          slot, (uint64_t)(uintptr_t)caller, native_legacy_stage, native_legacy_pm_stage,
          native_legacy_swap_validation_result, native_legacy_swap_validation_reason,
          (unsigned)native_legacy_transfer_status, native_legacy_transfer_bytes, native_legacy_retirement_calls);
}

void native_legacy_display_probe(void) {
    if (native_legacy_stage) return;
    native_legacy_stage = 1;
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) { native_legacy_display_checkpoint(); return; }
    native_legacy_display_static_init();
    native_gop_presenter_static_init();
    native_legacy_meta_status = OSMetaClass::postModLoad(handle);
    if (native_legacy_meta_status) { native_legacy_display_checkpoint(); return; }

    PE_Video video = {};
    native_legacy_stage = 2;
    if (PE_current_console(&video) || !video.v_baseAddr || !video.v_width || !video.v_height ||
        video.v_depth != 32 || video.v_rotate || video.v_width > 16384 || video.v_height > 16384 ||
        video.v_rowBytes < video.v_width * 4 || video.v_rowBytes > UINT64_MAX / video.v_height) {
        native_legacy_display_checkpoint();
        return;
    }
    IOService *display = native_legacy_display_allocate();
    native_legacy_object = (uintptr_t)display;
    if (!display) { native_legacy_display_checkpoint(); return; }
    native_legacy_object_size = display->getMetaClass()->getClassSize();
    native_legacy_parent_match = (display->metaCast("IOMobileFramebufferLegacy") &&
                                  display->metaCast("IOMobileFramebuffer") &&
                                  display->metaCast("IOService"));
    native_legacy_stage = 3;
    native_legacy_init_result = display->init();
    unsigned phase = 1;
    PE_parse_boot_argn("offline-legacy-phase", &phase, sizeof(phase));
    if (native_legacy_init_result && (phase == 2 || phase == 3 || phase == 4)) {
        pendingLegacyDisplay = display;
        return;
    }
    native_legacy_stage = 7;
    display->release();
    native_legacy_released = 1;
    native_legacy_stage = 8;
    native_legacy_display_checkpoint();
}

void native_legacy_display_late_probe(void) {
    // 0. Start Q706F Ramoops logger (0x9E400000, 896 KiB) & optional warm-reboot-to-Fastboot timer.
    q706f_ramoops_start();

    // 0b. Start bare-metal SM8250 DWC3 USB CDC-ACM live terminal + GSC1 PNG screenshot server
    //     (opt-in via j716f-usb=1; automatically yields if pipa-usb!=0).
    j716f_usb_debug_probe();
    q706f_power_control_install();

    // 0c. Start SM8250 TSENS v2 thermal monitor + EPSS dynamic CPUFreq & L3 boost
    //     (default ON Turbo 3.19 GHz / 2.42 GHz with active thermal clamp; disable via pipa-thermal=0).
    pipa_thermal_probe();

    // 0d. Start TB-Q706F dual-source battery gauge (TI BQ27541 I2C15 + PM8150B SMB5/FG)
    //     so IOPMPowerSource exists before launchd starts powerd.
    native_battery_probe();

    // 0e. Preload QCA6390 Wi-Fi/BT firmware from NGPUADD2 GpuAddon synchronously (before
    //     boot-payload-release=1 frees GpuAddon) and start PCIe0 + QCA6390 Bluetooth 5.2.
    native_wifi_probe();
    pipa_bt_probe();

    // 1. Register software IOAESAccelerator so AppleImage4 /defaults finishes matching cleanly.
    q706f_software_aes_probe();

    // 2. Register AppleKeyStoreState software keybag (aks=1 aks-sls=3 aks-data-identity=2 aks-keybag=1).
    native_keystore_probe();

    // 3. Register built-in virtual en0 so IOTimeSyncClockManager derives its clock ID & unblocks WindowServer.
    {
        unsigned eth = 1;
        PE_parse_boot_argn("q706f-eth", &eth, sizeof(eth));
        if (eth) q706f_ethernet_probe();
    }

    // 4. Bring up SM8250 USB-C Host (DWC3 xHCI + PM8150B GPIO8 OTG_BOOST -> AppleUSBXHCI) (opt-out: pipa-usb=0).
    pipa_usb_host_probe();

    // 5. Bring up Adreno 650 GPU + AGXAccelerator (enabled when pipa-gpu=<1..12> is passed).
    native_gpu_probe();

    // 5b. Register macOS 27.3 IOHIDDevice bridge, PM8150 Power/Vol buttons, and Goodix GT9916 SPI touch.
    q706f_hid_input_probe();
    q706f_buttons_probe();
    q706f_touch_probe();

    // 6. Bring up 2560x1600 GopFramebuffer (IOMobileFramebufferLegacy).
    IOService *display = pendingLegacyDisplay;
    if (!display) return;
    pendingLegacyDisplay = nullptr;

    native_legacy_surface_status = OSKextLoadKextWithIdentifier("com.apple.iokit.IOSurface");
    OSDictionary *matching = IOService::nameMatching("IOSurfaceRoot");
    IOService *surface = matching ? IOService::waitForMatchingService(matching, 5000000000ULL) : nullptr;
    native_legacy_surface_found = surface != nullptr;
    OSSafeReleaseNULL(surface);
    OSSafeReleaseNULL(matching);

    PE_Video video = {};
    if (!native_legacy_surface_status && native_legacy_surface_found && !PE_current_console(&video) &&
        video.v_baseAddr && video.v_width && video.v_height && video.v_depth == 32 &&
        !video.v_rotate && video.v_width <= 16384 && video.v_height <= 16384 &&
        video.v_rowBytes >= video.v_width * 4 && video.v_rowBytes <= UINT64_MAX / video.v_height) {
        native_legacy_video_base = video.v_baseAddr;
        native_legacy_video_bytes = video.v_rowBytes * video.v_height;
        native_legacy_stage = 4;
        IOPlatformDevice *nub = new IOPlatformDevice;
        native_legacy_nub = (uintptr_t)nub;
        bool nubAttached = false, nubStarted = false, attached = false, started = false;
        IORegistryEntry *displayTreeParent = nullptr;
        bool dtAttached = false;
        IOService *parent = IOService::getResourceService();
        IODeviceMemory *memory = IODeviceMemory::withRange(video.v_baseAddr, video.v_rowBytes * video.v_height);
        OSArray *ranges = OSArray::withCapacity(1);
        if (nub && memory && ranges && parent && nub->init()) {
            ranges->setObject(memory);
            nub->setDeviceMemory(ranges);
            nub->setName("NativeGOPFramebuffer");
            // Physical pixel density of Lenovo Tab P12 Pro 12.6-inch 2560x1600 AMOLED panel (240 PPI).
            {
                const uint32_t dotsPerInch = 240;
                if (OSData *pitch = OSData::withBytes(&dotsPerInch, sizeof(dotsPerInch))) {
                    nub->setProperty("dot-pitch", pitch);
                    pitch->release();
                }
                uint32_t nubRot = 0u;
                unsigned rotArg = 0;
                if (PE_parse_boot_argn("q706f-rot", &rotArg, sizeof(rotArg))) {
                    nubRot = (rotArg == 0u || rotArg == 90u || rotArg == 180u || rotArg == 270u) ? rotArg : 0u;
                }
                if (OSData *rotData = OSData::withBytes(&nubRot, sizeof(nubRot))) {
                    nub->setProperty("display-rotation", rotData);
                    rotData->release();
                }
            }
            nubAttached = nub->attach(parent);
            if (nubAttached) nubStarted = nub->start(parent);
            if (nubStarted) {
                unsigned phase = 0;
                PE_parse_boot_argn("offline-legacy-phase", &phase, sizeof(phase));
                if (phase == 4) {
                    displayTreeParent = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
                    const char type[] = "display-subsystem";
                    OSData *data = OSData::withBytes(type, sizeof(type));
                    if (displayTreeParent && data && nub->setProperty("device_type", data)) {
                        nub->setName("gop-display", gIODTPlane);
                        dtAttached = nub->attachToParent(displayTreeParent, gIODTPlane);
                    }
                    OSSafeReleaseNULL(data);
                    native_legacy_dt_attached = dtAttached;
                }
                if (phase == 3) {
                    IOService *presenter = native_gop_presenter_create();
                    bool presenterAttached = false;
                    if (presenter && presenter->init() && (presenterAttached = presenter->attach(nub)) && presenter->start(nub)) {
                        activeGOPPresenter = presenter;
                        activeGOPNub = nub;
                        nub = nullptr;
                        nubAttached = false;
                        nubStarted = false;
                    } else {
                        if (presenterAttached) presenter->detach(nub);
                        OSSafeReleaseNULL(presenter);
                    }
                } else {
                    SInt32 score = 0;
                    native_legacy_probe_match = (phase != 4 || dtAttached) && display->probe(nub, &score) == display;
                    if (native_legacy_probe_match) attached = display->attach(nub);
                    if (attached) {
                        native_legacy_stage = 5;
                        started = display->start(nub);
                        native_legacy_start_result = started;
                    }
                    if (started && phase == 4) {
                        activeLegacyDisplay = display;
                        activeGOPNub = nub;
                        native_legacy_stage = 10;
                        {
                            unsigned char *base = reinterpret_cast<unsigned char *>(display);
                            uint32_t req = *reinterpret_cast<volatile uint32_t *>(base + 8652);
                            uint32_t pow = *reinterpret_cast<volatile uint32_t *>(base + 8656);
                            if (!req) *reinterpret_cast<volatile uint32_t *>(base + 8652) = 1;
                            if (!pow) *reinterpret_cast<volatile uint32_t *>(base + 8656) = 1;
                            __asm__ volatile("dsb ishst" ::: "memory");
                            IOLog("q706f-fb: power state req=%u->1 pow=%u (26C5035r +8652/+8656)\n", req, pow);
                        }
                        display->retain();
                        thread_t dt = nullptr;
                        if (kernel_thread_start(attachAppleDisplayObject, display, &dt) == KERN_SUCCESS) {
                            thread_deallocate(dt);
                        } else {
                            display->release();
                        }
                        {
                            unsigned gpu = 0;
                            PE_parse_boot_argn("fb-gpu", &gpu, sizeof(gpu));
                            if (!gpu) PE_parse_boot_argn("sheng-fb-gpu", &gpu, sizeof(gpu));
                            if (gpu == 1) {
                                IOService *handoff = native_gop_presenter_create();
                                IOService *home = IOService::getResourceService();
                                bool handoffAttached = false;
                                if (handoff && home) native_gop_presenter_set_source(handoff, nub);
                                if (handoff && home && handoff->init() &&
                                    (handoffAttached = handoff->attach(home)) && handoff->start(home)) {
                                    gpuHandoffPresenter = handoff;
                                    IOLog("Q706fDisplayProbe: fb-gpu=1 NativeGOPPresenter attached\n");
                                } else {
                                    if (handoffAttached) handoff->detach(home);
                                    OSSafeReleaseNULL(handoff);
                                    IOLog("Q706fDisplayProbe: fb-gpu=1 NativeGOPPresenter attach FAILED\n");
                                }
                            }
                        }
                        finishUnitScalePolicy(true);
                        OSSafeReleaseNULL(displayTreeParent);
                        native_legacy_display_checkpoint();
                        return;
                    }
                }
            }
        }
        native_legacy_stage = 6;
        finishUnitScalePolicy(false);
        if (started) display->stop(nub);
        if (attached) display->detach(nub);
        if (dtAttached) nub->detachFromParent(displayTreeParent, gIODTPlane);
        if (nubStarted) nub->stop(parent);
        if (nubAttached) nub->detach(parent);
        OSSafeReleaseNULL(ranges);
        OSSafeReleaseNULL(memory);
        OSSafeReleaseNULL(nub);
        OSSafeReleaseNULL(displayTreeParent);
    }
    native_legacy_stage = 7;
    display->release();
    native_legacy_released = 1;
    native_legacy_stage = 8;
    native_legacy_display_checkpoint();
}
}
