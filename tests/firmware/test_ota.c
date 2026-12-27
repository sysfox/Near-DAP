/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include <stdio.h>
#include <string.h>
#include "services/ota.h"
#include "test_assert.h"

#define MOCK_STORAGE_CAP 4096U

typedef struct {
    uint8_t storage[MOCK_STORAGE_CAP];
    uint32_t max_size;
    bool busy;
    bool fail_write;
    bool fail_commit;
    uint32_t prepare_calls;
    uint32_t commit_calls;
    bool last_prog_active;
    uint8_t last_prog_pct;
    uint32_t complete_ok;
    uint32_t complete_fail;
} mock_ota_env_t;

static uint32_t mock_max_storage(void *ctx)
{
    return ((mock_ota_env_t *)ctx)->max_size;
}

static bool mock_is_busy(void *ctx)
{
    return ((mock_ota_env_t *)ctx)->busy;
}

static bool mock_prepare(void *ctx, uint32_t total_size)
{
    mock_ota_env_t *env = (mock_ota_env_t *)ctx;
    env->prepare_calls++;
    if (total_size > env->max_size) {
        return false;
    }
    (void)memset(env->storage, 0xFF, total_size);
    return true;
}

static bool mock_write_chunk(void *ctx, uint32_t offset, const uint8_t *data, uint16_t len)
{
    mock_ota_env_t *env = (mock_ota_env_t *)ctx;
    if (env->fail_write || offset + len > env->max_size) {
        return false;
    }
    (void)memcpy(env->storage + offset, data, len);
    return true;
}

static bool mock_commit(void *ctx)
{
    mock_ota_env_t *env = (mock_ota_env_t *)ctx;
    if (env->fail_commit) {
        return false;
    }
    env->commit_calls++;
    return true;
}

static void mock_on_progress(void *ctx, bool active, uint8_t pct)
{
    mock_ota_env_t *env = (mock_ota_env_t *)ctx;
    env->last_prog_active = active;
    env->last_prog_pct = pct;
}

