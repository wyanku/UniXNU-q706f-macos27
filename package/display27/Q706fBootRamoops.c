// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB-Q706F (Lenovo Tab P12 Pro / Xiaoxin Pad Pro 12.6, SM8250-AC) unattended Ramoops logger
// and PM8150 warm-reboot-to-Fastboot controller.
//
// Hardware verified against stock TB-Q706F DTB (q706f.dtb) & uefi-j716f MemoryMapLib.c:
//   - ramoops@9e400000: 1 MiB reserved region (UEFI marks 0x9E400000..0x9F300000 NoHob).
//     We use the first 896 KiB (0x9E400000..0x9E4E0000) as a Linux persistent_ram_buffer
//     ("DBGC" signature) so q706f-log-reader.img mounts it natively as /sys/fs/pstore/console-ramoops-0.
//   - SPMI arbiter v5 @ 0x0C440000 (chnls 0x0C600000, obsrvr 0x0E600000, cnfg 0x0C40A000, EE 0)
//   - PM8150 PON @ SID 0 peripheral 0x08 (PPID 0x008)
//   - IMEM restart_reason @ 0x146BF65C (RESTART_BOOTLOADER = 0x77665500)
//   - PS_HOLD @ 0x0C264000
//
// Boot arguments:
//   q706f-ramoops=0|1           (default 1: always log into 0x9E400000)
//   q706f-restart-after=<sec>   (also accepts pipa-restart-after=<sec>; default 0 = never auto-reboot)
//   q706f-panic-restart-after=<sec> (default 10 when restart-after > 0, else 0)
//   q706f-wd=0|1                (default 0; 1 arms 60s PM8150 warm-reset watchdog fed every 2s)
//
// ZERO __attribute__((weak_import)) declarations (arm64e XnuPrelink safe).
#include <stddef.h>
#include <stdint.h>

typedef uint64_t u64;
typedef uint32_t u32;
typedef uint8_t  u8;

#define ZONE_BASE  0x9E400000UL
#define ZONE_SIZE  0x000E0000UL   /* 896 KiB console ring inside stock 1 MiB ramoops@9e400000 */
#define ZONE_SIG   0x43474244U    /* "DBGC" */
#define ZONE_HEAD  12UL
#define ZONE_DATA  (ZONE_SIZE - ZONE_HEAD)
#define PASS_MS    100U

/* SM8250 SPMI v5 arbiter + PM8150 PON (PPID 0x008) */
#define SPMI_CORE             0x0C440000UL
#define SPMI_CHNLS            0x0C600000UL
#define SPMI_OBSRVR           0x0E600000UL
#define SPMI_CNFG             0x0C40A000UL
#define SPMI_EE               0U
#define SPMI_APID_MAP         0x900U
#define SPMI_CNFG_OWNER       0x700U
#define SPMI_MAX_APIDS        512U
#define SPMI_OBS_APID_STRIDE  0x80UL
#define SPMI_CHNL_APID_STRIDE 0x10000UL
#define SPMI_CMD              0x00U
#define SPMI_STATUS           0x08U
#define SPMI_WDATA0           0x10U
#define SPMI_RDATA0           0x18U
#define SPMI_POLLS            100000U
#define PON_PPID              0x008U
#define PON_KPDPWR_S2_CTL     0x42
#define PON_COMBO_S2_CTL      0x4A
#define PON_PS_HOLD_RST_CTL   0x5A
#define PON_SOFT_RB_SPARE     0x8F
#define PON_RESET_EN          0x80
#define PON_REASON_BOOTLOADER (2U << 1)
#define PON_WD_S1_TIMER       0x54
#define PON_WD_S2_TIMER       0x55
#define PON_WD_S2_CTL         0x56
#define PON_WD_S2_CTL2        0x57
#define PON_WD_PET            0x58
#define PON_WD_S2_EN          0x80
#define PON_WD_PET_BIT        0x01
#define PON_WD_RESET_WARM     0x01
#define PS_HOLD               0x0C264000UL
#define IMEM_RESTART_REASON   0x146BF65CUL
#define RESTART_BOOTLOADER    0x77665500U
#define SCM_WDOG_DEBUG_OFF    0xC2000109UL
#define SCM_HALT_PMIC_ARB     0xC2000901UL
#define PSCI_SYSTEM_RESET     0x84000009UL

