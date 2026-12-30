// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB-Q706F macOS 27.3 AppleKeyStoreState probe with strong overrides for all weak hooks
// in NativeKeyStoreEvents.cpp (so arm64e ld64 emits zero N_WEAK_DEF entries).
#include <IOKit/IOService.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSKext.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSSymbol.h>
#include <kern/clock.h>
#include <libkern/OSAtomic.h>
#include <pexpert/pexpert.h>
#include <mach/kmod.h>

#if defined(KERNEL) && !defined(NATIVE_AKS_HOST_TEST) && __has_include("NativeKeyStoreIdentityFile.h")
#include "NativeKeyStoreIdentityFile.h"
#define Q706F_HAVE_AKS_IDENTITY_FILE 1
#endif
#if defined(KERNEL) && !defined(NATIVE_AKS_HOST_TEST) && __has_include("NativeKeyStoreKeybagFile.h")
#include "NativeKeyStoreKeybagFile.h"
#define Q706F_HAVE_AKS_KEYBAG_FILE 1
#endif

extern kmod_info_t g_kernel_kmod_info;
#if defined(Q706F_HAVE_AKS_IDENTITY_FILE) || defined(Q706F_HAVE_AKS_KEYBAG_FILE)
extern "C" volatile dev_t native_owner_data_device;
extern "C" volatile int native_owner_data_stage;
extern "C" volatile int native_owner_data_status;
#endif
extern "C" int32_t native_aks_keybag_load_slots(const uint8_t *slot0, const uint8_t *slot1);
extern "C" void native_keyevents_static_init(void) __asm__("__GLOBAL__sub_I_NativeKeyStoreEvents.cpp");
extern "C" IOService *native_keyevents_allocate(void);
extern "C" int q706f_xnu_copyin(uint64_t uaddr, void *kaddr, size_t len) __asm__("_copyin");

