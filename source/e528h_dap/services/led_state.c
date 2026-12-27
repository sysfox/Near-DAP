/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include "services/led_state.h"
#include <stddef.h>

#define LED_WAIT_ADV_HALF_PERIOD_US  1800000U
#define LED_WAIT_SCAN_HALF_PERIOD_US 750000U
#define LED_IDENTIFY_HALF_PERIOD_US  90000U
#define LED_RAINBOW_PERIOD_US        6000000U
#define LED_OTA_PULSE_HALF_PERIOD_US 500000U
#define LED_SUCCESS_PERIOD_US        300000U
#define LED_SUCCESS_PULSES           3U
#define LED_FP_SHIFT                 4U
#define LED_FP_SCALE                 (1U << LED_FP_SHIFT)
#define LED_SLEW_SMOOTH              10U
#define LED_SLEW_SLOW                24U
#define LED_SLEW_FAST                48U
#define LED_CURVE_SEGMENTS           32U
#define LED_RSSI_HYST_DB             2
#define LED_DEFAULT_CUSTOM_R         0x00U
#define LED_DEFAULT_CUSTOM_G         0x18U
#define LED_DEFAULT_CUSTOM_B         0x10U

/* CMSIS-DAP command/status constants kept self-contained so host unit tests do not require DAP.h. */
#define LED_DAP_CMD_TRANSFER       0x05U
#define LED_DAP_CMD_TRANSFER_BLOCK 0x06U
#define LED_DAP_ACK_MASK           0x07U
#define LED_DAP_TRANSFER_OK        0x01U
#define LED_DAP_TRANSFER_WAIT      0x02U
#define LED_DAP_TRANSFER_FAULT     0x04U
#define LED_DAP_TRANSFER_ERROR     0x08U

/* Gamma-shaped raised-cosine breathing curve: round(255 * ((1 - cos(pi * i / 32)) / 2)^1.6). */
static const uint8_t g_breath_lut[LED_CURVE_SEGMENTS + 1U] = {
    0U,   0U,   0U,   1U,   1U,   3U,   5U,   8U,   12U,  17U,  23U,  30U,  39U,  49U,  59U,  71U,  84U,
    98U,  112U, 126U, 141U, 156U, 171U, 185U, 198U, 210U, 221U, 231U, 240U, 246U, 251U, 254U, 255U,
};

static const uint32_t g_swd_mode_colors[E528H_STREAM_SINK_WIFI + 1] = {
    [E528H_STREAM_SINK_UART] = E528H_LED_COLOR_SWD_UART,
    [E528H_STREAM_SINK_SLE] = E528H_LED_COLOR_SWD_SLE,
    [E528H_STREAM_SINK_WIFI] = E528H_LED_COLOR_SWD_WIFI,
};

static const uint32_t g_rssi_bucket_colors[4] = {
    E528H_LED_COLOR_RSSI_EXCELLENT,
    E528H_LED_COLOR_RSSI_GOOD,
    E528H_LED_COLOR_RSSI_FAIR,
    E528H_LED_COLOR_RSSI_WEAK,
};

void e528h_led_config_default(e528h_led_config_t *cfg)
{
    if (cfg == NULL) {
        return;
    }
    cfg->magic = E528H_LED_CFG_MAGIC;
    cfg->version = E528H_LED_CFG_VERSION;
    cfg->profile = (uint8_t)E528H_LED_PROFILE_AUTO;
    cfg->brightness_pct = 100U;
    cfg->custom_effect = (uint8_t)E528H_LED_EFFECT_SOLID;
    cfg->custom_r = LED_DEFAULT_CUSTOM_R;
    cfg->custom_g = LED_DEFAULT_CUSTOM_G;
    cfg->custom_b = LED_DEFAULT_CUSTOM_B;
    for (size_t i = 0U; i < sizeof(cfg->pad); i++) {
        cfg->pad[i] = 0U;
    }
}

bool e528h_led_config_valid(const e528h_led_config_t *cfg)
{
    if (cfg == NULL) {
        return false;
    }
    return cfg->magic == E528H_LED_CFG_MAGIC &&
           cfg->version == E528H_LED_CFG_VERSION &&
           cfg->profile <= (uint8_t)E528H_LED_PROFILE_CUSTOM &&
           cfg->brightness_pct <= 100U &&
           cfg->custom_effect <= (uint8_t)E528H_LED_EFFECT_RAINBOW;
}

