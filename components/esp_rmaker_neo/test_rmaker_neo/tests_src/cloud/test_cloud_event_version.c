/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file test_cloud_event_version.c
 * @brief Tests for the schedule and trigger version/details handshakes.
 */

#include "unity.h"
#include "test_rmaker_neo_prototypes.h"

#include "esp_rmaker_core.h"
#include "local_config.h"
#include "network/cloud/events.h"
#include "core_internal.h"
#include "esp_rmaker_mqtt_impl.h"
#include "esp_rmaker_runtime_gate.h"

#include <string.h>

#define __PENDING(tracker, pos) (((tracker).events_pending & (1 << (pos))) != 0)

typedef struct {
    void (*on_version)(esp_rmaker_cloud_events_tracker_t *p_events_tracker, int version);
    void (*on_details)(esp_rmaker_cloud_events_tracker_t *p_events_tracker, const char *details, int version);
    const char *nvs_key_version;
    esp_rmaker_cloud_event_flag_pos_t version_pos;
    esp_rmaker_cloud_event_flag_pos_t details_pos;
} __handshake_t;

static void __check_reset_drops_stale_details(const __handshake_t *h)
{
    esp_rmaker_config_t config = {
        .enable_time_sync = false,
    };
    esp_rmaker_node_t *node = esp_rmaker_node_init(&config, "test_node", "test_type");
    TEST_ASSERT_NOT_NULL(node);
    int saved_ver = esp_rmaker_local_config_get_version(h->nvs_key_version);
    esp_rmaker_cloud_events_reset_version_progress(&esp_rmaker_topic_ctx_self);
    esp_rmaker_local_config_set_version(h->nvs_key_version, 5);

    /* A failed attempt gets the details but not the version */
    esp_rmaker_cloud_events_tracker_t failed = {0};
    h->on_details(&failed, "[]", -1);
    bool ver_pending = __PENDING(failed, h->version_pos);

    esp_rmaker_cloud_events_reset_version_progress(&esp_rmaker_topic_ctx_self);

    /* A new version on the next attempt must fetch its details, not commit */
    esp_rmaker_cloud_events_tracker_t next = {0};
    h->on_version(&next, 6);
    bool details_pending = __PENDING(next, h->details_pos);
    int stored_after_details_lost = esp_rmaker_local_config_get_version(h->nvs_key_version);

    /* A failed attempt gets version 7 but not the details */
    esp_rmaker_cloud_events_reset_version_progress(&esp_rmaker_topic_ctx_self);
    failed = (esp_rmaker_cloud_events_tracker_t) {
        0
    };
    h->on_version(&failed, 7);

    esp_rmaker_cloud_events_reset_version_progress(&esp_rmaker_topic_ctx_self);

    /* Details without a version on the next attempt must not commit version 7 */
    next = (esp_rmaker_cloud_events_tracker_t) {
        0
    };
    h->on_details(&next, "[]", -1);
    bool ver_pending_next = __PENDING(next, h->version_pos);
    int stored_after_version_lost = esp_rmaker_local_config_get_version(h->nvs_key_version);

    /* Clean up before the asserts so that a failure does not leak state into later tests */
    esp_rmaker_cloud_events_reset_version_progress(&esp_rmaker_topic_ctx_self);
    esp_rmaker_local_config_set_version(h->nvs_key_version, saved_ver);
    esp_rmaker_node_deinit(node);

    TEST_ASSERT_TRUE(ver_pending);
    TEST_ASSERT_TRUE(details_pending);
    TEST_ASSERT_EQUAL(5, stored_after_details_lost);
    TEST_ASSERT_TRUE(ver_pending_next);
    TEST_ASSERT_EQUAL(5, stored_after_version_lost);
}

void test_cloud_event_sched_version_reset_drops_stale_details(void)
{
    const __handshake_t h = {
        .on_version = esp_rmaker_cloud_event_response_getSchedVer,
        .on_details = esp_rmaker_cloud_event_response_getSchedDetails,
        .nvs_key_version = RMAKER_NVS_LOCAL_CONFIG_KEY_SCHED_VER,
        .version_pos = RMAKER_CLOUD_EVENT_FLAG_POS_getSchedVer,
        .details_pos = RMAKER_CLOUD_EVENT_FLAG_POS_getSchedDetails,
    };
    __check_reset_drops_stale_details(&h);
}

