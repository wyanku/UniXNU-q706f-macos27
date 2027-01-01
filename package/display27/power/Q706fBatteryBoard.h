// SPDX-License-Identifier: BSD-2-Clause-Patent
// Lenovo Tab P12 Pro / Xiaoxin Pad Pro 12.6 (TB-Q706F, SM8250-AC) dual-source battery board facts
// and pure integer decoders for Q706fBattery.cpp; host-tested by Q706fBatteryBoardTest.c.
//
// Hardware verified against live TB-Q706F Android sysfs + stock DTB (boot_dtb_0.dts + dtbo_14.dts):
//   1. Primary fuel gauge: TI BQ27541 on QUPv3 Wrapper 2 SE1 (i2c@884000, qupv3_se15_i2c, addr 0x55)
//      - Pins: GPIO 44 (SDA) / GPIO 45 (SCL), SOUTH tile, func 1 = qup15, 2 mA, no pull
//      - GCC wrap2 vote 0x52010: core (bit 0), s_ahb (bit 1), m_ahb (bit 2), core_2x (bit 3), s1 (bit 5)
//      - Live sysfs verified: CHARGE_FULL_DESIGN = 10000 mAh, real SOC (%), FCC, RemCap, CycleCount, Temp
//   2. Charger & Type-C / VBUS / Watchdog: PM8150B SMB5 (SPMI USID 2, PPID 0x210..0x216)
//      - 0x210 CHGR 0x06 stage, 0x42 chg_en; 0x212 BATIF 0x10 present; 0x213 USBIN 0x10 VBUS;
//      - 0x216 MISC 0x43 watchdog pet, 0x51/0x53 watchdog config
//   3. Fallback fuel gauge: PM8150B gen4 FG (SPMI USID 2, PPID 0x240..0x243) if BQ27541 I2C is unreachable.
#ifndef Q706F_BATTERY_BOARD_H
#define Q706F_BATTERY_BOARD_H

#include <stdint.h>

// ============================================================================
// 1. PM8150B SPMI Fuel Gauge (fallback) & SMB5 Charger (USID 2)
// ============================================================================
#define BAT_PPID_FG_SOC          0x240u
#define BAT_PPID_FG_INFO         0x241u
#define BAT_PPID_FG_RRADC        0x242u
#define BAT_PPID_FG_MEMIF        0x243u
#define BAT_PPID_SMB_CHGR        0x210u
#define BAT_PPID_SMB_DCDC        0x211u
#define BAT_PPID_SMB_BATIF       0x212u
#define BAT_PPID_SMB_USBIN       0x213u
#define BAT_PPID_SMB_MISC        0x216u

#define BAT_FG_MSOC              0x09u
#define BAT_FG_MSOC_CP           0x0Au
#define BAT_FG_VBATT_LSB         0xA0u
#define BAT_FG_VBATT_LSB_CP      0xA6u
#define BAT_FG_IBATT_LSB         0xA2u
#define BAT_FG_IBATT_LSB_CP      0xA8u
#define BAT_FG_BATT_TEMP_LSB     0x50u
#define BAT_FG_TEMP_SRAM_WORD    328u
#define BAT_FG_SRAM_RD_DATA0     0x67u
#define BAT_FG_MEM_INTF_CFG      0x50u
#define BAT_FG_IMA_CTL           0x51u
#define BAT_FG_IMA_OPR_STS       0x54u
#define BAT_FG_IMA_EXP_STS       0x55u
#define BAT_FG_IMA_HW_STS        0x56u
#define BAT_FG_IMA_ERR_STS       0x5Fu
#define BAT_FG_ADDR_LSB          0x61u
#define BAT_FG_MEM_GNT           0x80u
#define BAT_FG_MEM_IACS_SLCT     0x20u
#define BAT_FG_IACS_RDY          0x02u

#define BAT_SMB_CHG_STAGE        0x06u
#define BAT_SMB_CHG_ENABLE       0x42u
#define BAT_SMB_USBIN_RT_STS     0x10u
#define BAT_SMB_BATIF_RT_STS     0x10u
#define BAT_SMB_WDOG_PET         0x43u
#define BAT_SMB_WDOG_PET_BIT     (1u << 0)
#define BAT_SMB_WD_CFG           0x51u
#define BAT_SMB_WD_EN_ON_PLUGIN  (1u << 1)
#define BAT_SMB_WD_BITE_DIS_CHG  (1u << 7)
#define BAT_SMB_WDOG_CFG         0x53u
#define BAT_SMB_STAGE_TRICKLE    1u
#define BAT_SMB_STAGE_TAPER      4u
#define BAT_SMB_STAGE_TERMINATE  5u
#define BAT_SMB_USBIN_PLUGIN     (1u << 4)
#define BAT_SMB_BATT_MISSING     ((1u << 5) | (1u << 4))