#define Q706F_GPU_ROWS 30U

extern u64 ml_io_map(u64 phys_addr, u64 size);
extern int PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_arg);
extern int kernel_thread_start(void (*continuation)(void *, int), void *parameter, void **new_thread);
extern void thread_deallocate(void *thread);
extern void IOSleep(unsigned milliseconds);
extern int snprintf(char *, size_t, const char *, ...);
extern int strncmp(const char *, const char *, size_t);
extern size_t strlcpy(char *, const char *, size_t);

struct q706f_msgbuf {
    int msg_magic;
    int msg_size;
    int msg_bufx;
    int msg_bufr;
    char *msg_bufc;
};
extern struct q706f_msgbuf *msgbufp;

/* Strongly defined by GpuProbe.cpp and Q706fDisplayProbe.cpp */
extern char native_gpu_rows[Q706F_GPU_ROWS][120];
extern volatile u32 native_gpu_step;
extern volatile u32 native_legacy_stage;
extern volatile u32 native_legacy_swap_validation_calls;
extern volatile u32 native_legacy_swap_accepted_count;
extern volatile u32 native_legacy_swap_rejected_count;
extern volatile u32 native_legacy_rej_reason;
extern volatile u64 native_legacy_rej_surface[7];
extern volatile u32 native_legacy_transfer_calls;
extern volatile int native_legacy_transfer_status;
extern volatile u64 native_legacy_transfer_bytes;
extern volatile u32 native_legacy_retirement_calls;
extern volatile u32 native_legacy_frame_count;
extern volatile u32 native_legacy_client_calls;
extern volatile u32 native_legacy_gpu_fallbacks;
extern volatile u32 native_legacy_gpu_last_status;

/* Exported for patch-xnu-entry-probe.py --panic-screen (256-byte banner) */
char boot_progress_panic_text[256];

static volatile u8 *g_zone;
static volatile u32 *g_ps_hold;
static volatile u32 *g_imem;
static volatile u32 *g_pon_obs;
static volatile u32 *g_pon_chnl;
static volatile int g_lock;
static volatile int g_started;
static char g_last_byte = '\n';
static u32 g_restart_after;
static u32 g_panic_restart_after;
static u32 g_wd_mode;

static u64 take_lock(void) {
    u64 daif;
    __asm__ volatile("mrs %0, daif\n\tmsr daifset, #3" : "=r"(daif) :: "memory");
    while (__atomic_exchange_n(&g_lock, 1, __ATOMIC_ACQUIRE)) {}
    return daif;
}

static void give_lock(u64 daif) {
    __atomic_store_n(&g_lock, 0, __ATOMIC_RELEASE);
    __asm__ volatile("msr daif, %0" :: "r"(daif) : "memory");
}

static u64 hw_ticks(void) {
    u64 t;
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(t) :: "memory");
    return t;
}

static u64 hw_freq(void) {
    u64 f;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
    return f ? f : 19200000UL;
}

static void busy_delay_ms(u64 ms) {
    const u64 start = hw_ticks();
    const u64 wait = (hw_freq() / 1000UL) * ms;
    while (hw_ticks() - start < wait) {}
}

static void zone_put_locked(const char *text, unsigned n) {
    if (!g_zone || !n) return;
    volatile u32 *head = (volatile u32 *)g_zone;
    u32 start = head[1];
    u32 size = head[2];
    if (head[0] != ZONE_SIG || start >= ZONE_DATA || size > ZONE_DATA) {
        head[0] = ZONE_SIG;
        start = 0;
        size = 0;
    }
    for (unsigned i = 0; i < n; ++i) {
        g_zone[ZONE_HEAD + start] = (u8)text[i];
        start = (start + 1U == (u32)ZONE_DATA) ? 0U : (start + 1U);
    }
    size = (size + n > (u32)ZONE_DATA) ? (u32)ZONE_DATA : (size + n);
    head[1] = start;
    head[2] = size;
    g_last_byte = text[n - 1];
    __asm__ volatile("dsb sy" ::: "memory");
}

