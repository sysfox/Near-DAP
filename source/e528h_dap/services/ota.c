/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include "services/ota.h"
#include <string.h>

static void put_u16_le(uint8_t *dst, uint16_t v)
{
    dst[0] = (uint8_t)(v & 0xFFU);
    dst[1] = (uint8_t)((v >> 8U) & 0xFFU);
}

static void put_u32_le(uint8_t *dst, uint32_t v)
{
    dst[0] = (uint8_t)(v & 0xFFU);
    dst[1] = (uint8_t)((v >> 8U) & 0xFFU);
    dst[2] = (uint8_t)((v >> 16U) & 0xFFU);
    dst[3] = (uint8_t)((v >> 24U) & 0xFFU);
}

static uint32_t get_u32_le(const uint8_t *src)
{
    return (uint32_t)src[0] | ((uint32_t)src[1] << 8U) | ((uint32_t)src[2] << 16U) | ((uint32_t)src[3] << 24U);
}

uint32_t e528h_ota_crc32_update(uint32_t state, const uint8_t *data, size_t len)
{
    uint32_t crc = state;
    if (data == NULL) {
        return crc;
    }
    for (size_t i = 0U; i < len; i++) {
        crc ^= (uint32_t)data[i];
        for (uint8_t bit = 0U; bit < 8U; bit++) {
            uint32_t mask = (uint32_t)(-(int32_t)(crc & 1U));
            crc = (crc >> 1U) ^ (0xEDB88320U & mask);
        }
    }
    return crc;
}

uint32_t e528h_ota_crc32_finalize(uint32_t state)
{
    return state ^ 0xFFFFFFFFU;
}

static uint8_t compute_pct(uint32_t received, uint32_t total)
{
    if (total == 0U) {
        return 0U;
    }
    if (received >= total) {
        return 100U;
    }
    return (uint8_t)(((uint64_t)received * 100ULL) / (uint64_t)total);
}

static uint32_t query_max_storage(const e528h_ota_ctx_t *ctx)
{
    if (ctx->ops.max_storage_size == NULL) {
        return 0U;
    }
    return ctx->ops.max_storage_size(ctx->ops.ctx);
}

static bool storage_ready(const e528h_ota_ctx_t *ctx)
{
    return query_max_storage(ctx) > 0U && ctx->ops.prepare != NULL && ctx->ops.write_chunk != NULL &&
           ctx->ops.commit != NULL;
}

static void reset_transfer(e528h_ota_ctx_t *ctx, bool clear_progress)
{
    ctx->state = E528H_OTA_STATE_IDLE;
    ctx->owner.sink = E528H_DAP_NONE;
    ctx->owner.generation = 0U;
    ctx->total_size = 0U;
    ctx->received_size = 0U;
    ctx->expected_crc32 = 0U;
    ctx->crc_state = 0xFFFFFFFFU;
    if (clear_progress && ctx->ops.on_progress != NULL) {
        ctx->ops.on_progress(ctx->ops.ctx, false, 0U);
    }
}

void e528h_ota_init(e528h_ota_ctx_t *ctx, const e528h_ota_ops_t *ops, uint8_t fw_major, uint8_t fw_minor,
                    uint8_t fw_patch)
{
    if (ctx == NULL) {
        return;
    }
    (void)memset(ctx, 0, sizeof(*ctx));
    if (ops != NULL) {
        ctx->ops = *ops;
    }
    ctx->fw_major = fw_major;
    ctx->fw_minor = fw_minor;
    ctx->fw_patch = fw_patch;
    ctx->crc_state = 0xFFFFFFFFU;
}

