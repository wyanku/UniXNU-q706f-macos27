// SPDX-License-Identifier: BSD-2-Clause-Patent
// One finger on the Mac pointer device: swipe scrolls, tap clicks, hold 300 ms drags.
// Adapted for TB-Q706F native 2560x1600 landscape display (1280x800 HiDPI points).
#ifndef TOUCH_SCROLL_CORE_H
#define TOUCH_SCROLL_CORE_H
#include <stdint.h>

#define TS_TICK_MS 16
#define TS_HOLD_TICKS 19        // 304 ms without moving: press button to drag
#define TS_SLOP (8 * 256)       // 8 points slop before swipe scroll
#define TS_WHEEL_MAX 2000
#define TS_FLING_MIN (2 * 256)
#define TS_FLING_MAX (120 * 256)
#define TS_STILL_TICKS 3
#define TS_AXIS_JITTER (4 * 256)

enum ts_state { TS_IDLE, TS_PENDING, TS_SCROLL, TS_DRAG, TS_DEAD };

struct ts_run { int dir, n; };

struct ts_core {
    enum ts_state state;
    int x0, y0, x, y;
    int sx, sy;
    unsigned ticks, still;
    int vx, vy;
    int rx, ry;
    unsigned click_ticks;
    struct ts_run hrun, vrun;
    int scale;
};

struct ts_out { int press, release, move, wheel, pan; };

static inline int ts_abs(int v) { return v < 0 ? -v : v; }
// TB-Q706F 2560x1600 (1280x800 @2x points): finger units 0..30480 x 0..20320 -> 1/256 point
static inline int ts_px(int units) { return (int)((int64_t)units * 2560 * 128 / 30480); }
static inline int ts_py(int units) { return (int)((int64_t)units * 1600 * 128 / 20320); }

static const int kTsCurve[][2] = {
#include "TouchScrollCurve.inc"
};

static const int kTsStart[] = {300, 560, 250, 150, 115, 105, 100, 100};

static inline int ts_boost(int counts, struct ts_run *r) {
    if (!counts) return 0;
    const int dir = counts < 0 ? -1 : 1;
    if (dir != r->dir) { r->dir = dir; r->n = 0; }
    if (r->n < (int)(sizeof kTsStart / sizeof kTsStart[0])) counts = counts * kTsStart[r->n++] / 100;
    return counts > TS_WHEEL_MAX ? TS_WHEEL_MAX : counts < -TS_WHEEL_MAX ? -TS_WHEEL_MAX : counts;
}

static inline int ts_counts(int dist, int *rest) {
    const int total = dist + *rest, mag = ts_abs(total), n = (int)(sizeof kTsCurve / sizeof kTsCurve[0]);
    if (mag < kTsCurve[0][0]) { *rest = total; return 0; }
    int c = kTsCurve[n - 1][1];
    for (int i = 1; i < n; ++i) {
        if (mag >= kTsCurve[i][0]) continue;
        const int x0 = kTsCurve[i - 1][0], x1 = kTsCurve[i][0], y0 = kTsCurve[i - 1][1], y1 = kTsCurve[i][1];
        c = y0 + ((mag - x0) * (y1 - y0) + (x1 - x0) / 2) / (x1 - x0);
        break;
    }
    if (c > TS_WHEEL_MAX) c = TS_WHEEL_MAX;
    *rest = 0;
    return total < 0 ? -c : c;
}

static inline void ts_suppress_wobble(int *dx, int *dy, int *rx, int *ry) {
    const int adx = ts_abs(*dx), ady = ts_abs(*dy);
    if (ady >= 2 * adx && adx < TS_AXIS_JITTER) { *dx = 0; *rx = 0; }
    else if (adx >= 2 * ady && ady < TS_AXIS_JITTER) { *dy = 0; *ry = 0; }
}

