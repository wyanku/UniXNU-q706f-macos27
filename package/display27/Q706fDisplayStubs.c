// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB-Q706F Stage-2 strong (non-weak) fallback definitions for optional DPU, Adreno,
// backlight, standby, and SoftwareAES hooks referenced by upstream GopFramebuffer,
// AppleKeyStoreState, and SoftwareAES.
//
// CRITICAL for arm64e XnuPrelink: ZERO __attribute__((weak)) definitions!
// Every definition here is strong so ld64 emits zero N_WEAK_DEF chained imports.
#include <stddef.h>
#include <stdint.h>

extern int PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_arg);

// Boot progress extension buffer consumed by KeyStoreProbe.cpp
char boot_progress_ext[8][48];

void boot_progress_stage(const char *text) {
    (void)text;
}

// Strong override for NativeLegacyDisplay.cpp weak native_legacy_refresh_hz()
unsigned native_legacy_refresh_hz(void) {
    unsigned hz = 60;
    if (PE_parse_boot_argn("vsync", &hz, (int)sizeof(hz))) {
        if (hz < 30u) hz = 30u;
        if (hz > 120u) hz = 120u;
    }
    return hz;
}

// Strong override for NativeAES.cpp weak native_aes_local_hardware_selectors()
int native_aes_local_hardware_selectors(void) {
    return -1;
}

// Optional GopFramebuffer / DPU / Adreno / Backlight / Standby hooks
// (Stage-3: Adreno 650 libAdreno650.a + GpuProbe.cpp now strongly define
//  native_adreno_both_rings_fences, native_adreno_fences, native_adreno_fences_detail,
//  native_adreno_register_display_wake, native_adreno_arm_display_watch,
//  and native_adreno_disarm_display_watch.)
void sheng_gpu_note_display_wait(void) {}
int sheng_dpu_vblank_register(void (*cb)(void *), void *ctx) { (void)cb; (void)ctx; return -19; }
void sheng_dpu_vblank_arm(_Bool enable) { (void)enable; }
uint64_t sheng_dpu_vblank_last_abs(void) { return 0; }

_Bool native_adreno_surface_fence(uint64_t a, uint64_t b, uint64_t c, void *d) {
    (void)a; (void)b; (void)c; (void)d; return 0;
}
_Bool native_adreno_ring_done_lockfree(uint32_t a[2], uint32_t *b) { (void)a; (void)b; return 0; }
void native_adreno_scanout_released(void) {}
_Bool native_gpu_trace_enabled(void) { return 0; }
void native_gpu_trace_record(uint32_t a, uint32_t b, uint64_t c, uint64_t d) {
    (void)a; (void)b; (void)c; (void)d;
}

// Strong zero defaults for optional board sensors referenced by GpuProbe.cpp
// (native_touch_seq is defined by input/Q706fTouchState.cpp; native_thermal_stats by Q706fThermal.cpp)

// Strong fallbacks for optional pipa boot-log export & DPU UBWC companion hooks
// referenced via weak_import by NativeAdrenoPublish.cpp & NativeAdrenoUserClient.cpp
int boot_log_export_put(uint32_t generation, uint32_t total, uint32_t offset,
                        const uint8_t *data, uint32_t bytes) {
    (void)generation; (void)total; (void)offset; (void)data; (void)bytes;
    return -1;
}
void pipa_dpu_note_ubwc_companion(uint64_t anchor_pa, void *comp_desc, uint32_t pixel_offset,
                                  uint32_t pixel_pitch, uint32_t flag_pitch, uint32_t total_bytes) {
    (void)anchor_pa; (void)comp_desc; (void)pixel_offset;
    (void)pixel_pitch; (void)flag_pitch; (void)total_bytes;
}
void pipa_dpu_clear_ubwc_companion(uint64_t anchor_pa) { (void)anchor_pa; }
void pipa_dpu_clear_ubwc_companion_reason(uint64_t anchor_pa, uint32_t reason) {
    (void)anchor_pa; (void)reason;
}
void pipa_dpu_clear_ubwc_companion_by_desc(const void *comp_desc) { (void)comp_desc; }