static uint16_t write_info_rsp(const e528h_ota_ctx_t *ctx, uint8_t status, uint8_t *rsp, size_t rsp_cap)
{
    if (rsp_cap < E528H_OTA_INFO_RSP_SIZE) {
        return 0U;
    }
    uint32_t max_storage = query_max_storage(ctx);
    uint8_t flags = storage_ready(ctx) ? E528H_OTA_FLAG_STORAGE_READY : 0U;
    rsp[0] = E528H_OTA_SUBCMD_INFO;
    rsp[1] = status;
    rsp[2] = E528H_OTA_PROTO_VERSION;
    rsp[3] = ctx->state;
    put_u16_le(rsp + 4U, E528H_OTA_MAX_CHUNK);
    put_u32_le(rsp + 6U, max_storage);
    put_u32_le(rsp + 10U, ctx->total_size);
    put_u32_le(rsp + 14U, ctx->received_size);
    put_u32_le(rsp + 18U, e528h_ota_crc32_finalize(ctx->crc_state));
    rsp[22] = ctx->fw_major;
    rsp[23] = ctx->fw_minor;
    rsp[24] = ctx->fw_patch;
    rsp[25] = flags;
    return E528H_OTA_INFO_RSP_SIZE;
}

static uint16_t write_begin_rsp(const e528h_ota_ctx_t *ctx, uint8_t status, uint8_t *rsp, size_t rsp_cap)
{
    if (rsp_cap < E528H_OTA_BEGIN_RSP_SIZE) {
        return 0U;
    }
    rsp[0] = E528H_OTA_SUBCMD_BEGIN;
    rsp[1] = status;
    put_u16_le(rsp + 2U, E528H_OTA_MAX_CHUNK);
    put_u32_le(rsp + 4U, query_max_storage(ctx));
    rsp[8] = compute_pct(ctx->received_size, ctx->total_size);
    rsp[9] = ctx->state;
    return E528H_OTA_BEGIN_RSP_SIZE;
}

static uint16_t write_chunk_rsp(const e528h_ota_ctx_t *ctx, uint8_t status, uint8_t *rsp, size_t rsp_cap)
{
    if (rsp_cap < E528H_OTA_CHUNK_RSP_SIZE) {
        return 0U;
    }
    rsp[0] = E528H_OTA_SUBCMD_CHUNK;
    rsp[1] = status;
    put_u32_le(rsp + 2U, ctx->received_size);
    rsp[6] = compute_pct(ctx->received_size, ctx->total_size);
    rsp[7] = ctx->state;
    return E528H_OTA_CHUNK_RSP_SIZE;
}

static uint16_t write_commit_rsp(const e528h_ota_ctx_t *ctx, uint8_t status, uint32_t computed_crc,
                                 bool will_reboot, uint8_t *rsp, size_t rsp_cap)
{
    if (rsp_cap < E528H_OTA_COMMIT_RSP_SIZE) {
        return 0U;
    }
    rsp[0] = E528H_OTA_SUBCMD_COMMIT;
    rsp[1] = status;
    put_u32_le(rsp + 2U, computed_crc);
    rsp[6] = ctx->state;
    rsp[7] = will_reboot ? 1U : 0U;
    return E528H_OTA_COMMIT_RSP_SIZE;
}

static uint16_t write_abort_rsp(const e528h_ota_ctx_t *ctx, uint8_t status, uint8_t *rsp, size_t rsp_cap)
{
    if (rsp_cap < E528H_OTA_ABORT_RSP_SIZE) {
        return 0U;
    }
    rsp[0] = E528H_OTA_SUBCMD_ABORT;
    rsp[1] = status;
    rsp[2] = ctx->state;
    rsp[3] = 0U;
    return E528H_OTA_ABORT_RSP_SIZE;
}

