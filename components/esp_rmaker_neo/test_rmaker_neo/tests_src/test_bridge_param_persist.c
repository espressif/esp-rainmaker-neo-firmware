/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file test_bridge_param_persist.c
 * @brief Unit tests for the NVS storage of persistent child params.
 */

#include "unity.h"
#include "test_rmaker_neo_prototypes.h"

#include "sdkconfig.h"

#ifdef CONFIG_ESP_RMAKER_NEO_BRIDGE_ENABLE

#include "esp_rmaker_bridge.h"
#include "esp_rmaker_standard_types.h"
#include "esp_rmaker_standard_params.h"
#include "bridge/bridge_internal.h"
#include "data_model_internal.h"

#include "osal_event_loop.h"
#include "osal_storage.h"

#include <string.h>

#define TEST_DEVICE_ID "Temperature"
#define TEST_DEFAULT_NAME "Sensor"

static void __setup(void)
{
    osal_event_loop_create_default();
    bridge_internal_deinit();
}

static void __teardown(void)
{
    bridge_internal_deinit();
    osal_event_loop_delete_default();
}

static void __erase_namespace(const char *ns)
{
    osal_storage_handle_t handle;
    if (osal_storage_open(RMAKER_NVS_PART_NAME, ns, OSAL_STORAGE_OPEN_READWRITE, &handle) == OSAL_ERR_OK) {
        osal_storage_erase_all(handle);
        osal_storage_commit(handle);
        osal_storage_close(handle);
    }
}

static esp_rmaker_device_t *__attach_device(esp_rmaker_bridge_child_handle_t child)
{
    esp_rmaker_device_t *device = esp_rmaker_device_create(TEST_DEVICE_ID, ESP_RMAKER_DEVICE_TEMP_SENSOR, NULL);
    TEST_ASSERT_NOT_NULL(device);
    esp_rmaker_param_t *name = esp_rmaker_param_create(ESP_RMAKER_DEF_NAME_PARAM_ID, ESP_RMAKER_PARAM_NAME,
                               esp_rmaker_str(TEST_DEFAULT_NAME),
                               PROP_FLAG_READ | PROP_FLAG_WRITE | PROP_FLAG_PERSIST);
    TEST_ASSERT_NOT_NULL(name);
    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, esp_rmaker_device_add_param(device, name));
    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, esp_rmaker_node_add_device(bridge_internal_child_node(child), device));
    return device;
}

static void __detach_device(esp_rmaker_bridge_child_handle_t child, esp_rmaker_device_t *device)
{
    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, esp_rmaker_node_remove_device(bridge_internal_child_node(child), device));
    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, esp_rmaker_device_delete(device));
}

static const char *__name_of(esp_rmaker_device_t *device)
{
    esp_rmaker_param_t *name = esp_rmaker_device_get_param_by_type(device, ESP_RMAKER_PARAM_NAME);
    TEST_ASSERT_NOT_NULL(name);
    return esp_rmaker_param_get_val(name)->val.s;
}

static void __set_name(esp_rmaker_device_t *device, const char *val)
{
    esp_rmaker_param_t *name = esp_rmaker_device_get_param_by_type(device, ESP_RMAKER_PARAM_NAME);
    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, esp_rmaker_param_update(name, esp_rmaker_str(val)));
}

