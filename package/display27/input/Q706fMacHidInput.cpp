// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB-Q706F macOS 27.3 (26C5035r) IOHIDDevice subclass:
// Exposes Goodix GT9916 touch as an Absolute Pointer/Mouse (with TouchScrollCore swipe scrolling,
// tap-to-click, hold-to-drag, or optional native 10-finger Multi-Touch via offline-hid-input=2)
// alongside Boot Keyboard and Consumer Control (Power/Volume buttons + VolUp+VolDown = Option-Cmd-F5).
// Zero __attribute__((weak_import)) declarations for arm64e XnuPrelink safety.
#include "OriginalHidDeviceMacABI.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSIterator.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>
#include "Q706fTouchBoard.h"
#include "TouchScrollCore.h"

extern "C" {
void native_hid_input_observed(unsigned, int);
void native_touch_set_sink(void (*)(void *), void *);
void native_buttons_set_sink(void (*)(void *, uint32_t), void *);
extern volatile uint32_t native_touch_seq, native_touch_count, native_touch_hid_reports;
extern volatile int native_touch_xs[12], native_touch_ys[12], native_touch_ids[12];
}

// Combined HID report descriptor:
//   Report 1: Standard Boot Keyboard (8 bytes)
//   Report 2: Consumer Control (1 byte: Menu, Power, Vol+, Vol-)
//   Report 3: Absolute Mouse / Pointer (5 bytes: Buttons 1..3 + pad, Abs X 0..32767, Abs Y 0..32767)
//   Report 4: Wheel and AC Pan (4 bytes, -2000..2000 each, 400 CPI)
static const unsigned char kMacHidReportDescriptor[] = {
    // Report 1: Keyboard
    0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x85, 0x01,
    0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02,
    0x75, 0x08, 0x95, 0x01, 0x81, 0x03,
    0x19, 0x00, 0x29, 0x65, 0x15, 0x00, 0x25, 0x65, 0x75, 0x08, 0x95, 0x06, 0x81, 0x00,
    0xc0,

    // Report 2: Consumer Control (hardware buttons)
    0x05, 0x0c, 0x09, 0x01, 0xa1, 0x01, 0x85, 0x02,
    0x09, 0x40, 0x09, 0x30, 0x09, 0xe9, 0x09, 0xea,
    0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x04, 0x81, 0x02,
    0x75, 0x04, 0x95, 0x01, 0x81, 0x03,
    0xc0,

    // Report 3: Absolute Mouse / Pointer
    0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0x09, 0x01, 0xa1, 0x00, 0x85, 0x03,
    0x05, 0x09, 0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x03, 0x81, 0x02,
    0x75, 0x05, 0x95, 0x01, 0x81, 0x03,
    0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x00, 0x26, 0xff, 0x7f, 0x75, 0x10, 0x95, 0x02, 0x81, 0x02,
    0xc0,

    // Report 4: Relative Wheel / AC Pan (400 CPI)
    0x09, 0x01, 0xa1, 0x00, 0x85, 0x04,
    0x16, 0x30, 0xf8, 0x26, 0xd0, 0x07,
    0x36, 0xe8, 0xfe, 0x46, 0x18, 0x01,
    0x55, 0x0e, 0x65, 0x13,
    0x75, 0x10, 0x95, 0x01,
    0x05, 0x01, 0x09, 0x38, 0x81, 0x06,
    0x05, 0x0c, 0x0a, 0x38, 0x02, 0x81, 0x06,
    0x35, 0x00, 0x45, 0x00, 0x55, 0x00, 0x65, 0x00,
    0xc0, 0xc0,
};

#define Q706F_TOUCH_FINGERS 10
#define Q706F_TOUCH_SLOT \
    0x05, 0x0d, 0x09, 0x22, 0xa1, 0x02, \
    0x09, 0x42, 0x09, 0x32, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x02, 0x81, 0x02, \
    0x75, 0x06, 0x95, 0x01, 0x81, 0x03, \
    0x09, 0x51, 0x75, 0x08, 0x95, 0x01, 0x15, 0x00, 0x26, 0xff, 0x00, 0x81, 0x02, \
    0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x26, 0xff, 0x7f, 0x75, 0x10, 0x95, 0x02, 0x81, 0x02, \
    0xc0