uint32_t e528h_led_rgb_to_grb(uint8_t r, uint8_t g, uint8_t b)
{
    return ((uint32_t)g << 16U) | ((uint32_t)r << 8U) | (uint32_t)b;
}

static uint8_t scale_channel_pct(uint8_t c, uint8_t pct)
{
    if (c == 0U || pct == 0U) {
        return 0U;
    }
    if (pct >= 100U) {
        return c;
    }
    uint32_t v = ((uint32_t)c * (uint32_t)pct + 50U) / 100U;
    return v == 0U ? 1U : (uint8_t)v;
}

uint32_t e528h_led_scale_brightness(uint32_t grb, uint8_t brightness_pct)
{
    if (brightness_pct >= 100U) {
        return grb & 0xFFFFFFU;
    }
    if (brightness_pct == 0U) {
        return 0U;
    }
    uint8_t g = scale_channel_pct((uint8_t)((grb >> 16U) & 0xFFU), brightness_pct);
    uint8_t r = scale_channel_pct((uint8_t)((grb >> 8U) & 0xFFU), brightness_pct);
    uint8_t b = scale_channel_pct((uint8_t)(grb & 0xFFU), brightness_pct);
    return ((uint32_t)g << 16U) | ((uint32_t)r << 8U) | (uint32_t)b;
}

uint8_t e528h_led_rssi_bucket_update(uint8_t prev_bucket, bool prev_valid, int8_t rssi_dbm)
{
    if (rssi_dbm >= -60) {
        return 0U;
    }
    if (prev_valid && prev_bucket == 0U && rssi_dbm >= (-60 - LED_RSSI_HYST_DB)) {
        return 0U;
    }
    if (rssi_dbm >= -74) {
        return 1U;
    }
    if (prev_valid && prev_bucket == 1U && rssi_dbm >= (-74 - LED_RSSI_HYST_DB)) {
        return 1U;
    }
    if (prev_valid && prev_bucket == 2U && rssi_dbm > (-74 + LED_RSSI_HYST_DB)) {
        return 1U;
    }
    if (rssi_dbm >= -84) {
        return 2U;
    }
    if (prev_valid && prev_bucket == 2U && rssi_dbm >= (-84 - LED_RSSI_HYST_DB)) {
        return 2U;
    }
    if (prev_valid && prev_bucket == 3U && rssi_dbm > (-84 + LED_RSSI_HYST_DB)) {
        return 2U;
    }
    return 3U;
}

uint32_t e528h_led_rssi_bucket_color(uint8_t bucket)
{
    return g_rssi_bucket_colors[bucket <= 3U ? bucket : 3U];
}

static uint8_t lerp_u8(uint8_t a, uint8_t b, uint32_t t, uint32_t span)
{
    if (span == 0U) {
        return b;
    }
    int32_t delta = (int32_t)b - (int32_t)a;
    return (uint8_t)((int32_t)a + (delta * (int32_t)t) / (int32_t)span);
}

uint32_t e528h_led_progress_color(uint8_t progress_pct)
{
    uint32_t p = progress_pct > 100U ? 100U : progress_pct;
    /* Smooth progress sweep: Blue -> Cyan -> Violet -> Emerald. */
    uint8_t r;
    uint8_t g;
    uint8_t b;
    if (p <= 33U) {
        r = lerp_u8(0x00U, 0x00U, p, 33U);
        g = lerp_u8(0x02U, 0x16U, p, 33U);
        b = lerp_u8(0x20U, 0x1CU, p, 33U);
    } else if (p <= 66U) {
        uint32_t t = p - 33U;
        r = lerp_u8(0x00U, 0x14U, t, 33U);
        g = lerp_u8(0x16U, 0x04U, t, 33U);
        b = lerp_u8(0x1CU, 0x20U, t, 33U);
    } else {
        uint32_t t = p - 66U;
        r = lerp_u8(0x14U, 0x00U, t, 34U);
        g = lerp_u8(0x04U, 0x22U, t, 34U);
        b = lerp_u8(0x20U, 0x08U, t, 34U);
    }
    return e528h_led_rgb_to_grb(r, g, b);
}