// TB-Q706F pack ratings (verified from live bq27541-0 sysfs + dtbo_14.dts qcom,p12pro)
#define BAT_SOC_FULL             255u
#define BAT_DESIGN_MAH           10000u
#define BAT_MAX_VOLTAGE_MV       4490u
#define BAT_ADAPTER_MAX_WATTS    45u
#define BAT_TIME_UNKNOWN         0xFFFFu
#define BAT_CONSECUTIVE_FAIL_LIMIT 3u

// ============================================================================
// 2. QUPv3 Wrapper 2 SE1 (i2c15 @ 0x00884000) & TI BQ27541 (@ 0x55)
// ============================================================================
#define BAT_I2C15_BASE           0x00884000ULL
#define BAT_I2C15_SIZE           0x00004000ULL
#define BAT_GCC_BASE             0x00100000ULL
#define BAT_GCC_WRAP2_VOTE       0x52010u
#define BAT_VOTE_WRAP2_CORE      (1u << 0)
#define BAT_VOTE_WRAP2_S_AHB     (1u << 1)
#define BAT_VOTE_WRAP2_M_AHB     (1u << 2)
#define BAT_VOTE_WRAP2_CORE_2X   (1u << 3)
#define BAT_VOTE_WRAP2_S1        (1u << 5)
#define BAT_VOTE_I2C15_ALL       (BAT_VOTE_WRAP2_CORE | BAT_VOTE_WRAP2_S_AHB | \
                                  BAT_VOTE_WRAP2_M_AHB | BAT_VOTE_WRAP2_CORE_2X | BAT_VOTE_WRAP2_S1)
#define BAT_HALT_WRAP2_M_AHB     0x1e004u
#define BAT_HALT_WRAP2_S_AHB     0x1e008u
#define BAT_HALT_WRAP2_S1        0x1e13cu
#define BAT_HALT_WRAP2_CORE      0x23270u
#define BAT_HALT_WRAP2_CORE_2X   0x23278u
#define BAT_CBCR_CLK_OFF         (1u << 31)

#define BAT_TLMM_BASE            0x0f000000ULL
#define BAT_TLMM_TILE_SOUTH      0x00500000u
#define BAT_TLMM_GPIO_STRIDE     0x00001000u
#define BAT_GPIO_I2C15_SDA       44u
#define BAT_GPIO_I2C15_SCL       45u
#define BAT_FUNC_QUP15           1u
#define BAT_DRIVE_2MA            0u
#define BAT_PULL_NONE            0u

// GENI I2C FIFO-mode registers (19.2 MHz -> 100 kHz / 400 kHz; 100 kHz is safest for BQ27541 clock stretching)
#define BAT_GENI_SER_M_CLK_CFG   0x048u
#define BAT_GENI_FW_REVISION_RO  0x068u
#define BAT_GENI_CLK_SEL         0x07cu
#define BAT_GENI_BYTE_GRAN       0x254u
#define BAT_GENI_DMA_MODE_EN     0x258u
#define BAT_GENI_TX_PACKING_CFG0 0x260u
#define BAT_GENI_TX_PACKING_CFG1 0x264u
#define BAT_I2C_TX_TRANS_LEN     0x26cu
#define BAT_I2C_RX_TRANS_LEN     0x270u
#define BAT_I2C_SCL_COUNTERS     0x278u
#define BAT_GENI_RX_PACKING_CFG0 0x284u
#define BAT_GENI_RX_PACKING_CFG1 0x288u
#define BAT_GENI_M_CMD0          0x600u
#define BAT_GENI_M_CMD_CTRL      0x604u
#define BAT_GENI_M_IRQ_STATUS    0x610u
#define BAT_GENI_M_IRQ_CLEAR     0x618u
#define BAT_GENI_TX_FIFO0        0x700u
#define BAT_GENI_RX_FIFO0        0x780u
#define BAT_GENI_PROTO_I2C       3u
// 19.2 MHz / (7 * 27) = 101.6 kHz (Linux i2c-qcom-geni.c 100 kHz table: clk_div=7, t_high=10, t_low=11, t_cycle=26)
#define BAT_GENI_I2C_100K_DIV    7u
#define BAT_GENI_I2C_100K_THIGH  10u
#define BAT_GENI_I2C_100K_TLOW   11u
#define BAT_GENI_I2C_100K_TCYCLE 26u
#define BAT_GENI_I2C_CMD_WRITE   1u
#define BAT_GENI_I2C_CMD_READ    2u
#define BAT_GENI_I2C_STOP_STRETCH (1u << 2)
#define BAT_GENI_M_CMD_DONE      (1u << 0)
#define BAT_GENI_M_I2C_ERR_MASK  ((1u << 1) | (1u << 2) | (1u << 3) | (1u << 10) | (1u << 12) | (1u << 13))
// 4x8-bit MSB-first FIFO packing (geni_se_config_packing(se, 8, 4, true))
#define BAT_GENI_PACKING_CFG0    0x0007f8feu
#define BAT_GENI_PACKING_CFG1    0x000ffefeu

