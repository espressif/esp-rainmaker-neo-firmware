/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file test_bridge_accessors.c
 * @brief Unit tests for the bridge module's new accessor surface
 *        (child <-> topic_ctx, local_id, version_progress) and the
 *        per-slot in-memory version-handshake state.
 *
 * Tests use ``bridge_internal_test_seed_child`` to construct real slot
 * entries without a live MQTT broker, then exercise the accessors that
 * cloud-manager dispatch + state pipeline depend on.
 */

#include "unity.h"
#include "test_rmaker_neo_prototypes.h"

#include "sdkconfig.h"

#ifdef CONFIG_ESP_RMAKER_NEO_BRIDGE_ENABLE

#include "esp_rmaker_bridge.h"
#include "esp_rmaker_flow.h"
#include "esp_rmaker_data_model.h"
#include "bridge/bridge_internal.h"
#include "network/mqtt_topics.h"
#include "network/cloud/events.h"
#include "network/cloud/manager_internal.h"
#include "network/common.h"
#include "esp_rmaker_runtime_gate.h"
#include "core_internal.h"
#include "node_internal.h"

#include "osal_event_loop.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

/* Fixture *******************************************************************/

static void __setup(void)
{
    osal_event_loop_create_default();
    /* Seed-child path init's the bridge subsystem itself; nothing else
     * to do here. */
    bridge_internal_deinit();
}

static void __teardown(void)
{
    bridge_internal_deinit();
    osal_event_loop_delete_default();
}

/* bridge_internal_child_local_id *******************************************/

void test_bridge_accessors_local_id(void)
{
    __setup();
    TEST_ASSERT_NULL(bridge_internal_child_local_id(NULL));

    esp_rmaker_bridge_child_handle_t c = bridge_internal_test_seed_child("A", "lid_a", "test--A");
    TEST_ASSERT_NOT_NULL(c);
    const char *lid = bridge_internal_child_local_id(c);
    TEST_ASSERT_NOT_NULL(lid);
    TEST_ASSERT_EQUAL_STRING("lid_a", lid);

    __teardown();
}

/* node-derived topic ctx **************************************************/

void test_bridge_accessors_topic_ctx(void)
{
    __setup();
    TEST_ASSERT_NULL(esp_rmaker_node_topic_ctx(bridge_internal_child_node(NULL)));

    esp_rmaker_bridge_child_handle_t c = bridge_internal_test_seed_child("A", "lid_a", "test--A");
    TEST_ASSERT_NOT_NULL(c);

    const esp_rmaker_topic_ctx_t *ctx = esp_rmaker_node_topic_ctx(bridge_internal_child_node(c));
    TEST_ASSERT_NOT_NULL(ctx);
    TEST_ASSERT_TRUE(esp_rmaker_topic_ctx_is_valid(ctx));
    /* ops must be non-NULL and resolve to the slot's child priv. */
    TEST_ASSERT_NOT_NULL(ctx->ops);

    /* Topic builders driven by the ctx resolve to the child's thing name. */
    char buf[MQTT_TOPIC_BUFFER_SIZE];
    int len = esp_rmaker_mqtt_topic_to_cloud(ctx, buf, sizeof(buf));
    TEST_ASSERT_GREATER_THAN(0, len);
    TEST_ASSERT_NOT_NULL(strstr(buf, "test--A"));

    /* After the child is torn down the same ctx pointer becomes invalid. */
    bridge_internal_deinit();
    TEST_ASSERT_FALSE(esp_rmaker_topic_ctx_is_valid(ctx));

    __teardown();
}

/* esp_rmaker_get_node_id_for_node ******************************************/