void test_bridge_param_persist_namespace(void)
{
    __setup();
    __erase_namespace(RMAKER_NVS_BRIDGE_PARAMS_NAMESPACE);
    esp_rmaker_bridge_child_handle_t a = bridge_internal_test_seed_child("A", "lid_a", "test--A");
    TEST_ASSERT_NOT_NULL(a);

    esp_rmaker_device_t *device = __attach_device(a);
    _esp_rmaker_param_t *name = (_esp_rmaker_param_t *)esp_rmaker_device_get_param_by_type(device, ESP_RMAKER_PARAM_NAME);
    esp_rmaker_param_nvs_loc_t loc;
    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, esp_rmaker_param_nvs_loc(name, &loc));
    TEST_ASSERT_EQUAL_STRING(RMAKER_NVS_BRIDGE_PARAMS_NAMESPACE, loc.ns);
    TEST_ASSERT_EQUAL(2 * 7, strlen(loc.key));

    char expected[RMAKER_NVS_KEY_LEN_MAX + 1];
    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, bridge_internal_compute_param_nvs_key("lid_a", TEST_DEVICE_ID,
                      ESP_RMAKER_DEF_NAME_PARAM_ID, expected, sizeof(expected)));
    TEST_ASSERT_EQUAL_STRING(expected, loc.key);

    /* The value is in the shared namespace under the hashed key. */
    __set_name(device, "Kitchen");
    osal_storage_handle_t handle;
    TEST_ASSERT_EQUAL(OSAL_ERR_OK, osal_storage_open(RMAKER_NVS_PART_NAME, RMAKER_NVS_BRIDGE_PARAMS_NAMESPACE,
                      OSAL_STORAGE_OPEN_READONLY, &handle));
    char stored[16] = {0};
    size_t len = sizeof(stored) - 1;
    TEST_ASSERT_EQUAL(OSAL_ERR_OK, osal_storage_get(handle, loc.key, stored, &len, OSAL_STORAGE_TYPE_BINARY));
    osal_storage_close(handle);
    TEST_ASSERT_EQUAL_STRING("Kitchen", stored);

    /* The NUL separators keep ids with a '/' apart. */
    char other[RMAKER_NVS_KEY_LEN_MAX + 1];
    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, bridge_internal_compute_param_nvs_key("a/b", "c", "p", expected, sizeof(expected)));
    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, bridge_internal_compute_param_nvs_key("a", "b/c", "p", other, sizeof(other)));
    TEST_ASSERT_NOT_EQUAL(0, strcmp(expected, other));

    /* A device that is not on a bridge child keeps its id as the namespace and the param id as the key. */
    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, esp_rmaker_node_clear_stored_values(bridge_internal_child_node(a)));
    __detach_device(a, device);
    device = esp_rmaker_device_create(TEST_DEVICE_ID, ESP_RMAKER_DEVICE_TEMP_SENSOR, NULL);
    TEST_ASSERT_NOT_NULL(device);
    esp_rmaker_param_t *param = esp_rmaker_param_create(ESP_RMAKER_DEF_NAME_PARAM_ID, ESP_RMAKER_PARAM_NAME,
                                esp_rmaker_str(TEST_DEFAULT_NAME), PROP_FLAG_READ);
    TEST_ASSERT_NOT_NULL(param);
    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, esp_rmaker_device_add_param(device, param));
    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, esp_rmaker_param_nvs_loc((const _esp_rmaker_param_t *)param, &loc));
    TEST_ASSERT_EQUAL_STRING(TEST_DEVICE_ID, loc.ns);
    TEST_ASSERT_EQUAL_STRING(ESP_RMAKER_DEF_NAME_PARAM_ID, loc.key);
    TEST_ASSERT_EQUAL(ESP_RMAKER_INVALID_ARG, esp_rmaker_param_nvs_loc((const _esp_rmaker_param_t *)param, NULL));
    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, esp_rmaker_device_delete(device));

    TEST_ASSERT_EQUAL(ESP_RMAKER_INVALID_ARG, bridge_internal_compute_param_nvs_key(NULL, TEST_DEVICE_ID,
                      ESP_RMAKER_DEF_NAME_PARAM_ID, expected, sizeof(expected)));
    TEST_ASSERT_EQUAL(ESP_RMAKER_INVALID_ARG, bridge_internal_compute_param_nvs_key("lid_a", TEST_DEVICE_ID, NULL,
                      expected, sizeof(expected)));
    TEST_ASSERT_EQUAL(ESP_RMAKER_INVALID_ARG, bridge_internal_compute_param_nvs_key("lid_a", TEST_DEVICE_ID,
                      ESP_RMAKER_DEF_NAME_PARAM_ID, expected, 4));
    __teardown();
}

void test_bridge_param_persist_children_isolated(void)
{
    __setup();
    __erase_namespace(TEST_DEVICE_ID);
    __erase_namespace(RMAKER_NVS_BRIDGE_PARAMS_NAMESPACE);
    esp_rmaker_bridge_child_handle_t a = bridge_internal_test_seed_child("A", "lid_a", "test--A");
    esp_rmaker_bridge_child_handle_t b = bridge_internal_test_seed_child("B", "lid_b", "test--B");
    TEST_ASSERT_NOT_NULL(a);
    TEST_ASSERT_NOT_NULL(b);

    esp_rmaker_device_t *dev_a = __attach_device(a);
    esp_rmaker_device_t *dev_b = __attach_device(b);
    __set_name(dev_a, "Kitchen");
    __set_name(dev_b, "Hall");

    /* Rebuild both devices, as after a reboot. */
    __detach_device(a, dev_a);
    __detach_device(b, dev_b);
    dev_a = __attach_device(a);
    dev_b = __attach_device(b);
    TEST_ASSERT_EQUAL_STRING("Kitchen", __name_of(dev_a));
    TEST_ASSERT_EQUAL_STRING("Hall", __name_of(dev_b));

    /* The shared device-id namespace holds no value. */
    osal_storage_handle_t handle;
    if (osal_storage_open(RMAKER_NVS_PART_NAME, TEST_DEVICE_ID, OSAL_STORAGE_OPEN_READONLY, &handle) == OSAL_ERR_OK) {
        size_t len = 0;
        TEST_ASSERT_NOT_EQUAL(OSAL_ERR_OK, osal_storage_get(handle, ESP_RMAKER_DEF_NAME_PARAM_ID, NULL, &len,
                              OSAL_STORAGE_TYPE_BINARY));
        osal_storage_close(handle);
    }

    /* Clearing one child keeps the values of the other child. */
    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, esp_rmaker_node_clear_stored_values(bridge_internal_child_node(a)));
    __detach_device(a, dev_a);
    __detach_device(b, dev_b);
    dev_a = __attach_device(a);
    dev_b = __attach_device(b);
    TEST_ASSERT_EQUAL_STRING(TEST_DEFAULT_NAME, __name_of(dev_a));
    TEST_ASSERT_EQUAL_STRING("Hall", __name_of(dev_b));

    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, esp_rmaker_node_clear_stored_values(bridge_internal_child_node(a)));
    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, esp_rmaker_node_clear_stored_values(bridge_internal_child_node(b)));
    __detach_device(a, dev_a);
    __detach_device(b, dev_b);
    __teardown();
}

#endif /* CONFIG_ESP_RMAKER_NEO_BRIDGE_ENABLE */