static const unsigned char kTouchScreenDescriptor[] = {
    0x05, 0x0d, 0x09, 0x04, 0xa1, 0x01, 0x85, 0x03,
    Q706F_TOUCH_SLOT, Q706F_TOUCH_SLOT, Q706F_TOUCH_SLOT, Q706F_TOUCH_SLOT, Q706F_TOUCH_SLOT,
    Q706F_TOUCH_SLOT, Q706F_TOUCH_SLOT, Q706F_TOUCH_SLOT, Q706F_TOUCH_SLOT, Q706F_TOUCH_SLOT,
    0x05, 0x0d, 0x09, 0x54, 0x15, 0x00, 0x25, Q706F_TOUCH_FINGERS, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02,
    0xc0,
};

static unsigned nativeInputMode(void) {
    unsigned input = 1;  // Default ON (Absolute Pointer + Swipe Scroll + Buttons); disable via offline-hid-input=0
    (void)PE_parse_boot_argn("offline-hid-input", &input, sizeof(input));
    return input;
}
static bool nativeTouchRequested(void) { return nativeInputMode() >= 2u; }

class Q706fMacHidInput : public IOHIDDevice {
    OSDeclareDefaultStructors(Q706fMacHidInput)

    IOWorkLoop *inputLoop = nullptr;
    bool touchRole = false;
    int prevIds[Q706F_TOUCH_FINGERS] = {-1, -1, -1, -1, -1, -1, -1, -1, -1, -1};
    uint16_t prevX[Q706F_TOUCH_FINGERS] = {}, prevY[Q706F_TOUCH_FINGERS] = {};

    uint32_t lastSeq = 0;
    bool wasDown = false;
    bool invertPointerY = false; // GT6975P native landscape raw_y=0..1599 matches macOS 27.3 Abs Mouse Y=0..32767 top-down
    uint16_t lastX = 0;
    uint16_t lastY = 0;

    ts_core scroll = {};
    unsigned scrollPercent = 100;
    int scrollId = -1;
    bool scrollArmed = false;
    IOTimerEventSource *scrollTimer = nullptr;

    bool volumeChordDown = false;
    static constexpr uint32_t kChordWindowMs = 150;
    IOTimerEventSource *volumeHoldTimer = nullptr;
    uint32_t heldMask = 0;
    bool volumeHeld = false;

    static uint16_t scaleCoord(int value, int maxVal) {
        if (value <= 0) return 0;
        if (value >= maxVal) return 32767;
        return static_cast<uint16_t>((static_cast<uint64_t>(value) * 32767ULL) / static_cast<uint64_t>(maxVal));
    }

    IOReturn sendPointerReportRaw(uint8_t buttons, uint16_t x, uint16_t y) {
        const uint16_t clampedX = x > 32767u ? 32767u : x;
        const uint16_t clampedY = y > 32767u ? 32767u : y;
        unsigned char report[6] = {
            3,
            buttons,
            static_cast<unsigned char>(clampedX & 0xffu),
            static_cast<unsigned char>((clampedX >> 8) & 0xffu),
            static_cast<unsigned char>(clampedY & 0xffu),
            static_cast<unsigned char>((clampedY >> 8) & 0xffu),
        };
        IOBufferMemoryDescriptor *buffer = IOBufferMemoryDescriptor::withBytes(report, sizeof(report), kIODirectionNone);
        IOReturn result = buffer ? handleReport(buffer, kIOHIDReportTypeInput, 0) : kIOReturnNoMemory;
        OSSafeReleaseNULL(buffer);
        return result;
    }

    IOReturn sendPointerReport(uint8_t buttons, uint16_t x, uint16_t y) {
        const uint16_t clampedY = y > 32767u ? 32767u : y;
        const uint16_t outY = invertPointerY ? static_cast<uint16_t>(32767u - clampedY) : clampedY;
        return sendPointerReportRaw(buttons, x, outY);
    }

