/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include <stdio.h>
#include <string.h>
#include "services/led_state.h"
#include "test_assert.h"

static e528h_led_inputs_t make_sle_ready_inputs(uint64_t now_us)
{
    e528h_led_inputs_t in;
    (void)memset(&in, 0, sizeof(in));
    in.now_us = now_us;
    in.boot_until_us = 300000ULL;
    in.board_mode = E528H_MODE_SLE;
    in.port_owner = E528H_DAP_NONE;
    in.stream_sink = E528H_DAP_NONE;
    in.sle_link_ready = true;
    return in;
}

static void test_four_mode_indications(void)
{
    e528h_led_inputs_t in;
    (void)memset(&in, 0, sizeof(in));
    in.now_us = 500000ULL;
    in.boot_until_us = 300000ULL;
    in.port_owner = E528H_DAP_NONE;
    in.stream_sink = E528H_DAP_NONE;

    /* 1. Boot alive pulse during first 300 ms. */
    in.now_us = 100000ULL;
    e528h_led_target_t t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_BOOT && t.pattern == E528H_LED_PAT_BOOT);
    in.now_us = 500000ULL;

    /* 2. IDLE mode -> steady green. */
    in.board_mode = E528H_MODE_IDLE;
    t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_READY && t.pattern == E528H_LED_PAT_SOLID);

    /* 3. WIRED mode -> steady cyan. */
    in.board_mode = E528H_MODE_WIRED;
    t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_SWD_UART && t.pattern == E528H_LED_PAT_SOLID);

    /* 4. SLE mode: searching -> blue breath, connecting -> double pulse, ready -> solid blue. */
    in.board_mode = E528H_MODE_SLE;
    t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_SLE_SCAN && t.pattern == E528H_LED_PAT_WAIT_SCAN);

    in.sle_connecting = true;
    t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_SLE_CONN && t.pattern == E528H_LED_PAT_DOUBLE);

    in.sle_connecting = false;
    in.sle_connected = true;
    t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_SLE_CONN && t.pattern == E528H_LED_PAT_DOUBLE);

    in.sle_link_ready = true;
    t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_SWD_SLE && t.pattern == E528H_LED_PAT_SOLID);

    /* 5. WIFI mode: unconfigured -> slow amber breath, joining -> amber breath, ready -> solid amber. */
    in.board_mode = E528H_MODE_WIFI;
    in.sle_link_ready = false;
    in.sle_connected = false;
    t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_WIFI_CONN && t.pattern == E528H_LED_PAT_WAIT_ADV);

    in.wifi_connecting = true;
    t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_WIFI_CONN && t.pattern == E528H_LED_PAT_WAIT_SCAN);

    in.wifi_connecting = false;
    in.wifi_ready = true;
    t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_SWD_WIFI && t.pattern == E528H_LED_PAT_SOLID);
}

static void test_active_swd_mode_colors_and_priority(void)
{
    e528h_led_inputs_t in = make_sle_ready_inputs(1000000ULL);

    /* Wi-Fi SWD active -> solid amber. */
    in.activity_until_us[E528H_STREAM_SINK_WIFI] = 2000000ULL;
    e528h_led_target_t t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_SWD_WIFI && t.pattern == E528H_LED_PAT_SOLID);

    /* SLE SWD active preempts Wi-Fi -> solid blue. */
    in.activity_until_us[E528H_STREAM_SINK_SLE] = 2000000ULL;
    t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_SWD_SLE && t.pattern == E528H_LED_PAT_SOLID);

    /* Wired SWD active preempts SLE -> solid cyan. */
    in.activity_until_us[E528H_STREAM_SINK_UART] = 2000000ULL;
    t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_SWD_UART && t.pattern == E528H_LED_PAT_SOLID);

    /* Expired activity returns to current board mode (SLE ready). */
    in = make_sle_ready_inputs(2500000ULL);
    in.activity_until_us[E528H_STREAM_SINK_SLE] = 2000000ULL;
    t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_SWD_SLE && t.pattern == E528H_LED_PAT_SOLID);
}

