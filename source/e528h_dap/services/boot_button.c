/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include "services/boot_button.h"

#include <stddef.h>

void e528h_boot_btn_init(e528h_boot_btn_t *btn, bool initial_pressed, uint64_t now_us)
{
    if (btn == NULL) {
        return;
    }
    btn->armed = !initial_pressed;
    btn->debounced_pressed = initial_pressed;
    btn->raw_last = initial_pressed;
    btn->long_fired = false;
    btn->pending_clicks = 0U;
    btn->raw_since_us = now_us;
    btn->pressed_since_us = initial_pressed ? now_us : 0ULL;
    btn->last_release_us = 0ULL;
}

e528h_boot_btn_event_t e528h_boot_btn_poll(e528h_boot_btn_t *btn, bool raw_pressed, uint64_t now_us)
{
    if (btn == NULL) {
        return E528H_BOOT_BTN_EVT_NONE;
    }
    if (raw_pressed != btn->raw_last) {
        btn->raw_last = raw_pressed;
        btn->raw_since_us = now_us;
    }
    if (btn->raw_last != btn->debounced_pressed && now_us >= btn->raw_since_us &&
        (now_us - btn->raw_since_us) >= E528H_BOOT_BTN_DEBOUNCE_US) {
        bool was_armed = btn->armed;
        bool was_long = btn->long_fired;
        btn->debounced_pressed = btn->raw_last;
        btn->long_fired = false;
        if (!btn->debounced_pressed) {
            uint64_t held_us = (now_us >= btn->pressed_since_us) ? (now_us - btn->pressed_since_us) : 0ULL;
            btn->armed = true;
            btn->pressed_since_us = 0ULL;
            if (was_armed && !was_long && held_us <= E528H_BOOT_BTN_SHORT_MAX_US) {
                if (btn->pending_clicks == 1U && now_us >= btn->last_release_us &&
                    (now_us - btn->last_release_us) <= (E528H_BOOT_BTN_DOUBLE_GAP_US + E528H_BOOT_BTN_SHORT_MAX_US)) {
                    btn->pending_clicks = 0U;
                    btn->last_release_us = 0ULL;
                    return E528H_BOOT_BTN_EVT_DOUBLE_CLICK;
                }
                btn->pending_clicks = 1U;
                btn->last_release_us = now_us;
                return E528H_BOOT_BTN_EVT_NONE;
            }
            btn->pending_clicks = 0U;
            btn->last_release_us = 0ULL;
        } else {
            btn->pressed_since_us = now_us;
        }
    }
    if (btn->armed && btn->debounced_pressed && !btn->long_fired && now_us >= btn->pressed_since_us &&
        (now_us - btn->pressed_since_us) >= E528H_BOOT_BTN_LONG_PRESS_US) {
        btn->long_fired = true;
        btn->pending_clicks = 0U;
        btn->last_release_us = 0ULL;
        return E528H_BOOT_BTN_EVT_LONG_PRESS;
    }
    if (!btn->debounced_pressed && btn->pending_clicks == 1U && now_us >= btn->last_release_us &&
        (now_us - btn->last_release_us) >= E528H_BOOT_BTN_DOUBLE_GAP_US) {
        btn->pending_clicks = 0U;
        btn->last_release_us = 0ULL;
        return E528H_BOOT_BTN_EVT_SHORT_CLICK;
    }
    return E528H_BOOT_BTN_EVT_NONE;
}
