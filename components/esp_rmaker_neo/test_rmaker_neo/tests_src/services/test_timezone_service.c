/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file test_timezone_service.c
 * @brief Tests for esp_rmaker_timezone_service_enable().
 */

#include "unity.h"
#include "test_rmaker_neo_prototypes.h"

#include <stdbool.h>
#include <stdlib.h>

#include "esp_rmaker_data_model.h"
#include "esp_rmaker_flow.h"
#include "esp_rmaker_standard_services.h"
#include "esp_rmaker_standard_types.h"
#include "osal_storage.h"
#include "osal_timesync_internal.h"

static void __set_stored_string(const char *key, const char *value)
{
    if (value) {
        osal_timesync_storage_set_string(key, value);
        return;
    }
    osal_storage_handle_t handle = NULL;
    if (osal_storage_open(NULL, OSAL_TIMESYNC_NVS_NAMESPACE, OSAL_STORAGE_OPEN_READWRITE, &handle) == OSAL_ERR_OK) {
        osal_storage_erase(handle, key);
        osal_storage_commit(handle);
        osal_storage_close(handle);
    }
}

void test_timezone_service_enable_without_stored_timezone(void)
{
    char *saved_tz = osal_timesync_get_timezone();
    char *saved_tz_posix = osal_timesync_get_timezone_posix();
    __set_stored_string(OSAL_TIMESYNC_TZ_KEY, NULL);
    __set_stored_string(OSAL_TIMESYNC_TZ_POSIX_KEY, NULL);

    esp_rmaker_config_t cfg = { .enable_time_sync = false };
    esp_rmaker_node_t *node = esp_rmaker_node_init(&cfg, "tz_node", "type");
    const esp_rmaker_error_t err = node ? esp_rmaker_timezone_service_enable() : ESP_RMAKER_FAIL;
    esp_rmaker_device_t *service = node ? esp_rmaker_node_get_device_by_id(node, "Time") : NULL;
    esp_rmaker_param_t *tz = service ? esp_rmaker_device_get_param_by_type(service, ESP_RMAKER_PARAM_TIMEZONE) : NULL;
    esp_rmaker_param_t *tz_posix = service ? esp_rmaker_device_get_param_by_type(service, ESP_RMAKER_PARAM_TIMEZONE_POSIX) : NULL;
    const char *tz_val = tz ? esp_rmaker_param_get_val(tz)->val.s : NULL;
    const char *tz_posix_val = tz_posix ? esp_rmaker_param_get_val(tz_posix)->val.s : NULL;
    const bool tz_empty = tz_val && tz_val[0] == '\0';
    const bool tz_posix_empty = tz_posix_val && tz_posix_val[0] == '\0';

    if (node) {
        esp_rmaker_timezone_service_disable();
        esp_rmaker_node_clear_stored_values(node);
        esp_rmaker_node_deinit(node);
    }
    __set_stored_string(OSAL_TIMESYNC_TZ_KEY, saved_tz);
    __set_stored_string(OSAL_TIMESYNC_TZ_POSIX_KEY, saved_tz_posix);
    free(saved_tz);
    free(saved_tz_posix);

    TEST_ASSERT_NOT_NULL(node);
    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, err);
    TEST_ASSERT_NOT_NULL(service);
    TEST_ASSERT_TRUE(tz_empty);
    TEST_ASSERT_TRUE(tz_posix_empty);
}