static void mock_on_complete(void *ctx, bool success)
{
    mock_ota_env_t *env = (mock_ota_env_t *)ctx;
    if (success) {
        env->complete_ok++;
    } else {
        env->complete_fail++;
    }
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

static void init_env(mock_ota_env_t *env, e528h_ota_ctx_t *ota)
{
    (void)memset(env, 0, sizeof(*env));
    env->max_size = MOCK_STORAGE_CAP;
    const e528h_ota_ops_t ops = {
        .ctx = env,
        .max_storage_size = mock_max_storage,
        .is_busy = mock_is_busy,
        .prepare = mock_prepare,
        .write_chunk = mock_write_chunk,
        .commit = mock_commit,
        .on_progress = mock_on_progress,
        .on_complete = mock_on_complete,
    };
    e528h_ota_init(ota, &ops, 0U, 4U, 0U);
}

static void test_ota_happy_path_and_crc32(void)
{
    mock_ota_env_t env;
    e528h_ota_ctx_t ota;
    init_env(&env, &ota);

    /* Standard IEEE 802.3 CRC-32 test vector: "123456789" -> 0xCBF43926. */
    const uint8_t vec[] = "123456789";
    uint32_t vec_crc = e528h_ota_crc32_finalize(e528h_ota_crc32_update(0xFFFFFFFFU, vec, 9U));
    TEST_CHECK(vec_crc == 0xCBF43926U);

    uint8_t image[2048];
    for (uint32_t i = 0U; i < sizeof(image); i++) {
        image[i] = (uint8_t)((i * 37U + 13U) & 0xFFU);
    }
    uint32_t image_crc = e528h_ota_crc32_finalize(e528h_ota_crc32_update(0xFFFFFFFFU, image, sizeof(image)));

    const e528h_dap_session_t sess = { E528H_STREAM_SINK_WIFI, 1U };
    uint8_t req[E528H_OTA_MAX_CHUNK + 16U];
    uint8_t rsp[64];

    /* INFO */
    req[0] = E528H_OTA_SUBCMD_INFO;
    uint16_t n = e528h_ota_handle(&ota, req, 1U, rsp, sizeof(rsp), sess);
    TEST_CHECK(n == E528H_OTA_INFO_RSP_SIZE);
    TEST_CHECK(rsp[1] == E528H_OTA_STATUS_OK && rsp[3] == E528H_OTA_STATE_IDLE);
    TEST_CHECK((rsp[25] & E528H_OTA_FLAG_STORAGE_READY) != 0U);
    TEST_CHECK(get_u32_le(rsp + 6U) == MOCK_STORAGE_CAP);

    /* BEGIN */
    req[0] = E528H_OTA_SUBCMD_BEGIN;
    put_u32_le(req + 1U, sizeof(image));
    put_u32_le(req + 5U, image_crc);
    req[9] = 0U;
    n = e528h_ota_handle(&ota, req, 10U, rsp, sizeof(rsp), sess);
    TEST_CHECK(n == E528H_OTA_BEGIN_RSP_SIZE && rsp[1] == E528H_OTA_STATUS_OK);
    TEST_CHECK(env.prepare_calls == 1U && env.last_prog_active && env.last_prog_pct == 0U);

    /* CHUNK loop including an out-of-order offset check. */
    uint32_t off = 0U;
    bool tested_bad_off = false;
    while (off < sizeof(image)) {
        uint16_t chunk_len = (uint16_t)((sizeof(image) - off > 900U) ? 900U : (sizeof(image) - off));
        if (!tested_bad_off && off > 0U) {
            tested_bad_off = true;
            req[0] = E528H_OTA_SUBCMD_CHUNK;
            put_u32_le(req + 1U, off + 10U);
            (void)memcpy(req + 5U, image + off, chunk_len);
            n = e528h_ota_handle(&ota, req, (uint16_t)(5U + chunk_len), rsp, sizeof(rsp), sess);
            TEST_CHECK(n == E528H_OTA_CHUNK_RSP_SIZE && rsp[1] == E528H_OTA_STATUS_OFFSET_ERR);
            TEST_CHECK(get_u32_le(rsp + 2U) == off);
        }
        req[0] = E528H_OTA_SUBCMD_CHUNK;
        put_u32_le(req + 1U, off);
        (void)memcpy(req + 5U, image + off, chunk_len);
        n = e528h_ota_handle(&ota, req, (uint16_t)(5U + chunk_len), rsp, sizeof(rsp), sess);
        TEST_CHECK(n == E528H_OTA_CHUNK_RSP_SIZE && rsp[1] == E528H_OTA_STATUS_OK);
        off += chunk_len;
        TEST_CHECK(get_u32_le(rsp + 2U) == off);
    }
    TEST_CHECK(memcmp(env.storage, image, sizeof(image)) == 0);
    TEST_CHECK(env.last_prog_pct == 100U);

    /* COMMIT with reboot=1 */
    req[0] = E528H_OTA_SUBCMD_COMMIT;
    req[1] = 1U;
    n = e528h_ota_handle(&ota, req, 2U, rsp, sizeof(rsp), sess);
    TEST_CHECK(n == E528H_OTA_COMMIT_RSP_SIZE && rsp[1] == E528H_OTA_STATUS_OK);
    TEST_CHECK(get_u32_le(rsp + 2U) == image_crc && rsp[7] == 1U);
    TEST_CHECK(env.commit_calls == 1U && env.complete_ok == 1U && !env.last_prog_active);
    TEST_CHECK(e528h_ota_take_reboot_request(&ota));
    TEST_CHECK(!e528h_ota_take_reboot_request(&ota));
}

static void test_ota_errors_and_isolation(void)
{
    mock_ota_env_t env;
    e528h_ota_ctx_t ota;
    init_env(&env, &ota);

    const e528h_dap_session_t s1 = { E528H_STREAM_SINK_WIFI, 1U };
    const e528h_dap_session_t s2 = { E528H_STREAM_SINK_UART, 2U };
    uint8_t req[64];
    uint8_t rsp[64];

    /* Busy SWD blocks BEGIN. */
    env.busy = true;
    req[0] = E528H_OTA_SUBCMD_BEGIN;
    put_u32_le(req + 1U, 16U);
    put_u32_le(req + 5U, 0x12345678U);
    req[9] = 0U;
    TEST_CHECK(e528h_ota_handle(&ota, req, 10U, rsp, sizeof(rsp), s1) == E528H_OTA_BEGIN_RSP_SIZE);
    TEST_CHECK(rsp[1] == E528H_OTA_STATUS_BUSY);
    env.busy = false;

    /* Oversized image rejected. */
    put_u32_le(req + 1U, MOCK_STORAGE_CAP + 1U);
    (void)e528h_ota_handle(&ota, req, 10U, rsp, sizeof(rsp), s1);
    TEST_CHECK(rsp[1] == E528H_OTA_STATUS_SIZE_ERR);

    /* CRC mismatch aborts without calling commit. */
    put_u32_le(req + 1U, 4U);
    put_u32_le(req + 5U, 0xDEADBEEFU);
    (void)e528h_ota_handle(&ota, req, 10U, rsp, sizeof(rsp), s1);
    TEST_CHECK(rsp[1] == E528H_OTA_STATUS_OK);

    /* Another session cannot inject chunks or abort. */
    req[0] = E528H_OTA_SUBCMD_CHUNK;
    put_u32_le(req + 1U, 0U);
    req[5] = 1U;
    req[6] = 2U;
    req[7] = 3U;
    req[8] = 4U;
    (void)e528h_ota_handle(&ota, req, 9U, rsp, sizeof(rsp), s2);
    TEST_CHECK(rsp[1] == E528H_OTA_STATUS_BUSY);
    uint8_t abort_req[1] = { E528H_OTA_SUBCMD_ABORT };
    (void)e528h_ota_handle(&ota, abort_req, 1U, rsp, sizeof(rsp), s2);
    TEST_CHECK(rsp[1] == E528H_OTA_STATUS_BUSY);

    /* Valid owner writes chunk, commit fails CRC check. */
    (void)e528h_ota_handle(&ota, req, 9U, rsp, sizeof(rsp), s1);
    TEST_CHECK(rsp[1] == E528H_OTA_STATUS_OK);
    uint8_t commit_req[2] = { E528H_OTA_SUBCMD_COMMIT, 1U };
    (void)e528h_ota_handle(&ota, commit_req, 2U, rsp, sizeof(rsp), s1);
    TEST_CHECK(rsp[1] == E528H_OTA_STATUS_CRC_ERR);
    TEST_CHECK(env.commit_calls == 0U && env.complete_fail == 1U && !env.last_prog_active);

    /* Disconnect mid-OTA cleans up state and progress LED. */
    req[0] = E528H_OTA_SUBCMD_BEGIN;
    put_u32_le(req + 1U, 4U);
    put_u32_le(req + 5U, 0U);
    req[9] = 0U;
    (void)e528h_ota_handle(&ota, req, 10U, rsp, sizeof(rsp), s1);
    TEST_CHECK(ota.state == E528H_OTA_STATE_RECEIVING && env.last_prog_active);
    e528h_ota_on_disconnect(&ota, s2); /* Wrong session ignored */
    TEST_CHECK(ota.state == E528H_OTA_STATE_RECEIVING);
    e528h_ota_on_disconnect(&ota, s1);
    TEST_CHECK(ota.state == E528H_OTA_STATE_IDLE && !env.last_prog_active);

    /* Unavailable storage backend reports UNAVAILABLE. */
    env.max_size = 0U;
    (void)e528h_ota_handle(&ota, req, 10U, rsp, sizeof(rsp), s1);
    TEST_CHECK(rsp[1] == E528H_OTA_STATUS_UNAVAILABLE);
}

int main(void)
{
    test_ota_happy_path_and_crc32();
    test_ota_errors_and_isolation();
    (void)printf("test_ota: PASS\n");
    return 0;
}
