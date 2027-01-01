// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB-Q706F (SM8250-AC) Dual-Source Battery & Charger IOPMPowerSource provider for macOS 27.3.
//
// Primary fuel gauge: TI BQ27541 on QUPv3 Wrap2 SE1 (i2c15 @ 0x00884000, addr 0x55) — matches
// Android's real SOC (%), FullChargeCapacity, RemainingCapacity, CycleCount, Voltage, Current, Temp.
// Charger & fallback: PM8150B SMB5 (PPID 0x210..0x216) for charger stage, VBUS present, battery present,
// and SMB5 watchdog pet (0x216:0x43); PM8150B FG (PPID 0x240..0x243) as automatic fallback if I2C fails.
//
// Boot argument `q706f-battery=<mode>`:
//   0 = disabled
//   1 = default ON (TI BQ27541 I2C15 primary + PM8150B SMB5 + FG fallback)
//   2 = PM8150B SPMI read-only mode (skip BQ27541 I2C)
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/pwr_mgt/IOPMPrivate.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/thread.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSharedPtr.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <stddef.h>
#include <stdint.h>

#include "Q706fBatteryBoard.h"

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
uint64_t ml_io_map(uint64_t phys_addr, uint64_t size);
void IOSleep(unsigned milliseconds);
int snprintf(char *, unsigned long, const char *, ...);
int PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_arg);
void q706f_battery_static_init(void) __asm__("__GLOBAL__sub_I_Q706fBattery.cpp");

char native_battery_row[160] = {};
volatile unsigned native_battery_changes = 0;
volatile int native_battery_error = 0;
volatile unsigned native_battery_published = 0;
volatile unsigned native_battery_match = 0;
volatile int32_t native_battery_temp_mc = 0;
}

