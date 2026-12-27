/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include <string.h>
#include "e528h_dap_transport.h"
#include "board/resources.h"
#include "services/led_state.h"
#include "arch_encoding.h"
#include "DAP.h"
#include "gpio.h"
#include "nv.h"
#include "pinctrl.h"
#include "soc_osal.h"
#include "tcxo.h"

#define LED_PIN GPIO_05
_Static_assert(LED_PIN == E528H_BOARD_PIN_LED, "LED_PIN must match board/resources.h");
#define LED_PIN_MODE PIN_MODE_4
#define LED_PIN_MASK (1U << LED_PIN)
#define LED_GPIO ((gpio_group_regs_t *)(uintptr_t)GPIO_CHANNEL_0_BASE_ADDR)
#define LED_BIT_NS 1260U
#define LED_ZERO_HIGH_NS 350U
#define LED_ONE_HIGH_NS 900U
#define LED_CALIBRATION_US 1000U
#define LED_ACTIVITY_US 1000000ULL
#define LED_STREAM_ACTIVITY_US 2000000ULL
#define LED_ERROR_US 2000000ULL
#define LED_BOOT_PULSE_US 300000ULL
#define LED_IDENTIFY_MAX_MS 10000U
#define LED_PEEK_DEFAULT_MS 3000U
#define LED_SUCCESS_MAX_MS 5000U
#define E528H_NV_KEY_LED 0x5282U

static uint64_t g_activity_until_us[E528H_STREAM_SINK_WIFI + 1];
static uint64_t g_stream_until_us[E528H_STREAM_SINK_WIFI + 1];
static uint64_t g_error_until_us;
static volatile bool g_error_active;
static uint64_t g_identify_until_us;
static uint64_t g_success_until_us;
static uint64_t g_rssi_peek_until_us;
static volatile bool g_ota_progress_active;
static volatile uint8_t g_ota_progress_pct;
static e528h_led_config_t g_led_cfg;
static uint8_t g_rssi_bucket;
static bool g_rssi_bucket_valid;
static uint32_t g_bit_ticks;
static uint32_t g_zero_ticks;
static uint32_t g_one_ticks;
static bool g_led_ready;
static uint64_t g_boot_until;
static e528h_led_renderer_t g_renderer;

static void note_activity_window(e528h_stream_sink_t sink, uint64_t duration_us, bool is_stream)
{
    if (!e528h_dap_sink_is_valid(sink)) {
        return;
    }
    uint64_t until_us = uapi_tcxo_get_us() + duration_us;
    unsigned int irq = osal_irq_lock();
    if (until_us > g_activity_until_us[sink]) {
        g_activity_until_us[sink] = until_us;
    }
    if (is_stream && until_us > g_stream_until_us[sink]) {
        g_stream_until_us[sink] = until_us;
    }
    osal_irq_restore(irq);
}

void e528h_dap_led_note_command(e528h_stream_sink_t sink, uint8_t command)
{
    switch (command) {
        case ID_DAP_Connect:
        case ID_DAP_Transfer:
        case ID_DAP_TransferBlock:
        case ID_DAP_WriteABORT:
        case ID_DAP_ResetTarget:
        case ID_DAP_SWJ_Pins:
        case ID_DAP_SWJ_Sequence:
        case ID_DAP_SWD_Sequence:
        case ID_DAP_ExecuteCommands:
            note_activity_window(sink, LED_ACTIVITY_US, false);
            break;
        case ID_DAP_Disconnect:
            e528h_dap_led_clear_activity(sink);
            break;
        default:
            break;
    }
}

void e528h_dap_led_note_dap_result(uint8_t command, const uint8_t *response, uint16_t response_size)
{
    e528h_led_dap_result_t res = e528h_led_classify_dap_response(command, response, response_size);
    if (res == E528H_LED_DAP_ERROR) {
        e528h_dap_led_note_error();
    } else if (res == E528H_LED_DAP_OK && g_error_active) {
        e528h_dap_led_clear_error();
    }
}

void e528h_dap_led_note_stream(e528h_stream_sink_t sink)
{
    note_activity_window(sink, LED_STREAM_ACTIVITY_US, true);
}

