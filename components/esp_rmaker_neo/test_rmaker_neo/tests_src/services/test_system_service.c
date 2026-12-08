/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file test_system_service.c
 */

#include "unity.h"
#include "test_rmaker_neo_prototypes.h"

#include "esp_rmaker_core.h"
#include "esp_rmaker_standard_services.h"
#include "esp_rmaker_system_ctrl.h"
#include "system_ctrl_internal.h"

static esp_rmaker_error_t __service_network_reset(void)
{
    return ESP_RMAKER_OK;
}

static esp_rmaker_error_t __app_network_reset(void)
{
    return ESP_RMAKER_OK;
}

static const esp_rmaker_system_serv_config_t s_config = {
    .flags = SYSTEM_SERV_FLAGS_ALL,
    .network_reset_fn = __service_network_reset,
};

static void __test_teardown(esp_rmaker_node_t *node)
{
    (void) esp_rmaker_system_service_disable();
    (void) esp_rmaker_system_ctrl_register_network_reset_fn(NULL);
    if (node != NULL) {
        (void) esp_rmaker_node_deinit(node);
    }
}

void test_system_service_registers_network_reset_fn_if_none(void)
{
    esp_rmaker_config_t config = {
        .enable_time_sync = false,
    };
    (void) esp_rmaker_system_ctrl_register_network_reset_fn(NULL);
    esp_rmaker_node_t *node = esp_rmaker_node_init(&config, "test", "type");
    if (TEST_PROTECT()) {
        TEST_ASSERT_NOT_NULL(node);

        TEST_ASSERT_EQUAL(ESP_RMAKER_OK, esp_rmaker_system_service_enable(&s_config));
        TEST_ASSERT_EQUAL_PTR(__service_network_reset, esp_rmaker_system_ctrl_get_network_reset_fn());

        TEST_ASSERT_EQUAL(ESP_RMAKER_OK, esp_rmaker_system_service_disable());
        TEST_ASSERT_NULL(esp_rmaker_system_ctrl_get_network_reset_fn());
    }
    __test_teardown(node);
}

void test_system_service_keeps_registered_network_reset_fn(void)
{
    esp_rmaker_config_t config = {
        .enable_time_sync = false,
    };
    (void) esp_rmaker_system_ctrl_register_network_reset_fn(__app_network_reset);
    esp_rmaker_node_t *node = esp_rmaker_node_init(&config, "test", "type");
    if (TEST_PROTECT()) {
        TEST_ASSERT_NOT_NULL(node);

        TEST_ASSERT_EQUAL(ESP_RMAKER_OK, esp_rmaker_system_service_enable(&s_config));
        TEST_ASSERT_EQUAL_PTR(__app_network_reset, esp_rmaker_system_ctrl_get_network_reset_fn());

        TEST_ASSERT_EQUAL(ESP_RMAKER_OK, esp_rmaker_system_service_disable());
        TEST_ASSERT_EQUAL_PTR(__app_network_reset, esp_rmaker_system_ctrl_get_network_reset_fn());
    }
    __test_teardown(node);
}