    IOReturn sendWheelReport(int16_t dy, int16_t dx) {
        unsigned char report[5] = {
            4,
            static_cast<unsigned char>(static_cast<uint16_t>(dy) & 0xffu),
            static_cast<unsigned char>((static_cast<uint16_t>(dy) >> 8) & 0xffu),
            static_cast<unsigned char>(static_cast<uint16_t>(dx) & 0xffu),
            static_cast<unsigned char>((static_cast<uint16_t>(dx) >> 8) & 0xffu),
        };
        auto *buffer = IOBufferMemoryDescriptor::withBytes(report, sizeof(report), kIODirectionNone);
        const IOReturn result = buffer ? handleReport(buffer, kIOHIDReportTypeInput, 0) : kIOReturnNoMemory;
        OSSafeReleaseNULL(buffer);
        return result;
    }

    void screenSend(unsigned count, const int *ids, const int *xs, const int *ys) {
        struct q706f_mt_state st;
        for (unsigned j = 0; j < Q706F_MT_MAX_CONTACTS; ++j) {
            st.prev_ids[j] = prevIds[j];
            st.prev_x[j] = prevX[j];
            st.prev_y[j] = prevY[j];
        }
        unsigned char report[1 + Q706F_TOUCH_FINGERS * 6 + 1];
        const unsigned slot = q706f_mt_build_screen_report62(&st, count, ids, xs, ys, 30480, 20320, report);
        for (unsigned j = 0; j < Q706F_MT_MAX_CONTACTS; ++j) {
            prevIds[j] = st.prev_ids[j];
            prevX[j] = st.prev_x[j];
            prevY[j] = st.prev_y[j];
        }
        if (!slot) return;
        auto *buffer = IOBufferMemoryDescriptor::withBytes(report, sizeof(report), kIODirectionNone);
        const IOReturn result = buffer ? handleReport(buffer, kIOHIDReportTypeInput, 0) : kIOReturnNoMemory;
        OSSafeReleaseNULL(buffer);
        native_hid_input_observed(6, result);
        native_touch_hid_reports = native_touch_hid_reports + 1;
    }

    void scrollApply(const ts_out &o) {
        const uint16_t x = scaleCoord(scroll.state == TS_DRAG ? scroll.x : scroll.x0, 30480);
        const uint16_t y = scaleCoord(scroll.state == TS_DRAG ? scroll.y : scroll.y0, 20320);
        if (o.release) sendPointerReport(0, lastX, lastY);
        if (o.move) sendPointerReport(0, x, y);
        if (o.press) sendPointerReport(1, x, y);
        if (o.move || o.press) { lastX = x; lastY = y; }
        if (o.wheel || o.pan) {
            unsigned char report[5] = {
                4,
                static_cast<unsigned char>(o.wheel & 0xff),
                static_cast<unsigned char>((o.wheel >> 8) & 0xff),
                static_cast<unsigned char>(o.pan & 0xff),
                static_cast<unsigned char>((o.pan >> 8) & 0xff),
            };
            auto *buffer = IOBufferMemoryDescriptor::withBytes(report, sizeof(report), kIODirectionNone);
            if (buffer) handleReport(buffer, kIOHIDReportTypeInput, 0);
            OSSafeReleaseNULL(buffer);
        }
        if (!scrollArmed && scrollTimer && ts_active(&scroll)) {
            scrollArmed = true;
            scrollTimer->setTimeoutMS(TS_TICK_MS);
        }
    }

    static void scrollTick(OSObject *owner, IOTimerEventSource *) {
        Q706fMacHidInput *self = OSDynamicCast(Q706fMacHidInput, owner);
        if (!self) return;
        self->scrollArmed = false;
        ts_out o = {};
        ts_tick(&self->scroll, &o);
        self->scrollApply(o);
    }

    void scrollTouch(unsigned count, const int *ids, const int *xs, const int *ys) {
        ts_out o = {};
        if (!count) {
            scrollId = -1;
            if (scroll.state != TS_IDLE) ts_touch(&scroll, 0, 0, 0, &o);
        } else {
            if (scroll.state == TS_IDLE && scrollId < 0) scrollId = ids[0];
            unsigned i = 0;
            while (i < count && ids[i] != scrollId) ++i;
            if (i < count) ts_touch(&scroll, 1, xs[i], ys[i], &o);
            else if (scroll.state != TS_IDLE) ts_touch(&scroll, 0, 0, 0, &o);
        }
        const bool dragging = scroll.state == TS_DRAG && count;
        scrollApply(o);
        if (dragging) {
            const uint16_t x = scaleCoord(scroll.x, 30480), y = scaleCoord(scroll.y, 20320);
            const int dx = static_cast<int>(x) - static_cast<int>(lastX);
            const int dy = static_cast<int>(y) - static_cast<int>(lastY);
            if (dx >= 6 || dx <= -6 || dy >= 6 || dy <= -6) {
                sendPointerReport(1, x, y);
                lastX = x;
                lastY = y;
            }
        }
    }