static void test_error_and_identify_priorities(void)
{
    e528h_led_inputs_t in = make_sle_ready_inputs(1000000ULL);

    /* Wi-Fi alert overrides active SWD -> solid red. */
    in.wifi_alert = true;
    in.activity_until_us[E528H_STREAM_SINK_SLE] = 2000000ULL;
    e528h_led_target_t t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_ERROR && t.pattern == E528H_LED_PAT_SOLID);

    /* Transient SWD/UART error triggers solid red until expiry. */
    in.wifi_alert = false;
    in.error_until_us = 2500000ULL;
    t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_ERROR && t.pattern == E528H_LED_PAT_SOLID);

    /* Identify overrides error -> fast white pulse when idle, steady white while streaming. */
    in.identify_until_us = 4000000ULL;
    t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_IDENTIFY && t.pattern == E528H_LED_PAT_IDENTIFY);

    in.stream_sink = E528H_STREAM_SINK_UART;
    t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_IDENTIFY && t.pattern == E528H_LED_PAT_SOLID);

    in.stream_sink = E528H_DAP_NONE;
    in.sle_stream_rx_active = true;
    t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_IDENTIFY && t.pattern == E528H_LED_PAT_SOLID);
}

static void test_instant_solid_snap_zero_steady_writes(void)
{
    e528h_led_renderer_t r;
    e528h_led_renderer_init(&r);

    uint32_t color = 0U;
    uint32_t writes = 0U;

    e528h_led_target_t ready = { E528H_LED_COLOR_READY, E528H_LED_PAT_SOLID };
    for (uint32_t i = 0U; i < 100U; i++) {
        uint64_t now = 1000000ULL + (uint64_t)i * 16000ULL;
        if (e528h_led_render_step(&r, now, ready, &color)) {
            writes++;
            e528h_led_renderer_commit(&r, color);
        }
    }
    TEST_CHECK(writes == 1U && color == E528H_LED_COLOR_READY);

    writes = 0U;
    e528h_led_target_t scan = { E528H_LED_COLOR_SLE_SCAN, E528H_LED_PAT_WAIT_SCAN };
    for (uint32_t i = 0U; i < 60U; i++) {
        uint64_t now = 9000000ULL + (uint64_t)i * 20000ULL;
        if (e528h_led_render_step(&r, now, scan, &color)) {
            writes++;
            e528h_led_renderer_commit(&r, color);
        }
    }
    TEST_CHECK(writes > 5U);
}

static void test_dap_response_classification(void)
{
    const uint8_t xfer_ok[] = { 0x05U, 0x01U, 0x01U, 0x11U, 0x22U, 0x33U, 0x44U };
    const uint8_t xfer_fault[] = { 0x05U, 0x00U, 0x04U };
    const uint8_t xfer_noack[] = { 0x05U, 0x00U, 0x07U };
    const uint8_t blk_ok[] = { 0x06U, 0x04U, 0x00U, 0x01U };
    const uint8_t blk_noack[] = { 0x06U, 0x00U, 0x00U, 0x07U };
    TEST_CHECK(e528h_led_classify_dap_response(0x05U, xfer_ok, sizeof(xfer_ok)) == E528H_LED_DAP_OK);
    TEST_CHECK(e528h_led_classify_dap_response(0x05U, xfer_fault, sizeof(xfer_fault)) == E528H_LED_DAP_IGNORE);
    TEST_CHECK(e528h_led_classify_dap_response(0x05U, xfer_noack, sizeof(xfer_noack)) == E528H_LED_DAP_ERROR);
    TEST_CHECK(e528h_led_classify_dap_response(0x06U, blk_ok, sizeof(blk_ok)) == E528H_LED_DAP_OK);
    TEST_CHECK(e528h_led_classify_dap_response(0x06U, blk_noack, sizeof(blk_noack)) == E528H_LED_DAP_ERROR);
}

