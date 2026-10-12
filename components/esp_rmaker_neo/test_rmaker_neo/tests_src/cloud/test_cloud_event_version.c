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