// TI BQ27541 standard 16-bit LE command registers (addr 0x55)
#define BQ27541_I2C_ADDR         0x55u
#define BQ27541_REG_TEMP         0x06u  // 0.1 K (unsigned 16-bit LE)
#define BQ27541_REG_VOLT         0x08u  // mV (unsigned 16-bit LE)
#define BQ27541_REG_RM           0x10u  // RemainingCapacity mAh
#define BQ27541_REG_FCC          0x12u  // FullChargeCapacity mAh
#define BQ27541_REG_AI           0x14u  // AverageCurrent mA (signed 16-bit LE, +charging/-discharging)
#define BQ27541_REG_CYCT         0x2Au  // CycleCount
#define BQ27541_REG_SOC          0x2Cu  // StateOfCharge % (0..100)

// ============================================================================
// 3. Pure Host-Testable Decoders & Helpers
// ============================================================================
static inline uint32_t bat_pin_cfg(unsigned func, unsigned drive, unsigned pull, unsigned oe) {
    return (pull & 3u) | ((func & 15u) << 2) | ((drive & 7u) << 6) | ((oe ? 1u : 0u) << 9);
}

static inline uint32_t bat_geni_ser_clk_cfg(unsigned div) {
    return 1u | (((uint32_t)div & 0xFFFu) << 4);
}

static inline uint32_t bat_geni_scl_counters(unsigned thigh, unsigned tlow, unsigned tcycle) {
    return ((thigh & 0x3FFu) << 20) | ((tlow & 0x3FFu) << 10) | (tcycle & 0x3FFu);
}

static inline uint32_t bat_geni_i2c_cmd(unsigned op, uint8_t slave_addr, uint32_t flags) {
    uint32_t params = ((uint32_t)(slave_addr & 0x7Fu) << 9) | (flags & 0x1FFu);
    return ((op & 0x1Fu) << 27) | (params & 0x07FFFFFFu);
}

static inline int bq27541_temp_centi_c(uint16_t raw_dk) {
    return ((int)raw_dk - 2731) * 10;
}

static inline int bq27541_current_ma(uint16_t raw) {
    return (int)(int16_t)raw;
}

static inline int bq27541_valid_sample(unsigned soc, int voltage_mv, unsigned fcc_mah) {
    if (soc > 100u) return 0;
    if (voltage_mv < 2500 || voltage_mv > 5000) return 0;
    if (fcc_mah < 2000u || fcc_mah > 15000u) return 0;
    return 1;
}

static inline unsigned battery_percent(unsigned raw) {
    if (raw >= BAT_SOC_FULL) return 100u;
    if (!raw) return 0u;
    return ((raw - 1u) * 98u + 126u) / 253u + 1u;
}

static inline unsigned battery_effective_percent(unsigned percent, int voltage_mv) {
    if (percent <= 1u && voltage_mv > 3700) return 2u;
    return percent;
}

static inline int battery_voltage_uv(unsigned raw) {
    return (int)((uint64_t)raw * 122070u / 1000u);
}

static inline int battery_current_ua(unsigned raw) {
    int v = (int)(raw & 0x7FFFu);
    if (raw & 0x8000u) v -= 0x8000;
    return (int)(((int64_t)v * 488281) / 1000);
}

static inline int battery_temp_millic(unsigned raw) {
    int v = (int)(raw & 0x3FFu);
    if (raw & 0x200u) v -= 0x400;
    return v * 250;
}

static inline int battery_charging(unsigned stage) {
    return stage >= BAT_SMB_STAGE_TRICKLE && stage <= BAT_SMB_STAGE_TAPER;
}