_Bool native_dpu_ubwc_ready(void) { return 0; }
void native_dpu_set_scanout_slot(unsigned slot, uint64_t pa) { (void)slot; (void)pa; }
_Bool native_dpu_retain_ubwc_companion(uint64_t pa, void **out, uint32_t *total_bytes,
                                       uint32_t *pixel_offset, uint32_t *pixel_pitch, uint32_t *flag_pitch) {
    (void)pa; (void)out; (void)total_bytes; (void)pixel_offset; (void)pixel_pitch; (void)flag_pitch;
    return 0;
}
_Bool native_dpu_query_ubwc_surface(uint64_t pa, uint32_t *total_bytes, uint32_t *pixel_offset,
                                    uint32_t *pixel_pitch, uint32_t *flag_pitch) {
    (void)pa; (void)total_bytes; (void)pixel_offset; (void)pixel_pitch; (void)flag_pitch;
    return 0;
}
_Bool native_dpu_ubwc_companion_matches(uint64_t pa, const void *desc, _Bool active) {
    (void)pa; (void)desc; (void)active;
    return !active && !desc;
}

uint64_t native_legacy_surface_plane_offset(void *s, uint32_t p) { (void)s; (void)p; return 0; }
uint64_t native_legacy_surface_plane_stride(void *s, uint32_t p) { (void)s; (void)p; return 0; }
uint64_t native_legacy_surface_plane_width(void *s, uint32_t p) { (void)s; (void)p; return 0; }
uint64_t native_legacy_surface_plane_height(void *s, uint32_t p) { (void)s; (void)p; return 0; }
uint64_t native_legacy_surface_plane_element(void *s, uint32_t p) { (void)s; (void)p; return 0; }
uint64_t native_legacy_surface_plane_size(void *s, uint32_t p) { (void)s; (void)p; return 0; }
void *native_legacy_surface_copy_value(void *s, const char *k, uint32_t *o) { (void)s; (void)k; (void)o; return 0; }

int qcom_dsi_backlight_set_level(int32_t level_q16) { (void)level_q16; return 0; }
int sheng_backlight_set_level(int32_t level_q16) { (void)level_q16; return 0; }
int qcom_dsi_backlight_set_nits(int32_t nits_q16) { (void)nits_q16; return 0; }

void sheng_display_standby_notify(_Bool off) { (void)off; }
_Bool sheng_display_standby_mmio_ready(void) { return 1; }
_Bool sheng_display_standby_wait_awake(void) { return 1; }

uint32_t native_ufs_dpu_map(unsigned slot, const uint64_t *pages, unsigned count) {
    (void)slot; (void)pages; (void)count; return 0;
}
volatile uint32_t native_ufs_dpu_state = 0;

int native_legacy_relbufinfo_notify_dispatch(void *d, uint32_t s, uint64_t t1, uint64_t t2) {
    (void)d; (void)s; (void)t1; (void)t2; return 0;
}

// Strong compatibility stubs for optional AWDL/ROC/vdev hooks referenced by
// UniXNU/Ath12kWifi src/nw_mainline.c when linked with PipaAth11kWifi (QCA6390 STA mode).
void nw_awdl_bridge_init(void) {}
void nw_awdl_bridge_shutdown(void) {}
void nw_awdl_bridge_radio_off(void) {}
void nw_awdl_bridge_drain_scan_events(void) {}
void nw_awdl_bridge_step(void) {}
void nw_awdl_bridge_quiesce_p2p_device(int reason) { (void)reason; }
void nw_awdl_bridge_preempt_roc(int reason) { (void)reason; }
int nw_awdl_bridge_pending(void) { return 0; }
unsigned nw_awdl_bridge_next_wait_ms(unsigned best) { return best; }
void nw_awdl_rx_hook_unbind(void) {}
void nw_roc_init(void) {}
unsigned nw_roc_next_wait_ms(unsigned best) { return best; }
void nw_roc_preempt(int reason) { (void)reason; }
void nw_roc_tick(void) {}
void nw_vdev_set_primary_state(int state) { (void)state; }
void nw_vdev_table_init(void) {}