    static void touchNotify(void *context) {
        Q706fMacHidInput *self = static_cast<Q706fMacHidInput *>(context);
        if (self && self->inputLoop) {
            self->inputLoop->runAction(&Q706fMacHidInput::touchAction, self);
        }
    }

    static IOReturn touchAction(OSObject *owner, void *, void *, void *, void *) {
        Q706fMacHidInput *self = OSDynamicCast(Q706fMacHidInput, owner);
        if (self) self->touchSend();
        return kIOReturnSuccess;
    }

    void touchSend() {
        uint32_t before = native_touch_seq;
        if ((before & 1u) || before == lastSeq) return;
        __asm__ volatile("dmb ish" ::: "memory");
        unsigned count = native_touch_count;
        int rawX = count ? native_touch_xs[0] : 0;
        int rawY = count ? native_touch_ys[0] : 0;
        if (count > 12) count = 12;
        int ids[12], xs[12], ys[12];
        for (unsigned i = 0; i < count; ++i) {
            ids[i] = native_touch_ids[i];
            xs[i] = native_touch_xs[i];
            ys[i] = native_touch_ys[i];
        }
        __asm__ volatile("dmb ish" ::: "memory");
        if (native_touch_seq != before) return;
        lastSeq = before;

        if (touchRole) {
            screenSend(count, ids, xs, ys);
            return;
        }
        if (scrollTimer) {
            scrollTouch(count, ids, xs, ys);
            native_touch_hid_reports = native_touch_hid_reports + 1;
            return;
        }

        IOReturn result = kIOReturnSuccess;
        bool sent = false;
        if (count > 0) {
            uint16_t x = scaleCoord(rawX, 30480);
            uint16_t y = scaleCoord(rawY, 20320);
            if (!wasDown) {
                result = sendPointerReport(0, x, y);
                if (result == kIOReturnSuccess) result = sendPointerReport(1, x, y);
                wasDown = true;
            } else {
                result = sendPointerReport(1, x, y);
            }
            lastX = x;
            lastY = y;
            sent = true;
        } else if (wasDown) {
            result = sendPointerReport(0, lastX, lastY);
            wasDown = false;
            sent = true;
        }
        if (sent) {
            native_hid_input_observed(6, result);
            native_touch_hid_reports = native_touch_hid_reports + 1;
        }
    }

    static void buttonsNotify(void *context, uint32_t mask) {
        Q706fMacHidInput *self = static_cast<Q706fMacHidInput *>(context);
        if (self && self->inputLoop) {
            self->inputLoop->runAction(&Q706fMacHidInput::buttonsAction, self,
                                       reinterpret_cast<void *>(static_cast<uintptr_t>(mask)));
        }
    }

    IOReturn sendKeyboardReport(uint8_t modifiers, uint8_t key) {
        unsigned char report[9] = {1, modifiers, 0, key};
        auto *buffer = IOBufferMemoryDescriptor::withBytes(report, sizeof(report), kIODirectionNone);
        const IOReturn result = buffer ? handleReport(buffer, kIOHIDReportTypeInput, 0) : kIOReturnNoMemory;
        OSSafeReleaseNULL(buffer);
        return result;
    }

    IOReturn sendButtonsReport(uint32_t bits) {
        unsigned char report[2] = {2, static_cast<unsigned char>(bits & 0x0eu)};
        IOBufferMemoryDescriptor *buffer = IOBufferMemoryDescriptor::withBytes(report, sizeof(report), kIODirectionNone);
        IOReturn result = buffer ? handleReport(buffer, kIOHIDReportTypeInput, 0) : kIOReturnNoMemory;
        OSSafeReleaseNULL(buffer);
        native_hid_input_observed(4, result);
        return result;
    }