static void ramoops_put(const char *text, unsigned n) {
    if (!g_zone || !n) return;
    u64 daif = take_lock();
    zone_put_locked(text, n);
    give_lock(daif);
}

static void ramoops_line(const char *prefix, const char *text) {
    char buf[512];
    int n = snprintf(buf, sizeof(buf), "%s[q706f] %s%s\n",
                     g_last_byte == '\n' ? "" : "\n",
                     prefix ? prefix : "",
                     text ? text : "");
    if (n > 0) {
        unsigned len = (unsigned)n < sizeof(buf) ? (unsigned)n : (unsigned)(sizeof(buf) - 1U);
        ramoops_put(buf, len);
    }
}

static void drain_msgbuf(void) {
    static int last = -1;
    struct q706f_msgbuf *m = msgbufp;
    if (!m || !m->msg_bufc || m->msg_size <= 0) return;
    const int size = m->msg_size;
    const int x = m->msg_bufx;
    if (x < 0 || x >= size) return;
    if (last < 0) {
        /* First pass: grab everything currently in msgbuf from 0..x (or wrap if full). */
        int start = 0;
        if (m->msg_bufc[x] != '\0') {
            start = (x + 1) % size;
        }
        last = start;
    }
    const int n = (x - last + size) % size;
    if (n <= 0) return;
    if (last + n <= size) {
        ramoops_put(m->msg_bufc + last, (unsigned)n);
    } else {
        ramoops_put(m->msg_bufc + last, (unsigned)(size - last));
        ramoops_put(m->msg_bufc, (unsigned)(n - (size - last)));
    }
    last = x;
}

static void dump_gpu_rows(void) {
    static char last_rows[Q706F_GPU_ROWS][120];
    for (unsigned i = 0; i < Q706F_GPU_ROWS; ++i) {
        if (!native_gpu_rows[i][0]) continue;
        if (strncmp(last_rows[i], native_gpu_rows[i], sizeof(last_rows[i])) == 0) continue;
        strlcpy(last_rows[i], native_gpu_rows[i], sizeof(last_rows[i]));
        ramoops_line("gpu: ", last_rows[i]);
    }
}

static void dump_display_state(void) {
    static char last_disp[320];
    char cur[320];
    snprintf(cur, sizeof(cur),
             "stage=%u clients=%u val=%u(ok=%u rej=%u reason=%u) xfer=%u(st=0x%x bytes=%llu) ret=%u frames=%u gpufb=%u(st=0x%x) gstep=%u rejsurf=%llux%llu fmt=0x%x pl=%llu str=%llu",
             (unsigned)native_legacy_stage,
             (unsigned)native_legacy_client_calls,
             (unsigned)native_legacy_swap_validation_calls,
             (unsigned)native_legacy_swap_accepted_count,
             (unsigned)native_legacy_swap_rejected_count,
             (unsigned)native_legacy_rej_reason,
             (unsigned)native_legacy_transfer_calls,
             (unsigned)native_legacy_transfer_status,
             (unsigned long long)native_legacy_transfer_bytes,
             (unsigned)native_legacy_retirement_calls,
             (unsigned)native_legacy_frame_count,
             (unsigned)native_legacy_gpu_fallbacks,
             (unsigned)native_legacy_gpu_last_status,
             (unsigned)native_gpu_step,
             (unsigned long long)native_legacy_rej_surface[0],
             (unsigned long long)native_legacy_rej_surface[1],
             (unsigned)native_legacy_rej_surface[2],
             (unsigned long long)native_legacy_rej_surface[3],
             (unsigned long long)native_legacy_rej_surface[4]);
    if (strncmp(last_disp, cur, sizeof(last_disp)) != 0) {
        strlcpy(last_disp, cur, sizeof(last_disp));
        ramoops_line("disp: ", last_disp);
    }
}