uint16_t e528h_ota_handle(e528h_ota_ctx_t *ctx, const uint8_t *req, uint16_t req_len, uint8_t *rsp,
                          size_t rsp_cap, e528h_dap_session_t session)
{
    if (ctx == NULL || req == NULL || req_len < 1U || rsp == NULL || rsp_cap < 4U) {
        return 0U;
    }
    uint8_t subcmd = req[0];
    switch (subcmd) {
        case E528H_OTA_SUBCMD_INFO:
            return write_info_rsp(ctx, E528H_OTA_STATUS_OK, rsp, rsp_cap);

        case E528H_OTA_SUBCMD_BEGIN: {
            if (req_len < 10U) {
                return write_begin_rsp(ctx, E528H_OTA_STATUS_PARAM_ERR, rsp, rsp_cap);
            }
            if (!storage_ready(ctx)) {
                return write_begin_rsp(ctx, E528H_OTA_STATUS_UNAVAILABLE, rsp, rsp_cap);
            }
            if (ctx->state == E528H_OTA_STATE_RECEIVING && !e528h_dap_same_session(ctx->owner, session)) {
                return write_begin_rsp(ctx, E528H_OTA_STATUS_BUSY, rsp, rsp_cap);
            }
            if (ctx->ops.is_busy != NULL && ctx->ops.is_busy(ctx->ops.ctx)) {
                return write_begin_rsp(ctx, E528H_OTA_STATUS_BUSY, rsp, rsp_cap);
            }
            uint32_t total_size = get_u32_le(req + 1U);
            uint32_t expected_crc = get_u32_le(req + 5U);
            uint32_t max_storage = query_max_storage(ctx);
            if (total_size == 0U || total_size > max_storage) {
                return write_begin_rsp(ctx, E528H_OTA_STATUS_SIZE_ERR, rsp, rsp_cap);
            }
            if (!ctx->ops.prepare(ctx->ops.ctx, total_size)) {
                reset_transfer(ctx, true);
                if (ctx->ops.on_complete != NULL) {
                    ctx->ops.on_complete(ctx->ops.ctx, false);
                }
                return write_begin_rsp(ctx, E528H_OTA_STATUS_WRITE_ERR, rsp, rsp_cap);
            }
            ctx->state = E528H_OTA_STATE_RECEIVING;
            ctx->owner = session;
            ctx->total_size = total_size;
            ctx->received_size = 0U;
            ctx->expected_crc32 = expected_crc;
            ctx->crc_state = 0xFFFFFFFFU;
            ctx->reboot_requested = false;
            if (ctx->ops.on_progress != NULL) {
                ctx->ops.on_progress(ctx->ops.ctx, true, 0U);
            }
            return write_begin_rsp(ctx, E528H_OTA_STATUS_OK, rsp, rsp_cap);
        }

        case E528H_OTA_SUBCMD_CHUNK: {
            if (req_len <= 5U) {
                return write_chunk_rsp(ctx, E528H_OTA_STATUS_PARAM_ERR, rsp, rsp_cap);
            }
            uint16_t data_len = (uint16_t)(req_len - 5U);
            if (data_len > E528H_OTA_MAX_CHUNK) {
                return write_chunk_rsp(ctx, E528H_OTA_STATUS_PARAM_ERR, rsp, rsp_cap);
            }
            if (ctx->state != E528H_OTA_STATE_RECEIVING) {
                return write_chunk_rsp(ctx, E528H_OTA_STATUS_STATE_ERR, rsp, rsp_cap);
            }
            if (!e528h_dap_same_session(ctx->owner, session)) {
                return write_chunk_rsp(ctx, E528H_OTA_STATUS_BUSY, rsp, rsp_cap);
            }
            uint32_t offset = get_u32_le(req + 1U);
            if (offset != ctx->received_size) {
                return write_chunk_rsp(ctx, E528H_OTA_STATUS_OFFSET_ERR, rsp, rsp_cap);
            }
            if ((uint64_t)offset + (uint64_t)data_len > (uint64_t)ctx->total_size) {
                return write_chunk_rsp(ctx, E528H_OTA_STATUS_SIZE_ERR, rsp, rsp_cap);
            }
            if (!ctx->ops.write_chunk(ctx->ops.ctx, offset, req + 5U, data_len)) {
                if (ctx->ops.on_complete != NULL) {
                    ctx->ops.on_complete(ctx->ops.ctx, false);
                }
                reset_transfer(ctx, true);
                return write_chunk_rsp(ctx, E528H_OTA_STATUS_WRITE_ERR, rsp, rsp_cap);
            }
            ctx->crc_state = e528h_ota_crc32_update(ctx->crc_state, req + 5U, data_len);
            ctx->received_size += (uint32_t)data_len;
            if (ctx->ops.on_progress != NULL) {
                ctx->ops.on_progress(ctx->ops.ctx, true, compute_pct(ctx->received_size, ctx->total_size));
            }
            return write_chunk_rsp(ctx, E528H_OTA_STATUS_OK, rsp, rsp_cap);
        }

        case E528H_OTA_SUBCMD_COMMIT: {
            if (ctx->state != E528H_OTA_STATE_RECEIVING) {
                return write_commit_rsp(ctx, E528H_OTA_STATUS_STATE_ERR, 0U, false, rsp, rsp_cap);
            }
            if (!e528h_dap_same_session(ctx->owner, session)) {
                return write_commit_rsp(ctx, E528H_OTA_STATUS_BUSY, 0U, false, rsp, rsp_cap);
            }
            uint32_t computed_crc = e528h_ota_crc32_finalize(ctx->crc_state);
            if (ctx->received_size != ctx->total_size) {
                return write_commit_rsp(ctx, E528H_OTA_STATUS_SIZE_ERR, computed_crc, false, rsp, rsp_cap);
            }
            if (computed_crc != ctx->expected_crc32) {
                reset_transfer(ctx, true);
                if (ctx->ops.on_complete != NULL) {
                    ctx->ops.on_complete(ctx->ops.ctx, false);
                }
                return write_commit_rsp(ctx, E528H_OTA_STATUS_CRC_ERR, computed_crc, false, rsp, rsp_cap);
            }
            bool want_reboot = (req_len >= 2U) ? (req[1] != 0U) : true;
            if (!ctx->ops.commit(ctx->ops.ctx)) {
                reset_transfer(ctx, true);
                if (ctx->ops.on_complete != NULL) {
                    ctx->ops.on_complete(ctx->ops.ctx, false);
                }
                return write_commit_rsp(ctx, E528H_OTA_STATUS_WRITE_ERR, computed_crc, false, rsp, rsp_cap);
            }
            ctx->state = E528H_OTA_STATE_COMMITTED;
            ctx->reboot_requested = want_reboot;
            if (ctx->ops.on_progress != NULL) {
                ctx->ops.on_progress(ctx->ops.ctx, false, 100U);
            }
            if (ctx->ops.on_complete != NULL) {
                ctx->ops.on_complete(ctx->ops.ctx, true);
            }
            return write_commit_rsp(ctx, E528H_OTA_STATUS_OK, computed_crc, want_reboot, rsp, rsp_cap);
        }

        case E528H_OTA_SUBCMD_ABORT: {
            if (ctx->state == E528H_OTA_STATE_RECEIVING && !e528h_dap_same_session(ctx->owner, session)) {
                return write_abort_rsp(ctx, E528H_OTA_STATUS_BUSY, rsp, rsp_cap);
            }
            reset_transfer(ctx, true);
            return write_abort_rsp(ctx, E528H_OTA_STATUS_OK, rsp, rsp_cap);
        }

        default:
            rsp[0] = subcmd;
            rsp[1] = E528H_OTA_STATUS_PARAM_ERR;
            rsp[2] = ctx->state;
            rsp[3] = 0U;
            return 4U;
    }
}

void e528h_ota_on_disconnect(e528h_ota_ctx_t *ctx, e528h_dap_session_t session)
{
    if (ctx == NULL) {
        return;
    }
    if (ctx->state == E528H_OTA_STATE_RECEIVING && e528h_dap_same_session(ctx->owner, session)) {
        reset_transfer(ctx, true);
    }
}

bool e528h_ota_take_reboot_request(e528h_ota_ctx_t *ctx)
{
    if (ctx == NULL || !ctx->reboot_requested) {
        return false;
    }
    ctx->reboot_requested = false;
    return true;
}
