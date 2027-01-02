// SPDX-License-Identifier: BSD-2-Clause-Patent
// Lenovo Tab P12 Pro / Xiaoxin Pad Pro 12.6 (TB-Q706F, SM8250-AC) Goodix GT9916 / Berlin SPI
// touchscreen driver over QUPv3 Wrapper 1 SE5 (spi@a94000, spi13) + RPMh ldoc7 (3.0V).
// Zero __attribute__((weak_import)) declarations for arm64e XnuPrelink safety.
//
// Boot arguments:
//   q706f-touch=<0..5>      (also accepts pipa-touch; default 5 = full touch reporting, 0 = disabled)
//   q706f-touch-rot=<0|90|180|270>  (default 0 = native 2560x1600 landscape)
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <libkern/c++/OSSharedPtr.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern "C" {
#include "GeniSpi.h"
#include "SmmuBypass.h"
#include "J716fQcomRpmh.h"
#include "Q706fTouchBoard.h"

extern volatile uint32_t native_touch_seq, native_touch_count, native_touch_hid_reports;
extern volatile int native_touch_xs[12], native_touch_ys[12], native_touch_ids[12];
void native_touch_published(void);

char native_touch_rows[3][120];
volatile uint32_t native_touch_stage_req, native_touch_stage_done, native_touch_step;
volatile uint32_t native_touch_frames, native_touch_valid, native_touch_contacts;
volatile int native_touch_error;
volatile int native_touch_last_x = -1, native_touch_last_y = -1;
}

