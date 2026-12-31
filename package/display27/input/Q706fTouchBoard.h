// SPDX-License-Identifier: BSD-2-Clause-Patent
// Lenovo Tab P12 Pro / Xiaoxin Pad Pro 12.6 (TB-Q706F, SM8250-AC) Goodix GT9916 (Berlin)
// SPI touchscreen hardware facts, QUPv3 Wrapper 1 SE5 (spi13) clocks/pins, and pure Berlin SPI helpers.
//
// Sources:
//   - Stock TB-Q706F boot_dtb_1.dts: spi@a94000 (qupv3_se13, Wrapper 1 SE5), qupv3_se13_spi_active (gpio36..39 func qup13)
//   - Verified mainline Linux Q706F DTS (0002-q706f-port-on-v7.3.4.patch):
//       spi13 -> touchscreen@0 compatible="goodix,gt9916", irq=TLMM 31 (LEVEL_LOW), reset=TLMM 30 (ACTIVE_LOW),
//       cs=TLMM 39, avdd=vreg_l7c_ts_3p0 (RPMh ldoc7 3008 mV), vddio=vreg_s4a_1p8, spi-max-frequency=1000000, 2560x1600.
//   - Mainline Linux drivers/pinctrl/qcom/pinctrl-sm8250.c: GPIO 30/31 = NORTH, GPIO 36..39 = SOUTH.
//   - Mainline Linux drivers/input/touchscreen/goodix_berlin_{core,spi}.c & goodix_berlin.h.
#ifndef Q706F_TOUCH_BOARD_H
#define Q706F_TOUCH_BOARD_H

#include <stddef.h>
#include <stdint.h>

// QUPv3 Wrapper 1 (qcom,qupv3_1_geni_se@ac0000) Serial Engine 5 (spi@a94000, spi13)
#define Q706F_TB_QUP_WRAPPER_BASE  0x00ac0000ULL
#define Q706F_TB_SE_BASE           0x00a94000ULL
#define Q706F_TB_SE_SIZE           0x00004000ULL
#define Q706F_TB_QUP_SMMU_SID      0x0043u
#define Q706F_TB_APPS_SMMU_BASE    0x15000000ULL
#define Q706F_TB_APPS_SMMU_SIZE    0x00100000ULL

// RPMh AOP cmd-db & apps_rsc drv-2 (SM8250)
#define Q706F_TB_CMD_DB_BASE       0x80860000ULL
#define Q706F_TB_CMD_DB_SIZE       0x00020000ULL
#define Q706F_TB_RSC_DRV_BASE      0x18220000ULL
#define Q706F_TB_RSC_DRV_SIZE      0x00010000ULL
#define Q706F_TB_RSC_TCS_OFFSET    0x0d00u

// GCC (qcom,gcc@100000): QUPv3 Wrap 1 SE5 votes in 0x52008, GPLL0 in 0x52018
#define Q706F_TB_GCC_BASE          0x00100000ULL
#define Q706F_TB_GCC_VOTE_ENABLE   0x52008u
#define Q706F_TB_GCC_GPLL0_ENABLE  0x52018u
#define Q706F_TB_GCC_GPLL0_MODE    0x00000u

#define Q706F_TB_VOTE_WRAP1_M_AHB  (1u << 18)  // halt 0x18004
#define Q706F_TB_VOTE_WRAP1_S_AHB  (1u << 19)  // halt 0x18008
#define Q706F_TB_VOTE_WRAP1_CORE   (1u << 20)  // halt 0x23138
#define Q706F_TB_VOTE_WRAP1_CORE2X (1u << 21)  // halt 0x23140
#define Q706F_TB_VOTE_WRAP1_S5     (1u << 27)  // halt 0x185fc
#define Q706F_TB_VOTE_ALL (Q706F_TB_VOTE_WRAP1_M_AHB | Q706F_TB_VOTE_WRAP1_S_AHB | \
                           Q706F_TB_VOTE_WRAP1_CORE | Q706F_TB_VOTE_WRAP1_CORE2X | Q706F_TB_VOTE_WRAP1_S5)

#define Q706F_TB_HALT_M_AHB        0x18004u
#define Q706F_TB_HALT_S_AHB        0x18008u
#define Q706F_TB_HALT_S5           0x185fcu
#define Q706F_TB_HALT_CORE         0x23138u
#define Q706F_TB_HALT_CORE2X       0x23140u
#define Q706F_TB_CBCR_CLK_OFF      (1u << 31)