uint32_t e528h_led_hsv_wheel_grb(uint16_t hue_deg, uint8_t max_level)
{
    if (max_level == 0U) {
        return 0U;
    }
    uint32_t h = (uint32_t)(hue_deg % 360U);
    uint32_t sector = h / 60U;
    uint32_t rem = h % 60U;
    uint8_t up = (uint8_t)(((uint32_t)max_level * rem + 30U) / 60U);
    uint8_t down = (uint8_t)(max_level - up);
    uint8_t r = 0U;
    uint8_t g = 0U;
    uint8_t b = 0U;
    switch (sector) {
        case 0U: r = max_level; g = up;        b = 0U;        break;
        case 1U: r = down;      g = max_level; b = 0U;        break;
        case 2U: r = 0U;        g = max_level; b = up;        break;
        case 3U: r = 0U;        g = down;      b = max_level; break;
        case 4U: r = up;        g = 0U;        b = max_level; break;
        default: r = max_level; g = 0U;        b = down;      break;
    }
    return e528h_led_rgb_to_grb(r, g, b);
}

static uint32_t apply_optional_brightness(uint32_t grb, const e528h_led_inputs_t *in)
{
    if (in->brightness_custom) {
        return e528h_led_scale_brightness(grb, in->brightness_pct);
    }
    return grb;
}

static uint8_t max_grb_channel(uint32_t grb)
{
    uint8_t g = (uint8_t)((grb >> 16U) & 0xFFU);
    uint8_t r = (uint8_t)((grb >> 8U) & 0xFFU);
    uint8_t b = (uint8_t)(grb & 0xFFU);
    uint8_t m = g > r ? g : r;
    return b > m ? b : m;
}

static uint32_t breath_curve(uint64_t elapsed_us, uint32_t half_period_us)
{
    uint32_t period_us = half_period_us * 2U;
    uint32_t pos = (uint32_t)(elapsed_us % period_us);
    uint32_t ramp = pos < half_period_us ? pos : period_us - pos;
    uint32_t scaled = (uint32_t)(((uint64_t)ramp * (LED_CURVE_SEGMENTS << 8U)) / half_period_us);
    uint32_t idx = scaled >> 8U;
    uint32_t frac = scaled & 0xFFU;
    if (idx >= LED_CURVE_SEGMENTS) {
        return g_breath_lut[LED_CURVE_SEGMENTS];
    }
    uint32_t y0 = g_breath_lut[idx];
    uint32_t y1 = g_breath_lut[idx + 1U];
    return y0 + (((y1 - y0) * frac + 128U) >> 8U);
}

static uint32_t slew_channel(uint32_t current, uint32_t target, uint32_t step)
{
    if (current < target) {
        uint32_t next = current + step;
        return next > target ? target : next;
    }
    if (current > target) {
        return current > target + step ? current - step : target;
    }
    return current;
}

static uint32_t double_pulse_scale(uint64_t elapsed_us)
{
    uint32_t pos = (uint32_t)(elapsed_us % 1200000ULL);
    if (pos < 160000U) {
        return breath_curve(pos, 80000U);
    }
    if (pos >= 240000U && pos < 400000U) {
        return breath_curve(pos - 240000U, 80000U);
    }
    return 0U;
}

static e528h_stream_sink_t pick_active_swd_sink(const e528h_led_inputs_t *in)
{
    static const e528h_stream_sink_t k_order[3] = {
        E528H_STREAM_SINK_UART,
        E528H_STREAM_SINK_SLE,
        E528H_STREAM_SINK_WIFI,
    };
    for (uint32_t i = 0U; i < 3U; i++) {
        e528h_stream_sink_t s = k_order[i];
        bool active = (in->stream_sink == s) ||
                      (in->activity_until_us[s] != 0ULL && in->now_us < in->activity_until_us[s]);
        if (active) {
            return s;
        }
    }
    return E528H_DAP_NONE;
}

void e528h_led_renderer_init(e528h_led_renderer_t *renderer)
{
    if (renderer == NULL) {
        return;
    }
    renderer->shown = UINT32_MAX;
    renderer->cur_g = 0U;
    renderer->cur_r = 0U;
    renderer->cur_b = 0U;
    renderer->phase_start_us = 0ULL;
    renderer->last_base = UINT32_MAX;
    renderer->last_pattern = E528H_LED_PAT_OFF;
}