void test_bridge_accessors_get_node_id_for_node(void)
{
    __setup();
    TEST_ASSERT_NULL(esp_rmaker_get_node_id_for_node(NULL));

    esp_rmaker_bridge_child_handle_t c = bridge_internal_test_seed_child("A", "lid_a", "test--A");
    TEST_ASSERT_NOT_NULL(c);
    esp_rmaker_node_t *child_node = bridge_internal_child_node(c);
    char *child_id = esp_rmaker_get_node_id_for_node(child_node);
    esp_rmaker_device_t *dev = esp_rmaker_device_create("Dev", NULL, NULL);
    const esp_rmaker_node_t *before_add = esp_rmaker_device_get_node(dev);
    const esp_rmaker_error_t add_err = esp_rmaker_node_add_device(child_node, dev);
    const esp_rmaker_node_t *after_add = esp_rmaker_device_get_node(dev);
    esp_rmaker_node_remove_device(child_node, dev);
    const esp_rmaker_node_t *after_remove = esp_rmaker_device_get_node(dev);
    esp_rmaker_device_delete(dev);

    esp_rmaker_config_t config = { .enable_time_sync = false };
    esp_rmaker_node_t *self = esp_rmaker_node_init(&config, "tnode", "ttype");
    char *self_id = self ? esp_rmaker_get_node_id_for_node(self) : NULL;
    char *expected_self_id = esp_rmaker_get_node_id();
    if (self) {
        esp_rmaker_node_deinit(self);
    }
    __teardown();

    TEST_ASSERT_NULL(esp_rmaker_device_get_node(NULL));
    TEST_ASSERT_NULL(before_add);
    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, add_err);
    TEST_ASSERT_EQUAL_PTR(child_node, after_add);
    TEST_ASSERT_NULL(after_remove);
    TEST_ASSERT_NOT_NULL(self);
    TEST_ASSERT_NOT_NULL(child_id);
    TEST_ASSERT_EQUAL_STRING("test--A", child_id);
    TEST_ASSERT_NOT_NULL(self_id);
    TEST_ASSERT_NOT_NULL(expected_self_id);
    TEST_ASSERT_EQUAL_STRING(expected_self_id, self_id);
    free(child_id);
    free(self_id);
    free(expected_self_id);
}

/* bridge_internal_child_from_ctx - round trip identity ********************/

void test_bridge_accessors_child_from_ctx_roundtrip(void)
{
    __setup();

    /* NULL ctx -> NULL. */
    TEST_ASSERT_NULL(bridge_internal_child_from_ctx(NULL));

    /* Self ctx -> NULL (never a child). */
    TEST_ASSERT_NULL(bridge_internal_child_from_ctx(&esp_rmaker_topic_ctx_self));

    /* Arbitrary stack-allocated ctx not in the pool -> NULL. */
    esp_rmaker_topic_ctx_t stack_ctx = { 0 };
    TEST_ASSERT_NULL(bridge_internal_child_from_ctx(&stack_ctx));

    /* Seed two children; each ctx must round-trip to its own child. */
    esp_rmaker_bridge_child_handle_t a = bridge_internal_test_seed_child("A", "lid_a", "test--A");
    esp_rmaker_bridge_child_handle_t b = bridge_internal_test_seed_child("B", "lid_b", "test--B");
    TEST_ASSERT_NOT_NULL(a);
    TEST_ASSERT_NOT_NULL(b);
    TEST_ASSERT_NOT_EQUAL(a, b);

    const esp_rmaker_topic_ctx_t *ctx_a = esp_rmaker_node_topic_ctx(bridge_internal_child_node(a));
    const esp_rmaker_topic_ctx_t *ctx_b = esp_rmaker_node_topic_ctx(bridge_internal_child_node(b));
    TEST_ASSERT_NOT_NULL(ctx_a);
    TEST_ASSERT_NOT_NULL(ctx_b);
    TEST_ASSERT_NOT_EQUAL(ctx_a, ctx_b);

    TEST_ASSERT_EQUAL_PTR(a, bridge_internal_child_from_ctx(ctx_a));
    TEST_ASSERT_EQUAL_PTR(b, bridge_internal_child_from_ctx(ctx_b));

    __teardown();
}

/* bridge_internal_child_from_ctx after slot invalidation *******************/