/* ---- SPMI v5 + PM8150 PON warm-reset-to-Fastboot ---- */
static int spmi_wait(volatile u32 *channel) {
    for (u32 poll = 0; poll < SPMI_POLLS; ++poll) {
        u32 status = channel[SPMI_STATUS / 4];
        if (status & 1U) return (status & 0xEU) ? 2 : 0;
    }
    return 1;
}

static int spmi_read8(volatile u32 *observer, u8 addr, u8 *val) {
    observer[SPMI_CMD / 4] = (1U << 27) | ((u32)addr << 4);
    int rc = spmi_wait(observer);
    if (!rc) *val = (u8)observer[SPMI_RDATA0 / 4];
    return rc;
}

static int spmi_write8(volatile u32 *channel, u8 addr, u8 val) {
    if (!channel) return 1;
    channel[SPMI_WDATA0 / 4] = val;
    channel[SPMI_CMD / 4] = (u32)addr << 4;
    return spmi_wait(channel);
}

static int spmi_update8(volatile u32 *observer, volatile u32 *channel, u8 addr, u8 mask, u8 val) {
    u8 old = 0;
    int rc = spmi_read8(observer, addr, &old);
    if (rc) return rc;
    return spmi_write8(channel, addr, (u8)((old & ~mask) | (val & mask)));
}

static int spmi_warm_reset(volatile u32 *observer, volatile u32 *channel, u8 ctl) {
    u8 en = 0;
    int rc = spmi_read8(observer, (u8)(ctl + 1U), &en);
    if (!rc && (en & PON_RESET_EN)) {
        rc = spmi_update8(observer, channel, (u8)(ctl + 1U), PON_RESET_EN, 0);
        busy_delay_ms(1);
    }
    if (!rc) rc = spmi_update8(observer, channel, ctl, 0x0F, 0x01);
    if (!rc && (en & PON_RESET_EN)) {
        rc = spmi_update8(observer, channel, (u8)(ctl + 1U), PON_RESET_EN, PON_RESET_EN);
    }
    return rc;
}

static u32 prepare_warm_fastboot(void) {
    volatile u32 *core = (volatile u32 *)ml_io_map(SPMI_CORE, 0x2000);
    volatile u32 *cnfg = (volatile u32 *)ml_io_map(SPMI_CNFG, 0x1000);
    if (!core || !cnfg) return 0x01;
    u32 version = core[0];
    u32 apids = core[1] & 0x7FFU;
    if (version < 0x50000000U || version >= 0x70000000U) return 0x10;
    if (!apids || apids > SPMI_MAX_APIDS) return 0x11;
    int apid = -1;
    for (u32 i = 0; i < apids; ++i) {
        u32 map = core[(SPMI_APID_MAP + 4U * i) / 4U];
        if (!map || ((map >> 8) & 0xFFFU) != PON_PPID) continue;
        if (apid < 0 || (cnfg[(SPMI_CNFG_OWNER + 4U * i) / 4U] & 7U) == SPMI_EE) apid = (int)i;
    }
    if (apid < 0) return 0x12;
    if ((cnfg[(SPMI_CNFG_OWNER + 4U * (u32)apid) / 4U] & 7U) != SPMI_EE) return 0x13;
    u64 obs_phys = SPMI_OBSRVR + SPMI_OBS_APID_STRIDE * (u64)apid;
    volatile u8 *obs_page = (volatile u8 *)ml_io_map(obs_phys & ~0xFFFUL, 0x1000);
    volatile u32 *chnl = (volatile u32 *)ml_io_map(SPMI_CHNLS + SPMI_CHNL_APID_STRIDE * (u64)apid, 0x1000);
    if (!obs_page || !chnl) return 0x02;
    volatile u32 *obs = (volatile u32 *)(obs_page + (obs_phys & 0xFFFUL));
    g_pon_obs = obs;
    g_pon_chnl = chnl;
    u8 type = 0, subtype = 0;
    if (spmi_read8(obs, 0x04, &type) || spmi_read8(obs, 0x05, &subtype)) return 0x20;
    if (type != 0x01 || (subtype != 0x04 && subtype != 0x05)) return 0x21;
    if (spmi_update8(obs, chnl, PON_SOFT_RB_SPARE, 0xFE, PON_REASON_BOOTLOADER)) return 0x30;
    if (spmi_warm_reset(obs, chnl, PON_PS_HOLD_RST_CTL)) return 0x40;
    if (spmi_warm_reset(obs, chnl, PON_KPDPWR_S2_CTL)) return 0x41;
    if (spmi_warm_reset(obs, chnl, PON_COMBO_S2_CTL)) return 0x42;
    return 0;
}