void e528h_dap_led_note_error(void)
{
    uint64_t until_us = uapi_tcxo_get_us() + LED_ERROR_US;
    unsigned int irq = osal_irq_lock();
    g_error_until_us = until_us;
    g_error_active = true;
    osal_irq_restore(irq);
}

void e528h_dap_led_clear_error(void)
{
    unsigned int irq = osal_irq_lock();
    g_error_until_us = 0ULL;
    g_error_active = false;
    osal_irq_restore(irq);
}

void e528h_dap_led_clear_activity(e528h_stream_sink_t sink)
{
    if (!e528h_dap_sink_is_valid(sink)) {
        return;
    }
    unsigned int irq = osal_irq_lock();
    g_activity_until_us[sink] = 0ULL;
    g_stream_until_us[sink] = 0ULL;
    osal_irq_restore(irq);
}

void e528h_dap_led_identify(uint32_t duration_ms)
{
    if (duration_ms > LED_IDENTIFY_MAX_MS) {
        duration_ms = LED_IDENTIFY_MAX_MS;
    }
    uint64_t until = (duration_ms == 0U) ? 0ULL : (uapi_tcxo_get_us() + (uint64_t)duration_ms * 1000ULL);
    unsigned int irq = osal_irq_lock();
    g_identify_until_us = until;
    osal_irq_restore(irq);
}

void e528h_dap_led_peek_rssi(uint32_t duration_ms)
{
    if (duration_ms > LED_IDENTIFY_MAX_MS) {
        duration_ms = LED_IDENTIFY_MAX_MS;
    }
    uint64_t until = (duration_ms == 0U) ? 0ULL : (uapi_tcxo_get_us() + (uint64_t)duration_ms * 1000ULL);
    unsigned int irq = osal_irq_lock();
    g_rssi_peek_until_us = until;
    osal_irq_restore(irq);
}

void e528h_dap_led_set_progress(bool active, uint8_t progress_pct)
{
    if (progress_pct > 100U) {
        progress_pct = 100U;
    }
    unsigned int irq = osal_irq_lock();
    g_ota_progress_active = active;
    g_ota_progress_pct = active ? progress_pct : 0U;
    osal_irq_restore(irq);
}

void e528h_dap_led_note_success(uint32_t duration_ms)
{
    if (duration_ms > LED_SUCCESS_MAX_MS) {
        duration_ms = LED_SUCCESS_MAX_MS;
    }
    uint64_t until = (duration_ms == 0U) ? 0ULL : (uapi_tcxo_get_us() + (uint64_t)duration_ms * 1000ULL);
    unsigned int irq = osal_irq_lock();
    g_success_until_us = until;
    osal_irq_restore(irq);
}

static void load_led_nv_config(void)
{
    e528h_led_config_t nv = {0};
    uint16_t read_len = 0U;
    if (uapi_nv_read(E528H_NV_KEY_LED, sizeof(nv), &read_len, (uint8_t *)&nv) == ERRCODE_SUCC &&
        read_len == sizeof(nv) && e528h_led_config_valid(&nv)) {
        g_led_cfg = nv;
    } else {
        e528h_led_config_default(&g_led_cfg);
    }
}

static bool save_led_nv_config(const e528h_led_config_t *cfg)
{
    e528h_led_config_t verified = {0};
    uint16_t read_len = 0U;
    return uapi_nv_write(E528H_NV_KEY_LED, (const uint8_t *)cfg, sizeof(*cfg)) == ERRCODE_SUCC &&
           uapi_nv_read(E528H_NV_KEY_LED, sizeof(verified), &read_len, (uint8_t *)&verified) == ERRCODE_SUCC &&
           read_len == sizeof(verified) && memcmp(cfg, &verified, sizeof(*cfg)) == 0;
}

void e528h_dap_led_get_config(e528h_led_config_t *out)
{
    if (out == NULL) {
        return;
    }
    unsigned int irq = osal_irq_lock();
    if (!e528h_led_config_valid(&g_led_cfg)) {
        e528h_led_config_default(&g_led_cfg);
    }
    *out = g_led_cfg;
    osal_irq_restore(irq);
}

