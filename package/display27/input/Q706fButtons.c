// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB-Q706F PM8150 Power + Volume Up/Down keys for Q706fMacHidInput (report 2 Consumer Control).
// Default ON (0 bytes needed in kernel_args), kill-switch via q706f-buttons=0 (or pipa-buttons=0).
#include <stdint.h>
#include "Q706fButtonsCore.h"

extern uint64_t ml_io_map(uint64_t phys_addr, uint64_t size);
extern int PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_arg);
extern int kernel_thread_start(void (*continuation)(void *, int), void *parameter, void **new_thread);
extern void thread_deallocate(void *thread);
extern void IOSleep(unsigned milliseconds);
extern int snprintf(char *, unsigned long, const char *, ...);
extern void IOLog(const char *format, ...) __attribute__((format(printf, 1, 2)));

#define SPMI_CORE            0x0C440000ull
#define SPMI_OBSRVR          0x0E600000ull
#define SPMI_APID_MAP        0x900u
#define SPMI_MAX_APIDS       512u
#define SPMI_OBS_APID_STRIDE 0x80ull
#define SPMI_CMD             0x00u
#define SPMI_STATUS          0x08u
#define SPMI_RDATA0          0x18u
#define SPMI_POLLS           100000u

char native_buttons_row[120];
volatile uint32_t native_buttons_changes, native_buttons_mask;
volatile int native_buttons_error;

static void (*volatile g_btn_sink)(void *, uint32_t);
static void *volatile g_btn_ctx;

void native_buttons_set_sink(void (*callback)(void *, uint32_t), void *context) {
    __atomic_store_n(&g_btn_sink, (void (*)(void *, uint32_t))0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_btn_ctx, context, __ATOMIC_RELEASE);
    __atomic_store_n(&g_btn_sink, callback, __ATOMIC_RELEASE);
}

static volatile uint32_t *observer_for(volatile uint32_t *core, uint32_t apids, uint32_t ppid) {
    for (uint32_t i = 0; i < apids; ++i) {
        uint32_t map = core[(SPMI_APID_MAP + 4u * i) / 4u];
        if (!map || ((map >> 8) & 0xFFFu) != ppid) continue;
        uint64_t phys = SPMI_OBSRVR + SPMI_OBS_APID_STRIDE * i;
        uint64_t page = ml_io_map(phys & ~0xFFFull, 0x1000ull);
        return page ? (volatile uint32_t *)(uintptr_t)(page + (phys & 0xFFFull)) : 0;
    }
    return 0;
}

static int read8(volatile uint32_t *observer, uint8_t address, uint8_t *value) {
    observer[SPMI_CMD / 4u] = (1u << 27) | ((uint32_t)address << 4);
    for (uint32_t poll = 0; poll < SPMI_POLLS; ++poll) {
        uint32_t status = observer[SPMI_STATUS / 4u];
        if (status & 1u) {
            if (status & 0xEu) return 2;
            *value = (uint8_t)observer[SPMI_RDATA0 / 4u];
            return 0;
        }
    }
    return 1;
}

static void buttons_thread(void *parameter, int wait_result) {
    (void)parameter;
    (void)wait_result;
    volatile uint32_t *core = (volatile uint32_t *)(uintptr_t)ml_io_map(SPMI_CORE, 0x2000ull);
    if (!core) {
        native_buttons_error = -1;
        IOLog("Q706fButtons: init failed err=-1 (spmi core map)\n");
        return;
    }
    uint32_t version = core[0], apids = core[1] & 0x7FFu;
    if (version < 0x50000000u || version >= 0x70000000u || !apids || apids > SPMI_MAX_APIDS) {
        native_buttons_error = -2;
        IOLog("Q706fButtons: init failed err=-2 (spmi ver=%08x apids=%u)\n", version, apids);
        return;
    }
    volatile uint32_t *pon = observer_for(core, apids, BTN_PON_PPID);
    volatile uint32_t *gpio6 = observer_for(core, apids, BTN_GPIO6_PPID);
    if (!pon || !gpio6) {
        native_buttons_error = pon ? -4 : -3;
        IOLog("Q706fButtons: init failed err=%d (pon=%d gpio6=%d)\n", native_buttons_error, pon ? 1 : 0, gpio6 ? 1 : 0);
        return;
    }
    uint8_t type = 0, subtype = 0, mode = 0, pull = 0, en = 0, pon_sts = 0, gpio_sts = 0;
    int rc = read8(gpio6, BTN_GPIO_TYPE, &type) | read8(gpio6, BTN_GPIO_SUBTYPE, &subtype) |
             read8(gpio6, BTN_GPIO_MODE_CTL, &mode) | read8(gpio6, BTN_GPIO_DIG_PULL, &pull) |
             read8(gpio6, BTN_GPIO_EN_CTL, &en) | read8(pon, BTN_RT_STS, &pon_sts) |
             read8(gpio6, BTN_RT_STS, &gpio_sts);
    snprintf(native_buttons_row, sizeof native_buttons_row,
             "start rc%d gpio6 type%02x/%02x mode%02x pull%02x en%02x sts%02x pon sts%02x",
             rc, type, subtype, mode, pull, en, gpio_sts, pon_sts);
    native_buttons_changes = 1;
    IOLog("Q706fButtons: %s\n", native_buttons_row);
    if (rc) {
        native_buttons_error = -5;
        return;
    }

    struct buttons_debounce d = {0, 0, 0};
    uint32_t errors = 0;
    for (;;) {
        IOSleep((d.stable != 0u || d.candidate != d.stable) ? 10u : 40u);
        if (read8(pon, BTN_RT_STS, &pon_sts) || read8(gpio6, BTN_RT_STS, &gpio_sts)) {
            ++errors;
            continue;
        }
        if (!buttons_debounce_step(&d, buttons_mask(pon_sts, gpio_sts), 2u)) continue;
        native_buttons_mask = d.stable;
        void (*cb)(void *, uint32_t) = __atomic_load_n(&g_btn_sink, __ATOMIC_ACQUIRE);
        if (cb) cb(__atomic_load_n(&g_btn_ctx, __ATOMIC_ACQUIRE), d.stable);
        snprintf(native_buttons_row, sizeof native_buttons_row,
                 "keys %s%s%s(mask %x)%s pon %02x gpio6 %02x err %u",
                 (d.stable & BTN_POWER) ? "power " : "",
                 (d.stable & BTN_VOLUME_UP) ? "vol+ " : "",
                 (d.stable & BTN_VOLUME_DOWN) ? "vol- " : "",
                 d.stable, cb ? "" : " no-sink", pon_sts, gpio_sts, errors);
        native_buttons_changes = native_buttons_changes + 1u;
    }
}

void q706f_buttons_probe(void) {
    static int started;
    if (started) return;
    unsigned enabled = 1u;
    if (!PE_parse_boot_argn("q706f-buttons", &enabled, (int)sizeof enabled)) {
        (void)PE_parse_boot_argn("pipa-buttons", &enabled, (int)sizeof enabled);
    }
    if (!enabled) return;
    started = 1;
    void *t = 0;
    if (kernel_thread_start(buttons_thread, 0, &t) == 0) {
        thread_deallocate(t);
    } else {
        native_buttons_error = -6;
    }
}
