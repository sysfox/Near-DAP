/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#ifndef E528H_SERVICES_LED_STATE_H
#define E528H_SERVICES_LED_STATE_H

#include <stdbool.h>
#include <stdint.h>
#include "core/session.h"
#include "transport/sle_state.h"

/* WS2812 pixel encoding is 24-bit GRB (bits 23..16 = G, 15..8 = R, 7..0 = B). */
#define E528H_LED_COLOR_OFF            0x000000U
#define E528H_LED_COLOR_READY          0x060000U /* Soft green: IDLE mode. */
#define E528H_LED_COLOR_ERROR          0x001600U /* Red: Wi-Fi, SWD, or UART error. */
#define E528H_LED_COLOR_SWD_UART       0x0A000CU /* Bright cyan: WIRED mode / wired SWD active. */
#define E528H_LED_COLOR_SWD_SLE        0x000010U /* Bright blue: SLE ready / SLE SWD active. */
#define E528H_LED_COLOR_SWD_WIFI       0x050E00U /* Warm amber: Wi-Fi ready / Wi-Fi SWD active. */
#define E528H_LED_COLOR_SLE_ADV        0x000006U /* Dim blue: SLE advertising / idle wait. */
#define E528H_LED_COLOR_SLE_SCAN       0x00000AU /* Medium blue: SLE searching. */
#define E528H_LED_COLOR_SLE_CONN       0x000010U /* Blue: SLE connecting / handshake. */
#define E528H_LED_COLOR_WIFI_CONN      0x040B00U /* Amber: Wi-Fi joining / DHCP / unconfigured wait. */
#define E528H_LED_COLOR_BOOT           0x0E0E0EU /* Soft white: 300 ms boot alive pulse. */
#define E528H_LED_COLOR_IDENTIFY       0x282828U /* Bright white: board identify / BOOT button confirm. */

/* RSSI quality palette (gentle workbench intensity, 24-bit GRB). */
#define E528H_LED_COLOR_RSSI_EXCELLENT 0x160004U /* >= -60 dBm: emerald green. */
#define E528H_LED_COLOR_RSSI_GOOD      0x0E0012U /* -61..-74 dBm: sky cyan. */
#define E528H_LED_COLOR_RSSI_FAIR      0x081400U /* -75..-84 dBm: warm amber. */
#define E528H_LED_COLOR_RSSI_WEAK      0x00160AU /* <= -85 dBm: magenta-red. */
#define E528H_LED_COLOR_SUCCESS        0x200006U /* Bright emerald: OTA / action confirmation. */

#define E528H_LED_CFG_MAGIC            0x4E444C44U /* "NDLD" */
#define E528H_LED_CFG_VERSION          1U

typedef enum {
    E528H_LED_PROFILE_AUTO = 0,
    E528H_LED_PROFILE_RSSI = 1,
    E528H_LED_PROFILE_STEALTH = 2,
    E528H_LED_PROFILE_CUSTOM = 3,
} e528h_led_profile_t;

typedef enum {
    E528H_LED_EFFECT_SOLID = 0,
    E528H_LED_EFFECT_BREATH = 1,
    E528H_LED_EFFECT_RAINBOW = 2,
} e528h_led_effect_t;

/* 16-byte persistent LED config record stored in NV key 0x5282. */
typedef struct {
    uint32_t magic;
    uint8_t version;
    uint8_t profile;
    uint8_t brightness_pct;
    uint8_t custom_effect;
    uint8_t custom_r;
    uint8_t custom_g;
    uint8_t custom_b;
    uint8_t pad[5];
} e528h_led_config_t;

/* Shared binary control sub-commands (UART BIN 0x13 and Wi-Fi TCP type 10). */
#define E528H_LED_CTRL_GET      0x00U
#define E528H_LED_CTRL_SET      0x01U
#define E528H_LED_CTRL_PEEK     0x02U
#define E528H_LED_CTRL_PROGRESS 0x03U
#define E528H_LED_CTRL_RESET    0x04U
#define E528H_LED_CTRL_RSP_SIZE 8U