void test_cloud_event_trigger_version_reset_drops_stale_details(void)
{
    const __handshake_t h = {
        .on_version = esp_rmaker_cloud_event_response_getTriggerVer,
        .on_details = esp_rmaker_cloud_event_response_getTriggerDetails,
        .nvs_key_version = RMAKER_NVS_LOCAL_CONFIG_KEY_TRIGGER_VER,
        .version_pos = RMAKER_CLOUD_EVENT_FLAG_POS_getTriggerVer,
        .details_pos = RMAKER_CLOUD_EVENT_FLAG_POS_getTriggerDetails,
    };
    __check_reset_drops_stale_details(&h);
}

#define __SPY_PAYLOAD_SIZE 1024
static int __spy_publish_count;
static char __spy_payload[__SPY_PAYLOAD_SIZE];

static osal_err_t __spy_publish(osal_mqtt_event_loop_channel_t *channel, const char *topic, size_t topic_len,
                                void *data, size_t data_len, osal_mqtt_QoS_t qos, bool retain)
{
    (void)channel;
    (void)topic;
    (void)topic_len;
    (void)qos;
    (void)retain;
    __spy_publish_count++;
    __spy_payload[0] = '\0';
    if (data != NULL && data_len < sizeof(__spy_payload)) {
        memcpy(__spy_payload, data, data_len);
        __spy_payload[data_len] = '\0';
    }
    return OSAL_ERR_OK;
}

void test_cloud_setup_resends_only_missing_events(void)
{
    esp_rmaker_config_t config = {
        .enable_time_sync = false,
    };
    esp_rmaker_node_t *node = esp_rmaker_node_init(&config, "test_node", "test_type");
    TEST_ASSERT_NOT_NULL(node);
    const uint16_t group_bit = 1 << RMAKER_CLOUD_EVENT_FLAG_POS_getGroupInfo;
    const uint16_t alexa_bit = 1 << RMAKER_CLOUD_EVENT_FLAG_POS_getAlexaEn;

    osal_mqtt_impl_t saved_impl = esp_rmaker_mqtt_impl;
    esp_rmaker_mqtt_impl.publish = __spy_publish;
    esp_rmaker_core_subscribed_to_cloud();
    esp_rmaker_runtime_gate_set_active(true);

    /* A new connection sends the full bundle */
    esp_rmaker_core_next_connection_gen();
    __spy_publish_count = 0;
    esp_rmaker_error_t err_full = esp_rmaker_core_test_run_cloud_setup();
    uint16_t missing_full = esp_rmaker_core_test_cloud_info_missing();
    bool full_has_group = strstr(__spy_payload, "getGroupInfo") != NULL;
    bool full_has_alexa = strstr(__spy_payload, "getAlexaEn") != NULL;

    /* After the getGroupInfo reply, the resend asks only for the rest */
    esp_rmaker_core_cloud_info_replied(group_bit);
    __spy_publish_count = 0;
    __spy_payload[0] = '\0';
    esp_rmaker_error_t err_resend = esp_rmaker_core_test_run_cloud_setup();
    int count_resend = __spy_publish_count;
    uint16_t missing_resend = esp_rmaker_core_test_cloud_info_missing();
    bool resend_has_group = strstr(__spy_payload, "getGroupInfo") != NULL;
    bool resend_has_alexa = strstr(__spy_payload, "getAlexaEn") != NULL;

    /* With every reply in, a run sends nothing */
    esp_rmaker_core_cloud_info_replied(0xFFFF);
    __spy_publish_count = 0;
    esp_rmaker_error_t err_done = esp_rmaker_core_test_run_cloud_setup();
    int count_done = __spy_publish_count;

    /* Clean up before the asserts so that a failure does not leak state into later tests */
    esp_rmaker_runtime_gate_set_active(false);
    esp_rmaker_core_unsubscribed_from_cloud();
    esp_rmaker_mqtt_impl = saved_impl;
    esp_rmaker_cloud_events_reset_version_progress(&esp_rmaker_topic_ctx_self);
    esp_rmaker_node_deinit(node);

    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, err_full);
    TEST_ASSERT_TRUE(full_has_group);
    TEST_ASSERT_TRUE(full_has_alexa);
    TEST_ASSERT_TRUE((missing_full & group_bit) != 0);
    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, err_resend);
    TEST_ASSERT_EQUAL(1, count_resend);
    TEST_ASSERT_FALSE(resend_has_group);
    TEST_ASSERT_TRUE(resend_has_alexa);
    TEST_ASSERT_EQUAL(missing_full & (uint16_t)~group_bit, missing_resend);
    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, err_done);
    TEST_ASSERT_EQUAL(0, count_done);
}