void test_bridge_accessors_child_from_ctx_after_invalidate(void)
{
    __setup();
    esp_rmaker_bridge_child_handle_t c = bridge_internal_test_seed_child("A", "lid_a", "test--A");
    TEST_ASSERT_NOT_NULL(c);
    const esp_rmaker_topic_ctx_t *ctx = esp_rmaker_node_topic_ctx(bridge_internal_child_node(c));
    TEST_ASSERT_NOT_NULL(ctx);

    /* Tear down: same ctx pointer must now resolve to NULL - slot's
     * in_use flag has been cleared but the ctx address itself remains
     * valid storage (per the topic_ctx lifetime contract). */
    bridge_internal_deinit();
    TEST_ASSERT_NULL(bridge_internal_child_from_ctx(ctx));

    __teardown();
}

/* bridge_internal_child_version_progress ***********************************/

void test_bridge_accessors_version_progress(void)
{
    __setup();
    TEST_ASSERT_NULL(bridge_internal_child_version_progress(NULL, BRIDGE_VERSION_KIND_SCHED));
    TEST_ASSERT_NULL(bridge_internal_child_version_progress(NULL, BRIDGE_VERSION_KIND_TRIGGER));

    esp_rmaker_bridge_child_handle_t c = bridge_internal_test_seed_child("A", "lid_a", "test--A");
    TEST_ASSERT_NOT_NULL(c);

    esp_rmaker_bridge_version_progress_t *sched =
        bridge_internal_child_version_progress(c, BRIDGE_VERSION_KIND_SCHED);
    esp_rmaker_bridge_version_progress_t *trig =
        bridge_internal_child_version_progress(c, BRIDGE_VERSION_KIND_TRIGGER);
    TEST_ASSERT_NOT_NULL(sched);
    TEST_ASSERT_NOT_NULL(trig);
    /* Two distinct slots per child. */
    TEST_ASSERT_NOT_EQUAL(sched, trig);

    /* Freshly-seeded slot: unset sentinels - pending_version is -1, flags clear. */
    TEST_ASSERT_FALSE(sched->is_new_version);
    TEST_ASSERT_FALSE(sched->is_new_details);
    TEST_ASSERT_EQUAL_INT(-1, sched->pending_version);
    TEST_ASSERT_FALSE(trig->is_new_version);
    TEST_ASSERT_FALSE(trig->is_new_details);
    TEST_ASSERT_EQUAL_INT(-1, trig->pending_version);

    /* Mutations through the returned pointer are observed on re-lookup. */
    sched->is_new_version = true;
    sched->pending_version = 42;
    esp_rmaker_bridge_version_progress_t *sched_again =
        bridge_internal_child_version_progress(c, BRIDGE_VERSION_KIND_SCHED);
    TEST_ASSERT_EQUAL_PTR(sched, sched_again);
    TEST_ASSERT_TRUE(sched_again->is_new_version);
    TEST_ASSERT_EQUAL_INT(42, sched_again->pending_version);
    /* Trigger slot untouched. */
    TEST_ASSERT_FALSE(trig->is_new_version);
    TEST_ASSERT_EQUAL_INT(-1, trig->pending_version);

    __teardown();
}

static void __dirty_progress(esp_rmaker_bridge_version_progress_t *p, int pending_version)
{
    p->is_new_version = true;
    p->is_new_details = true;
    p->pending_version = pending_version;
}

static bool __progress_is_clear(const esp_rmaker_bridge_version_progress_t *p)
{
    return !p->is_new_version && !p->is_new_details && p->pending_version == -1;
}

void test_bridge_accessors_reset_version_progress(void)
{
    __setup();
    esp_rmaker_bridge_child_handle_t a = bridge_internal_test_seed_child("A", "lid_a", "test--A");
    esp_rmaker_bridge_child_handle_t b = bridge_internal_test_seed_child("B", "lid_b", "test--B");
    TEST_ASSERT_NOT_NULL(a);
    TEST_ASSERT_NOT_NULL(b);
    esp_rmaker_bridge_version_progress_t *a_sched = bridge_internal_child_version_progress(a, BRIDGE_VERSION_KIND_SCHED);
    esp_rmaker_bridge_version_progress_t *a_trig = bridge_internal_child_version_progress(a, BRIDGE_VERSION_KIND_TRIGGER);
    esp_rmaker_bridge_version_progress_t *b_sched = bridge_internal_child_version_progress(b, BRIDGE_VERSION_KIND_SCHED);
    __dirty_progress(a_sched, 6);
    __dirty_progress(a_trig, 7);
    __dirty_progress(b_sched, 8);

    esp_rmaker_cloud_events_reset_version_progress(esp_rmaker_node_topic_ctx(bridge_internal_child_node(a)));

    TEST_ASSERT_TRUE(__progress_is_clear(a_sched));
    TEST_ASSERT_TRUE(__progress_is_clear(a_trig));
    TEST_ASSERT_TRUE(b_sched->is_new_details);
    TEST_ASSERT_EQUAL_INT(8, b_sched->pending_version);

    __teardown();
}