static u64 smc3(u64 fn, u64 a1, u64 a2, u64 a3) {
    register u64 x0 __asm__("x0") = fn;
    register u64 x1 __asm__("x1") = a1;
    register u64 x2 __asm__("x2") = a2;
    register u64 x3 __asm__("x3") = a3;
    __asm__ volatile("smc #0"
                     : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
                     :
                     : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
                       "x12", "x13", "x14", "x15", "x16", "x17", "memory");
    return x0;
}

__attribute__((noreturn)) static void restart_into_fastboot(void) {
    __asm__ volatile("msr daifset, #3" ::: "memory");
    if (g_ps_hold && g_imem) {
        *g_imem = RESTART_BOOTLOADER;
        __asm__ volatile("dsb sy" ::: "memory");
        smc3(SCM_WDOG_DEBUG_OFF, 2, 1, 0);
        smc3(SCM_HALT_PMIC_ARB, 1, 0, 0);
        *g_ps_hold = 0;
        __asm__ volatile("dsb sy" ::: "memory");
        busy_delay_ms(1000);
        ramoops_line("restart: ", "PS_HOLD did not reset; falling back to PSCI SYSTEM_RESET");
    }
    smc3(PSCI_SYSTEM_RESET, 0, 0, 0);
    for (;;) { __asm__ volatile("wfi"); }
}

static void watchdog_thread(void *arg, int res) {
    (void)arg; (void)res;
    if (!g_pon_obs || !g_pon_chnl) return;
    if (spmi_update8(g_pon_obs, g_pon_chnl, PON_WD_S2_CTL2, PON_WD_S2_EN, 0)) return;
    if (spmi_write8(g_pon_chnl, PON_WD_S1_TIMER, 60)) return;
    if (spmi_write8(g_pon_chnl, PON_WD_S2_TIMER, 0)) return;
    if (spmi_update8(g_pon_obs, g_pon_chnl, PON_WD_S2_CTL, 0x0F, PON_WD_RESET_WARM)) return;
    if (spmi_update8(g_pon_obs, g_pon_chnl, PON_WD_S2_CTL2, PON_WD_S2_EN, PON_WD_S2_EN)) return;
    (void)spmi_write8(g_pon_chnl, PON_WD_PET, PON_WD_PET_BIT);
    ramoops_line("wd: ", "PM8150 60s warm watchdog armed");
    for (;;) {
        IOSleep(2000);
        (void)spmi_write8(g_pon_chnl, PON_WD_PET, PON_WD_PET_BIT);
    }
}