e528h_led_target_t e528h_led_eval(const e528h_led_inputs_t *in)
{
    e528h_led_target_t out = {
        .base_color = E528H_LED_COLOR_OFF,
        .pattern = E528H_LED_PAT_OFF,
    };
    if (in == NULL) {
        return out;
    }

    bool streaming = e528h_dap_sink_is_valid(in->stream_sink) || in->sle_stream_rx_active;

    /* 1. Identify locate or BOOT button confirmation: fast white pulse (solid while streaming). */
    if (in->identify_until_us != 0ULL && in->now_us < in->identify_until_us) {
        out.base_color = E528H_LED_COLOR_IDENTIFY;
        out.pattern = streaming ? E528H_LED_PAT_SOLID : E528H_LED_PAT_IDENTIFY;
        return out;
    }

    /* 2. Startup alive pulse during first 300 ms unless an alert is already active. */
    if (in->now_us < in->boot_until_us && !in->wifi_alert) {
        out.base_color = E528H_LED_COLOR_BOOT;
        out.pattern = E528H_LED_PAT_BOOT;
        return out;
    }

    /* 3. Success celebration (e.g. OTA verified / action ok): brisk emerald pulses. */
    if (in->success_until_us != 0ULL && in->now_us < in->success_until_us) {
        out.base_color = E528H_LED_COLOR_SUCCESS;
        out.pattern = streaming ? E528H_LED_PAT_SOLID : E528H_LED_PAT_SUCCESS;
        return out;
    }

    /* 4. OTA / host flashing progress bar: smooth Blue -> Cyan -> Violet -> Emerald sweep. */
    if (in->ota_active) {
        out.base_color = e528h_led_progress_color(in->ota_progress_pct);
        out.pattern = streaming ? E528H_LED_PAT_SOLID : E528H_LED_PAT_OTA_PULSE;
        return out;
    }

    /* 5. Error / alert: steady red (never suppressed by Stealth mode). */
    if (in->wifi_alert || (in->error_until_us != 0ULL && in->now_us < in->error_until_us)) {
        out.base_color = E528H_LED_COLOR_ERROR;
        out.pattern = E528H_LED_PAT_SOLID;
        return out;
    }

    /* 6. Temporary RSSI peek (triggered by single-click BOOT or AT+E5LED=PEEK). */
    if (in->rssi_peek_until_us != 0ULL && in->now_us < in->rssi_peek_until_us && in->link_rssi_valid) {
        out.base_color = e528h_led_rssi_bucket_color(in->rssi_bucket);
        out.pattern = E528H_LED_PAT_SOLID;
        return out;
    }

    /* 7. Stealth mode or explicit 0% brightness: completely off during normal operation. */
    if (in->profile == (uint8_t)E528H_LED_PROFILE_STEALTH ||
        (in->brightness_custom && in->brightness_pct == 0U)) {
        out.base_color = E528H_LED_COLOR_OFF;
        out.pattern = E528H_LED_PAT_OFF;
        return out;
    }

    /* 8. Active SWD access or autonomous streaming: steady transport hue. */
    e528h_stream_sink_t active_sink = pick_active_swd_sink(in);
    if (e528h_dap_sink_is_valid(active_sink)) {
        out.base_color = apply_optional_brightness(g_swd_mode_colors[active_sink], in);
        out.pattern = E528H_LED_PAT_SOLID;
        return out;
    }

    /* 9. Custom user RGB profile (auto-downgrades animations to solid while streaming). */
    if (in->profile == (uint8_t)E528H_LED_PROFILE_CUSTOM) {
        uint32_t scaled = apply_optional_brightness(in->custom_color & 0xFFFFFFU, in);
        if (scaled == 0U) {
            out.base_color = E528H_LED_COLOR_OFF;
            out.pattern = E528H_LED_PAT_OFF;
            return out;
        }
        out.base_color = scaled;
        if (in->custom_effect == (uint8_t)E528H_LED_EFFECT_RAINBOW) {
            out.pattern = streaming ? E528H_LED_PAT_SOLID : E528H_LED_PAT_RAINBOW;
        } else if (in->custom_effect == (uint8_t)E528H_LED_EFFECT_BREATH) {
            out.pattern = streaming ? E528H_LED_PAT_SOLID : E528H_LED_PAT_WAIT_SCAN;
        } else {
            out.pattern = E528H_LED_PAT_SOLID;
        }
        return out;
    }

    /* 10. Live RSSI quality mode when wireless link is ready. */
    if (in->profile == (uint8_t)E528H_LED_PROFILE_RSSI && in->link_rssi_valid &&
        ((in->board_mode == E528H_MODE_SLE && in->sle_link_ready) ||
         (in->board_mode == E528H_MODE_WIFI && in->wifi_ready))) {
        out.base_color = apply_optional_brightness(e528h_led_rssi_bucket_color(in->rssi_bucket), in);
        out.pattern = E528H_LED_PAT_SOLID;
        return out;
    }

    /* 11. Authoritative 4-mode steady / transitional indication. */
    switch (in->board_mode) {
        case E528H_MODE_WIRED:
            out.base_color = apply_optional_brightness(E528H_LED_COLOR_SWD_UART, in);
            out.pattern = E528H_LED_PAT_SOLID;
            return out;
        case E528H_MODE_SLE:
            if (in->sle_link_ready) {
                out.base_color = apply_optional_brightness(E528H_LED_COLOR_SWD_SLE, in);
                out.pattern = E528H_LED_PAT_SOLID;
            } else if (in->sle_connecting || in->sle_connected) {
                out.base_color = apply_optional_brightness(E528H_LED_COLOR_SLE_CONN, in);
                out.pattern = E528H_LED_PAT_DOUBLE;
            } else {
                out.base_color = apply_optional_brightness(E528H_LED_COLOR_SLE_SCAN, in);
                out.pattern = E528H_LED_PAT_WAIT_SCAN;
            }
            return out;
        case E528H_MODE_WIFI:
            if (in->wifi_ready) {
                out.base_color = apply_optional_brightness(E528H_LED_COLOR_SWD_WIFI, in);
                out.pattern = E528H_LED_PAT_SOLID;
            } else if (in->wifi_connecting) {
                out.base_color = apply_optional_brightness(E528H_LED_COLOR_WIFI_CONN, in);
                out.pattern = E528H_LED_PAT_WAIT_SCAN;
            } else {
                out.base_color = apply_optional_brightness(E528H_LED_COLOR_WIFI_CONN, in);
                out.pattern = E528H_LED_PAT_WAIT_ADV;
            }
            return out;
        case E528H_MODE_IDLE:
        default:
            out.base_color = apply_optional_brightness(E528H_LED_COLOR_READY, in);
            out.pattern = E528H_LED_PAT_SOLID;
            return out;
    }
}