void test_bridge_accessors_child_not_gated(void)
{
    __setup();
    esp_rmaker_bridge_child_handle_t c = bridge_internal_test_seed_child("A", "lid_a", "test--A");
    TEST_ASSERT_NOT_NULL(c);
    const esp_rmaker_topic_ctx_t *ctx = esp_rmaker_node_topic_ctx(bridge_internal_child_node(c));
    bool child_before = esp_rmaker_topic_ctx_group_usable(ctx);

    /* A disconnect closes only the self gate */
    esp_rmaker_topic_ctx_self_group_confirmed(esp_rmaker_core_connection_gen());
    bool self_before = esp_rmaker_topic_ctx_group_usable(&esp_rmaker_topic_ctx_self);
    esp_rmaker_core_next_connection_gen();
    bool child_after = esp_rmaker_topic_ctx_group_usable(ctx);
    bool self_after = esp_rmaker_topic_ctx_group_usable(&esp_rmaker_topic_ctx_self);
    esp_rmaker_topic_ctx_self_group_confirmed(0);
    __teardown();

    TEST_ASSERT_TRUE(child_before);
    TEST_ASSERT_TRUE(self_before);
    TEST_ASSERT_TRUE(child_after);
    TEST_ASSERT_FALSE(self_after);
}

static int s_publish_count = 0;

static osal_err_t __publish_count(osal_mqtt_event_loop_channel_t *channel, const char *topic, size_t topic_len,
                                  void *data, size_t data_len, osal_mqtt_QoS_t qos, bool retain)
{
    (void)channel; (void)topic; (void)topic_len; (void)data; (void)data_len; (void)qos; (void)retain;
    s_publish_count++;
    return OSAL_ERR_MQTT_NOT_CONNECTED;
}