bool e528h_dap_led_set_config(const e528h_led_config_t *cfg, bool persist)
{
    if (!e528h_led_config_valid(cfg)) {
        return false;
    }
    if (persist && !save_led_nv_config(cfg)) {
        return false;
    }
    unsigned int irq = osal_irq_lock();
    g_led_cfg = *cfg;
    osal_irq_restore(irq);
    return true;
}

void e528h_dap_led_reset_config(bool persist)
{
    e528h_led_config_t def;
    e528h_led_config_default(&def);
    (void)e528h_dap_led_set_config(&def, persist);
}

static uint16_t write_led_ctrl_rsp(uint8_t subcmd, uint8_t status, uint8_t rsp[DAP_PACKET_SIZE])
{
    e528h_led_config_t cfg;
    e528h_dap_led_get_config(&cfg);
    rsp[0] = subcmd;
    rsp[1] = status;
    rsp[2] = cfg.profile;
    rsp[3] = cfg.brightness_pct;
    rsp[4] = cfg.custom_r;
    rsp[5] = cfg.custom_g;
    rsp[6] = cfg.custom_b;
    rsp[7] = cfg.custom_effect;
    return E528H_LED_CTRL_RSP_SIZE;
}

uint16_t e528h_dap_led_handle_ctrl(const uint8_t *req, uint16_t req_len, uint8_t rsp[DAP_PACKET_SIZE])
{
    if (req == NULL || req_len < 1U || rsp == NULL) {
        if (rsp != NULL) {
            return write_led_ctrl_rsp(0U, E528H_LED_CTRL_PARAM_ERR, rsp);
        }
        return 0U;
    }
    uint8_t subcmd = req[0];
    switch (subcmd) {
        case E528H_LED_CTRL_GET:
            return write_led_ctrl_rsp(subcmd, E528H_LED_CTRL_OK, rsp);
        case E528H_LED_CTRL_SET: {
            if (req_len < 8U) {
                return write_led_ctrl_rsp(subcmd, E528H_LED_CTRL_PARAM_ERR, rsp);
            }
            e528h_led_config_t cfg;
            e528h_led_config_default(&cfg);
            cfg.profile = req[1];
            cfg.brightness_pct = req[2];
            cfg.custom_r = req[3];
            cfg.custom_g = req[4];
            cfg.custom_b = req[5];
            cfg.custom_effect = req[6];
            bool persist = (req[7] != 0U);
            if (!e528h_led_config_valid(&cfg)) {
                return write_led_ctrl_rsp(subcmd, E528H_LED_CTRL_PARAM_ERR, rsp);
            }
            bool ok = e528h_dap_led_set_config(&cfg, persist);
            return write_led_ctrl_rsp(subcmd, ok ? E528H_LED_CTRL_OK : E528H_LED_CTRL_NV_ERR, rsp);
        }
        case E528H_LED_CTRL_PEEK: {
            uint32_t ms = LED_PEEK_DEFAULT_MS;
            if (req_len >= 3U) {
                ms = (uint32_t)req[1] | ((uint32_t)req[2] << 8U);
            }
            e528h_dap_led_peek_rssi(ms);
            return write_led_ctrl_rsp(subcmd, E528H_LED_CTRL_OK, rsp);
        }
        case E528H_LED_CTRL_PROGRESS: {
            if (req_len < 3U) {
                return write_led_ctrl_rsp(subcmd, E528H_LED_CTRL_PARAM_ERR, rsp);
            }
            if (req[1] == 2U) {
                e528h_dap_led_set_progress(false, 0U);
                e528h_dap_led_note_success(1200U);
            } else {
                e528h_dap_led_set_progress(req[1] != 0U, req[2]);
            }
            return write_led_ctrl_rsp(subcmd, E528H_LED_CTRL_OK, rsp);
        }
        case E528H_LED_CTRL_RESET: {
            bool persist = (req_len >= 2U && req[1] != 0U);
            e528h_dap_led_reset_config(persist);
            return write_led_ctrl_rsp(subcmd, E528H_LED_CTRL_OK, rsp);
        }
        default:
            return write_led_ctrl_rsp(subcmd, E528H_LED_CTRL_PARAM_ERR, rsp);
    }
}