// gcc_qupv3_wrap1_s5_clk_src RCG at 0x18600
#define Q706F_TB_S5_RCG            0x18600u
#define Q706F_TB_RCG_CMD           0x00u
#define Q706F_TB_RCG_CFG           0x04u
#define Q706F_TB_RCG_DFSR_CMD      0x14u
#define Q706F_TB_RCG_PERF_CFG(l)   (0x1cu + 4u * (l))
#define Q706F_TB_RCG_PERF_M(l)     (0x5cu + 4u * (l))
#define Q706F_TB_RCG_PERF_N(l)     (0x9cu + 4u * (l))
#define Q706F_TB_DFS_LEVELS        8u

// TLMM tiles (pinctrl-sm8250.c): SOUTH = 0x0f500000 (GPIO 36..39), NORTH = 0x0f900000 (GPIO 30, 31)
#define Q706F_TB_TLMM_SOUTH_BASE   0x0f500000ULL
#define Q706F_TB_TLMM_NORTH_BASE   0x0f900000ULL
#define Q706F_TB_GPIO_STRIDE       0x1000u
#define Q706F_TB_GPIO_RESET        30u   // NORTH, active-low output
#define Q706F_TB_GPIO_IRQ          31u   // NORTH, active-low input
#define Q706F_TB_GPIO_SPI_FIRST    36u   // SOUTH, GPIO 36..39 = qup13 (func 1, 6 mA, no pull -> 0x84)
#define Q706F_TB_SPI_PIN_CFG       ((2u << 6) | (1u << 2))  // 6 mA (drive=2), func=1 (qup13), pull=0
#define Q706F_TB_SPI_HZ            1000000u
#define Q706F_TB_SPI_MODE          0u    // SPI_MODE_0 (CPOL=0, CPHA=0)

// Panel coordinates (native landscape 2560x1600)
#define Q706F_TB_PANEL_W           2560u
#define Q706F_TB_PANEL_H           1600u
#define Q706F_TB_HID_W             30480u
#define Q706F_TB_HID_H             20320u
#define Q706F_TB_MAX_FINGERS       10u

// Goodix Berlin SPI protocol (goodix_berlin_spi.c / goodix_berlin_core.c / goodix_berlin.h)
#define GBRL_SPI_WRITE_FLAG        0xF0u
#define GBRL_SPI_READ_FLAG         0xF1u
#define GBRL_BOOTOPTION_ADDR       0x10000u
#define GBRL_DEV_CONFIRM_VAL       0xAAu
#define GBRL_FW_VER_ADDR_D         0x10014u
#define GBRL_IC_INFO_ADDR_D        0x10070u
#define GBRL_FW_VER_ADDR_A         0x1000Cu
#define GBRL_IC_INFO_ADDR_A        0x10068u
#define GBRL_TOUCH_EVENT           0x80u
#define GBRL_REQUEST_EVENT         0x40u
#define GBRL_REQUEST_RESET         3u
#define GBRL_POINT_STYLUS_HOVER    1u
#define GBRL_POINT_STYLUS          3u
#define GBRL_HEADER_SIZE           8u
#define GBRL_TOUCH_SIZE            8u
#define GBRL_CHECKSUM_SIZE         2u
#define GBRL_IC_INFO_MAX_LEN       1024u

static inline uint16_t gbrl_le16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t gbrl_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline int gbrl_checksum_valid(const uint8_t *data, size_t size) {
    if (!data || size < GBRL_CHECKSUM_SIZE) return 0;
    uint32_t sum = 0;
    for (size_t i = 0; i < size - GBRL_CHECKSUM_SIZE; ++i) sum += data[i];
    return (uint16_t)sum == gbrl_le16(data + size - GBRL_CHECKSUM_SIZE);
}

static inline int gbrl_is_dummy_data(const uint8_t *data, size_t size) {
    for (size_t i = 0; i < size; ++i) {
        if (data[i] != 0x00u && data[i] != 0xFFu) return 0;
    }
    return 1;
}