    static void volumeHoldTick(OSObject *owner, IOTimerEventSource *) {
        Q706fMacHidInput *self = OSDynamicCast(Q706fMacHidInput, owner);
        if (!self || !self->volumeHeld) return;
        self->volumeHeld = false;
        self->sendButtonsReport(self->heldMask);
    }

    static IOReturn buttonsAction(OSObject *owner, void *mask, void *, void *, void *) {
        Q706fMacHidInput *self = OSDynamicCast(Q706fMacHidInput, owner);
        if (!self) return kIOReturnSuccess;
        const uint32_t rawBits = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(mask)) & 0x0eu;
        // Mask out BTN_POWER (0x02): emitting HID Consumer Power (0x30) puts macOS WindowServer
        // into display-sleep with no panel-wake driver wired yet, freezing the screen.
        if (rawBits & 0x02u) {
            IOLog("Q706fHid: power button masked (display wake not wired; long-press PMIC reboot still active)\n");
        }
        const uint32_t bits = rawBits & 0x0cu;
        if ((bits & 0x0cu) == 0x0cu && !self->volumeChordDown) {
            self->volumeChordDown = true;
            if (self->volumeHeld) {
                self->volumeHeld = false;
                if (self->volumeHoldTimer) self->volumeHoldTimer->cancelTimeout();
            } else {
                self->sendButtonsReport(0);
            }
        }
        if (self->volumeChordDown) {
            if (bits) return kIOReturnSuccess;
            self->volumeChordDown = false;
            self->heldMask = 0;
            IOSleep(150);
            const IOReturn down = self->sendKeyboardReport(0x0c, 0x3e);  // Option + Command + F5
            IOSleep(100);
            const IOReturn up = self->sendKeyboardReport(0, 0);
            IOLog("Q706fHid: volume chord -> Option-Command-F5 (0x%x/0x%x)\n", down, up);
            return kIOReturnSuccess;
        }
        if (self->volumeHeld) {
            self->volumeHeld = false;
            if (self->volumeHoldTimer) self->volumeHoldTimer->cancelTimeout();
            self->sendButtonsReport(self->heldMask);
        } else if (self->volumeHoldTimer && (bits & 0x0cu) && !(self->heldMask & 0x0cu)) {
            self->volumeHeld = true;
            self->heldMask = bits;
            self->volumeHoldTimer->setTimeoutMS(kChordWindowMs);
            return kIOReturnSuccess;
        }
        self->heldMask = bits;
        self->sendButtonsReport(bits);
        return kIOReturnSuccess;
    }

    static IOReturn injectPointerAction(OSObject *owner, void *a0, void *a1, void *a2, void *) {
        Q706fMacHidInput *self = OSDynamicCast(Q706fMacHidInput, owner);
        if (!self) return kIOReturnNotReady;
        const uint8_t btns = static_cast<uint8_t>(reinterpret_cast<uintptr_t>(a0) & 0x7u);
        const uint16_t hx = scaleCoord(static_cast<int>(reinterpret_cast<uintptr_t>(a1)), 2559);
        const uint16_t hy = scaleCoord(static_cast<int>(reinterpret_cast<uintptr_t>(a2)), 1599);
        return self->sendPointerReportRaw(btns, hx, hy);
    }

    static IOReturn injectWheelAction(OSObject *owner, void *a0, void *a1, void *, void *) {
        Q706fMacHidInput *self = OSDynamicCast(Q706fMacHidInput, owner);
        if (!self) return kIOReturnNotReady;
        const int16_t dy = static_cast<int16_t>(reinterpret_cast<intptr_t>(a0));
        const int16_t dx = static_cast<int16_t>(reinterpret_cast<intptr_t>(a1));
        return self->sendWheelReport(dy, dx);
    }

    static IOReturn injectKeyAction(OSObject *owner, void *a0, void *a1, void *, void *) {
        Q706fMacHidInput *self = OSDynamicCast(Q706fMacHidInput, owner);
        if (!self) return kIOReturnNotReady;
        const uint8_t mod = static_cast<uint8_t>(reinterpret_cast<uintptr_t>(a0) & 0xffu);
        const uint8_t key = static_cast<uint8_t>(reinterpret_cast<uintptr_t>(a1) & 0xffu);
        return self->sendKeyboardReport(mod, key);
    }