static inline int battery_temp_deci_kelvin(int centi_c) {
    return (centi_c + (centi_c >= 0 ? 5 : -5)) / 10 + 2731;
}

static inline unsigned battery_charge_full_mah(unsigned learned_mah, int learned_valid) {
    if (learned_valid && learned_mah >= 4000u && learned_mah <= 15000u) return learned_mah;
    return BAT_DESIGN_MAH;
}

static inline unsigned battery_charge_now_mah(unsigned charge_full_mah, unsigned percent) {
    if (percent > 100u) percent = 100u;
    return (unsigned)(((unsigned long long)charge_full_mah * (unsigned long long)percent) / 100ULL);
}

static inline int battery_should_report_failure(unsigned consecutive_failures, int has_valid_sample) {
    if (!has_valid_sample) return 1;
    return consecutive_failures >= BAT_CONSECUTIVE_FAIL_LIMIT ? 1 : 0;
}

static inline int battery_wdog_needs_pet(uint8_t wd51, int external) {
    return (external && (wd51 & BAT_SMB_WD_EN_ON_PLUGIN)) ? 1 : 0;
}

static inline uint16_t battery_u16(const uint8_t *bytes) {
    return (uint16_t)((uint16_t)bytes[0] | ((uint16_t)bytes[1] << 8));
}

static inline int battery_ema_update_ma(int prev_ema_ma, int sample_ma, int initialized) {
    if (!initialized) return sample_ma;
    return (prev_ema_ma * 3 + sample_ma) / 4;
}

static inline unsigned battery_estimate_minutes(unsigned percent, int charging, int current_ma,
                                                unsigned full_mah) {
    if (percent > 100u) percent = 100u;
    if (full_mah < 2000u) full_mah = BAT_DESIGN_MAH;
    int mag = current_ma < 0 ? -current_ma : current_ma;
    if (mag <= 20) return BAT_TIME_UNKNOWN;
    unsigned long long rem_mah =
        (unsigned long long)(charging ? (100u - percent) : percent) * (unsigned long long)full_mah / 100ULL;
    unsigned long long mins = (rem_mah * 60ULL) / (unsigned long long)mag;
    return mins < 0x7FFFULL ? (unsigned)mins : BAT_TIME_UNKNOWN;
}

static inline unsigned battery_adapter_watts(int external, int voltage_mv, int current_ma) {
    if (!external) return 0u;
    int mag_ma = current_ma < 0 ? -current_ma : current_ma;
    if (voltage_mv <= 0) voltage_mv = 5000;
    unsigned long long mw = ((unsigned long long)voltage_mv * (unsigned long long)mag_ma) / 1000ULL;
    unsigned watts = (unsigned)((mw + 500ULL) / 1000ULL);
    if (watts < 5u) watts = 5u;
    if (watts > BAT_ADAPTER_MAX_WATTS) watts = BAT_ADAPTER_MAX_WATTS;
    return watts;
}

struct bat_telemetry_cache {
    int valid;
    unsigned percent;
    int charging;
    int external;
    unsigned stage;
    int present;
    int temp_valid;
    int voltage_mv;
    int current_ma;
    int temp_centi_c;
};

static inline int bat_telemetry_is_dirty(struct bat_telemetry_cache *c,
                                         unsigned percent, int charging, int external,
                                         unsigned stage, int present, int temp_valid,
                                         int voltage_mv, int current_ma, int temp_centi_c) {
    if (!c) return 1;
    int dirty = !c->valid || c->percent != percent || c->charging != charging ||
                c->external != external || c->stage != stage ||
                c->present != present || c->temp_valid != temp_valid;
    if (!dirty) {
        int dv = voltage_mv - c->voltage_mv;
        int di = current_ma - c->current_ma;
        int dt = temp_centi_c - c->temp_centi_c;
        if (dv < 0) dv = -dv;
        if (di < 0) di = -di;
        if (dt < 0) dt = -dt;
        if (dv >= 5 || di >= 15 || (temp_valid && dt >= 25)) dirty = 1;
    }
    if (dirty) {
        c->valid = 1;
        c->percent = percent;
        c->charging = charging;
        c->external = external;
        c->stage = stage;
        c->present = present;
        c->temp_valid = temp_valid;
        c->voltage_mv = voltage_mv;
        c->current_ma = current_ma;
        c->temp_centi_c = temp_centi_c;
    }
    return dirty;
}

#endif // Q706F_BATTERY_BOARD_H
