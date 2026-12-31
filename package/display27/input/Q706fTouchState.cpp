// SPDX-License-Identifier: BSD-2-Clause-Patent
// Sequence-locked touch finger state shared between Q706fTouchProbe (Goodix GT9916 SPI)
// and Q706fMacHidInput (macOS 27.3 IOHIDDevice).
#include <stdint.h>

extern "C" {
volatile uint32_t native_touch_seq, native_touch_count, native_touch_hid_reports;
volatile int native_touch_xs[12], native_touch_ys[12], native_touch_ids[12];
void native_touch_set_sink(void (*sink)(void *), void *context);
void native_touch_published(void);
}

namespace {
void (*volatile gSink)(void *);
void *volatile gSinkContext;
}

void native_touch_set_sink(void (*sink)(void *), void *context) {
    gSink = nullptr;
    __asm__ volatile("dmb ish" ::: "memory");
    gSinkContext = context;
    __asm__ volatile("dmb ish" ::: "memory");
    gSink = sink;
}

void native_touch_published(void) {
    void (*sink)(void *) = gSink;
    __asm__ volatile("dmb ish" ::: "memory");
    if (sink) sink(gSinkContext);
}