public:
    static Q706fMacHidInput *volatile gPrimaryInstance;

    IOReturn injectPointerPx(uint32_t buttons, uint32_t px, uint32_t py) {
        if (!inputLoop) return kIOReturnNotReady;
        return inputLoop->runAction(&Q706fMacHidInput::injectPointerAction, this,
                                    reinterpret_cast<void *>(static_cast<uintptr_t>(buttons)),
                                    reinterpret_cast<void *>(static_cast<uintptr_t>(px)),
                                    reinterpret_cast<void *>(static_cast<uintptr_t>(py)));
    }

    IOReturn injectWheel(int32_t dy, int32_t dx) {
        if (!inputLoop) return kIOReturnNotReady;
        return inputLoop->runAction(&Q706fMacHidInput::injectWheelAction, this,
                                    reinterpret_cast<void *>(static_cast<intptr_t>(dy)),
                                    reinterpret_cast<void *>(static_cast<intptr_t>(dx)));
    }

    IOReturn injectKey(uint8_t modifiers, uint8_t key) {
        if (!inputLoop) return kIOReturnNotReady;
        return inputLoop->runAction(&Q706fMacHidInput::injectKeyAction, this,
                                    reinterpret_cast<void *>(static_cast<uintptr_t>(modifiers)),
                                    reinterpret_cast<void *>(static_cast<uintptr_t>(key)));
    }

    IOReturn injectButtons(uint32_t mask) {
        if (!inputLoop) return kIOReturnNotReady;
        return inputLoop->runAction(&Q706fMacHidInput::buttonsAction, this,
                                    reinterpret_cast<void *>(static_cast<uintptr_t>(mask)));
    }

    IOWorkLoop *getWorkLoop() const override { return inputLoop; }
    OSString *newTransportString() const override { return OSString::withCString("SPI"); }
    OSString *newManufacturerString() const override {
        return OSString::withCString(touchRole ? "Lenovo" : "Apple Inc.");
    }
    OSString *newProductString() const override {
        return OSString::withCString(touchRole ? "Lenovo Tab P12 Pro Touch Screen" : "Apple Internal Keyboard / Trackpad");
    }
    OSNumber *newVendorIDNumber() const override { return OSNumber::withNumber(touchRole ? 0x17efu : 0x05acu, 32); }
    OSNumber *newProductIDNumber() const override { return OSNumber::withNumber(touchRole ? 0x7061u : 0x026cu, 32); }
    void setTouchRole() { touchRole = true; }

    IOReturn newReportDescriptor(IOMemoryDescriptor **out) const override {
        if (!out) return kIOReturnBadArgument;
        *out = touchRole ? IOBufferMemoryDescriptor::withBytes(kTouchScreenDescriptor, sizeof(kTouchScreenDescriptor), kIODirectionNone)
                         : IOBufferMemoryDescriptor::withBytes(kMacHidReportDescriptor, sizeof(kMacHidReportDescriptor), kIODirectionNone);
        return *out ? kIOReturnSuccess : kIOReturnNoMemory;
    }

    bool start(IOService *provider) override {
        inputLoop = IOWorkLoop::workLoop();
        if (!inputLoop) return false;
        if (!setProperty("HIDDefaultBehavior", kOSBooleanTrue)) return false;
        setProperty("Built-In", kOSBooleanTrue);
        setProperty("DisplayIntegrated", kOSBooleanTrue);
        if (!touchRole) {
            setProperty("StandardType", static_cast<unsigned long long>(0), 32);
            setProperty("CountryCode", static_cast<unsigned long long>(33), 32);
        }
        if (touchRole) setProperty("DigitizerCollectionDispatch", kOSBooleanTrue);
        if (!IOHIDDevice::start(provider)) return false;
        registerService();
        if (touchRole) {
            native_touch_set_sink(&Q706fMacHidInput::touchNotify, this);
            IOLog("Q706fHid: native multi-touch digitizer active\n");
            return true;
        }
        unsigned flipY = 0;
        if (!PE_parse_boot_argn("q706f-touch-flipy", &flipY, sizeof(flipY))) {
            (void)PE_parse_boot_argn("pipa-touch-flipy", &flipY, sizeof(flipY));
        }
        invertPointerY = (flipY != 0u);
        unsigned percent = 100;
        if (!PE_parse_boot_argn("q706f-scroll", &percent, sizeof(percent))) {
            (void)PE_parse_boot_argn("pipa-scroll", &percent, sizeof(percent));
        }
        if (percent <= 400u) scrollPercent = percent;
        scroll.scale = static_cast<int>(scrollPercent);
        if (scrollPercent) {
            scrollTimer = IOTimerEventSource::timerEventSource(this, scrollTick);
            if (scrollTimer && inputLoop->addEventSource(scrollTimer) != kIOReturnSuccess) OSSafeReleaseNULL(scrollTimer);
        }
        IOLog("Q706fHid: pointer+keys started (flipY=%d scroll=%u%%)\n", invertPointerY ? 1 : 0, scrollPercent);
        if (!nativeTouchRequested()) {
            native_touch_set_sink(&Q706fMacHidInput::touchNotify, this);
        }
        volumeHoldTimer = IOTimerEventSource::timerEventSource(this, volumeHoldTick);
        if (volumeHoldTimer && inputLoop->addEventSource(volumeHoldTimer) != kIOReturnSuccess) {
            OSSafeReleaseNULL(volumeHoldTimer);
        }
        native_buttons_set_sink(&Q706fMacHidInput::buttonsNotify, this);
        __atomic_store_n(&gPrimaryInstance, this, __ATOMIC_RELEASE);
        native_hid_input_observed(2, 0);
        return true;
    }

    void stop(IOService *provider) override {
        if (!touchRole) __atomic_store_n(&gPrimaryInstance, static_cast<Q706fMacHidInput *>(nullptr), __ATOMIC_RELEASE);
        if (scrollTimer) {
            scrollTimer->cancelTimeout();
            inputLoop->removeEventSource(scrollTimer);
            OSSafeReleaseNULL(scrollTimer);
        }
        if (volumeHoldTimer) {
            volumeHoldTimer->cancelTimeout();
            inputLoop->removeEventSource(volumeHoldTimer);
            OSSafeReleaseNULL(volumeHoldTimer);
        }
        if (touchRole || !nativeTouchRequested()) native_touch_set_sink(nullptr, nullptr);
        if (!touchRole) native_buttons_set_sink(nullptr, nullptr);
        IOHIDDevice::stop(provider);
    }

    void free() override {
        OSSafeReleaseNULL(inputLoop);
        IOHIDDevice::free();
    }
};

