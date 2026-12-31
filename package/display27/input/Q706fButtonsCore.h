// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB-Q706F PM8150 Power + Volume Up/Down keys (identical SPMI PPIDs to SM8250 pipa/j716f):
//   Power       PM8150 (SID 0) PON 0x800 (PPID 0x008), RT_STS 0x10 bit 0 (active high)
//   Volume Down PM8150 (SID 0) PON 0x800 (PPID 0x008), RT_STS 0x10 bit 1 (active high)
//   Volume Up   PM8150 (SID 0) GPIO6 0xc500 (PPID 0x0c5), RT_STS 0x10 bit 0 (active low)
#ifndef Q706F_BUTTONS_CORE_H
#define Q706F_BUTTONS_CORE_H
#include <stdint.h>

#define BTN_PON_PPID      0x008u
#define BTN_GPIO6_PPID    0x0c5u
#define BTN_RT_STS        0x10u
#define BTN_PON_KPDPWR    (1u << 0)
#define BTN_PON_RESIN     (1u << 1)
#define BTN_GPIO_IN       (1u << 0)
#define BTN_GPIO_TYPE     0x04u
#define BTN_GPIO_SUBTYPE  0x05u
#define BTN_GPIO_MODE_CTL 0x40u
#define BTN_GPIO_DIG_PULL 0x42u
#define BTN_GPIO_EN_CTL   0x46u

#define BTN_POWER         (1u << 1)
#define BTN_VOLUME_UP     (1u << 2)
#define BTN_VOLUME_DOWN   (1u << 3)

static inline uint32_t buttons_mask(uint8_t pon_rt_sts, uint8_t gpio6_rt_sts) {
    return ((pon_rt_sts & BTN_PON_KPDPWR) ? BTN_POWER : 0u) |
           ((pon_rt_sts & BTN_PON_RESIN) ? BTN_VOLUME_DOWN : 0u) |
           ((gpio6_rt_sts & BTN_GPIO_IN) ? 0u : BTN_VOLUME_UP);
}

struct buttons_debounce { uint32_t stable, candidate; unsigned seen; };

static inline int buttons_debounce_step(struct buttons_debounce *d, uint32_t mask, unsigned samples) {
    if (mask != d->candidate) { d->candidate = mask; d->seen = 1; }
    else if (d->seen < samples) ++d->seen;
    if (d->seen >= samples && d->candidate != d->stable) { d->stable = d->candidate; return 1; }
    return 0;
}

#endif