static void ramoops_worker(void *arg, int res) {
    (void)arg; (void)res;
    const u64 start_ticks = hw_ticks();
    const u64 freq = hw_freq();
    u32 tick_count = 0;

    if (g_restart_after > 0 || g_panic_restart_after > 0 || g_wd_mode > 0) {
        u32 rc = prepare_warm_fastboot();
        char msg[96];
        snprintf(msg, sizeof(msg), "prepare_warm_fastboot rc=0x%x restart_after=%us panic_restart=%us wd=%u",
                 (unsigned)rc, (unsigned)g_restart_after, (unsigned)g_panic_restart_after, (unsigned)g_wd_mode);
        ramoops_line("pmic: ", msg);
        if (rc == 0 && g_wd_mode > 0) {
            void *wt = 0;
            if (kernel_thread_start(watchdog_thread, 0, &wt) == 0 && wt) {
                thread_deallocate(wt);
            }
        }
    }

    for (;;) {
        drain_msgbuf();
        if ((tick_count % 5U) == 0U) {
            dump_gpu_rows();
            dump_display_state();
        }
        if (boot_progress_panic_text[0]) {
            ramoops_line("panic: ", boot_progress_panic_text);
            if (g_panic_restart_after > 0) {
                char msg[64];
                snprintf(msg, sizeof(msg), "panic detected -> warm reboot to fastboot in %us",
                         (unsigned)g_panic_restart_after);
                ramoops_line("restart: ", msg);
                IOSleep(g_panic_restart_after * 1000U);
                drain_msgbuf();
                dump_gpu_rows();
                dump_display_state();
                restart_into_fastboot();
            }
        }
        if (g_restart_after > 0) {
            u64 elapsed_s = (hw_ticks() - start_ticks) / freq;
            if (elapsed_s >= (u64)g_restart_after) {
                char msg[96];
                snprintf(msg, sizeof(msg), "elapsed %llus >= %us -> flushing and warm-rebooting to fastboot",
                         (unsigned long long)elapsed_s, (unsigned)g_restart_after);
                ramoops_line("restart: ", msg);
                drain_msgbuf();
                dump_gpu_rows();
                dump_display_state();
                restart_into_fastboot();
            }
        }
        ++tick_count;
        IOSleep(PASS_MS);
    }
}

void q706f_ramoops_start(void) {
    if (__atomic_exchange_n(&g_started, 1, __ATOMIC_ACQ_REL)) return;

    unsigned enable = 1;
    PE_parse_boot_argn("q706f-ramoops", &enable, (int)sizeof(enable));
    if (!enable) return;

    unsigned ra = 0;
    if (PE_parse_boot_argn("q706f-restart-after", &ra, (int)sizeof(ra)) ||
        PE_parse_boot_argn("pipa-restart-after", &ra, (int)sizeof(ra))) {
        g_restart_after = ra;
    }
    unsigned pra = (g_restart_after > 0) ? 10U : 0U;
    if (PE_parse_boot_argn("q706f-panic-restart-after", &pra, (int)sizeof(pra)) ||
        PE_parse_boot_argn("pipa-panic-restart-after", &pra, (int)sizeof(pra))) {
        g_panic_restart_after = pra;
    }
    unsigned wd = 0;
    if (PE_parse_boot_argn("q706f-wd", &wd, (int)sizeof(wd))) {
        g_wd_mode = wd;
    }

    u64 va = ml_io_map(ZONE_BASE, ZONE_SIZE);
    if (!va) return;
    g_zone = (volatile u8 *)va;
    /* Fresh persistent_ram_buffer header for this boot */
    volatile u32 *head = (volatile u32 *)g_zone;
    head[0] = ZONE_SIG;
    head[1] = 0;
    head[2] = 0;
    __asm__ volatile("dsb sy" ::: "memory");

    u64 ps_va = ml_io_map(PS_HOLD, 0x1000);
    u64 imem_page = ml_io_map(IMEM_RESTART_REASON & ~0xFFFUL, 0x1000);
    if (ps_va) g_ps_hold = (volatile u32 *)ps_va;
    if (imem_page) g_imem = (volatile u32 *)(imem_page + (IMEM_RESTART_REASON & 0xFFFUL));

    char banner[160];
    snprintf(banner, sizeof(banner),
             "TB-Q706F Ramoops mapped @ 0x%lx (%u KiB), restart_after=%us panic_restart=%us wd=%u",
             (unsigned long)ZONE_BASE, (unsigned)(ZONE_SIZE / 1024UL),
             (unsigned)g_restart_after, (unsigned)g_panic_restart_after, (unsigned)g_wd_mode);
    ramoops_line("boot: ", banner);
    drain_msgbuf();

    void *thread = 0;
    if (kernel_thread_start(ramoops_worker, 0, &thread) == 0 && thread) {
        thread_deallocate(thread);
    }
}