OSDefineMetaClassAndStructors(Q706fMacHidInput, IOHIDDevice)

Q706fMacHidInput *volatile Q706fMacHidInput::gPrimaryInstance = nullptr;

extern "C" int q706f_hid_inject_pointer(uint32_t buttons, uint32_t px, uint32_t py) {
    Q706fMacHidInput *inst = __atomic_load_n(&Q706fMacHidInput::gPrimaryInstance, __ATOMIC_ACQUIRE);
    return inst ? static_cast<int>(inst->injectPointerPx(buttons, px, py)) : -1;
}

extern "C" int q706f_hid_inject_wheel(int32_t dy, int32_t dx) {
    Q706fMacHidInput *inst = __atomic_load_n(&Q706fMacHidInput::gPrimaryInstance, __ATOMIC_ACQUIRE);
    return inst ? static_cast<int>(inst->injectWheel(dy, dx)) : -1;
}

extern "C" int q706f_hid_inject_key(uint8_t modifiers, uint8_t key) {
    Q706fMacHidInput *inst = __atomic_load_n(&Q706fMacHidInput::gPrimaryInstance, __ATOMIC_ACQUIRE);
    return inst ? static_cast<int>(inst->injectKey(modifiers, key)) : -1;
}

extern "C" int q706f_hid_inject_buttons(uint32_t mask) {
    Q706fMacHidInput *inst = __atomic_load_n(&Q706fMacHidInput::gPrimaryInstance, __ATOMIC_ACQUIRE);
    return inst ? static_cast<int>(inst->injectButtons(mask)) : -1;
}

extern "C" IOService *native_hid_input_allocate(void) { return new Q706fMacHidInput; }
extern "C" IOService *native_hid_touch_allocate(void) {
    Q706fMacHidInput *device = nativeTouchRequested() ? new Q706fMacHidInput : nullptr;
    if (device) device->setTouchRole();
    return device;
}