namespace {

struct Region {
    OSSharedPtr<IOMemoryMap> keep;
    uintptr_t va = 0;
};

bool mapRegion(uint64_t phys, uint64_t length, Region &r) {
    IODeviceMemory *mem = IODeviceMemory::withRange(phys, length);
    if (!mem) return false;
    r.keep = OSSharedPtr<IOMemoryMap>(mem->map(kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
    mem->release();
    r.va = r.keep ? static_cast<uintptr_t>(r.keep->getVirtualAddress()) : 0;
    return r.va != 0;
}

inline uint32_t rd32(uintptr_t base, uint32_t reg) {
    return *reinterpret_cast<volatile uint32_t *>(base + reg);
}

inline void wr32(uintptr_t base, uint32_t reg, uint32_t val) {
    *reinterpret_cast<volatile uint32_t *>(base + reg) = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

constexpr size_t kDmaBytes = 64 * 1024;

void cacheRange(void *p, size_t len, int op) {
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    size_t line = 4u << ((ctr >> 16) & 15u);
    uintptr_t a = reinterpret_cast<uintptr_t>(p) & ~(line - 1u);
    uintptr_t end = reinterpret_cast<uintptr_t>(p) + len;
    for (; a < end; a += line) {
        if (op == 0) __asm__ volatile("dc cvac, %0" :: "r"(a) : "memory");
        else if (op == 1) __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
        else __asm__ volatile("dc ivac, %0" :: "r"(a) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

void dmaClean(void *, void *p, size_t len) { cacheRange(p, len, 0); }
void dmaCleanInval(void *, void *p, size_t len) { cacheRange(p, len, 1); }
void dmaInval(void *, void *p, size_t len) { cacheRange(p, len, 2); }
uint32_t smmuRd(void *ctx, unsigned o) { return rd32(reinterpret_cast<uintptr_t>(ctx), o); }
void smmuWr(void *ctx, unsigned o, uint32_t v) { wr32(reinterpret_cast<uintptr_t>(ctx), o, v); }
uint32_t ioRd(void *ctx, uint32_t reg) { return rd32(reinterpret_cast<uintptr_t>(ctx), reg); }
void ioWr(void *ctx, uint32_t reg, uint32_t val) { wr32(reinterpret_cast<uintptr_t>(ctx), reg, val); }
void ioDelayUs(void *, unsigned us) { IODelay(us); }

struct Session {
    Region cmdDb, rscDrv, gccLow, gccQup1, gccCore, gccVote;
    Region tlmmSpi, tlmmReset, tlmmIrq, wrapper, se, smmu;
    IOBufferMemoryDescriptor *dmaMem = nullptr;
    uint64_t dmaPhys = 0;
    int rpmhRc = 0;
    int smmuSlot = -1, smmuBank = -1, smmuErr = 0;
    uint32_t voteReg = 0, cbcr[5] = {}, pinSpi[4] = {};
    uint64_t levelHz[Q706F_TB_DFS_LEVELS] = {};
    unsigned level = 0, div = 0;
    uint64_t actualHz = 0;
    struct geni_spi spi = {};
    uint8_t txBuf[GBRL_IC_INFO_MAX_LEN + 16];
    uint8_t rxBuf[GBRL_IC_INFO_MAX_LEN + 16];
    unsigned dummyLen = 3u;       // Rev D (GT9916) = 3 dummy bytes; fallback Rev A = 4
    uint32_t fwVerAddr = GBRL_FW_VER_ADDR_D;
    uint32_t icInfoAddr = GBRL_IC_INFO_ADDR_D;
    uint32_t touchDataAddr = 0;
    uint16_t icInfoLen = 0;
    char patchPid[9] = {};
    uint8_t confirmRx[8] = {};
    uint32_t rotDeg = 0;
    uint32_t irqPolls = 0, badHdr = 0, badData = 0;
};

void updateRows(const Session &s, bool forceLog = false) {
    snprintf(native_touch_rows[0], sizeof native_touch_rows[0],
             "Q706F-GT9916 stg%u/%u stp%u err%d rpmh%d vote%08x cbcr(%08x,%08x) spi(%03x,%03x,%03x,%03x)",
             native_touch_stage_done, native_touch_stage_req, native_touch_step, native_touch_error,
             s.rpmhRc, s.voteReg, s.cbcr[0], s.cbcr[4],
             s.pinSpi[0] & 0xfffu, s.pinSpi[1] & 0xfffu, s.pinSpi[2] & 0xfffu, s.pinSpi[3] & 0xfffu);
    snprintf(native_touch_rows[1], sizeof native_touch_rows[1],
             "TCH se fw%08x if%x dma%u sm(%d/%d/e%d) L%u/%u %uHz dum%u cf(%02x%02x%02x%02x)",
             s.spi.info.fw_revision, s.spi.info.if_disable, s.spi.use_dma ? 1u : 0u,
             s.smmuSlot, s.smmuBank, s.smmuErr, s.level, s.div, (unsigned)s.actualHz,
             s.dummyLen, s.confirmRx[0], s.confirmRx[1], s.confirmRx[2], s.confirmRx[3]);
    snprintf(native_touch_rows[2], sizeof native_touch_rows[2],
             "TCH pid=%.8s ic=%u addr=0x%x fr=%u ok=%u bad=%u/%u c=%u last=(%d,%d) hid=%u",
             s.patchPid[0] ? s.patchPid : "-", static_cast<unsigned>(s.icInfoLen), s.touchDataAddr,
             native_touch_frames, native_touch_valid, s.badHdr, s.badData,
             native_touch_contacts, native_touch_last_x, native_touch_last_y, native_touch_hid_reports);
    if (forceLog) {
        IOLog("Q706fTouch: %s | %s | %s\n", native_touch_rows[0], native_touch_rows[1], native_touch_rows[2]);
    }
}

int voteRpmhRail(uintptr_t dbVa, uintptr_t tcsVa, const QcomRscLayout &layout, const char *name, uint32_t mv) {
    QcomRpmhResource res = {};
    int r = qcom_cmd_db_find(reinterpret_cast<const uint8_t *>(dbVa), Q706F_TB_CMD_DB_SIZE, name, &res);
    if (r != QcomRpmhOk) return r;
    unsigned tcs = 1u;
    for (unsigned retry = 0; retry < 50u; ++retry) {
        if (rd32(tcsVa, layout.tcs_stride * 1u + layout.status) != 0u) { tcs = 1u; break; }
        if (rd32(tcsVa, layout.status) != 0u) { tcs = 0u; break; }
        IODelay(20);
    }
    const uint32_t addrs[3] = { res.address + 8u, res.address + 0u, res.address + 4u };
    const uint32_t vals[3]  = { 7u, mv, 1u };
    QcomRpmhWrite fin[8] = {};
    unsigned fn = qcom_rpmh_finish(&layout, tcs, fin, 8);
    for (unsigned i = 0; i < fn; ++i) wr32(tcsVa, fin[i].offset, fin[i].value);

    QcomRpmhWrite writes[16] = {};
    unsigned wn = qcom_rpmh_active_request(&layout, tcs, addrs, vals, 3, writes, 16);
    if (!wn) return -10;
    for (unsigned i = 0; i < wn; ++i) wr32(tcsVa, writes[i].offset, writes[i].value);
    bool done = false;
    const uint32_t irqBit = 1u << tcs;
    for (unsigned i = 0; i < 5000; ++i) {
        if (rd32(tcsVa, layout.irq_status) & irqBit) { done = true; break; }
        IODelay(5);
    }
    fn = qcom_rpmh_finish(&layout, tcs, fin, 8);
    for (unsigned i = 0; i < fn; ++i) wr32(tcsVa, fin[i].offset, fin[i].value);
    IOSleep(2);
    return done ? 0 : -110;
}

int spiReadChunk(Session &s, uint32_t addr, uint8_t *out, size_t len) {
    const size_t prefix = 1u + 4u + s.dummyLen;
    if (prefix + len > sizeof(s.txBuf)) return -22;
    s.txBuf[0] = GBRL_SPI_READ_FLAG;
    s.txBuf[1] = static_cast<uint8_t>((addr >> 24) & 0xffu);
    s.txBuf[2] = static_cast<uint8_t>((addr >> 16) & 0xffu);
    s.txBuf[3] = static_cast<uint8_t>((addr >> 8) & 0xffu);
    s.txBuf[4] = static_cast<uint8_t>(addr & 0xffu);
    memset(s.txBuf + 5, 0xff, s.dummyLen);
    memset(s.txBuf + prefix, 0x00, len);
    memset(s.rxBuf, 0x00, prefix + len);
    int rc = geni_spi_transfer(&s.spi, s.txBuf, s.rxBuf, prefix + len, 0);
    if (rc != 0) return rc;
    memcpy(out, s.rxBuf + prefix, len);
    return 0;
}

int spiReadReg(Session &s, uint32_t addr, uint8_t *out, size_t len) {
    // In GENI FIFO (PIO) mode, the hardware TX/RX FIFO is 64 bytes (16x32-bit).
    // Chunking to <= 48B payload (prefix 8B + 48B = 56B <= 64B) guarantees each
    // transfer fits wholly inside the hardware FIFO with zero overrun under preemption.
    const size_t maxChunk = s.spi.use_dma ? len : 48u;
    size_t off = 0;
    while (off < len) {
        size_t chunk = len - off;
        if (chunk > maxChunk) chunk = maxChunk;
        int rc = -5;
        for (unsigned retry = 0; retry < 3u; ++retry) {
            rc = spiReadChunk(s, addr + static_cast<uint32_t>(off), out + off, chunk);
            if (rc == 0) break;
            IOSleep(1);
        }
        if (rc != 0) return rc;
        off += chunk;
    }
    return 0;
}

int spiWriteChunk(Session &s, uint32_t addr, const uint8_t *data, size_t len) {
    const size_t prefix = 5u;
    if (prefix + len > sizeof(s.txBuf)) return -22;
    s.txBuf[0] = GBRL_SPI_WRITE_FLAG;
    s.txBuf[1] = static_cast<uint8_t>((addr >> 24) & 0xffu);
    s.txBuf[2] = static_cast<uint8_t>((addr >> 16) & 0xffu);
    s.txBuf[3] = static_cast<uint8_t>((addr >> 8) & 0xffu);
    s.txBuf[4] = static_cast<uint8_t>(addr & 0xffu);
    if (len && data) memcpy(s.txBuf + prefix, data, len);
    return geni_spi_transfer(&s.spi, s.txBuf, nullptr, prefix + len, 0);
}

int spiWriteReg(Session &s, uint32_t addr, const uint8_t *data, size_t len) {
    const size_t maxChunk = s.spi.use_dma ? len : 48u;
    size_t off = 0;
    while (off < len) {
        size_t chunk = len - off;
        if (chunk > maxChunk) chunk = maxChunk;
        int rc = -5;
        for (unsigned retry = 0; retry < 3u; ++retry) {
            rc = spiWriteChunk(s, addr + static_cast<uint32_t>(off), data + off, chunk);
            if (rc == 0) break;
            IOSleep(1);
        }
        if (rc != 0) return rc;
        off += chunk;
    }
    return 0;
}

void setReset(Session &s, bool assertedLow) {
    if (!s.tlmmReset.va) return;
    // Active-LOW reset: assertedLow=true -> drive 0; deasserted -> drive bit 1 (HIGH)
    wr32(s.tlmmReset.va, 4u, assertedLow ? 0u : 2u);
}

bool devConfirm(Session &s) {
    uint8_t tx[8];
    memset(tx, GBRL_DEV_CONFIRM_VAL, sizeof(tx));
    const unsigned dummies[2] = { 3u, 4u };
    for (unsigned d = 0; d < 2u; ++d) {
        s.dummyLen = dummies[d];
        s.fwVerAddr = (s.dummyLen == 3u) ? GBRL_FW_VER_ADDR_D : GBRL_FW_VER_ADDR_A;
        s.icInfoAddr = (s.dummyLen == 3u) ? GBRL_IC_INFO_ADDR_D : GBRL_IC_INFO_ADDR_A;
        for (unsigned retry = 0; retry < 5u; ++retry) {
            if (spiWriteReg(s, GBRL_BOOTOPTION_ADDR, tx, sizeof(tx)) == 0 &&
                spiReadReg(s, GBRL_BOOTOPTION_ADDR, s.confirmRx, sizeof(s.confirmRx)) == 0 &&
                memcmp(tx, s.confirmRx, sizeof(tx)) == 0) {
                return true;
            }
            IOSleep(5);
        }
    }
    return false;
}

bool prepareDma(Session &s) {
    s.dmaMem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        2 * kDmaBytes,
        0xfffffff000ULL);
    if (!s.dmaMem || s.dmaMem->prepare() != kIOReturnSuccess) { native_touch_error = -12; return false; }
    addr64_t segLen = 0;
    s.dmaPhys = s.dmaMem->getPhysicalSegment(0, &segLen);
    uint8_t *virt = static_cast<uint8_t *>(s.dmaMem->getBytesNoCopy());
    if (!virt || !s.dmaPhys || segLen < 2 * kDmaBytes) { native_touch_error = -14; return false; }
    memset(virt, 0, 2 * kDmaBytes);
    cacheRange(virt, 2 * kDmaBytes, 1);
    if (!mapRegion(Q706F_TB_APPS_SMMU_BASE, Q706F_TB_APPS_SMMU_SIZE, s.smmu)) { native_touch_error = -12; return false; }
    struct smmu_io io = { reinterpret_cast<void *>(s.smmu.va), smmuRd, smmuWr };
    struct smmu_plan plan = smmu_plan_bypass(&io, Q706F_TB_QUP_SMMU_SID, s.dmaPhys, 2 * kDmaBytes);
    s.smmuSlot = static_cast<int>(plan.slot);
    s.smmuBank = static_cast<int>(plan.bank);
    if (plan.error) { s.smmuErr = 1; native_touch_error = -101; return false; }
    if (smmu_configure_bypass(&io, &plan, Q706F_TB_QUP_SMMU_SID)) { s.smmuErr = 2; native_touch_error = -102; return false; }
    s.spi.use_dma = 1;
    s.spi.dma.ctx = nullptr;
    s.spi.dma.clean = dmaClean;
    s.spi.dma.clean_inval = dmaCleanInval;
    s.spi.dma.inval = dmaInval;
    s.spi.dma.tx_virt = virt;
    s.spi.dma.rx_virt = virt + kDmaBytes;
    s.spi.dma.tx_phys = s.dmaPhys;
    s.spi.dma.rx_phys = s.dmaPhys + kDmaBytes;
    s.spi.dma.size = kDmaBytes;
    return true;
}

void publishContacts(const Session &s, unsigned count, const int *ids, const int *xs, const int *ys) {
    int hids[Q706F_TB_MAX_FINGERS], hxs[Q706F_TB_MAX_FINGERS], hys[Q706F_TB_MAX_FINGERS];
    if (count > Q706F_TB_MAX_FINGERS) count = Q706F_TB_MAX_FINGERS;
    for (unsigned i = 0; i < count; ++i) {
        const int32_t maxRawX = static_cast<int32_t>(Q706F_TB_PANEL_W - 1u);
        const int32_t maxRawY = static_cast<int32_t>(Q706F_TB_PANEL_H - 1u);
        int32_t nx = 0, ny = 0, nmx = maxRawX, nmy = maxRawY;
        q706f_tb_normalize_point(xs[i], ys[i], maxRawX, maxRawY, s.rotDeg, &nx, &ny, &nmx, &nmy);
        hids[i] = ids[i];
        hxs[i] = static_cast<int>((static_cast<uint64_t>(nx) * Q706F_TB_HID_W) / static_cast<uint64_t>(nmx));
        hys[i] = static_cast<int>((static_cast<uint64_t>(ny) * Q706F_TB_HID_H) / static_cast<uint64_t>(nmy));
    }
    native_touch_contacts = count;
    if (count > 0) {
        native_touch_last_x = hxs[0];
        native_touch_last_y = hys[0];
    }
    native_touch_seq = native_touch_seq + 1u;
    __asm__ volatile("dmb ish" ::: "memory");
    native_touch_count = count;
    for (unsigned i = 0; i < count; ++i) {
        native_touch_ids[i] = hids[i];
        native_touch_xs[i] = hxs[i];
        native_touch_ys[i] = hys[i];
    }
    __asm__ volatile("dmb ish" ::: "memory");
    native_touch_seq = native_touch_seq + 1u;
    native_touch_published();
}

void touchThread(void *, wait_result_t) {
    Session *s = new Session();
    if (!s) { native_touch_error = -12; return; }
    unsigned rotArg = 0;
    if (PE_parse_boot_argn("q706f-touch-rot", &rotArg, sizeof(rotArg)) &&
        (rotArg == 0u || rotArg == 90u || rotArg == 180u || rotArg == 270u)) {
        s->rotDeg = rotArg;
    }

    // Stage 1: map GCC + TLMM and snapshot clocks/pins
    native_touch_step = 1;
    if (!mapRegion(Q706F_TB_GCC_BASE + 0x00000u, 0x1000u, s->gccLow) ||
        !mapRegion(Q706F_TB_GCC_BASE + 0x18000u, 0x1000u, s->gccQup1) ||
        !mapRegion(Q706F_TB_GCC_BASE + 0x23000u, 0x1000u, s->gccCore) ||
        !mapRegion(Q706F_TB_GCC_BASE + 0x52000u, 0x1000u, s->gccVote) ||
        !mapRegion(Q706F_TB_TLMM_SOUTH_BASE + Q706F_TB_GPIO_SPI_FIRST * Q706F_TB_GPIO_STRIDE, 4u * Q706F_TB_GPIO_STRIDE, s->tlmmSpi) ||
        !mapRegion(Q706F_TB_TLMM_NORTH_BASE + Q706F_TB_GPIO_RESET * Q706F_TB_GPIO_STRIDE, 0x1000u, s->tlmmReset) ||
        !mapRegion(Q706F_TB_TLMM_NORTH_BASE + Q706F_TB_GPIO_IRQ * Q706F_TB_GPIO_STRIDE, 0x1000u, s->tlmmIrq)) {
        native_touch_error = -12;
        updateRows(*s, true);
        return;
    }
    native_touch_stage_done = 1;
    if (native_touch_stage_req < 2u) { updateRows(*s, true); return; }

    // Stage 2: RPMh ldoc7 3.0V power + Reset LOW + GCC QUPv3 Wrap1 SE5 clocks + TLMM pins
    native_touch_step = 2;
    wr32(s->tlmmReset.va, 0u, 0x200u);  // GPIO 30 output-enable, 2mA, no pull
    setReset(*s, true);                 // hold in reset while enabling AVDD
    wr32(s->tlmmIrq.va, 0u, 0x003u);    // GPIO 31 input, pull-up (active-low IRQ)

    if (mapRegion(Q706F_TB_CMD_DB_BASE, Q706F_TB_CMD_DB_SIZE, s->cmdDb) &&
        mapRegion(Q706F_TB_RSC_DRV_BASE, Q706F_TB_RSC_DRV_SIZE, s->rscDrv)) {
        const uint32_t drvId = rd32(s->rscDrv.va, 0u);
        const QcomRscLayout layout = qcom_rsc_layout(drvId);
        const uintptr_t tcsVa = s->rscDrv.va + Q706F_TB_RSC_TCS_OFFSET;
        wr32(tcsVa, 0u, rd32(tcsVa, 0u) | 3u);
        s->rpmhRc = voteRpmhRail(s->cmdDb.va, tcsVa, layout, "ldoc7", 3008u);
    } else {
        s->rpmhRc = -12;
    }
    IOSleep(20);  // AVDD settle (>= 15 ms per goodix_berlin_power_on)

    // Vote GPLL0 + QUPv3 Wrap1 SE5 clocks
    wr32(s->gccVote.va, Q706F_TB_GCC_GPLL0_ENABLE & 0xfffu, rd32(s->gccVote.va, Q706F_TB_GCC_GPLL0_ENABLE & 0xfffu) | 1u);
    for (unsigned i = 0; i < 5000 && !(rd32(s->gccLow.va, Q706F_TB_GCC_GPLL0_MODE) & (1u << 31)); ++i) IODelay(10);
    wr32(s->gccVote.va, Q706F_TB_GCC_VOTE_ENABLE & 0xfffu,
         rd32(s->gccVote.va, Q706F_TB_GCC_VOTE_ENABLE & 0xfffu) | Q706F_TB_VOTE_ALL);

    auto running = [](uint32_t cbcr) { return !(cbcr & Q706F_TB_CBCR_CLK_OFF) || (cbcr & 2u); };
    bool clkOk = false;
    for (unsigned i = 0; i < 3000 && !clkOk; ++i) {
        s->cbcr[0] = rd32(s->gccQup1.va, Q706F_TB_HALT_M_AHB & 0xfffu);
        s->cbcr[1] = rd32(s->gccQup1.va, Q706F_TB_HALT_S_AHB & 0xfffu);
        s->cbcr[2] = rd32(s->gccCore.va, Q706F_TB_HALT_CORE & 0xfffu);
        s->cbcr[3] = rd32(s->gccCore.va, Q706F_TB_HALT_CORE2X & 0xfffu);
        s->cbcr[4] = rd32(s->gccQup1.va, Q706F_TB_HALT_S5 & 0xfffu);
        clkOk = running(s->cbcr[0]) && running(s->cbcr[1]) && running(s->cbcr[2]) &&
                running(s->cbcr[3]) && !(s->cbcr[4] & Q706F_TB_CBCR_CLK_OFF);
        if (!clkOk) IODelay(10);
    }
    s->voteReg = rd32(s->gccVote.va, Q706F_TB_GCC_VOTE_ENABLE & 0xfffu);
    if (!clkOk) { native_touch_error = -110; updateRows(*s, true); return; }

    // Read S5 RCG DFS levels
    const uint32_t dfsr = rd32(s->gccQup1.va, (Q706F_TB_S5_RCG + Q706F_TB_RCG_DFSR_CMD) & 0xfffu);
    const uint32_t plainCfg = rd32(s->gccQup1.va, (Q706F_TB_S5_RCG + Q706F_TB_RCG_CFG) & 0xfffu);
    const bool dfs = (dfsr & 1u) != 0u;
    for (unsigned l = 0; l < Q706F_TB_DFS_LEVELS; ++l) {
        uint32_t cfg = dfs ? rd32(s->gccQup1.va, (Q706F_TB_S5_RCG + Q706F_TB_RCG_PERF_CFG(l)) & 0xfffu) : plainCfg;
        uint32_t m   = dfs ? rd32(s->gccQup1.va, (Q706F_TB_S5_RCG + Q706F_TB_RCG_PERF_M(l)) & 0xfffu)
                           : rd32(s->gccQup1.va, (Q706F_TB_S5_RCG + 0x08u) & 0xfffu);
        uint32_t n   = dfs ? rd32(s->gccQup1.va, (Q706F_TB_S5_RCG + Q706F_TB_RCG_PERF_N(l)) & 0xfffu)
                           : rd32(s->gccQup1.va, (Q706F_TB_S5_RCG + 0x0cu) & 0xfffu);
        s->levelHz[l] = q706f_tb_dfs_level_hz(cfg, m, n);
        if (!dfs) break;
    }

    // Configure GPIO 36..39 to func 1 (qup13), 6 mA, bias-disable
    for (unsigned i = 0; i < 4u; ++i) {
        wr32(s->tlmmSpi.va, i * Q706F_TB_GPIO_STRIDE, Q706F_TB_SPI_PIN_CFG);
        s->pinSpi[i] = rd32(s->tlmmSpi.va, i * Q706F_TB_GPIO_STRIDE);
    }
    native_touch_stage_done = 2;
    if (native_touch_stage_req < 3u) { updateRows(*s, true); return; }

    // Stage 3: GENI SPI init + Reset release + Goodix Berlin dev_confirm
    native_touch_step = 3;
    if (!mapRegion(Q706F_TB_QUP_WRAPPER_BASE, 0x2000u, s->wrapper) ||
        !mapRegion(Q706F_TB_SE_BASE, Q706F_TB_SE_SIZE, s->se)) {
        native_touch_error = -12;
        updateRows(*s, true);
        return;
    }
    s->spi.se = geni_io{ reinterpret_cast<void *>(s->se.va), ioRd, ioWr, ioDelayUs };
    s->spi.wrapper = geni_io{ reinterpret_cast<void *>(s->wrapper.va), ioRd, ioWr, ioDelayUs };
    int rc = geni_spi_read_info(&s->spi);
    if (rc != 0) { native_touch_error = rc; updateRows(*s, true); return; }

    s->spi.poll_limit = 400000;
    s->spi.poll_only = 2;
    if (s->spi.info.fifo_disabled && !prepareDma(*s)) { updateRows(*s, true); return; }
    rc = geni_spi_init(&s->spi);
    if (rc != 0) { native_touch_error = rc; updateRows(*s, true); return; }

    struct q706f_tb_clock_choice clk = {};
    if (q706f_tb_choose_clock(s->levelHz, Q706F_TB_DFS_LEVELS, s->spi.oversampling, Q706F_TB_SPI_HZ, &clk) != 0) {
        native_touch_error = -22;
        updateRows(*s, true);
        return;
    }
    s->level = clk.level;
    s->div = clk.div;
    s->actualHz = clk.actual_hz;
    rc = geni_spi_set_clock(&s->spi, Q706F_TB_SPI_HZ, static_cast<unsigned>(clk.sclk_hz), clk.level);
    if (rc != 0) { native_touch_error = rc; updateRows(*s, true); return; }
    rc = geni_spi_setup(&s->spi, Q706F_TB_SPI_MODE, 0);
    if (rc != 0) { native_touch_error = rc; updateRows(*s, true); return; }

    // Deassert Reset HIGH -> wait 5 ms -> dev_confirm (0x10000 = 0xAA x 8) -> wait 100 ms
    setReset(*s, false);
    IOSleep(5);
    if (!devConfirm(*s)) {
        native_touch_error = -5;
        updateRows(*s, true);
        return;
    }
    IOSleep(100);
    native_touch_stage_done = 3;
    updateRows(*s, true);
    if (native_touch_stage_req < 4u) return;

    // Stage 4: Read fw_version + ic_info and extract touch_data_addr
    native_touch_step = 4;
    uint8_t fwVer[28] = {};
    if (spiReadReg(*s, s->fwVerAddr, fwVer, sizeof(fwVer)) == 0 && gbrl_checksum_valid(fwVer, sizeof(fwVer))) {
        memcpy(s->patchPid, fwVer + 10, 8);
        s->patchPid[8] = '\0';
    }
    uint8_t lenRaw[2] = {};
    rc = spiReadReg(*s, s->icInfoAddr, lenRaw, 2);
    if (rc != 0) { native_touch_error = rc; updateRows(*s, true); return; }
    uint16_t icLen = gbrl_le16(lenRaw);
    s->icInfoLen = icLen;
    if (icLen < 80u || icLen >= GBRL_IC_INFO_MAX_LEN) {
        native_touch_error = -74;
        updateRows(*s, true);
        return;
    }
    uint8_t icInfo[GBRL_IC_INFO_MAX_LEN] = {};
    rc = spiReadReg(*s, s->icInfoAddr, icInfo, icLen);
    if (rc != 0 || gbrl_is_dummy_data(icInfo, icLen) || !gbrl_checksum_valid(icInfo, icLen)) {
        native_touch_error = rc ? rc : -75;
        updateRows(*s, true);
        return;
    }
    rc = gbrl_parse_touch_data_addr(icInfo, icLen, &s->touchDataAddr);
    if (rc != 0) {
        native_touch_error = -76;
        updateRows(*s, true);
        return;
    }
    native_touch_stage_done = 4;
    updateRows(*s, true);
    if (native_touch_stage_req < 5u) return;

    // Stage 5: Active touch polling loop (IRQ GPIO 31 active-low, 4ms active / 8ms idle)
    native_touch_step = 5;
    native_touch_stage_done = 5;
    updateRows(*s, true);

    bool hadContacts = false;
    unsigned idleTicks = 0;
    uint8_t evBuf[GBRL_HEADER_SIZE + GBRL_TOUCH_SIZE * Q706F_TB_MAX_FINGERS + GBRL_CHECKSUM_SIZE];
    const uint8_t zeroByte = 0u;

    for (;;) {
        const bool irqLow = (rd32(s->tlmmIrq.va, 4u) & 1u) == 0u;
        if (!irqLow && (++idleTicks < 6u)) {
            IOSleep(hadContacts ? 4u : 8u);
            continue;
        }
        idleTicks = 0;
        ++s->irqPolls;

        const size_t initialLen = GBRL_HEADER_SIZE + 2u * GBRL_TOUCH_SIZE + GBRL_CHECKSUM_SIZE;  // 26B
        if (spiReadReg(*s, s->touchDataAddr, evBuf, initialLen) != 0) {
            IOSleep(8u);
            continue;
        }
        const uint8_t status = evBuf[0];
        if (status == 0u) {
            IOSleep(hadContacts ? 4u : 8u);
            continue;
        }
        native_touch_frames = native_touch_frames + 1u;

        if (!gbrl_checksum_valid(evBuf, GBRL_HEADER_SIZE)) {
            ++s->badHdr;
            (void)spiWriteReg(*s, s->touchDataAddr, &zeroByte, 1u);
            IOSleep(4u);
            continue;
        }

        if (status & GBRL_TOUCH_EVENT) {
            unsigned touchNum = evBuf[2] & 0x0Fu;
            if (touchNum <= Q706F_TB_MAX_FINGERS) {
                bool readOk = true;
                if (touchNum > 2u) {
                    const size_t extraOff = GBRL_HEADER_SIZE + 2u * GBRL_TOUCH_SIZE + GBRL_CHECKSUM_SIZE;
                    const size_t extraLen = (touchNum - 2u) * GBRL_TOUCH_SIZE;
                    if (spiReadReg(*s, s->touchDataAddr + static_cast<uint32_t>(extraOff), evBuf + extraOff, extraLen) != 0) {
                        readOk = false;
                    }
                }
                const uint8_t *cdata = evBuf + GBRL_HEADER_SIZE;
                if (readOk && (touchNum == 0u || gbrl_checksum_valid(cdata, touchNum * GBRL_TOUCH_SIZE + GBRL_CHECKSUM_SIZE))) {
                    int ids[Q706F_TB_MAX_FINGERS], xs[Q706F_TB_MAX_FINGERS], ys[Q706F_TB_MAX_FINGERS];
                    unsigned outN = 0;
                    for (unsigned i = 0; i < touchNum; ++i) {
                        const uint8_t *pt = cdata + i * GBRL_TOUCH_SIZE;
                        const uint8_t ptype = pt[0] & 0x0Fu;
                        if (ptype == GBRL_POINT_STYLUS || ptype == GBRL_POINT_STYLUS_HOVER) continue;
                        const uint8_t pid = (pt[0] >> 4) & 0x0Fu;
                        if (pid >= Q706F_TB_MAX_FINGERS) continue;
                        ids[outN] = static_cast<int>(pid);
                        xs[outN] = static_cast<int>(gbrl_le16(pt + 2));
                        ys[outN] = static_cast<int>(gbrl_le16(pt + 4));
                        ++outN;
                    }
                    native_touch_valid = native_touch_valid + 1u;
                    hadContacts = (outN > 0u);
                    publishContacts(*s, outN, ids, xs, ys);
                    if ((native_touch_valid == 1u) || ((native_touch_valid & 127u) == 0u)) {
                        updateRows(*s, false);
                    }
                } else {
                    ++s->badData;
                }
            }
        } else if ((status & GBRL_REQUEST_EVENT) && evBuf[2] == GBRL_REQUEST_RESET) {
            setReset(*s, true);
            IOSleep(3);
            setReset(*s, false);
            IOSleep(100);
        }

        (void)spiWriteReg(*s, s->touchDataAddr, &zeroByte, 1u);
        IOSleep(4u);
    }
}

}  // namespace

extern "C" void q706f_touch_probe(void) {
    static int started = 0;
    if (started) return;
    unsigned stage = 5u;  // Default ON (Stage 5); disable via q706f-touch=0
    if (!PE_parse_boot_argn("q706f-touch", &stage, sizeof(stage))) {
        (void)PE_parse_boot_argn("pipa-touch", &stage, sizeof(stage));
    }
    if (stage == 0u) return;
    if (stage > 5u) stage = 5u;
    started = 1;
    native_touch_stage_req = stage;

    thread_t th = nullptr;
    if (kernel_thread_start(touchThread, nullptr, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    } else {
        native_touch_error = -1;
    }
}