bool e528h_led_render_step(e528h_led_renderer_t *renderer, uint64_t now_us, e528h_led_target_t target,
                           uint32_t *color_out)
{
    if (renderer == NULL || color_out == NULL) {
        return false;
    }

    if (target.base_color != renderer->last_base || target.pattern != renderer->last_pattern) {
        /* For OTA progress hue updates, preserve pulse phase so pulsing does not stutter. */
        bool keep_phase = (target.pattern == E528H_LED_PAT_OTA_PULSE &&
                           renderer->last_pattern == E528H_LED_PAT_OTA_PULSE);
        if (!keep_phase) {
            renderer->phase_start_us = now_us;
        }
        renderer->last_base = target.base_color;
        renderer->last_pattern = target.pattern;
    }

    if (target.pattern == E528H_LED_PAT_OFF || target.base_color == E528H_LED_COLOR_OFF) {
        renderer->cur_g = 0U;
        renderer->cur_r = 0U;
        renderer->cur_b = 0U;
        *color_out = E528H_LED_COLOR_OFF;
        return *color_out != renderer->shown;
    }

    if (target.pattern == E528H_LED_PAT_SOLID) {
        renderer->cur_g = ((target.base_color >> 16U) & 0xFFU) << LED_FP_SHIFT;
        renderer->cur_r = ((target.base_color >> 8U) & 0xFFU) << LED_FP_SHIFT;
        renderer->cur_b = (target.base_color & 0xFFU) << LED_FP_SHIFT;
        *color_out = target.base_color;
        return *color_out != renderer->shown;
    }

    uint64_t elapsed = (now_us >= renderer->phase_start_us) ? (now_us - renderer->phase_start_us) : 0ULL;
    if (target.pattern == E528H_LED_PAT_RAINBOW) {
        uint8_t level = max_grb_channel(target.base_color);
        if (level == 0U) {
            level = 0x18U;
        }
        uint16_t hue = (uint16_t)(((elapsed % LED_RAINBOW_PERIOD_US) * 360ULL) / LED_RAINBOW_PERIOD_US);
        uint32_t grb = e528h_led_hsv_wheel_grb(hue, level);
        renderer->cur_g = ((grb >> 16U) & 0xFFU) << LED_FP_SHIFT;
        renderer->cur_r = ((grb >> 8U) & 0xFFU) << LED_FP_SHIFT;
        renderer->cur_b = (grb & 0xFFU) << LED_FP_SHIFT;
        *color_out = grb;
        return *color_out != renderer->shown;
    }

    uint32_t scale = 255U;
    uint32_t slew = LED_SLEW_SMOOTH;
    if (target.pattern == E528H_LED_PAT_IDENTIFY) {
        scale = breath_curve(elapsed, LED_IDENTIFY_HALF_PERIOD_US);
        slew = LED_SLEW_FAST;
    } else if (target.pattern == E528H_LED_PAT_OTA_PULSE) {
        uint32_t wave = breath_curve(elapsed, LED_OTA_PULSE_HALF_PERIOD_US);
        scale = 115U + ((wave * 140U + 127U) / 255U);
        slew = LED_SLEW_SLOW;
    } else if (target.pattern == E528H_LED_PAT_SUCCESS) {
        if (elapsed < (uint64_t)LED_SUCCESS_PULSES * LED_SUCCESS_PERIOD_US) {
            scale = breath_curve(elapsed % LED_SUCCESS_PERIOD_US, LED_SUCCESS_PERIOD_US / 2U);
        } else {
            scale = 255U;
        }
        slew = LED_SLEW_FAST;
    } else if (target.pattern == E528H_LED_PAT_BOOT) {
        scale = 255U;
        slew = LED_SLEW_SLOW;
    } else if (target.pattern == E528H_LED_PAT_DOUBLE) {
        scale = double_pulse_scale(elapsed);
        slew = LED_SLEW_FAST;
    } else if (target.pattern == E528H_LED_PAT_WAIT_SCAN) {
        scale = breath_curve(elapsed, LED_WAIT_SCAN_HALF_PERIOD_US);
        slew = LED_SLEW_SLOW;
    } else {
        scale = breath_curve(elapsed, LED_WAIT_ADV_HALF_PERIOD_US);
        slew = LED_SLEW_SMOOTH;
    }

    uint32_t tgt_g = ((((target.base_color >> 16U) & 0xFFU) << LED_FP_SHIFT) * scale + 127U) / 255U;
    uint32_t tgt_r = ((((target.base_color >> 8U) & 0xFFU) << LED_FP_SHIFT) * scale + 127U) / 255U;
    uint32_t tgt_b = (((target.base_color & 0xFFU) << LED_FP_SHIFT) * scale + 127U) / 255U;

    renderer->cur_g = slew_channel(renderer->cur_g, tgt_g, slew);
    renderer->cur_r = slew_channel(renderer->cur_r, tgt_r, slew);
    renderer->cur_b = slew_channel(renderer->cur_b, tgt_b, slew);

    uint32_t out_g = (renderer->cur_g + (LED_FP_SCALE >> 1U)) >> LED_FP_SHIFT;
    uint32_t out_r = (renderer->cur_r + (LED_FP_SCALE >> 1U)) >> LED_FP_SHIFT;
    uint32_t out_b = (renderer->cur_b + (LED_FP_SCALE >> 1U)) >> LED_FP_SHIFT;
    *color_out = (out_g << 16U) | (out_r << 8U) | out_b;
    return *color_out != renderer->shown;
}