// Parse goodix_berlin_ic_info variable-length structure to extract misc.touch_data_addr.
// Matches Linux goodix_berlin_core.c::goodix_berlin_parse_ic_info() byte-for-byte:
//   2B length + 16B version + 10B feature + 4B (drv,sen,btn,force) + 5 x (1B count + count*2B)
//   then struct goodix_berlin_ic_info_misc where touch_data_addr sits at offset +44 (0x2c).
static inline int gbrl_parse_touch_data_addr(const uint8_t *data, uint16_t length, uint32_t *out_addr) {
    if (!data || !out_addr || length < 80u) return -22;
    size_t off = 2u + 16u + 10u + 4u;
    if (off >= length) return -22;
    for (unsigned k = 0; k < 5u; ++k) {
        if (off >= length) return -22;
        uint8_t cnt = data[off++];
        off += (size_t)cnt * 2u;
        if (off >= length) return -22;
    }
    // Offset of touch_data_addr inside struct goodix_berlin_ic_info_misc (packed):
    // cmd_addr(4)+cmd_max_len(2)+cmd_reply_addr(4)+cmd_reply_len(2)+fw_state_addr(4)+fw_state_len(2)+
    // fw_buffer_addr(4)+fw_buffer_max_len(2)+frame_data_addr(4)+frame_data_head_len(2)+fw_attr_len(2)+
    // fw_log_len(2)+pack_max_num(1)+pack_compress_version(1)+stylus_len(2)+mutual_len(2)+self_len(2)+noise_len(2) = 44B
    if (off + 48u > length) return -22;
    uint32_t addr = gbrl_le32(data + off + 44u);
    if (!addr) return -22;
    *out_addr = addr;
    return 0;
}

static inline uint64_t q706f_tb_src_hz(unsigned sel) {
    return sel == 0u ? 19200000ULL : sel == 1u ? 600000000ULL : sel == 6u ? 300000000ULL : 0ULL;
}

static inline uint64_t q706f_tb_calc_rate(uint64_t prate, uint32_t m, uint32_t n, unsigned mode, unsigned hid) {
    if (hid) { prate *= 2ULL; prate /= (hid + 1ULL); }
    if (mode && n) { prate *= m; prate /= n; }
    return prate;
}

static inline uint64_t q706f_tb_dfs_level_hz(uint32_t cfg, uint32_t mreg, uint32_t nreg) {
    unsigned src = (cfg >> 8) & 7u, mode = (cfg >> 12) & 3u, hid = cfg & 0x1fu;
    uint32_t m = 0, n = 0;
    if (mode) { m = mreg & 0xffffu; n = ((~nreg) & 0xffffu) + m; }
    return q706f_tb_calc_rate(q706f_tb_src_hz(src), m, n, mode, hid);
}

struct q706f_tb_clock_choice { unsigned level, div; uint64_t sclk_hz, actual_hz; };

static inline int q706f_tb_choose_clock(const uint64_t *level_hz, unsigned n, unsigned os, unsigned target,
                                        struct q706f_tb_clock_choice *out) {
    int found = 0;
    if (!os) os = 1u;
    for (unsigned l = 0; l < n; ++l) {
        uint64_t f = level_hz[l];
        if (!f) continue;
        uint64_t d = (f + (uint64_t)os * target - 1ULL) / ((uint64_t)os * target);
        if (d < 1ULL) d = 1ULL;
        if (d > 0xfffULL) continue;
        uint64_t actual = f / ((uint64_t)os * d);
        if (actual > target) continue;
        if (!found || actual > out->actual_hz || (actual == out->actual_hz && d < out->div)) {
            out->level = l;
            out->div = (unsigned)d;
            out->sclk_hz = f;
            out->actual_hz = actual;
            found = 1;
        }
    }
    return found ? 0 : -1;
}

static inline void q706f_tb_normalize_point(int32_t x, int32_t y, int32_t max_x, int32_t max_y, uint32_t rot_deg,
                                            int32_t *out_x, int32_t *out_y, int32_t *out_max_x, int32_t *out_max_y) {
    if (max_x <= 0) max_x = 1;
    if (max_y <= 0) max_y = 1;
    if (x < 0) x = 0; else if (x > max_x) x = max_x;
    if (y < 0) y = 0; else if (y > max_y) y = max_y;
    int32_t rx = x, ry = y, rmx = max_x, rmy = max_y;
    switch (rot_deg) {
    case 90u:  rx = max_y - y; ry = x;         rmx = max_y; rmy = max_x; break;
    case 180u: rx = max_x - x; ry = max_y - y; break;
    case 270u: rx = y;         ry = max_x - x; rmx = max_y; rmy = max_x; break;
    default:   break;
    }
    if (out_x) *out_x = rx;
    if (out_y) *out_y = ry;
    if (out_max_x) *out_max_x = rmx;
    if (out_max_y) *out_max_y = rmy;
}

