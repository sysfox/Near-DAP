/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#ifndef E528H_SERVICES_OTA_H
#define E528H_SERVICES_OTA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "core/session.h"

#define E528H_OTA_PROTO_VERSION      1U
#define E528H_OTA_MAX_CHUNK          960U

#define E528H_OTA_SUBCMD_INFO        0x01U
#define E528H_OTA_SUBCMD_BEGIN       0x02U
#define E528H_OTA_SUBCMD_CHUNK       0x03U
#define E528H_OTA_SUBCMD_COMMIT      0x04U
#define E528H_OTA_SUBCMD_ABORT       0x05U

#define E528H_OTA_STATUS_OK          0U
#define E528H_OTA_STATUS_PARAM_ERR   1U
#define E528H_OTA_STATUS_BUSY        2U
#define E528H_OTA_STATUS_SIZE_ERR    3U
#define E528H_OTA_STATUS_STATE_ERR   4U
#define E528H_OTA_STATUS_OFFSET_ERR  5U
#define E528H_OTA_STATUS_WRITE_ERR   6U
#define E528H_OTA_STATUS_CRC_ERR     7U
#define E528H_OTA_STATUS_UNAVAILABLE 8U

#define E528H_OTA_STATE_IDLE         0U
#define E528H_OTA_STATE_RECEIVING    1U
#define E528H_OTA_STATE_COMMITTED    2U

#define E528H_OTA_FLAG_STORAGE_READY (1U << 0U)

#define E528H_OTA_INFO_RSP_SIZE      26U
#define E528H_OTA_BEGIN_RSP_SIZE     10U
#define E528H_OTA_CHUNK_RSP_SIZE     8U
#define E528H_OTA_COMMIT_RSP_SIZE    8U
#define E528H_OTA_ABORT_RSP_SIZE     4U

typedef struct {
    void *ctx;
    uint32_t (*max_storage_size)(void *ctx);
    bool (*is_busy)(void *ctx);
    bool (*prepare)(void *ctx, uint32_t total_size);
    bool (*write_chunk)(void *ctx, uint32_t offset, const uint8_t *data, uint16_t len);
    bool (*commit)(void *ctx);
    void (*on_progress)(void *ctx, bool active, uint8_t pct);
    void (*on_complete)(void *ctx, bool success);
} e528h_ota_ops_t;

typedef struct {
    e528h_ota_ops_t ops;
    uint8_t fw_major;
    uint8_t fw_minor;
    uint8_t fw_patch;
    uint8_t state;
    e528h_dap_session_t owner;
    uint32_t total_size;
    uint32_t received_size;
    uint32_t expected_crc32;
    uint32_t crc_state;
    bool reboot_requested;
} e528h_ota_ctx_t;

uint32_t e528h_ota_crc32_update(uint32_t state, const uint8_t *data, size_t len);
uint32_t e528h_ota_crc32_finalize(uint32_t state);

void e528h_ota_init(e528h_ota_ctx_t *ctx, const e528h_ota_ops_t *ops, uint8_t fw_major, uint8_t fw_minor,
                    uint8_t fw_patch);
uint16_t e528h_ota_handle(e528h_ota_ctx_t *ctx, const uint8_t *req, uint16_t req_len, uint8_t *rsp,
                          size_t rsp_cap, e528h_dap_session_t session);
void e528h_ota_on_disconnect(e528h_ota_ctx_t *ctx, e528h_dap_session_t session);
bool e528h_ota_take_reboot_request(e528h_ota_ctx_t *ctx);

#endif
