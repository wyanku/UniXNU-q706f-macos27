// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB-Q706F (SM8250-AC / PM8150) XNU PE_halt_restart platform shutdown & reboot handler.
// Ported from Denis0x00/UniXNU-j716f J716fPowerControl.c with zero weak_import for arm64e XnuPrelink.
// Pre-maps PM8150 PON SPMI channel, IMEM restart_reason, and SM8250 MPM_PS_HOLD at boot
// so final PEHaltRestart callback performs zero dynamic allocation or page-table updates.
// Disable with boot-arg q706f-halt-restart=0.
#include <stddef.h>
#include <stdint.h>

extern uint64_t ml_io_map(uint64_t phys_addr, uint64_t size);
extern int PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_arg);
extern void IOLog(const char *format, ...);
extern int snprintf(char *str, size_t size, const char *format, ...);
extern int (*PE_halt_restart)(unsigned int type);
extern int native_ufs_store_sync(void);

enum {
    Q706F_PE_HALT_CPU                      = 0u,
    Q706F_PE_RESTART_CPU                   = 1u,
    Q706F_PE_HANG_CPU                      = 2u,
    Q706F_PE_UPS_DELAY_HALT_CPU            = 3u,
    Q706F_PE_PANIC_RESTART_CPU             = 4u,
    Q706F_PE_PANIC_SYNC                    = 5u,
    Q706F_PE_PAGING_OFF                    = 6u,
    Q706F_PE_PANIC_BEGIN                   = 7u,
    Q706F_PE_PANIC_END                     = 8u,
    Q706F_PE_PANIC_RESTART_CPU_NO_CALLOUTS = 9u,
    Q706F_PE_PANIC_DIAGNOSTICS_DONE        = 10u,
    Q706F_PE_PANIC_DIAGNOSTICS_IN_PROGRESS = 11u,
};

enum {
    Q706F_PSCI_FID_VERSION      = 0x84000000u,
    Q706F_PSCI_FID_SYSTEM_OFF   = 0x84000008u,
    Q706F_PSCI_FID_SYSTEM_RESET = 0x84000009u,
    Q706F_PSCI_FID_FEATURES     = 0x8400000Au,
};

enum {
    Q706F_PON_RESET_TYPE_WARM_RESET = 0x01u,
    Q706F_PON_RESET_TYPE_SHUTDOWN   = 0x04u,
    Q706F_PON_RESET_TYPE_HARD_RESET = 0x07u,
};

#define PWR_IMEM_BASE                0x146BF000ULL
#define PWR_IMEM_SIZE                0x00001000ULL
#define PWR_IMEM_RESTART_REASON_OFF  0x0000065Cu
#define PWR_IMEM_REASON_NORMAL       0x77665501u
#define PWR_MPM_PS_HOLD_BASE         0x0C264000ULL
#define PWR_MPM_PS_HOLD_SIZE         0x00001000ULL

#define PWR_SPMI_CORE_BASE           0x0C440000ULL
#define PWR_SPMI_CHNLS_BASE          0x0C600000ULL
#define PWR_SPMI_OBSRVR_BASE         0x0E600000ULL
#define PWR_SPMI_CNFG_BASE           0x0C40A000ULL
#define PWR_SPMI_APID_MAP_OFF        0x0900u
#define PWR_SPMI_CNFG_OWNER_OFF      0x0700u
#define PWR_SPMI_MAX_APIDS           512u
#define PWR_SPMI_OBS_APID_STRIDE     0x0080ULL
#define PWR_SPMI_CHNL_APID_STRIDE    0x10000ULL
#define PWR_PM8150_PON_PPID          0x008u
#define PWR_PON_PS_HOLD_RESET_CTL    0x5Au
#define PWR_PON_PS_HOLD_RESET_CTL2   0x5Bu
#define PWR_PON_S2_RESET_ENABLE      0x80u
#define PWR_PON_SOFT_RB_SPARE        0x8Fu
#define PWR_PON_REASON_MASK          0xFEu

static volatile uint32_t *g_pon_obs = 0;
static volatile uint32_t *g_pon_chnl = 0;
static volatile uint32_t *g_imem_reason = 0;
static volatile uint32_t *g_pshold = 0;
static int g_pon_apid = -1;
static int g_installed = 0;
static int g_replaced_prior = 0;
static volatile int g_panicking = 0;
static int g_off_available = 0;
static int g_reset_available = 0;
static uint32_t g_psci_ver = 0;
static int32_t g_off_feat = -1;
static int32_t g_rst_feat = -1;
static int (*g_prev_halt_restart)(unsigned int) = 0;
static volatile uint32_t g_last_type = 0;
static volatile uint32_t g_last_fid = 0;

static uint64_t pwr_psci_smc(uint64_t fid, uint64_t arg1) {
    register uint64_t x0 __asm__("x0") = fid;
    register uint64_t x1 __asm__("x1") = arg1;
    register uint64_t x2 __asm__("x2") = 0;
    register uint64_t x3 __asm__("x3") = 0;
    __asm__ volatile("smc #0"
                     : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
                     :
                     : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
                       "x12", "x13", "x14", "x15", "x16", "x17", "memory");
    return x0;
}