// 10-finger Multi-Touch HID report builder (Report ID 3, 62 bytes) for optional offline-hid-input=2 mode
#define Q706F_MT_MAX_CONTACTS  10u
#define Q706F_MT_REPORT_ID     3u
#define Q706F_MT_TIP_SWITCH    (1u << 0)
#define Q706F_MT_IN_RANGE      (1u << 1)
#define Q706F_MT_HID_MAX_COORD 32767u

struct q706f_mt_state {
    int      prev_ids[Q706F_MT_MAX_CONTACTS];
    uint16_t prev_x[Q706F_MT_MAX_CONTACTS];
    uint16_t prev_y[Q706F_MT_MAX_CONTACTS];
};

static inline uint16_t q706f_mt_scale_coord(int32_t value, int32_t max_val) {
    if (value <= 0 || max_val <= 0) return 0u;
    if (value >= max_val) return Q706F_MT_HID_MAX_COORD;
    return (uint16_t)(((uint64_t)(uint32_t)value * (uint64_t)Q706F_MT_HID_MAX_COORD) / (uint64_t)(uint32_t)max_val);
}

static inline unsigned q706f_mt_build_screen_report62(struct q706f_mt_state *st,
                                                      unsigned count, const int *ids,
                                                      const int *xs, const int *ys,
                                                      int32_t max_x, int32_t max_y,
                                                      uint8_t out_buf[1u + Q706F_MT_MAX_CONTACTS * 6u + 1u]) {
    if (!st || !out_buf) return 0u;
    __builtin_memset(out_buf, 0, 1u + Q706F_MT_MAX_CONTACTS * 6u + 1u);
    out_buf[0] = Q706F_MT_REPORT_ID;
    if (count > Q706F_MT_MAX_CONTACTS) count = Q706F_MT_MAX_CONTACTS;

    int cur_ids[Q706F_MT_MAX_CONTACTS];
    uint16_t cur_x[Q706F_MT_MAX_CONTACTS], cur_y[Q706F_MT_MAX_CONTACTS];
    for (unsigned i = 0; i < Q706F_MT_MAX_CONTACTS; ++i) { cur_ids[i] = -1; cur_x[i] = 0; cur_y[i] = 0; }

    unsigned slot = 0;
    for (unsigned i = 0; i < count && slot < Q706F_MT_MAX_CONTACTS; ++i) {
        uint16_t x = q706f_mt_scale_coord(xs[i], max_x);
        uint16_t y = q706f_mt_scale_coord(ys[i], max_y);
        cur_ids[slot] = ids[i] & 0xff;
        cur_x[slot] = x;
        cur_y[slot] = y;
        uint8_t *f = out_buf + 1u + slot * 6u;
        f[0] = (uint8_t)(Q706F_MT_TIP_SWITCH | Q706F_MT_IN_RANGE);
        f[1] = (uint8_t)(ids[i] & 0xff);
        f[2] = (uint8_t)(x & 0xffu);
        f[3] = (uint8_t)(x >> 8);
        f[4] = (uint8_t)(y & 0xffu);
        f[5] = (uint8_t)(y >> 8);
        ++slot;
    }
    unsigned active = slot;
    for (unsigned j = 0; j < Q706F_MT_MAX_CONTACTS && slot < Q706F_MT_MAX_CONTACTS; ++j) {
        if (st->prev_ids[j] < 0) continue;
        int kept = 0;
        for (unsigned i = 0; i < active; ++i) {
            if (cur_ids[i] == st->prev_ids[j]) { kept = 1; break; }
        }
        if (!kept) {
            uint8_t *f = out_buf + 1u + slot * 6u;
            f[0] = Q706F_MT_IN_RANGE;
            f[1] = (uint8_t)st->prev_ids[j];
            f[2] = (uint8_t)(st->prev_x[j] & 0xffu);
            f[3] = (uint8_t)(st->prev_x[j] >> 8);
            f[4] = (uint8_t)(st->prev_y[j] & 0xffu);
            f[5] = (uint8_t)(st->prev_y[j] >> 8);
            ++slot;
        }
    }
    for (unsigned j = 0; j < Q706F_MT_MAX_CONTACTS; ++j) {
        st->prev_ids[j] = cur_ids[j];
        st->prev_x[j] = cur_x[j];
        st->prev_y[j] = cur_y[j];
    }
    out_buf[1u + Q706F_MT_MAX_CONTACTS * 6u] = (uint8_t)slot;
    return slot;
}

#endif