void test_bridge_accessors_cloud_info_retry_until_replied(void)
{
    __setup();
    esp_rmaker_bridge_child_handle_t c = bridge_internal_test_seed_child("A", "lid_a", "test--A");
    TEST_ASSERT_NOT_NULL(c);
    c->devices_committed = true;
    const esp_rmaker_topic_ctx_t *ctx = esp_rmaker_node_topic_ctx(bridge_internal_child_node(c));
    const uint16_t bundle = (1 << RMAKER_CLOUD_EVENT_FLAG_POS_getGroupInfo) |
                            (1 << RMAKER_CLOUD_EVENT_FLAG_POS_getSchedVer) |
                            (1 << RMAKER_CLOUD_EVENT_FLAG_POS_getTriggerVer);
    static const char reply[] = "{\"event\":[\"getGroupInfo\"],\"getGroupInfo\":{\"pgrp\":\"\"}}";
    osal_mqtt_impl_t saved_impl = esp_rmaker_mqtt_impl;
    esp_rmaker_mqtt_impl.publish = __publish_count;
    s_publish_count = 0;
    esp_rmaker_runtime_gate_set_active(true);

    /* No missing reply, so no send */
    bridge_internal_test_run_cloud_info_retry();
    int idle_sends = s_publish_count;

    /* A missing reply sends the whole bundle again */
    c->cloud_info_missing = 1 << RMAKER_CLOUD_EVENT_FLAG_POS_getGroupInfo;
    bridge_internal_test_run_cloud_info_retry();
    int resent_sends = s_publish_count;
    uint16_t resent = bridge_internal_child_cloud_info_missing(c);

    /* Only a reply on the current connection counts */
    uint32_t gen = esp_rmaker_core_connection_gen();
    esp_rmaker_core_next_connection_gen();
    cloud_manager_internal_dispatch_payload(ctx, gen, reply, sizeof(reply) - 1);
    uint16_t after_stale = bridge_internal_child_cloud_info_missing(c);
    cloud_manager_internal_dispatch_payload(ctx, esp_rmaker_core_connection_gen(), reply, sizeof(reply) - 1);
    uint16_t after_fresh = bridge_internal_child_cloud_info_missing(c);

    /* Every reply arrived, so no send */
    c->cloud_info_missing = 0;
    int before_done = s_publish_count;
    bridge_internal_test_run_cloud_info_retry();
    int done_sends = s_publish_count - before_done;

    /* An uncommitted child gets no send */
    c->devices_committed = false;
    c->cloud_info_missing = 1 << RMAKER_CLOUD_EVENT_FLAG_POS_getGroupInfo;
    bridge_internal_test_run_cloud_info_retry();
    uint16_t uncommitted = bridge_internal_child_cloud_info_missing(c);

    esp_rmaker_runtime_gate_set_active(false);
    esp_rmaker_mqtt_impl = saved_impl;
    __teardown();

    TEST_ASSERT_EQUAL_INT(0, idle_sends);
    TEST_ASSERT_EQUAL_INT(1, resent_sends);
    TEST_ASSERT_EQUAL_HEX16(bundle, resent);
    TEST_ASSERT_EQUAL_HEX16(bundle, after_stale);
    TEST_ASSERT_EQUAL_HEX16(bundle & ~(1 << RMAKER_CLOUD_EVENT_FLAG_POS_getGroupInfo), after_fresh);
    TEST_ASSERT_EQUAL_INT(0, done_sends);
    TEST_ASSERT_EQUAL_HEX16(1 << RMAKER_CLOUD_EVENT_FLAG_POS_getGroupInfo, uncommitted);
}

static osal_err_t __publish_ok(osal_mqtt_event_loop_channel_t *channel, const char *topic, size_t topic_len,
                               void *data, size_t data_len, osal_mqtt_QoS_t qos, bool retain)
{
    (void)channel; (void)topic; (void)topic_len; (void)data; (void)data_len; (void)qos; (void)retain;
    return OSAL_ERR_OK;
}

void test_bridge_accessors_remove_child_on_work_queue(void)
{
    __setup();
    esp_rmaker_bridge_child_handle_t a = bridge_internal_test_seed_child("A", "lid_a", "test--A");
    esp_rmaker_bridge_child_handle_t b = bridge_internal_test_seed_child("B", "lid_b", "test--B");
    TEST_ASSERT_NOT_NULL(a);
    TEST_ASSERT_NOT_NULL(b);
    osal_mqtt_impl_t saved_impl = esp_rmaker_mqtt_impl;
    esp_rmaker_runtime_gate_set_active(true);

    /* A failed publish keeps the child, so that the app can remove it again */
    a->state = ESP_RMAKER_BRIDGE_CHILD_STATE_REMOVING;
    esp_rmaker_mqtt_impl.publish = __publish_count;
    bridge_internal_test_run_remove_child("lid_a");
    bool kept_on_failure = bridge_internal_find_by_local_id("lid_a") == a;
    bool pending_after_failure = a->state == ESP_RMAKER_BRIDGE_CHILD_STATE_REMOVING;

    /* A sent remove frees the slot */
    a->state = ESP_RMAKER_BRIDGE_CHILD_STATE_REMOVING;
    esp_rmaker_mqtt_impl.publish = __publish_ok;
    bridge_internal_test_run_remove_child("lid_a");
    bool freed = bridge_internal_find_by_local_id("lid_a") == NULL;

    /* A task for a child that does not wait for its remove does nothing */
    bridge_internal_test_run_remove_child("lid_b");
    bool other_kept = bridge_internal_find_by_local_id("lid_b") == b;
    esp_rmaker_bridge_child_cloud_state_t other_state = b->cloud_state;

    esp_rmaker_runtime_gate_set_active(false);
    esp_rmaker_mqtt_impl = saved_impl;
    __teardown();

    TEST_ASSERT_TRUE(kept_on_failure);
    TEST_ASSERT_FALSE(pending_after_failure);
    TEST_ASSERT_TRUE(freed);
    TEST_ASSERT_TRUE(other_kept);
    TEST_ASSERT_EQUAL(ESP_RMAKER_BRIDGE_CHILD_REGISTERED, other_state);
}