namespace {

constexpr uint64_t kSpmiCore          = 0x0C440000ULL;
constexpr uint64_t kSpmiChnls         = 0x0C600000ULL;
constexpr uint64_t kSpmiObsrvr        = 0x0E600000ULL;
constexpr uint64_t kSpmiCnfg          = 0x0C40A000ULL;
constexpr uint32_t kSpmiApidMap       = 0x900u;
constexpr uint32_t kSpmiCnfgOwner     = 0x700u;
constexpr uint32_t kSpmiMaxApids      = 512u;
constexpr uint64_t kSpmiObsApidStride = 0x80ULL;
constexpr uint64_t kSpmiChnlStride    = 0x10000ULL;
constexpr uint32_t kSpmiCmd           = 0x00u;
constexpr uint32_t kSpmiStatus        = 0x08u;
constexpr uint32_t kSpmiWdata0        = 0x10u;
constexpr uint32_t kSpmiRdata0        = 0x18u;
constexpr uint32_t kSpmiPolls         = 100000u;
constexpr uint32_t kPollMs            = 10000u;

struct Region {
    OSSharedPtr<IOMemoryMap> map;
    uintptr_t va = 0;
};

struct BatterySample {
    unsigned percent, stage, charge_enable, wd_en_cfg, wd_cfg, soc_raw;
    unsigned charge_full_mah, charge_now_mah, cycle_count;
    int voltage_mv, current_ma, temp_centi_c;
    bool present, external, charging, full, temp_valid, from_bq27541;
};

BatterySample gSample = {};
unsigned gMode = 1u;
unsigned gFailures = 0u;
bool gHasValidSample = false;
int gEmaMa = 0;
int gEmaInit = 0;
struct bat_telemetry_cache gTelCache = {};

volatile uint32_t *gCore = nullptr;
volatile uint32_t *gCnfg = nullptr;
uint32_t gApids = 0u;
volatile uint32_t *gFgSoc = nullptr;
volatile uint32_t *gFgInfo = nullptr;
volatile uint32_t *gChgr = nullptr;
volatile uint32_t *gBatIf = nullptr;
volatile uint32_t *gUsbIn = nullptr;
volatile uint32_t *gMisc = nullptr;
volatile uint32_t *gMiscCh = nullptr;

Region gGccVote, gGccWrap2, gGccCore, gTlmmI2c, gI2c15;
bool gI2c15Ready = false;

bool mapRegion(uint64_t phys, uint64_t len, Region &out) {
    IODeviceMemory *mem = IODeviceMemory::withRange(phys, len);
    if (!mem) return false;
    out.map = OSSharedPtr<IOMemoryMap>(mem->map(kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
    mem->release();
    out.va = out.map ? static_cast<uintptr_t>(out.map->getVirtualAddress()) : 0;
    return out.va != 0;
}

inline uint32_t rd32(uintptr_t base, uint32_t off) {
    return *reinterpret_cast<volatile uint32_t *>(base + off);
}

inline void wr32(uintptr_t base, uint32_t off, uint32_t val) {
    *reinterpret_cast<volatile uint32_t *>(base + off) = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

volatile uint32_t *pageOf(uint64_t phys) {
    uint64_t page = ml_io_map(phys & ~0xFFFULL, 0x1000u);
    return page ? reinterpret_cast<volatile uint32_t *>(static_cast<uintptr_t>(page + (phys & 0xFFFu))) : nullptr;
}

int apidOf(uint32_t ppid, uint32_t *apid) {
    int found = -1;
    for (uint32_t i = 0; i < gApids; ++i) {
        const uint32_t map = gCore[(kSpmiApidMap + 4u * i) / 4u];
        if (!map || ((map >> 8) & 0xFFFu) != ppid) continue;
        if (found < 0 || (gCnfg[(kSpmiCnfgOwner + 4u * i) / 4u] & 7u) == 0u) {
            found = static_cast<int>(i);
        }
    }
    if (found < 0) return -1;
    *apid = static_cast<uint32_t>(found);
    return 0;
}

int waitDone(volatile uint32_t *engine) {
    for (uint32_t poll = 0; poll < kSpmiPolls; ++poll) {
        const uint32_t status = engine[kSpmiStatus / 4u];
        if (status & 1u) return (status & 0xEu) ? 2 : 0;
    }
    return 1;
}

int read8(volatile uint32_t *observer, uint8_t address, uint8_t *value) {
    if (!observer) return 3;
    observer[kSpmiCmd / 4u] = (1u << 27) | (static_cast<uint32_t>(address) << 4);
    const int rc = waitDone(observer);
    if (!rc) *value = static_cast<uint8_t>(observer[kSpmiRdata0 / 4u]);
    return rc;
}

int write8(volatile uint32_t *channel, uint8_t address, uint8_t value) {
    if (!channel) return 3;
    channel[kSpmiWdata0 / 4u] = value;
    channel[kSpmiCmd / 4u] = static_cast<uint32_t>(address) << 4;
    return waitDone(channel);
}

int read16(volatile uint32_t *observer, uint8_t address, uint16_t *value) {
    uint8_t bytes[2] = {0, 0};
    int rc = read8(observer, address, &bytes[0]);
    if (!rc) rc = read8(observer, static_cast<uint8_t>(address + 1u), &bytes[1]);
    if (!rc) *value = battery_u16(bytes);
    return rc;
}

// ---- QUPv3 Wrap2 SE1 (i2c15 @ 0x884000) GENI FIFO-mode 16-bit LE read for TI BQ27541 ----

int geniWaitDone(uintptr_t se) {
    for (unsigned i = 0; i < 15000u; ++i) {
        const uint32_t st = rd32(se, BAT_GENI_M_IRQ_STATUS);
        if (st & BAT_GENI_M_I2C_ERR_MASK) {
            wr32(se, BAT_GENI_M_IRQ_CLEAR, st);
            return -2;
        }
        if (st & BAT_GENI_M_CMD_DONE) {
            wr32(se, BAT_GENI_M_IRQ_CLEAR, st);
            return 0;
        }
        IODelay(2);
    }
    wr32(se, BAT_GENI_M_CMD_CTRL, 1u << 1);
    IODelay(50);
    wr32(se, BAT_GENI_M_IRQ_CLEAR, 0xFFFFFFFFu);
    return -1;
}

int geniRead16Le(uintptr_t se, uint8_t addr, uint8_t reg, uint16_t *out) {
    wr32(se, BAT_GENI_M_IRQ_CLEAR, 0xFFFFFFFFu);
    wr32(se, BAT_I2C_TX_TRANS_LEN, 1u);
    wr32(se, BAT_GENI_M_CMD0, bat_geni_i2c_cmd(BAT_GENI_I2C_CMD_WRITE, addr, BAT_GENI_I2C_STOP_STRETCH));
    wr32(se, BAT_GENI_TX_FIFO0, static_cast<uint32_t>(reg));
    int rc = geniWaitDone(se);
    if (rc) return rc;

    wr32(se, BAT_GENI_M_IRQ_CLEAR, 0xFFFFFFFFu);
    wr32(se, BAT_I2C_RX_TRANS_LEN, 2u);
    wr32(se, BAT_GENI_M_CMD0, bat_geni_i2c_cmd(BAT_GENI_I2C_CMD_READ, addr, 0u));
    rc = geniWaitDone(se);
    if (rc) return rc;

    // 4x8-bit packing puts byte 0 in [7:0] and byte 1 in [15:8] of RX_FIFO0.
    const uint32_t word = rd32(se, BAT_GENI_RX_FIFO0);
    *out = static_cast<uint16_t>(word & 0xFFFFu);
    return 0;
}

bool initBq27541I2c15() {
    if (gI2c15Ready) return true;
    if (!mapRegion(BAT_GCC_BASE + 0x52000u, 0x1000u, gGccVote) ||
        !mapRegion(BAT_GCC_BASE + 0x1e000u, 0x1000u, gGccWrap2) ||
        !mapRegion(BAT_GCC_BASE + 0x23000u, 0x1000u, gGccCore) ||
        !mapRegion(BAT_TLMM_BASE + BAT_TLMM_TILE_SOUTH + BAT_GPIO_I2C15_SDA * BAT_TLMM_GPIO_STRIDE,
                   0x2000u, gTlmmI2c) ||
        !mapRegion(BAT_I2C15_BASE, BAT_I2C15_SIZE, gI2c15)) {
        return false;
    }

    const uint32_t vote = rd32(gGccVote.va, 0x010u); // GCC + 0x52010
    wr32(gGccVote.va, 0x010u, vote | BAT_VOTE_I2C15_ALL);
    for (unsigned i = 0; i < 300u; ++i) {
        if (!(rd32(gGccWrap2.va, BAT_HALT_WRAP2_M_AHB - 0x1e000u) & BAT_CBCR_CLK_OFF) &&
            !(rd32(gGccWrap2.va, BAT_HALT_WRAP2_S1 - 0x1e000u) & BAT_CBCR_CLK_OFF) &&
            !(rd32(gGccCore.va, BAT_HALT_WRAP2_CORE - 0x23000u) & BAT_CBCR_CLK_OFF)) {
            break;
        }
        IODelay(5);
    }

    const uint32_t pin = bat_pin_cfg(BAT_FUNC_QUP15, BAT_DRIVE_2MA, BAT_PULL_NONE, 0u);
    wr32(gTlmmI2c.va, 0x0000u, pin); // GPIO 44 SDA
    wr32(gTlmmI2c.va, 0x1000u, pin); // GPIO 45 SCL

    const uintptr_t se = gI2c15.va;
    const uint32_t proto = (rd32(se, BAT_GENI_FW_REVISION_RO) >> 8) & 0xFFu;
    if (proto != BAT_GENI_PROTO_I2C) {
        IOLog("Q706fBattery: i2c15 GENI proto=%u (expected %u)\n", proto, BAT_GENI_PROTO_I2C);
        return false;
    }

    wr32(se, BAT_GENI_BYTE_GRAN, 0u);
    wr32(se, BAT_GENI_DMA_MODE_EN, 0u);
    wr32(se, BAT_GENI_CLK_SEL, 0u);
    wr32(se, BAT_GENI_TX_PACKING_CFG0, BAT_GENI_PACKING_CFG0);
    wr32(se, BAT_GENI_TX_PACKING_CFG1, BAT_GENI_PACKING_CFG1);
    wr32(se, BAT_GENI_RX_PACKING_CFG0, BAT_GENI_PACKING_CFG0);
    wr32(se, BAT_GENI_RX_PACKING_CFG1, BAT_GENI_PACKING_CFG1);
    wr32(se, BAT_GENI_SER_M_CLK_CFG, bat_geni_ser_clk_cfg(BAT_GENI_I2C_100K_DIV));
    wr32(se, BAT_I2C_SCL_COUNTERS, bat_geni_scl_counters(
        BAT_GENI_I2C_100K_THIGH, BAT_GENI_I2C_100K_TLOW, BAT_GENI_I2C_100K_TCYCLE));

    gI2c15Ready = true;
    IOLog("Q706fBattery: i2c15 (0x884000) ready at 100 kHz for TI BQ27541 @ 0x%02x\n", BQ27541_I2C_ADDR);
    return true;
}

bool sampleBq27541(BatterySample *s) {
    if (!gI2c15Ready) return false;
    uint16_t rawSoc = 0, rawVolt = 0, rawCurr = 0, rawTemp = 0, rawFcc = 0, rawRm = 0, rawCyc = 0;
    if (geniRead16Le(gI2c15.va, BQ27541_I2C_ADDR, BQ27541_REG_SOC, &rawSoc) != 0) return false;
    if (geniRead16Le(gI2c15.va, BQ27541_I2C_ADDR, BQ27541_REG_VOLT, &rawVolt) != 0) return false;
    if (geniRead16Le(gI2c15.va, BQ27541_I2C_ADDR, BQ27541_REG_AI, &rawCurr) != 0) return false;
    if (geniRead16Le(gI2c15.va, BQ27541_I2C_ADDR, BQ27541_REG_TEMP, &rawTemp) != 0) return false;
    if (geniRead16Le(gI2c15.va, BQ27541_I2C_ADDR, BQ27541_REG_FCC, &rawFcc) != 0) return false;
    if (geniRead16Le(gI2c15.va, BQ27541_I2C_ADDR, BQ27541_REG_RM, &rawRm) != 0) return false;
    (void)geniRead16Le(gI2c15.va, BQ27541_I2C_ADDR, BQ27541_REG_CYCT, &rawCyc);

    const unsigned soc = rawSoc & 0xFFu;
    const int voltMv = static_cast<int>(rawVolt);
    const unsigned fccMah = static_cast<unsigned>(rawFcc);
    if (!bq27541_valid_sample(soc, voltMv, fccMah)) return false;

    s->soc_raw = soc;
    s->voltage_mv = voltMv;
    s->percent = battery_effective_percent(soc, voltMv);
    s->current_ma = bq27541_current_ma(rawCurr);
    s->charge_full_mah = battery_charge_full_mah(fccMah, 1);
    s->charge_now_mah = (rawRm <= s->charge_full_mah) ? static_cast<unsigned>(rawRm)
                                                       : battery_charge_now_mah(s->charge_full_mah, s->percent);
    s->cycle_count = (rawCyc < 10000u) ? static_cast<unsigned>(rawCyc) : 0u;
    const int centi = bq27541_temp_centi_c(rawTemp);
    if (centi > -4000 && centi < 12500) {
        s->temp_centi_c = centi;
        s->temp_valid = true;
        native_battery_temp_mc = centi * 10;
    }
    s->from_bq27541 = true;
    return true;
}

int sampleNow(BatterySample *s) {
    uint8_t stage = 0, enable = 0, usbin = 0, batif = 0, wd51 = 0, wd53 = 0;
    if (read8(gChgr, BAT_SMB_CHG_STAGE, &stage) || read8(gChgr, BAT_SMB_CHG_ENABLE, &enable)) return -4;
    if (read8(gUsbIn, BAT_SMB_USBIN_RT_STS, &usbin) || read8(gBatIf, BAT_SMB_BATIF_RT_STS, &batif)) return -5;
    if (read8(gMisc, BAT_SMB_WD_CFG, &wd51) || read8(gMisc, BAT_SMB_WDOG_CFG, &wd53)) return -6;

    s->stage = stage & 7u;
    s->charge_enable = enable & 1u;
    s->wd_en_cfg = wd51;
    s->wd_cfg = wd53;
    s->external = (usbin & BAT_SMB_USBIN_PLUGIN) != 0u;
    s->present = (batif & BAT_SMB_BATT_MISSING) == 0u;
    s->charging = battery_charging(s->stage) && s->external;
    s->full = (s->stage == BAT_SMB_STAGE_TERMINATE);
    s->temp_valid = false;
    s->from_bq27541 = false;

    // Pet SMB5 watchdog when armed on USB plugin so charging never trips bite timeout.
    if (gMiscCh && battery_wdog_needs_pet(wd51, s->external ? 1 : 0)) {
        (void)write8(gMiscCh, BAT_SMB_WDOG_PET, BAT_SMB_WDOG_PET_BIT);
    }

    // Primary: TI BQ27541 on I2C15 (real P12 Pro 10000 mAh fuel gauge)
    if (gMode == 1u && sampleBq27541(s)) {
        return 0;
    }

    // Fallback: PM8150B gen4 fuel gauge over SPMI observer
    uint8_t soc[2] = {0, 0};
    uint16_t vbat = 0, vbat_cp = 0, ibat = 0, ibat_cp = 0, rawTemp = 0;
    if (read8(gFgSoc, BAT_FG_MSOC, &soc[0]) || read8(gFgSoc, BAT_FG_MSOC_CP, &soc[1]) || soc[0] != soc[1]) return -1;
    if (read16(gFgInfo, BAT_FG_VBATT_LSB, &vbat) || read16(gFgInfo, BAT_FG_VBATT_LSB_CP, &vbat_cp) || vbat != vbat_cp) return -2;
    if (read16(gFgInfo, BAT_FG_IBATT_LSB, &ibat) || read16(gFgInfo, BAT_FG_IBATT_LSB_CP, &ibat_cp) || ibat != ibat_cp) return -3;

    s->soc_raw = soc[0];
    s->voltage_mv = battery_voltage_uv(vbat) / 1000;
    s->percent = battery_effective_percent(battery_percent(soc[0]), s->voltage_mv);
    s->current_ma = -battery_current_ua(ibat) / 1000;
    s->charge_full_mah = BAT_DESIGN_MAH;
    s->charge_now_mah = battery_charge_now_mah(BAT_DESIGN_MAH, s->percent);
    s->cycle_count = 0u;
    if (read16(gFgInfo, BAT_FG_BATT_TEMP_LSB, &rawTemp) == 0 && rawTemp != 0u) {
        const int centi = battery_temp_millic(rawTemp) / 10;
        if (centi > -4000 && centi < 12500) {
            s->temp_centi_c = centi;
            s->temp_valid = true;
            native_battery_temp_mc = centi * 10;
        }
    }
    return 0;
}

void formatTemp(int centi, char *text, unsigned cap) {
    const int absC = centi < 0 ? -centi : centi;
    snprintf(text, cap, "%s%d.%02dC", centi < 0 ? "-" : "", absC / 100, absC % 100);
}

void publishRow(const BatterySample &s) {
    char tbuf[16] = "n/a";
    if (s.temp_valid) formatTemp(s.temp_centi_c, tbuf, sizeof(tbuf));
    snprintf(native_battery_row, sizeof(native_battery_row),
             "%s %u%% %dmV %dmA %s fcc=%u/%u cyc=%u stg%u ext%u bat%u%s",
             s.from_bq27541 ? "bq27541" : "pm8150b",
             s.percent, s.voltage_mv, s.current_ma, tbuf,
             s.charge_now_mah, s.charge_full_mah, s.cycle_count,
             s.stage, s.external ? 1u : 0u, s.present ? 1u : 0u,
             s.charging ? " chg" : "");
}

} // namespace

class NativeBattery : public IOPMPowerSource {
    OSDeclareDefaultStructors(NativeBattery)
    const OSSymbol *fFullyCharged = nullptr;
    const OSSymbol *fDesignCapacity = nullptr;
    const OSSymbol *fRawCurrentCap = nullptr;
    const OSSymbol *fRawMaxCap = nullptr;
    const OSSymbol *fCycleCount = nullptr;
    const OSSymbol *fTemperature = nullptr;
    const OSSymbol *fAvgTimeToEmpty = nullptr;
    const OSSymbol *fAvgTimeToFull = nullptr;
    const OSSymbol *fAdapterDetails = nullptr;
    const OSSymbol *fTransport = nullptr;
    const OSSymbol *fType = nullptr;
    bool fPublished = false;
    bool fHasExternal = false;
    bool fExternal = false;

    void setU32(const OSSymbol *key, uint64_t val) {
        if (!key) return;
        OSNumber *n = OSNumber::withNumber(val, 32);
        if (!n) return;
        setPSProperty(key, n);
        n->release();
    }

public:
    bool start(IOService *provider) override {
        if (!IOPMPowerSource::start(provider)) return false;
        fFullyCharged = OSSymbol::withCString("FullyCharged");
        fDesignCapacity = OSSymbol::withCString("DesignCapacity");
        fRawCurrentCap = OSSymbol::withCString("AppleRawCurrentCapacity");
        fRawMaxCap = OSSymbol::withCString("AppleRawMaxCapacity");
        fCycleCount = OSSymbol::withCString("CycleCount");
        fTemperature = OSSymbol::withCString("Temperature");
        fAvgTimeToEmpty = OSSymbol::withCString("AvgTimeToEmpty");
        fAvgTimeToFull = OSSymbol::withCString("AvgTimeToFull");
        fAdapterDetails = OSSymbol::withCString("AdapterDetails");
        fTransport = OSSymbol::withCString("Internal");
        fType = OSSymbol::withCString("InternalBattery");
        return fFullyCharged && fDesignCapacity && fTemperature && fTransport && fType;
    }

    void stop(IOService *provider) override {
        OSSafeReleaseNULL(fFullyCharged);
        OSSafeReleaseNULL(fDesignCapacity);
        OSSafeReleaseNULL(fRawCurrentCap);
        OSSafeReleaseNULL(fRawMaxCap);
        OSSafeReleaseNULL(fCycleCount);
        OSSafeReleaseNULL(fTemperature);
        OSSafeReleaseNULL(fAvgTimeToEmpty);
        OSSafeReleaseNULL(fAvgTimeToFull);
        OSSafeReleaseNULL(fAdapterDetails);
        OSSafeReleaseNULL(fTransport);
        OSSafeReleaseNULL(fType);
        IOPMPowerSource::stop(provider);
    }

    void update(const BatterySample &s) {
        gEmaMa = battery_ema_update_ma(gEmaMa, s.current_ma, gEmaInit);
        gEmaInit = 1;

        setBatteryInstalled(s.present);
        setExternalConnected(s.external);
        setExternalChargeCapable(s.external);
        setIsCharging(s.charging);
        setCurrentCapacity(s.present ? s.percent : 0u);
        setMaxCapacity(100u);
        setVoltage(s.voltage_mv > 0 ? static_cast<unsigned>(s.voltage_mv) : 0u);
        setAmperage(s.current_ma);
        setAtWarnLevel(s.percent <= 20u);
        setAtCriticalLevel(s.percent <= 5u);

        const unsigned mins = s.present
            ? battery_estimate_minutes(s.percent, s.charging ? 1 : 0, gEmaMa, s.charge_full_mah)
            : BAT_TIME_UNKNOWN;
        setTimeRemaining(static_cast<int>(mins));
        setU32(fAvgTimeToEmpty, s.charging ? BAT_TIME_UNKNOWN : mins);
        setU32(fAvgTimeToFull, s.charging ? mins : BAT_TIME_UNKNOWN);
        setU32(fFullyCharged, s.full ? 1u : 0u);
        setU32(fDesignCapacity, BAT_DESIGN_MAH);
        setU32(fRawCurrentCap, s.charge_now_mah);
        setU32(fRawMaxCap, s.charge_full_mah);
        setU32(fCycleCount, s.cycle_count);
        if (s.temp_valid) {
            setU32(fTemperature, static_cast<uint64_t>(battery_temp_deci_kelvin(s.temp_centi_c)));
        }
        if (fAdapterDetails) {
            if (s.external) {
                OSDictionary *ad = OSDictionary::withCapacity(3);
                if (ad) {
                    const unsigned watts = battery_adapter_watts(1, s.voltage_mv, s.current_ma);
                    if (OSNumber *w = OSNumber::withNumber(watts, 32)) { ad->setObject("Watts", w); w->release(); }
                    if (OSString *desc = OSString::withCString("USB-C Charger")) { ad->setObject("Description", desc); desc->release(); }
                    setPSProperty(fAdapterDetails, ad);
                    ad->release();
                }
            } else {
                removeProperty(fAdapterDetails);
            }
        }
        setPSProperty(fTransport, const_cast<OSSymbol *>(fTransport));
        setPSProperty(fType, const_cast<OSSymbol *>(fType));
        updateStatus();

        if (!fPublished) {
            fPublished = true;
            native_battery_published = 1u;
            IOLog("Q706fBattery: published %s\n", native_battery_row);
        }
        if (!fHasExternal || fExternal != s.external) {
            IOPMrootDomain *domain = IOService::getPMRootDomain();
            if (domain) {
                domain->receivePowerNotification(kIOPMSetACAdaptorConnected | (s.external ? kIOPMSetValue : 0u));
            }
            fHasExternal = true;
            fExternal = s.external;
        }
    }
};

OSDefineMetaClassAndStructors(NativeBattery, IOPMPowerSource)

namespace {

NativeBattery *gBattery = nullptr;

int loadClass() {
    static int state = 0;
    if (state) return state > 0 ? 0 : state;
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) { state = -1; return state; }
    q706f_battery_static_init();
    state = OSMetaClass::postModLoad(handle) ? -2 : 1;
    return state > 0 ? 0 : state;
}

unsigned verifyMatch(NativeBattery *battery) {
    OSDictionary *matching = IOService::serviceMatching("IOPMPowerSource");
    IOService *found = matching ? IOService::copyMatchingService(matching) : nullptr;
    const unsigned result = (found == battery) ? 1u : (found ? 2u : 0u);
    if (found) found->release();
    OSSafeReleaseNULL(matching);
    return result;
}

bool attachBattery(const BatterySample &sample) {
    if (loadClass()) return false;
    NativeBattery *battery = new NativeBattery;
    if (!battery) return false;
    if (!battery->init()) { battery->release(); return false; }
    IOService *domain = IOService::getPMRootDomain();
    if (!domain || !battery->attach(domain) || !battery->start(domain)) {
        battery->release();
        return false;
    }
    battery->setName("NativeBattery");
    battery->update(sample);
    battery->registerService(kIOServiceSynchronous);
    battery->retain();
    gBattery = battery;
    native_battery_match = verifyMatch(battery);
    IOLog("Q706fBattery: IOPMPowerSource match=%u\n", native_battery_match);
    return true;
}

void batteryThread(void *, wait_result_t) {
    bool publishFailLogged = false;
    bool first = true;
    for (;;) {
        BatterySample sample = {};
        if (sampleNow(&sample) != 0) {
            ++gFailures;
            if (battery_should_report_failure(gFailures, gHasValidSample ? 1 : 0)) {
                native_battery_error = -1;
                if (gFailures == 1u || gFailures == BAT_CONSECUTIVE_FAIL_LIMIT) {
                    snprintf(native_battery_row, sizeof(native_battery_row),
                             "no sample (miss %u, i2c15=%d)", gFailures, gI2c15Ready ? 1 : 0);
                    native_battery_changes = native_battery_changes + 1u;
                }
            }
        } else {
            const bool changed = first || sample.percent != gSample.percent ||
                                 sample.charging != gSample.charging || sample.external != gSample.external ||
                                 sample.voltage_mv != gSample.voltage_mv || sample.current_ma != gSample.current_ma;
            first = false;
            gSample = sample;
            gHasValidSample = true;
            gFailures = 0u;
            native_battery_error = 0;
            publishRow(sample);
            if (!gBattery && !attachBattery(sample)) {
                native_battery_error = -2;
                if (!publishFailLogged) {
                    publishFailLogged = true;
                    IOLog("Q706fBattery: publish failed, retrying every %us\n", kPollMs / 1000u);
                }
            } else if (gBattery) {
                if (bat_telemetry_is_dirty(&gTelCache, sample.percent, sample.charging ? 1 : 0,
                                           sample.external ? 1 : 0, sample.stage, sample.present ? 1 : 0,
                                           sample.temp_valid ? 1 : 0, sample.voltage_mv,
                                           sample.current_ma, sample.temp_centi_c)) {
                    gBattery->update(sample);
                }
                if (!native_battery_match) {
                    const unsigned found = verifyMatch(gBattery);
                    if (found) native_battery_match = found;
                }
                if (changed) native_battery_changes = native_battery_changes + 1u;
            }
        }
        IOSleep(kPollMs);
    }
}

int mapHardware() {
    gCore = reinterpret_cast<volatile uint32_t *>(static_cast<uintptr_t>(ml_io_map(kSpmiCore, 0x2000u)));
    if (!gCore) return -1;
    gApids = gCore[1] & 0x7FFu;
    if (gCore[0] < 0x50000000u || gCore[0] >= 0x70000000u || !gApids || gApids > kSpmiMaxApids) return -2;
    gCnfg = reinterpret_cast<volatile uint32_t *>(static_cast<uintptr_t>(ml_io_map(kSpmiCnfg, 0x1000u)));
    if (!gCnfg) return -3;

    static const struct { uint32_t ppid; volatile uint32_t **obs; } kMap[] = {
        {BAT_PPID_FG_SOC, &gFgSoc},
        {BAT_PPID_FG_INFO, &gFgInfo},
        {BAT_PPID_SMB_CHGR, &gChgr},
        {BAT_PPID_SMB_BATIF, &gBatIf},
        {BAT_PPID_SMB_USBIN, &gUsbIn},
        {BAT_PPID_SMB_MISC, &gMisc},
    };
    for (unsigned i = 0; i < sizeof(kMap) / sizeof(kMap[0]); ++i) {
        uint32_t apid = 0;
        if (apidOf(kMap[i].ppid, &apid) != 0) return -4;
        *kMap[i].obs = pageOf(kSpmiObsrvr + kSpmiObsApidStride * apid);
        if (!*kMap[i].obs) return -5;
    }
    uint32_t miscApid = 0;
    if (apidOf(BAT_PPID_SMB_MISC, &miscApid) == 0 &&
        (gCnfg[(kSpmiCnfgOwner + 4u * miscApid) / 4u] & 7u) == 0u) {
        gMiscCh = pageOf(kSpmiChnls + kSpmiChnlStride * miscApid);
    }
    if (gMode == 1u) {
        (void)initBq27541I2c15();
    }
    return 0;
}

} // namespace

extern "C" void native_battery_probe(void) {
    static int started = 0;
    if (started) return;
    unsigned mode = 1u;
    if (PE_parse_boot_argn("q706f-battery", &mode, sizeof(mode))) gMode = mode;
    if (!gMode || gMode > 2u) return;
    started = 1;
    IOLog("Q706fBattery: probe mode=%u\n", gMode);
    const int rc = mapHardware();
    if (rc) {
        native_battery_error = rc;
        IOLog("Q706fBattery: SPMI map failed rc=%d\n", rc);
        return;
    }
    thread_t thread = nullptr;
    if (kernel_thread_start(batteryThread, nullptr, &thread) == KERN_SUCCESS && thread) {
        thread_deallocate(thread);
    } else {
        native_battery_error = -12;
    }
}