/* Keep the timed GPIO writes in SRAM and mask interrupts only for the 24-bit frame. */
__attribute__((section(".patch.text.on.sram"), noinline))
static void write_pixel(uint32_t color, uint32_t bit_ticks, uint32_t zero_ticks, uint32_t one_ticks)
{
    unsigned int irq = osal_irq_lock();
    uint32_t edge = (uint32_t)rdcycle() - bit_ticks;
    for (uint32_t mask = 1U << 23U; mask != 0U; mask >>= 1U) {
        uint32_t high_ticks = (color & mask) != 0U ? one_ticks : zero_ticks;
        while ((uint32_t)rdcycle() - edge < bit_ticks) {
        }
        edge = (uint32_t)rdcycle();
        LED_GPIO->gpio_data_set = LED_PIN_MASK;
        while ((uint32_t)rdcycle() - edge < high_ticks) {
        }
        LED_GPIO->gpio_data_clr = LED_PIN_MASK;
    }
    osal_irq_restore(irq);
}

static void calibrate_pixel_timing(void)
{
    uint32_t samples[3] = {0};
    uint32_t valid = 0U;
    for (uint32_t i = 0U; i < 3U; i++) {
        unsigned int irq = osal_irq_lock();
        uint64_t start_us = uapi_tcxo_get_us();
        uint32_t start_cycles = (uint32_t)rdcycle();
        osal_irq_restore(irq);
        uapi_tcxo_delay_us(LED_CALIBRATION_US);
        irq = osal_irq_lock();
        uint64_t end_us = uapi_tcxo_get_us();
        uint32_t end_cycles = (uint32_t)rdcycle();
        osal_irq_restore(irq);
        uint32_t elapsed_cycles = end_cycles - start_cycles;
        uint32_t elapsed_us = (uint32_t)(end_us - start_us);
        if (elapsed_us > 0U && elapsed_cycles >= elapsed_us) {
            samples[valid++] = (elapsed_cycles + elapsed_us / 2U) / elapsed_us;
        }
    }
    uint32_t cycles_per_us = CPU_CLOCK / 1000000U;
    if (valid == 3U) {
        if (samples[0] > samples[1]) {
            uint32_t t = samples[0];
            samples[0] = samples[1];
            samples[1] = t;
        }
        if (samples[1] > samples[2]) {
            uint32_t t = samples[1];
            samples[1] = samples[2];
            samples[2] = t;
        }
        if (samples[0] > samples[1]) {
            uint32_t t = samples[0];
            samples[0] = samples[1];
            samples[1] = t;
        }
        cycles_per_us = samples[1];
    } else if (valid > 0U) {
        cycles_per_us = samples[0];
    }
    if (cycles_per_us < 40U || cycles_per_us > 480U) {
        cycles_per_us = CPU_CLOCK / 1000000U;
    }
    g_bit_ticks = cycles_per_us * LED_BIT_NS / 1000U;
    g_zero_ticks = cycles_per_us * LED_ZERO_HIGH_NS / 1000U;
    g_one_ticks = cycles_per_us * LED_ONE_HIGH_NS / 1000U;
}

static bool set_pixel(uint32_t color)
{
    if (g_bit_ticks == 0U) {
        calibrate_pixel_timing();
    }
    write_pixel(color, g_bit_ticks, g_zero_ticks, g_one_ticks);
    return true;
}

bool e528h_dap_led_init(void)
{
    if (uapi_pin_set_mode(LED_PIN, LED_PIN_MODE) != ERRCODE_SUCC ||
        uapi_gpio_set_dir(LED_PIN, GPIO_DIRECTION_OUTPUT) != ERRCODE_SUCC ||
        uapi_gpio_set_val(LED_PIN, GPIO_LEVEL_LOW) != ERRCODE_SUCC) {
        g_led_ready = false;
        return false;
    }
    calibrate_pixel_timing();
    load_led_nv_config();

    g_boot_until = uapi_tcxo_get_us() + LED_BOOT_PULSE_US;
    e528h_led_renderer_init(&g_renderer);
    g_led_ready = true;
    return true;
}