/* find_by_thing_name / find_by_local_id round-trip *************************/

void test_bridge_accessors_find_by_thing_name_and_local_id(void)
{
    __setup();
    esp_rmaker_bridge_child_handle_t seeded =
        bridge_internal_test_seed_child("A", "lid_a", "test--A");
    TEST_ASSERT_NOT_NULL(seeded);

    /* Positive lookups round-trip to the same handle. */
    TEST_ASSERT_EQUAL_PTR(seeded, bridge_internal_find_by_thing_name("test--A"));
    TEST_ASSERT_EQUAL_PTR(seeded, bridge_internal_find_by_local_id("lid_a"));

    /* Negative lookups. */
    TEST_ASSERT_NULL(bridge_internal_find_by_thing_name("nope"));
    TEST_ASSERT_NULL(bridge_internal_find_by_local_id("nope"));
    TEST_ASSERT_NULL(bridge_internal_find_by_thing_name(NULL));
    TEST_ASSERT_NULL(bridge_internal_find_by_local_id(NULL));

    /* After tear-down both lookups miss. */
    bridge_internal_deinit();
    TEST_ASSERT_NULL(bridge_internal_find_by_thing_name("test--A"));
    TEST_ASSERT_NULL(bridge_internal_find_by_local_id("lid_a"));

    __teardown();
}

/* Slot pool exhaustion behaviour *******************************************/

void test_bridge_accessors_slot_pool_exhaustion(void)
{
    __setup();

    /* Fill the pool. Use a different local_id per slot. */
    char suffix[8];
    char lid[16];
    char tn[24];
    size_t seeded_count = 0;
    for (size_t i = 0; i < (size_t)CONFIG_ESP_RMAKER_NEO_BRIDGE_MAX_CHILDREN; i++) {
        snprintf(suffix, sizeof(suffix), "S%zu", i);
        snprintf(lid, sizeof(lid), "lid_%zu", i);
        snprintf(tn, sizeof(tn), "test--%zu", i);
        if (bridge_internal_test_seed_child(suffix, lid, tn)) {
            seeded_count++;
        }
    }
    TEST_ASSERT_EQUAL_size_t((size_t)CONFIG_ESP_RMAKER_NEO_BRIDGE_MAX_CHILDREN, seeded_count);

    /* One-past-the-end fails (pool exhausted). */
    TEST_ASSERT_NULL(bridge_internal_test_seed_child("X", "lid_overflow", "test--X"));

    /* Duplicate local_id rejected even with room. */
    bridge_internal_deinit();
    TEST_ASSERT_NOT_NULL(bridge_internal_test_seed_child("A", "shared", "test--A"));
    TEST_ASSERT_NULL(bridge_internal_test_seed_child("B", "shared", "test--B"));

    __teardown();
}

/* Seed-child validates suffix + non-NULL args *******************************/

void test_bridge_accessors_seed_child_arg_validation(void)
{
    __setup();
    /* NULL args. */
    TEST_ASSERT_NULL(bridge_internal_test_seed_child(NULL, "lid", "tn"));
    TEST_ASSERT_NULL(bridge_internal_test_seed_child("A", NULL, "tn"));
    TEST_ASSERT_NULL(bridge_internal_test_seed_child("A", "lid", NULL));

    /* Suffix rejected by validator. */
    TEST_ASSERT_NULL(bridge_internal_test_seed_child("has-hyphen", "lid", "tn"));
    TEST_ASSERT_NULL(bridge_internal_test_seed_child("", "lid", "tn"));

    __teardown();
}

/* Lookups and iterators before init ****************************************/

static esp_rmaker_error_t __count_child(esp_rmaker_bridge_child_handle_t child, void *priv)
{
    (void)child;
    (*(int *)priv)++;
    return ESP_RMAKER_OK;
}