static void test_enhanced_rgb_profiles_and_helpers(void)
{
    /* Config validation & defaults. */
    e528h_led_config_t cfg;
    e528h_led_config_default(&cfg);
    TEST_CHECK(e528h_led_config_valid(&cfg));
    cfg.brightness_pct = 101U;
    TEST_CHECK(!e528h_led_config_valid(&cfg));
    cfg.brightness_pct = 50U;
    cfg.profile = 9U;
    TEST_CHECK(!e528h_led_config_valid(&cfg));

    /* Brightness scaling with dim-channel floor. */
    TEST_CHECK(e528h_led_scale_brightness(0x102030U, 100U) == 0x102030U);
    TEST_CHECK(e528h_led_scale_brightness(0x102030U, 0U) == 0x000000U);
    TEST_CHECK(e528h_led_scale_brightness(0x102030U, 50U) == 0x081018U);
    TEST_CHECK(e528h_led_scale_brightness(0x010002U, 10U) == 0x010001U);

    /* RSSI hysteresis buckets. */
    uint8_t b = e528h_led_rssi_bucket_update(0U, false, -58);
    TEST_CHECK(b == 0U);
    b = e528h_led_rssi_bucket_update(b, true, -61); /* inside 2 dB hysteresis */
    TEST_CHECK(b == 0U);
    b = e528h_led_rssi_bucket_update(b, true, -64);
    TEST_CHECK(b == 1U);
    b = e528h_led_rssi_bucket_update(b, true, -88);
    TEST_CHECK(b == 3U);

    /* Stealth turns off steady state, preserves error and identify. */
    e528h_led_inputs_t in = make_sle_ready_inputs(1000000ULL);
    in.profile = (uint8_t)E528H_LED_PROFILE_STEALTH;
    e528h_led_target_t t = e528h_led_eval(&in);
    TEST_CHECK(t.pattern == E528H_LED_PAT_OFF && t.base_color == E528H_LED_COLOR_OFF);
    in.error_until_us = 2000000ULL;
    t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_ERROR && t.pattern == E528H_LED_PAT_SOLID);
    in.identify_until_us = 2000000ULL;
    t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_IDENTIFY);

    /* Custom RGB RAINBOW animates when idle, downgrades to SOLID while streaming. */
    in = make_sle_ready_inputs(1000000ULL);
    in.profile = (uint8_t)E528H_LED_PROFILE_CUSTOM;
    in.custom_color = e528h_led_rgb_to_grb(0x10U, 0x20U, 0x30U);
    in.custom_effect = (uint8_t)E528H_LED_EFFECT_RAINBOW;
    t = e528h_led_eval(&in);
    TEST_CHECK(t.pattern == E528H_LED_PAT_RAINBOW);

    e528h_led_renderer_t r;
    e528h_led_renderer_init(&r);
    uint32_t c1 = 0U;
    uint32_t c2 = 0U;
    TEST_CHECK(e528h_led_render_step(&r, 1000000ULL, t, &c1));
    e528h_led_renderer_commit(&r, c1);
    TEST_CHECK(e528h_led_render_step(&r, 2500000ULL, t, &c2));
    TEST_CHECK(c1 != c2);

    in.stream_sink = E528H_STREAM_SINK_SLE;
    t = e528h_led_eval(&in);
    TEST_CHECK(t.pattern == E528H_LED_PAT_SOLID);

    /* RSSI profile & OTA progress sweep & success pulse. */
    in = make_sle_ready_inputs(1000000ULL);
    in.profile = (uint8_t)E528H_LED_PROFILE_RSSI;
    in.link_rssi_valid = true;
    in.rssi_bucket = 2U;
    t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_RSSI_FAIR && t.pattern == E528H_LED_PAT_SOLID);

    in.ota_active = true;
    in.ota_progress_pct = 0U;
    t = e528h_led_eval(&in);
    uint32_t p0 = t.base_color;
    TEST_CHECK(t.pattern == E528H_LED_PAT_OTA_PULSE);
    in.ota_progress_pct = 100U;
    t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color != p0 && t.pattern == E528H_LED_PAT_OTA_PULSE);

    in.success_until_us = 2000000ULL;
    t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_SUCCESS && t.pattern == E528H_LED_PAT_SUCCESS);

    /* RSSI peek overrides stealth and steady mode temporarily. */
    in = make_sle_ready_inputs(1000000ULL);
    in.profile = (uint8_t)E528H_LED_PROFILE_STEALTH;
    in.link_rssi_valid = true;
    in.rssi_bucket = 0U;
    in.rssi_peek_until_us = 3000000ULL;
    t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_RSSI_EXCELLENT && t.pattern == E528H_LED_PAT_SOLID);
}

int main(void)
{
    test_four_mode_indications();
    test_active_swd_mode_colors_and_priority();
    test_error_and_identify_priorities();
    test_instant_solid_snap_zero_steady_writes();
    test_dap_response_classification();
    test_enhanced_rgb_profiles_and_helpers();
    (void)printf("test_led_state: PASS\n");
    return 0;
}