extern "C" {
volatile uint32_t native_keyevents_stage, native_keyevents_refused_opens;
volatile int native_keyevents_status = -1;
volatile uint64_t native_keyevents_service;

void native_keyevents_open_refused(void) {
    native_keyevents_refused_opens = native_keyevents_refused_opens + 1;
}

extern char boot_progress_ext[8][48];
volatile uint32_t native_aks_opens, native_aks_calls;
static volatile uint32_t aks_count[96];
static volatile int32_t aks_rc[96];

bool native_aks_state_enabled(void) {
    static int cached = -1;
    if (cached < 0) {
        unsigned value = 0;
        if (PE_parse_boot_argn("aks", &value, sizeof(value)))
            cached = (value == 1) ? 1 : 0;
        else if (PE_parse_boot_argn("sheng-aks", &value, sizeof(value)))
            cached = (value == 1) ? 1 : 0;
        else
            cached = 0;
    }
    return cached == 1;
}

uint32_t native_aks_lock_state(void) {
    static int cached = -1;
    if (cached < 0) {
        unsigned value = 0;
        if (PE_parse_boot_argn("aks-sls", &value, sizeof(value)) && value <= 7)
            cached = (int)value;
        else if (PE_parse_boot_argn("sheng-aks-sls", &value, sizeof(value)) && value <= 7)
            cached = (int)value;
        else
            cached = 0;
    }
    return (uint32_t)cached;
}

int native_aks_per_user_enabled(void) {
    static int cached = -2;
    if (cached == -2) {
        int mode = 0;
        unsigned value = 0;
        if (PE_parse_boot_argn("aks-per-user", &value, sizeof(value)))
            mode = (value != 0) ? 1 : 0;
        cached = mode;
    }
    return cached;
}

uint32_t native_aks_caller_uid(void) {
    return 0xffffffffu;  // unixnu::aks_keybag::kUidShared
}

int native_aks_caller_is_lastatus(void) {
    return 0;
}

int native_aks_ref_key_enabled(void) {
    static int cached = -2;
    if (cached == -2) {
        int mode = 1;
        unsigned value = 1;
        if (PE_parse_boot_argn("aks-ref-key", &value, sizeof(value)))
            mode = (value != 0) ? 1 : 0;
        cached = mode;
    }
    return cached;
}

int native_aks_keybag_enabled(void) {
    static int cached = -2;
    if (cached == -2) {
        int mode = 0;
        unsigned value = 0;
        if (PE_parse_boot_argn("aks-keybag", &value, sizeof(value)))
            mode = (value != 0) ? 1 : 0;
        cached = mode;
    }
    return cached;
}

int native_aks_passcode_reset(void) {
    static int cached = -2;
    if (cached == -2) {
        int mode = 0;
        unsigned value = 0;
        if (PE_parse_boot_argn("passcode-reset", &value, sizeof(value)))
            mode = (value != 0) ? 1 : 0;
        cached = mode;
    }
    return cached;
}

#ifdef Q706F_HAVE_AKS_KEYBAG_FILE
static IOLock *volatile gKeybagLock = nullptr;

static IOLock *keybag_lock_get(void) {
    IOLock *lk = __atomic_load_n(&gKeybagLock, __ATOMIC_ACQUIRE);
    if (!lk) {
        IOLock *created = IOLockAlloc();
        if (!created) return nullptr;
        IOLock *expected = nullptr;
        if (__atomic_compare_exchange_n(&gKeybagLock, &expected, created, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            lk = created;
        } else {
            IOLockFree(created);
            lk = expected;
        }
    }
    return lk;
}

static bool keybag_data_ready(void) {
    return native_owner_data_stage >= 4 && native_owner_data_status == 0 && native_owner_data_device != NODEV;
}

void native_aks_keybag_lock(void) {
    if (IOLock *lk = keybag_lock_get()) IOLockLock(lk);
}

void native_aks_keybag_unlock(void) {
    if (IOLock *lk = __atomic_load_n(&gKeybagLock, __ATOMIC_ACQUIRE)) IOLockUnlock(lk);
}

int native_aks_keybag_copyin(uint64_t uaddr, void *dst, size_t len) {
    if (!dst || len == 0) return 0;
    return q706f_xnu_copyin(uaddr, dst, len);
}

uint64_t native_aks_keybag_now_seconds(void) {
    clock_sec_t sec = 0;
    clock_nsec_t nsec = 0;
    clock_get_system_nanotime(&sec, &nsec);
    return static_cast<uint64_t>(sec);
}

void *native_aks_keybag_alloc_scratch(size_t bytes) {
    if (!bytes || bytes > (32u * 1024u * 1024u)) return nullptr;
    return IOMallocData(bytes);
}

void native_aks_keybag_free_scratch(void *ptr, size_t bytes) {
    if (!ptr) return;
    if (bytes) {
        volatile uint8_t *p = static_cast<volatile uint8_t *>(ptr);
        for (size_t i = 0; i < bytes; ++i) p[i] = 0;
    }
    IOFreeData(ptr, bytes);
}

bool native_aks_keybag_write_slot(uint32_t slotIndex, const uint8_t slotData[4096]) {
    if (!keybag_data_ready() || !slotData || slotIndex > 1u) return false;
    return unixnu::aks_keybag_file::writeSlot(native_owner_data_device, slotIndex, slotData) == 0;
}

static void native_aks_keybag_try_load(void) {
    static volatile uint32_t gKeybagLoaded = 0;
    if (__atomic_load_n(&gKeybagLoaded, __ATOMIC_ACQUIRE) != 0) return;
    if (native_aks_keybag_enabled() <= 0 || !keybag_data_ready()) return;
    uint32_t expected = 0;
    if (!__atomic_compare_exchange_n(&gKeybagLoaded, &expected, 1u, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    constexpr size_t kDual = unixnu::aks_keybag::kDualSlotBytes;
    uint8_t *buf = static_cast<uint8_t *>(IOMallocData(kDual));
    if (!buf) {
        __atomic_store_n(&gKeybagLoaded, 0u, __ATOMIC_RELEASE);
        return;
    }
    memset(buf, 0, kDual);
    int err = unixnu::aks_keybag_file::loadDualSlots(native_owner_data_device, buf);
    if (err == 0 || err == ENOENT) {
        (void)native_aks_keybag_load_slots(buf, buf + unixnu::aks_keybag::kSlotSize);
    } else {
        __atomic_store_n(&gKeybagLoaded, 2u, __ATOMIC_RELEASE);
    }
    native_aks_keybag_free_scratch(buf, kDual);
}
#endif

static void aks_publish(void) {
    char row[48];
    unsigned used = 0;
    row[0] = 0;
    for (unsigned sel = 0; sel < 96; ++sel) {
        if (!aks_count[sel]) continue;
        char token[16];
        int n = snprintf(token, sizeof token, "%u:%u%s ", sel, aks_count[sel], aks_rc[sel] ? "e" : "");
        if (n <= 0 || used + (unsigned)n > 46) break;
        memcpy(row + used, token, (size_t)n + 1);
        used += (unsigned)n;
    }
    char head[48];
    snprintf(head, sizeof head, "AKS opens=%u calls=%u", native_aks_opens, native_aks_calls);
    for (unsigned i = 0; i < 47; ++i) boot_progress_ext[0][i] = head[i] ? head[i] : ' ';
    boot_progress_ext[0][47] = 0;
    unsigned i = 0;
    for (; i < 47 && row[i]; ++i) boot_progress_ext[1][i] = row[i];
    for (; i < 47; ++i) boot_progress_ext[1][i] = ' ';
    boot_progress_ext[1][47] = 0;
}

size_t native_aks_device_id(uint8_t *out, size_t capacity) {
    if (!out || capacity < 8) return 0;
#ifdef Q706F_HAVE_AKS_IDENTITY_FILE
    unsigned mode = 0;
    if (PE_parse_boot_argn("aks-data-identity", &mode, sizeof(mode)) && mode >= 1 &&
        native_owner_data_stage >= 4 && native_owner_data_status == 0 && native_owner_data_device != NODEV) {
        static uint8_t cachedId[32];
        static size_t cachedLen = 0;
        if (cachedLen == 0) {
            uint8_t idBuf[32];
            memset(idBuf, 0, sizeof(idBuf));
            const bool allowCreate = (mode >= 2);
            if (unixnu::aks_identity::loadOrCreateDataIdentity(native_owner_data_device, idBuf, allowCreate) == 0) {
                memcpy(cachedId, idBuf, sizeof(idBuf));
                cachedLen = sizeof(idBuf);
            }
        }
        if (cachedLen > 0) {
            const size_t n = cachedLen < capacity ? cachedLen : capacity;
            memcpy(out, cachedId, n);
            return n;
        }
    }
#endif
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    if (!chosen) return 0;
    OSData *id = OSDynamicCast(OSData, chosen->getProperty("unique-chip-id"));
    size_t n = 0;
    if (id && id->getLength() > 0) {
        n = id->getLength() < capacity ? id->getLength() : capacity;
        memcpy(out, id->getBytesNoCopy(), n);
    }
    chosen->release();
    return n;
}

void native_aks_opened(void) {
    __atomic_add_fetch(&native_aks_opens, 1u, __ATOMIC_RELAXED);
#ifdef Q706F_HAVE_AKS_KEYBAG_FILE
    native_aks_keybag_try_load();
#endif
    aks_publish();
}

void native_aks_call(uint32_t selector, int32_t result) {
    __atomic_add_fetch(&native_aks_calls, 1u, __ATOMIC_RELAXED);
    if (selector < 96) {
        __atomic_add_fetch(&aks_count[selector], 1u, __ATOMIC_RELAXED);
        aks_rc[selector] = result;
    }
    aks_publish();
}

void native_aks_call_detail(uint32_t, uint32_t, uint64_t, int32_t) {}
int native_aks_per_user_not_found(void) { return 0; }
int native_aks_soft_screen_lock(void) { return 0; }

static void native_keyevents_probe(void) {
    unsigned enabled = 0, original = 0;
    if (!PE_parse_boot_argn("offline-key-events", &enabled, sizeof(enabled)) || enabled != 1 ||
        native_keyevents_stage) return;
    native_keyevents_stage = 1;
    PE_parse_boot_argn("offline-keystore", &original, sizeof(original));
    native_keyevents_status = kIOReturnNotPermitted;
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    if (!chosen) { native_keyevents_status = kIOReturnNoDevice; return; }
    OSData *data = OSDynamicCast(OSData, chosen->getProperty("ephemeral-storage"));
    uint32_t ephemeral = 0;
    if (data && data->getLength() == sizeof(ephemeral))
        memcpy(&ephemeral, data->getBytesNoCopy(), sizeof(ephemeral));
    OSSafeReleaseNULL(chosen);
    if (ephemeral != 1 || original) return;
    const OSSymbol *name = OSSymbol::withCString("AppleKeyStore");
    bool absent = name && !OSMetaClass::getMetaClassWithName(name);
    OSSafeReleaseNULL(name);
    if (!absent) return;
    IOService *provider = IOService::getResourceService();
    if (!provider) return;
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) return;
    native_keyevents_static_init();
    native_keyevents_status = OSMetaClass::postModLoad(handle);
    if (native_keyevents_status) return;
    native_keyevents_stage = 2;
    IOService *service = native_keyevents_allocate();
    bool initialized = service && service->init();
    bool attached = initialized && service->attach(provider);
    bool started = attached && service->start(provider);
    if (!started) {
        if (attached) service->detach(provider);
        OSSafeReleaseNULL(service);
        native_keyevents_status = kIOReturnError;
        return;
    }
    native_keyevents_service = (uintptr_t)service;
    native_keyevents_status = kIOReturnSuccess;
    native_keyevents_stage = 3;
    IOLog("Q706fKeyStore: AppleKeyStore registered (aks=%u sls=%u keybag=%d)\n",
          native_aks_state_enabled() ? 1u : 0u, native_aks_lock_state(), native_aks_keybag_enabled());
}

volatile uint32_t native_keystore_stage;
volatile int native_keystore_load_status = -1;
volatile uint64_t native_keystore_service;
volatile uint32_t native_keystore_class_size;

void native_keystore_probe(void) {
    native_keyevents_probe();
}
}