static esp_rmaker_error_t __count_node(const esp_rmaker_node_t *node, void *priv)
{
    (void)node;
    (*(int *)priv)++;
    return ESP_RMAKER_OK;
}

void test_bridge_accessors_before_init(void)
{
    __setup();
    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, bridge_internal_test_free_pool());
    TEST_ASSERT_NULL(bridge_internal_find_by_thing_name("tn"));
    TEST_ASSERT_NULL(bridge_internal_find_by_local_id("lid"));
    TEST_ASSERT_NULL(bridge_internal_find_by_nvs_key("0123456789abcd"));

    int visits = 0;
    bridge_internal_for_each_registered_child(__count_child, &visits);
    bridge_internal_for_each_registered_node(__count_node, &visits);
    TEST_ASSERT_EQUAL(0, visits);

    __teardown();
}

/* Topic parser: extended edge cases ****************************************/

void test_bridge_parse_child_from_from_cloud_topic_edge_cases(void)
{
    char child[64];

    /* Empty child segment ("//"). */
    const char *t1 = "rainmaker/bridges/brdg/children//from_cloud";
    TEST_ASSERT_EQUAL(-1, bridge_internal_parse_child_from_from_cloud_topic(t1, strlen(t1), child, sizeof(child)));

    /* Trailing slash on the child segment - parsed as empty. */
    const char *t2 = "rainmaker/bridges/brdg/children/A/"; /* incomplete; still parses A */
    int n = bridge_internal_parse_child_from_from_cloud_topic(t2, strlen(t2), child, sizeof(child));
    TEST_ASSERT_GREATER_THAN(0, n);
    TEST_ASSERT_EQUAL_STRING("A", child);

    /* Exact-size buffer: child len = 7 (brdg--A) + NUL = 8. */
    const char *t3 = "rainmaker/bridges/brdg/children/brdg--A/from_cloud";
    char exact_too_small[7]; /* not enough for "brdg--A" + NUL */
    TEST_ASSERT_EQUAL(-1, bridge_internal_parse_child_from_from_cloud_topic(t3, strlen(t3), exact_too_small, sizeof(exact_too_small)));
    char exact_ok[8];
    n = bridge_internal_parse_child_from_from_cloud_topic(t3, strlen(t3), exact_ok, sizeof(exact_ok));
    TEST_ASSERT_GREATER_THAN(0, n);
    TEST_ASSERT_EQUAL_STRING("brdg--A", exact_ok);

    /* topic_len shorter than the actual string truncates parsing. */
    const char *t4 = "rainmaker/bridges/brdg/children/brdg--A/from_cloud";
    /* Pass length up to the start of '/from_cloud' - child should still parse. */
    n = bridge_internal_parse_child_from_from_cloud_topic(t4, strlen("rainmaker/bridges/brdg/children/brdg--A"),
            child, sizeof(child));
    TEST_ASSERT_GREATER_THAN(0, n);
    TEST_ASSERT_EQUAL_STRING("brdg--A", child);

    /* Truncated mid-child (no terminating slash) - parses what's there. */
    n = bridge_internal_parse_child_from_from_cloud_topic(t4, strlen("rainmaker/bridges/brdg/children/brdg-"),
            child, sizeof(child));
    TEST_ASSERT_GREATER_THAN(0, n);
    TEST_ASSERT_EQUAL_STRING("brdg-", child);
}

