/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include <string.h>
#include "e528h_dap_transport.h"
#include "services/ota.h"
#include "soc_osal.h"

#if defined(__has_include)
#if __has_include("upg.h")
#include "upg.h"
#define E528H_HAVE_SDK_UPG 1
#elif __has_include("middleware/utils/upg.h")
#include "middleware/utils/upg.h"
#define E528H_HAVE_SDK_UPG 1
#else
#define E528H_HAVE_SDK_UPG 0
#endif
#else
#define E528H_HAVE_SDK_UPG 0
#endif

static osal_mutex g_ota_mutex;
static bool g_ota_mutex_ready;
static e528h_ota_ctx_t g_ota_ctx;

#if E528H_HAVE_SDK_UPG
static uint8_t g_ota_scratch[E528H_OTA_MAX_CHUNK];

static uint32_t ws63_max_storage_size(void *ctx)
{
    (void)ctx;
    return uapi_upg_get_storage_size();
}

static bool ws63_prepare(void *ctx, uint32_t total_size)
{
    (void)ctx;
    upg_prepare_info_t info;
    (void)memset(&info, 0, sizeof(info));
    info.package_len = total_size;
    return uapi_upg_prepare(&info) == ERRCODE_SUCC;
}

static bool ws63_write_chunk(void *ctx, uint32_t offset, const uint8_t *data, uint16_t len)
{
    (void)ctx;
    if (len == 0U || len > sizeof(g_ota_scratch)) {
        return false;
    }
    (void)memcpy(g_ota_scratch, data, len);
    return uapi_upg_write_package_sync(offset, g_ota_scratch, len) == ERRCODE_SUCC;
}

static bool ws63_commit(void *ctx)
{
    (void)ctx;
    /* Reboot is triggered by the transport worker after flushing the OK reply. */
    return uapi_upg_request_upgrade(false) == ERRCODE_SUCC;
}
#else
static uint32_t ws63_max_storage_size(void *ctx)
{
    (void)ctx;
    return 0U;
}

static bool ws63_prepare(void *ctx, uint32_t total_size)
{
    (void)ctx;
    (void)total_size;
    return false;
}

static bool ws63_write_chunk(void *ctx, uint32_t offset, const uint8_t *data, uint16_t len)
{
    (void)ctx;
    (void)offset;
    (void)data;
    (void)len;
    return false;
}

static bool ws63_commit(void *ctx)
{
    (void)ctx;
    return false;
}
#endif

static bool ota_is_busy(void *ctx)
{
    (void)ctx;
    return e528h_dap_port_owner() != E528H_DAP_NONE || e528h_dap_stream_busy() || e528h_dap_mode_changing();
}

static void ota_on_progress(void *ctx, bool active, uint8_t pct)
{
    (void)ctx;
    e528h_dap_led_set_progress(active, pct);
}

static void ota_on_complete(void *ctx, bool success)
{
    (void)ctx;
    if (success) {
        e528h_dap_led_note_success(1500U);
    } else {
        e528h_dap_led_note_error();
    }
}

void e528h_dap_ota_init(void)
{
    if (!g_ota_mutex_ready && osal_mutex_init(&g_ota_mutex) == OSAL_SUCCESS) {
        g_ota_mutex_ready = true;
    }
    const e528h_ota_ops_t ops = {
        .ctx = NULL,
        .max_storage_size = ws63_max_storage_size,
        .is_busy = ota_is_busy,
        .prepare = ws63_prepare,
        .write_chunk = ws63_write_chunk,
        .commit = ws63_commit,
        .on_progress = ota_on_progress,
        .on_complete = ota_on_complete,
    };
    e528h_ota_init(&g_ota_ctx, &ops, E528H_FW_VERSION_MAJOR, E528H_FW_VERSION_MINOR, E528H_FW_VERSION_PATCH);
}

uint16_t e528h_dap_ota_handle(const uint8_t *req, uint16_t req_len, uint8_t rsp[DAP_PACKET_SIZE],
                              e528h_dap_session_t session)
{
    if (!g_ota_mutex_ready) {
        return 0U;
    }
    (void)osal_mutex_lock(&g_ota_mutex);
    uint16_t n = e528h_ota_handle(&g_ota_ctx, req, req_len, rsp, DAP_PACKET_SIZE, session);
    osal_mutex_unlock(&g_ota_mutex);
    return n;
}

void e528h_dap_ota_on_disconnect(e528h_dap_session_t session)
{
    if (!g_ota_mutex_ready) {
        return;
    }
    (void)osal_mutex_lock(&g_ota_mutex);
    e528h_ota_on_disconnect(&g_ota_ctx, session);
    osal_mutex_unlock(&g_ota_mutex);
}

void e528h_dap_ota_get_info(uint8_t *state_out, uint32_t *max_storage_out, uint32_t *received_out,
                            uint32_t *total_out)
{
    if (!g_ota_mutex_ready) {
        if (state_out != NULL) {
            *state_out = E528H_OTA_STATE_IDLE;
        }
        if (max_storage_out != NULL) {
            *max_storage_out = 0U;
        }
        if (received_out != NULL) {
            *received_out = 0U;
        }
        if (total_out != NULL) {
            *total_out = 0U;
        }
        return;
    }
    (void)osal_mutex_lock(&g_ota_mutex);
    if (state_out != NULL) {
        *state_out = g_ota_ctx.state;
    }
    if (max_storage_out != NULL) {
        *max_storage_out = g_ota_ctx.ops.max_storage_size != NULL ? g_ota_ctx.ops.max_storage_size(NULL) : 0U;
    }
    if (received_out != NULL) {
        *received_out = g_ota_ctx.received_size;
    }
    if (total_out != NULL) {
        *total_out = g_ota_ctx.total_size;
    }
    osal_mutex_unlock(&g_ota_mutex);
}

bool e528h_dap_ota_take_reboot_request(void)
{
    if (!g_ota_mutex_ready) {
        return false;
    }
    (void)osal_mutex_lock(&g_ota_mutex);
    bool reboot = e528h_ota_take_reboot_request(&g_ota_ctx);
    osal_mutex_unlock(&g_ota_mutex);
    return reboot;
}
