// SPDX-License-Identifier: BSD-2-Clause-Patent
// The slices of the SM8250 system cache (LLCC, 3 MB in front of the memory) that Linux activates
// when its driver starts: the CPUs', the SMMUs' table walker's, and the write cache.
// While a slice is inactive its traffic goes to memory uncached.
// Values from Linux v6.12: llcc-qcom.c (sm8250_data, activate_on_init rows) and sm8250.dtsi
// (four banks from 0x09200000, broadcast 0x09600000).
// Ported from 7HE-W0R1D/UniXNU-pipa-macos27 (commit 516bcea) for TB-Q706F (SM8250-AC).
#ifndef Q706F_SYS_CACHE_H
#define Q706F_SYS_CACHE_H
#include <stdint.h>

#define LLCC_PHYS       0x09200000ull
#define LLCC_PHYS_SIZE  0x450000ull
enum {
    LLCC_BANK_STEP = 0x80000, LLCC_BANKS = 4, LLCC_BCAST = 0x400000,
    LLCC_HW_INFO = 0x30000, LLCC_STATUS0 = 0x3000c,
    LLCC_ATTR = 0x21000, LLCC_DIS_CAP = 0x21f00, LLCC_PCB_ACT = 0x21f04, LLCC_WRSC_EN = 0x21f20,
    LLCC_ACTIVE = 1, LLCC_INACTIVE = 2, LLCC_SLICES = 3,
};
static const struct {uint8_t id, retain; uint16_t kib;} kLlccSlices[LLCC_SLICES] = {
    {1, 1, 3072},   // CPUSS (3 MiB, retain on power collapse)
    {13, 0, 1024},  // SMMU page-table walker (1 MiB)
    {31, 0, 256},   // Write cache (256 KiB)
};

typedef struct {
    void *cookie;
    uint32_t (*read)(void *, uint32_t at);
    void (*write)(void *, uint32_t at, uint32_t v);
    void (*delay_us)(void *, uint32_t);
} llcc_io;

static inline uint32_t llcc_state(const llcc_io *io, uint32_t n) {
    uint32_t any = 0;
    for (uint32_t i = 0; i < LLCC_BANKS; ++i)
        any |= io->read(io->cookie, i * LLCC_BANK_STEP + kLlccSlices[n].id * 0x1000u + 4);
    return any & (LLCC_ACTIVE | LLCC_INACTIVE);
}

static inline int llcc_known(const llcc_io *io) {
    const uint32_t version = io->read(io->cookie, LLCC_HW_INFO);
    return version && version < 0x04010000u && (io->read(io->cookie, LLCC_STATUS0) >> 28) == LLCC_BANKS;
}

static inline void llcc_bit(const llcc_io *io, uint32_t reg, uint32_t bit, int on) {
    const uint32_t v = io->read(io->cookie, reg), want = on ? (v | bit) : (v & ~bit);
    if (v != want) io->write(io->cookie, LLCC_BCAST + reg, want);
}

static inline int llcc_set(const llcc_io *io, uint32_t mask) {
    if (!llcc_known(io)) return -1;
    for (uint32_t n = 0; n < LLCC_SLICES; ++n) {
        const uint32_t id = kLlccSlices[n].id, on = (mask >> n) & 1u;
        const uint32_t gone = on ? LLCC_INACTIVE : LLCC_ACTIVE, op = (on ? 1u : 2u) << 1;
        if (!(llcc_state(io, n) & gone)) continue;
        if (on) {
            io->write(io->cookie, LLCC_BCAST + LLCC_ATTR + 8u * id + 4u,
                      ((kLlccSlices[n].kib * 1024u / LLCC_BANKS) >> 6) << 16 | (1u << 4) | (1u << 3));
            io->write(io->cookie, LLCC_BCAST + LLCC_ATTR + 8u * id, 0xfffu << 16);
            llcc_bit(io, LLCC_DIS_CAP, 1u << id, 0);
            llcc_bit(io, LLCC_PCB_ACT, 1u << id, kLlccSlices[n].retain);
            llcc_bit(io, LLCC_WRSC_EN, 1u << id, 0);
        }
        io->write(io->cookie, LLCC_BCAST + id * 0x1000u, op | 1u);
        io->write(io->cookie, LLCC_BCAST + id * 0x1000u, op);
        uint32_t polls = 0;
        while ((llcc_state(io, n) & gone) && ++polls < 1000u) io->delay_us(io->cookie, 1u);
        if (polls >= 1000u) return 1 + (int)n;
    }
    return 0;
}
#endif