#define E528H_LED_CTRL_OK        0x00U
#define E528H_LED_CTRL_PARAM_ERR 0x01U
#define E528H_LED_CTRL_NV_ERR    0x02U

typedef enum {
    E528H_LED_PAT_OFF = 0,
    E528H_LED_PAT_SOLID = 1,
    E528H_LED_PAT_BOOT = 2,
    E528H_LED_PAT_WAIT_ADV = 3,
    E528H_LED_PAT_WAIT_SCAN = 4,
    E528H_LED_PAT_DOUBLE = 5,
    E528H_LED_PAT_IDENTIFY = 6,
    E528H_LED_PAT_RAINBOW = 7,
    E528H_LED_PAT_OTA_PULSE = 8,
    E528H_LED_PAT_SUCCESS = 9,
} e528h_led_pattern_t;

typedef enum {
    E528H_LED_DAP_IGNORE = 0,
    E528H_LED_DAP_OK = 1,
    E528H_LED_DAP_ERROR = 2,
} e528h_led_dap_result_t;

typedef struct {
    uint64_t now_us;
    uint64_t boot_until_us;
    uint64_t identify_until_us;
    uint64_t error_until_us;
    e528h_mode_t board_mode;
    e528h_stream_sink_t port_owner;
    e528h_stream_sink_t stream_sink;
    uint64_t activity_until_us[E528H_STREAM_SINK_WIFI + 1];
    bool sle_stream_rx_active;
    bool sle_link_ready;
    bool sle_connecting;
    bool sle_connected;
    bool wifi_ready;
    bool wifi_connecting;
    bool wifi_alert;
    /* Enhanced RGB fields (zero-initialized preserves exact legacy v4 behavior). */
    uint8_t profile;
    bool brightness_custom;
    uint8_t brightness_pct;
    uint32_t custom_color;
    uint8_t custom_effect;
    bool ota_active;
    uint8_t ota_progress_pct;
    uint64_t success_until_us;
    uint64_t rssi_peek_until_us;
    bool link_rssi_valid;
    int8_t link_rssi_dbm;
    uint8_t rssi_bucket;
} e528h_led_inputs_t;

typedef struct {
    uint32_t base_color;
    e528h_led_pattern_t pattern;
} e528h_led_target_t;

typedef struct {
    uint32_t shown;
    uint32_t cur_g;
    uint32_t cur_r;
    uint32_t cur_b;
    uint64_t phase_start_us;
    uint32_t last_base;
    e528h_led_pattern_t last_pattern;
} e528h_led_renderer_t;

void e528h_led_config_default(e528h_led_config_t *cfg);
bool e528h_led_config_valid(const e528h_led_config_t *cfg);
uint32_t e528h_led_rgb_to_grb(uint8_t r, uint8_t g, uint8_t b);
uint32_t e528h_led_scale_brightness(uint32_t grb, uint8_t brightness_pct);
uint8_t e528h_led_rssi_bucket_update(uint8_t prev_bucket, bool prev_valid, int8_t rssi_dbm);
uint32_t e528h_led_rssi_bucket_color(uint8_t bucket);
uint32_t e528h_led_progress_color(uint8_t progress_pct);
uint32_t e528h_led_hsv_wheel_grb(uint16_t hue_deg, uint8_t max_level);

void e528h_led_renderer_init(e528h_led_renderer_t *renderer);
e528h_led_target_t e528h_led_eval(const e528h_led_inputs_t *in);
bool e528h_led_render_step(e528h_led_renderer_t *renderer, uint64_t now_us, e528h_led_target_t target,
                           uint32_t *color_out);
void e528h_led_renderer_commit(e528h_led_renderer_t *renderer, uint32_t color);
e528h_led_dap_result_t e528h_led_classify_dap_response(uint8_t command, const uint8_t *response,
                                                       uint16_t response_size);

#endif