void e528h_dap_led_poll(void)
{
    if (!g_led_ready) {
        return;
    }
    uint64_t now = uapi_tcxo_get_us();
    e528h_arbiter_snapshot_t arb_snap;
    e528h_dap_get_arbiter_snapshot(&arb_snap);
    e528h_wifi_led_state_t wifi_led = e528h_dap_wifi_led_state();

    e528h_led_inputs_t in = {0};
    in.now_us = now;
    in.boot_until_us = g_boot_until;
    in.board_mode = e528h_dap_mode();
    in.port_owner = arb_snap.owner.sink;
    in.stream_sink = e528h_dap_stream_running_sink();
    in.sle_link_ready = e528h_dap_sle_link_ready();
    in.wifi_ready = e528h_dap_wifi_ready() && wifi_led != E528H_WIFI_LED_ALERT;
    in.wifi_connecting = (wifi_led == E528H_WIFI_LED_CONNECTING);
    in.wifi_alert = (wifi_led == E528H_WIFI_LED_ALERT);

    e528h_led_config_t cfg;
    unsigned int irq = osal_irq_lock();
    cfg = g_led_cfg;
    in.identify_until_us = g_identify_until_us;
    in.success_until_us = g_success_until_us;
    in.rssi_peek_until_us = g_rssi_peek_until_us;
    in.ota_active = g_ota_progress_active;
    in.ota_progress_pct = g_ota_progress_pct;
    in.error_until_us = g_error_until_us;
    if (g_error_active && (g_error_until_us == 0ULL || now >= g_error_until_us)) {
        g_error_until_us = 0ULL;
        g_error_active = false;
    }
    in.activity_until_us[E528H_STREAM_SINK_UART] = g_activity_until_us[E528H_STREAM_SINK_UART];
    in.activity_until_us[E528H_STREAM_SINK_SLE] = g_activity_until_us[E528H_STREAM_SINK_SLE];
    in.activity_until_us[E528H_STREAM_SINK_WIFI] = g_activity_until_us[E528H_STREAM_SINK_WIFI];
    uint64_t sle_stream_until = g_stream_until_us[E528H_STREAM_SINK_SLE];
    osal_irq_restore(irq);
    in.sle_stream_rx_active = (sle_stream_until != 0ULL && now < sle_stream_until);

    in.profile = cfg.profile;
    in.brightness_custom = true;
    in.brightness_pct = cfg.brightness_pct;
    in.custom_color = e528h_led_rgb_to_grb(cfg.custom_r, cfg.custom_g, cfg.custom_b);
    in.custom_effect = cfg.custom_effect;

    if (in.board_mode == E528H_MODE_SLE) {
        e528h_sle_status_t sle;
        e528h_dap_sle_get_status(&sle);
        if (!in.sle_link_ready) {
            in.sle_connecting = sle.connecting;
            in.sle_connected = sle.connected;
        } else if (sle.link_rssi < 0) {
            in.link_rssi_valid = true;
            in.link_rssi_dbm = sle.link_rssi;
        }
    } else if (in.board_mode == E528H_MODE_WIFI && in.wifi_ready) {
        int8_t wifi_rssi = 0;
        e528h_dap_wifi_get_snapshot(NULL, &wifi_rssi, NULL, NULL, NULL, 0U);
        if (wifi_rssi < 0) {
            in.link_rssi_valid = true;
            in.link_rssi_dbm = wifi_rssi;
        }
    }

    if (in.link_rssi_valid) {
        g_rssi_bucket = e528h_led_rssi_bucket_update(g_rssi_bucket, g_rssi_bucket_valid, in.link_rssi_dbm);
        g_rssi_bucket_valid = true;
        in.rssi_bucket = g_rssi_bucket;
    } else {
        g_rssi_bucket_valid = false;
    }

    e528h_led_target_t target = e528h_led_eval(&in);
    uint32_t color = 0U;
    if (e528h_led_render_step(&g_renderer, now, target, &color) && set_pixel(color)) {
        e528h_led_renderer_commit(&g_renderer, color);
    }
}