void test_bridge_parse_child_and_shadow_from_params_topic_edge_cases(void)
{
    char child[64];
    char shadow[64];

    /* Multiple subgroups in the shadow name. */
    const char *t1 = "rainmaker/bridges/brdg/children/brdg--A/user/params-grp-sg1-sg2-sg3/params";
    int n = bridge_internal_parse_child_and_shadow_from_params_topic(t1, strlen(t1),
            child, sizeof(child), shadow, sizeof(shadow));
    TEST_ASSERT_GREATER_THAN(0, n);
    TEST_ASSERT_EQUAL_STRING("brdg--A", child);
    TEST_ASSERT_EQUAL_STRING("params-grp-sg1-sg2-sg3", shadow);

    /* Wrong tail (/notify instead of /params) rejected. */
    const char *t2 = "rainmaker/bridges/brdg/children/brdg--A/user/params-grp/notify";
    TEST_ASSERT_EQUAL(-1, bridge_internal_parse_child_and_shadow_from_params_topic(t2, strlen(t2),
                      child, sizeof(child), shadow, sizeof(shadow)));

    /* Truncated tail (/param missing trailing 's') rejected. */
    const char *t3 = "rainmaker/bridges/brdg/children/brdg--A/user/params-grp/param";
    TEST_ASSERT_EQUAL(-1, bridge_internal_parse_child_and_shadow_from_params_topic(t3, strlen(t3),
                      child, sizeof(child), shadow, sizeof(shadow)));

    /* Empty shadow segment. */
    const char *t4 = "rainmaker/bridges/brdg/children/brdg--A/user//params";
    TEST_ASSERT_EQUAL(-1, bridge_internal_parse_child_and_shadow_from_params_topic(t4, strlen(t4),
                      child, sizeof(child), shadow, sizeof(shadow)));

    /* Buffer too small for the shadow. */
    const char *t5 = "rainmaker/bridges/brdg/children/brdg--A/user/params-LongGroupName-LongSubGroup/params";
    char small_shadow[8];
    TEST_ASSERT_EQUAL(-1, bridge_internal_parse_child_and_shadow_from_params_topic(t5, strlen(t5),
                      child, sizeof(child), small_shadow, sizeof(small_shadow)));

    /* Null pointer guards. */
    const char *t6 = "rainmaker/bridges/brdg/children/brdg--A/user/params-grp/params";
    TEST_ASSERT_EQUAL(-1, bridge_internal_parse_child_and_shadow_from_params_topic(NULL, 0,
                      child, sizeof(child), shadow, sizeof(shadow)));
    TEST_ASSERT_EQUAL(-1, bridge_internal_parse_child_and_shadow_from_params_topic(t6, strlen(t6),
                      NULL, sizeof(child), shadow, sizeof(shadow)));
    TEST_ASSERT_EQUAL(-1, bridge_internal_parse_child_and_shadow_from_params_topic(t6, strlen(t6),
                      child, sizeof(child), NULL, sizeof(shadow)));
    TEST_ASSERT_EQUAL(-1, bridge_internal_parse_child_and_shadow_from_params_topic(t6, strlen(t6),
                      child, 0, shadow, sizeof(shadow)));
    TEST_ASSERT_EQUAL(-1, bridge_internal_parse_child_and_shadow_from_params_topic(t6, strlen(t6),
                      child, sizeof(child), shadow, 0));
}

/* Suffix validator: extended *********************************************/

void test_bridge_suffix_validator_extended(void)
{
    /* Every disallowed punctuation char rejected. */
    const char *bad[] = {
        "a.b", "a-b", "a+b", "a/b", "a\\b", "a:b", "a;b", "a,b",
        "a@b", "a#b", "a$b", "a%b", "a^b", "a&b", "a*b", "a(b",
        "a)b", "a=b", "a[b", "a]b", "a{b", "a}b", "a|b", "a\"b",
        "a'b", "a`b", "a~b", "a!b", "a?b", "a<b", "a>b", "a b",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        TEST_ASSERT_FALSE_MESSAGE(bridge_internal_valid_suffix(bad[i]), bad[i]);
    }

    /* Only digits / only underscore accepted. */
    TEST_ASSERT_TRUE(bridge_internal_valid_suffix("0000"));
    TEST_ASSERT_TRUE(bridge_internal_valid_suffix("____"));
    TEST_ASSERT_TRUE(bridge_internal_valid_suffix("_"));

    /* Boundary lengths. */
    TEST_ASSERT_TRUE(bridge_internal_valid_suffix("01234567890123456789012345678901")); /* 32 */
    TEST_ASSERT_FALSE(bridge_internal_valid_suffix("012345678901234567890123456789012")); /* 33 */
}

#endif /* CONFIG_ESP_RMAKER_NEO_BRIDGE_ENABLE */
