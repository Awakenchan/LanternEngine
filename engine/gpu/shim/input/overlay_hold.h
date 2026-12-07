// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stdint.h>

#ifdef LANTERN_OVERLAY_HOLD_MUTANTS
static int overlay_hold_mutant = 0;
#define OVERLAY_HOLD_PICK(n, wrong, right) (overlay_hold_mutant == (n) ? (wrong) : (right))
#else
#define OVERLAY_HOLD_PICK(n, wrong, right) (right)
#endif

enum { OVERLAY_HOLD_MUTANTS = 8 };

#define OVERLAY_HOLD_MAX_US UINT64_C(500000)

typedef enum { OVERLAY_HOLD_SAME = 0, OVERLAY_HOLD_TAKEN = 1, OVERLAY_HOLD_RELEASED = 2 } OverlayHoldChange;

typedef struct {
    int captured;
    uint32_t latched;
    uint64_t released_us;
} OverlayHold;

static inline OverlayHoldChange overlay_hold_step(OverlayHold *h, int captured, uint64_t now_us, uint32_t *buttons) {
    OverlayHoldChange change = OVERLAY_HOLD_SAME;
    if (captured) {
        if (!h->captured) change = OVERLAY_HOLD_TAKEN;
        h->captured = 1;
        h->latched = 0;
        *buttons = OVERLAY_HOLD_PICK(1, *buttons, 0u);
        return change;
    }
    if (h->captured) {
        change = OVERLAY_HOLD_PICK(6, OVERLAY_HOLD_SAME, OVERLAY_HOLD_RELEASED);
        h->captured = 0;
        h->latched = OVERLAY_HOLD_PICK(2, 0u, *buttons);
        h->released_us = now_us;
    }
    if (h->latched && now_us - h->released_us >= OVERLAY_HOLD_PICK(5, UINT64_MAX, OVERLAY_HOLD_MAX_US)) h->latched = 0;
    h->latched &= OVERLAY_HOLD_PICK(3, h->latched, *buttons);
    *buttons = OVERLAY_HOLD_PICK(4, h->latched ? 0u : *buttons, *buttons & ~h->latched);
    return change;
}

static inline uint8_t overlay_hold_trigger(const OverlayHold *h, uint32_t bit, uint8_t value) {
    return (h->latched & bit) ? OVERLAY_HOLD_PICK(8, value, (uint8_t)0) : value;
}

static inline uint32_t overlay_hold_mouse(uint32_t held, int blocked, int down, uint32_t bit) {
    if (!down) return OVERLAY_HOLD_PICK(7, blocked ? held : held & ~bit, held & ~bit);
    return blocked ? held : held | bit;
}