static inline void ts_touch(struct ts_core *s, int down, int x, int y, struct ts_out *o) {
    if (!down) {
        if (s->state == TS_PENDING) { o->move = 1; o->press = 1; s->click_ticks = 2; }
        if (s->state == TS_DRAG) o->release = 1;
        if (s->state == TS_SCROLL) {
            int dx = ts_px(s->x - s->sx), dy = ts_py(s->y - s->sy);
            s->sx = s->x;
            s->sy = s->y;
            if (dx || dy) {
                ts_suppress_wobble(&dx, &dy, &s->rx, &s->ry);
                if (dx || dy) {
                    s->still = 0;
                    s->vx = s->vx ? (s->vx + dx) / 2 : dx;
                    s->vy = s->vy ? (s->vy + dy) / 2 : dy;
                    o->pan = ts_boost(ts_counts(dx * s->scale / 100, &s->rx), &s->hrun);
                    o->wheel = -ts_boost(ts_counts(dy * s->scale / 100, &s->ry), &s->vrun);
                }
            }
            if (s->still >= TS_STILL_TICKS || (ts_abs(s->vx) < TS_FLING_MIN && ts_abs(s->vy) < TS_FLING_MIN)) {
                s->vx = s->vy = 0;
            } else if (ts_abs(s->vy) >= 4 * ts_abs(s->vx)) {
                s->vx = 0;
            } else if (ts_abs(s->vx) >= 4 * ts_abs(s->vy)) {
                s->vy = 0;
            }
        }
        s->state = TS_IDLE;
        return;
    }
    if (s->state == TS_IDLE) {
        const int flinging = s->vx || s->vy;
        if (s->click_ticks) { o->release = 1; s->click_ticks = 0; }
        s->vx = s->vy = s->rx = s->ry = 0;
        s->hrun.dir = s->vrun.dir = 0;
        s->x0 = s->x = s->sx = x;
        s->y0 = s->y = s->sy = y;
        s->ticks = s->still = 0;
        s->state = flinging ? TS_SCROLL : TS_PENDING;
        o->move = 1;
        return;
    }
    s->x = x;
    s->y = y;
    if (s->state == TS_PENDING && (ts_abs(ts_px(x - s->x0)) > TS_SLOP || ts_abs(ts_py(y - s->y0)) > TS_SLOP)) {
        s->state = TS_SCROLL;
        s->sx = x;
        s->sy = y;
    }
}

static inline void ts_tick(struct ts_core *s, struct ts_out *o) {
    if (s->click_ticks && !--s->click_ticks) o->release = 1;
    if (s->state == TS_PENDING && ++s->ticks >= TS_HOLD_TICKS) { s->state = TS_DRAG; o->press = 1; }
    int dx = 0, dy = 0;
    if (s->state == TS_SCROLL) {
        dx = ts_px(s->x - s->sx);
        dy = ts_py(s->y - s->sy);
        s->sx = s->x;
        s->sy = s->y;
        ts_suppress_wobble(&dx, &dy, &s->rx, &s->ry);
        s->still = dx || dy ? 0 : s->still + 1;
        s->vx = (s->vx + dx) / 2;
        s->vy = (s->vy + dy) / 2;
    } else if (s->state == TS_IDLE && (s->vx || s->vy)) {
        s->vx = s->vx > TS_FLING_MAX ? TS_FLING_MAX : s->vx < -TS_FLING_MAX ? -TS_FLING_MAX : s->vx;
        s->vy = s->vy > TS_FLING_MAX ? TS_FLING_MAX : s->vy < -TS_FLING_MAX ? -TS_FLING_MAX : s->vy;
        dx = s->vx;
        dy = s->vy;
        s->vx = s->vx * 31 / 32;
        s->vy = s->vy * 31 / 32;
        if (ts_abs(s->vx) < 128 && ts_abs(s->vy) < 128) s->vx = s->vy = 0;
    }
    o->pan = ts_boost(ts_counts(dx * s->scale / 100, &s->rx), &s->hrun);
    o->wheel = -ts_boost(ts_counts(dy * s->scale / 100, &s->ry), &s->vrun);
}

static inline int ts_active(const struct ts_core *s) {
    return s->state == TS_PENDING || s->state == TS_SCROLL || s->click_ticks || (s->state == TS_IDLE && (s->vx || s->vy));
}
#endif