static void pwr_spin_us(uint32_t usec) {
    uint64_t freq = 0, start = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    if (freq == 0) freq = 19200000ULL;
    const uint64_t ticks = (freq * (uint64_t)usec) / 1000000ULL;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(start));
    for (;;) {
        uint64_t now = 0;
        __asm__ volatile("mrs %0, cntpct_el0" : "=r"(now));
        if ((now - start) >= ticks) break;
        __asm__ volatile("yield" ::: "memory");
    }
}

static int pwr_spmi_wait(volatile uint32_t *eng) {
    for (uint32_t i = 0; i < 100000u; ++i) {
        uint32_t st = eng[0x08u / 4u];
        if (st & 1u) return (st & 0xEu) ? 2 : 0;
    }
    return 1;
}

static void pwr_spmi_write8(volatile uint32_t *chnl, uint8_t reg, uint8_t val) {
    chnl[0x10u / 4u] = val;
    chnl[0x00u / 4u] = ((uint32_t)reg << 4);
    (void)pwr_spmi_wait(chnl);
}

static void pwr_clear_reboot_reason(void) {
    if (g_pon_obs && g_pon_chnl) {
        g_pon_obs[0x00u / 4u] = (1u << 27) | ((uint32_t)PWR_PON_SOFT_RB_SPARE << 4);
        if (pwr_spmi_wait(g_pon_obs) == 0) {
            uint8_t cur = (uint8_t)g_pon_obs[0x18u / 4u];
            uint8_t next = (uint8_t)(cur & ~PWR_PON_REASON_MASK);
            pwr_spmi_write8(g_pon_chnl, PWR_PON_SOFT_RB_SPARE, next);
        }
    }
    if (g_imem_reason) {
        *g_imem_reason = PWR_IMEM_REASON_NORMAL;
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static void pwr_prepare_pshold(uint8_t reset_type) {
    __asm__ volatile("msr daifset, #0xf" ::: "memory");
    if (g_pon_chnl) {
        pwr_spmi_write8(g_pon_chnl, PWR_PON_PS_HOLD_RESET_CTL2, 0u);
        pwr_spin_us(1000u);
        pwr_spmi_write8(g_pon_chnl, PWR_PON_PS_HOLD_RESET_CTL, reset_type);
        pwr_spmi_write8(g_pon_chnl, PWR_PON_PS_HOLD_RESET_CTL2, PWR_PON_S2_RESET_ENABLE);
        pwr_spin_us(1000u);
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static int pwr_drop_pshold(void) {
    if (!g_pshold) return -1;
    *g_pshold = 0u;
    __asm__ volatile("dsb sy" ::: "memory");
    pwr_spin_us(500000u);
    return -1;
}

static int q706f_platform_halt_restart(unsigned int type) {
    g_last_type = type;
    switch (type) {
    case Q706F_PE_PANIC_BEGIN:
    case Q706F_PE_PANIC_END:
    case Q706F_PE_PANIC_DIAGNOSTICS_DONE:
    case Q706F_PE_PANIC_DIAGNOSTICS_IN_PROGRESS:
        g_panicking = 1;
        return g_prev_halt_restart ? g_prev_halt_restart(type) : 0;

    case Q706F_PE_PANIC_RESTART_CPU:
    case Q706F_PE_PANIC_RESTART_CPU_NO_CALLOUTS:
        g_panicking = 1;
        return g_prev_halt_restart ? g_prev_halt_restart(type) : -1;

    case Q706F_PE_PANIC_SYNC:
    case Q706F_PE_PAGING_OFF:
        return 0;

    case Q706F_PE_HALT_CPU:
    case Q706F_PE_UPS_DELAY_HALT_CPU:
        if (g_panicking) return -1;
        (void)native_ufs_store_sync();
        pwr_clear_reboot_reason();
        pwr_prepare_pshold(Q706F_PON_RESET_TYPE_SHUTDOWN);
        if (g_off_available) {
            g_last_fid = Q706F_PSCI_FID_SYSTEM_OFF;
            (void)pwr_psci_smc(Q706F_PSCI_FID_SYSTEM_OFF, 0);
        }
        return pwr_drop_pshold();

    case Q706F_PE_RESTART_CPU:
        if (g_panicking) return -1;
        (void)native_ufs_store_sync();
        pwr_clear_reboot_reason();
        pwr_prepare_pshold(Q706F_PON_RESET_TYPE_HARD_RESET);
        if (g_reset_available) {
            g_last_fid = Q706F_PSCI_FID_SYSTEM_RESET;
            (void)pwr_psci_smc(Q706F_PSCI_FID_SYSTEM_RESET, 0);
        }
        return pwr_drop_pshold();

    default:
        return g_prev_halt_restart ? g_prev_halt_restart(type) : -1;
    }
}

static void pwr_premap_reboot_regs(void) {
    uint64_t core_va = ml_io_map(PWR_SPMI_CORE_BASE, 0x2000u);
    uint64_t cnfg_va = ml_io_map(PWR_SPMI_CNFG_BASE, 0x2000u);
    if (core_va && cnfg_va) {
        volatile uint32_t *core = (volatile uint32_t *)(uintptr_t)core_va;
        volatile uint32_t *cnfg = (volatile uint32_t *)(uintptr_t)cnfg_va;
        uint32_t ver = core[0];
        uint32_t apids = core[1] & 0x7FFu;
        int apid = -1;
        int owner = -1;
        if (ver >= 0x50000000u && ver < 0x70000000u && apids > 0u && apids <= PWR_SPMI_MAX_APIDS) {
            for (uint32_t i = 0; i < apids; ++i) {
                uint32_t m = core[(PWR_SPMI_APID_MAP_OFF + 4u * i) / 4u];
                if (!m || ((m >> 8) & 0xFFFu) != PWR_PM8150_PON_PPID) continue;
                int own = (int)(cnfg[(PWR_SPMI_CNFG_OWNER_OFF + 4u * i) / 4u] & 7u);
                if (apid < 0 || own == 0) {
                    apid = (int)i;
                    owner = own;
                }
            }
        }
        if (apid >= 0 && owner == 0) {
            uint64_t obs_phys = PWR_SPMI_OBSRVR_BASE + PWR_SPMI_OBS_APID_STRIDE * (uint64_t)apid;
            uint64_t obs_page = ml_io_map(obs_phys & ~0xFFFULL, 0x1000u);
            uint64_t ch_phys = PWR_SPMI_CHNLS_BASE + PWR_SPMI_CHNL_APID_STRIDE * (uint64_t)apid;
            uint64_t ch_page = ml_io_map(ch_phys, 0x1000u);
            if (obs_page && ch_page) {
                g_pon_apid = apid;
                g_pon_obs = (volatile uint32_t *)(uintptr_t)(obs_page + (obs_phys & 0xFFFu));
                g_pon_chnl = (volatile uint32_t *)(uintptr_t)ch_page;
            }
        }
    }
    uint64_t imem_va = ml_io_map(PWR_IMEM_BASE, PWR_IMEM_SIZE);
    if (imem_va) {
        g_imem_reason = (volatile uint32_t *)(uintptr_t)(imem_va + PWR_IMEM_RESTART_REASON_OFF);
    }
    uint64_t pshold_va = ml_io_map(PWR_MPM_PS_HOLD_BASE, PWR_MPM_PS_HOLD_SIZE);
    if (pshold_va) {
        g_pshold = (volatile uint32_t *)(uintptr_t)pshold_va;
    }
}

void q706f_power_control_install(void) {
    static int attempted = 0;
    if (attempted) return;
    attempted = 1;

    unsigned enabled = 1u;
    PE_parse_boot_argn("q706f-halt-restart", &enabled, sizeof(enabled));
    if (!enabled) {
        IOLog("[Q706F pwr] PE_halt_restart disabled by q706f-halt-restart=0\n");
        return;
    }

    g_psci_ver = (uint32_t)pwr_psci_smc(Q706F_PSCI_FID_VERSION, 0);
    g_off_feat = (int32_t)pwr_psci_smc(Q706F_PSCI_FID_FEATURES, Q706F_PSCI_FID_SYSTEM_OFF);
    g_rst_feat = (int32_t)pwr_psci_smc(Q706F_PSCI_FID_FEATURES, Q706F_PSCI_FID_SYSTEM_RESET);

    pwr_premap_reboot_regs();

    const int psci_ok = (g_psci_ver != 0u && g_psci_ver != 0xFFFFFFFFu) ? 1 : 0;
    g_off_available = (psci_ok || g_off_feat >= 0) ? 1 : 0;
    g_reset_available = (psci_ok || g_rst_feat >= 0) ? 1 : 0;
    g_panicking = 0;

    // Install unconditionally while preserving any prior handler for panic notifications.
    g_prev_halt_restart = PE_halt_restart;
    g_replaced_prior = (g_prev_halt_restart != 0) ? 1 : 0;
    PE_halt_restart = q706f_platform_halt_restart;
    __asm__ volatile("dsb ish" ::: "memory");
    g_installed = 1;

    IOLog("[Q706F pwr] PE_halt_restart installed (prior=%d) psci=0x%x off=%d(f=%d) reset=%d(f=%d) pon_apid=%d imem=%d pshold=%d\n",
          g_replaced_prior, g_psci_ver, g_off_available, g_off_feat,
          g_reset_available, g_rst_feat, g_pon_apid, g_imem_reason != 0, g_pshold != 0);
}

void q706f_power_control_snapshot(char *out, size_t cap) {
    if (!out || !cap) return;
    snprintf(out, cap,
             "[usb] POWER_CTL: installed=%d prior=%d psci=0x%x off=%d(f=%d) reset=%d(f=%d) pon_apid=%d imem=%d pshold=%d last_type=%u last_fid=0x%x\r\n",
             g_installed, g_replaced_prior, g_psci_ver, g_off_available, g_off_feat,
             g_reset_available, g_rst_feat, g_pon_apid, g_imem_reason != 0, g_pshold != 0,
             g_last_type, g_last_fid);
}