void e528h_led_renderer_commit(e528h_led_renderer_t *renderer, uint32_t color)
{
    if (renderer != NULL) {
        renderer->shown = color;
    }
}

e528h_led_dap_result_t e528h_led_classify_dap_response(uint8_t command, const uint8_t *response,
                                                       uint16_t response_size)
{
    if (response == NULL) {
        return E528H_LED_DAP_IGNORE;
    }
    uint8_t status = 0U;
    if (command == LED_DAP_CMD_TRANSFER) {
        if (response_size < 3U || response[0] != LED_DAP_CMD_TRANSFER) {
            return E528H_LED_DAP_IGNORE;
        }
        status = response[2];
    } else if (command == LED_DAP_CMD_TRANSFER_BLOCK) {
        if (response_size < 4U || response[0] != LED_DAP_CMD_TRANSFER_BLOCK) {
            return E528H_LED_DAP_IGNORE;
        }
        status = response[3];
    } else {
        return E528H_LED_DAP_IGNORE;
    }

    if (status == 0U) {
        return E528H_LED_DAP_IGNORE;
    }
    if ((status & LED_DAP_TRANSFER_ERROR) != 0U) {
        return E528H_LED_DAP_ERROR;
    }
    uint8_t ack = status & LED_DAP_ACK_MASK;
    if (ack == LED_DAP_TRANSFER_OK) {
        return E528H_LED_DAP_OK;
    }
    if (ack == LED_DAP_TRANSFER_FAULT) {
        return E528H_LED_DAP_IGNORE;
    }
    if (ack == LED_DAP_TRANSFER_WAIT || ack != 0U) {
        return E528H_LED_DAP_ERROR;
    }
    return E528H_LED_DAP_IGNORE;
}
