/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file test_bridge.c
 * @brief Unit tests for the bridge subsystem.
 *
 * Covers pure helpers that do not depend on a live MQTT connection:
 *   - Bridge-specific MQTT topic builders.
 *   - Suffix validator.
 *   - Topic parsers for Rule-A and Rule-B rewritten topics.
 *   - Public API argument validation (rejects bad input without
 *     touching the cloud).
 *   - Bridge event payloads, with a publish spy.
 */

#include "unity.h"
#include "test_rmaker_neo_prototypes.h"

#include "sdkconfig.h"

#include "esp_rmaker_bridge.h"
#include "bridge/bridge_internal.h"
#include "network/mqtt_topics.h"
#include "local_config.h"
#include "esp_rmaker_runtime_gate.h"

#include "esp_rmaker_core.h"
#include "esp_rmaker_event_loop.h"
#include "esp_rmaker_mqtt_impl.h"
#include "osal_event_group.h"
#include "osal_event_loop.h"
#include "osal_ticks.h"

#include <string.h>
#include <stdio.h>

/* Topic builders ************************************************************/

void test_bridge_topic_group_control_subgroup_wildcard(void)
{
    char buf[MQTT_TOPIC_BUFFER_SIZE];
    int len = esp_rmaker_mqtt_topic_group_control_subgroup_wildcard(buf, sizeof(buf), "grpX");
    TEST_ASSERT_GREATER_THAN(0, len);
    TEST_ASSERT_EQUAL_STRING("rainmaker/nodes/groups/grpX/subgroups/+/control", buf);

    /* NULL / empty primary rejected. */
    TEST_ASSERT_EQUAL(-1, esp_rmaker_mqtt_topic_group_control_subgroup_wildcard(buf, sizeof(buf), NULL));
    TEST_ASSERT_EQUAL(-1, esp_rmaker_mqtt_topic_group_control_subgroup_wildcard(buf, sizeof(buf), ""));
    TEST_ASSERT_EQUAL(-1, esp_rmaker_mqtt_topic_group_control_subgroup_wildcard(NULL, sizeof(buf), "grpX"));
    TEST_ASSERT_EQUAL(-1, esp_rmaker_mqtt_topic_group_control_subgroup_wildcard(buf, 0, "grpX"));
}

void test_bridge_topic_bridges_to_cloud(void)
{
    esp_rmaker_local_config_init();
    char *thing = NULL;
    if (esp_rmaker_credentials_get_thing_name(&thing) != ESP_RMAKER_OK || thing == NULL) {
        /* No factory NVS in this test environment - same skip path as
         * test_mqtt_topics_basic. The topic builders are exercised
         * indirectly by the cloud-connected integration tests. */
        TEST_IGNORE_MESSAGE("Thing name unavailable (no factory NVS); skipping");
        return;
    }

    char buf[MQTT_TOPIC_BUFFER_SIZE];
    char expected[MQTT_TOPIC_BUFFER_SIZE];

    int len = esp_rmaker_mqtt_topic_bridges_to_cloud(buf, sizeof(buf));
    TEST_ASSERT_GREATER_THAN(0, len);
#if CONFIG_ESP_RMAKER_NEO_MQTT_USE_BASIC_INGEST_TOPICS
    snprintf(expected, sizeof(expected), "$aws/rules/bridge_to_cloud_rule/rainmaker/bridges/%s/to_cloud", thing);
#else
    snprintf(expected, sizeof(expected), "rainmaker/bridges/%s/to_cloud", thing);
#endif
    TEST_ASSERT_EQUAL_STRING(expected, buf);

    len = esp_rmaker_mqtt_topic_bridges_children_from_cloud_filter(buf, sizeof(buf));
    TEST_ASSERT_GREATER_THAN(0, len);
    snprintf(expected, sizeof(expected), "rainmaker/bridges/%s/children/+/from_cloud", thing);
    TEST_ASSERT_EQUAL_STRING(expected, buf);

    len = esp_rmaker_mqtt_topic_bridges_children_params_filter(buf, sizeof(buf));
    TEST_ASSERT_GREATER_THAN(0, len);
    snprintf(expected, sizeof(expected), "rainmaker/bridges/%s/children/+/user/+/params", thing);
    TEST_ASSERT_EQUAL_STRING(expected, buf);

    free(thing);
}

/* Inline ops impl for the test (writes a fixed thing name + group info). */
typedef struct {
    const char *thing_name;
    const char *group_info;
} __test_priv_t;

static int __test_write_thing_name(void *priv, char *buf, size_t buf_size)
{
    __test_priv_t *p = (__test_priv_t *)priv;
    int written = snprintf(buf, buf_size, "%s", p->thing_name);
    return (written > 0 && (size_t)written < buf_size) ? written : -1;
}

static int __test_write_group_info_str(void *priv, char *buf, size_t buf_size)
{
    __test_priv_t *p = (__test_priv_t *)priv;
    int written = snprintf(buf, buf_size, "%s", p->group_info ? p->group_info : "");
    return (written >= 0 && (size_t)written < buf_size) ? written : -1;
}

static const esp_rmaker_topic_ops_t __test_ops = {
    .write_thing_name = __test_write_thing_name,
    .write_group_info_str = __test_write_group_info_str,
};

void test_bridge_topic_child_shadow_updates(void)
{
    char buf[MQTT_TOPIC_BUFFER_SIZE];
    int len;
    __test_priv_t priv = { .thing_name = "br--A", .group_info = "grp-s1" };
    esp_rmaker_topic_ctx_t ctx = { .ops = &__test_ops, .priv = &priv };

    len = esp_rmaker_mqtt_topic_params_named_shadow_update(&ctx, buf, sizeof(buf));
    TEST_ASSERT_GREATER_THAN(0, len);
    TEST_ASSERT_EQUAL_STRING("$aws/things/br--A/shadow/name/params-grp-s1/update", buf);

    /* Empty group info permitted. */
    priv.group_info = "";
    len = esp_rmaker_mqtt_topic_params_named_shadow_update(&ctx, buf, sizeof(buf));
    TEST_ASSERT_GREATER_THAN(0, len);
    TEST_ASSERT_EQUAL_STRING("$aws/things/br--A/shadow/name/params-/update", buf);

    /* iparams topic is group-info-independent. */
    len = esp_rmaker_mqtt_topic_params_indexed_shadow_update(&ctx, buf, sizeof(buf));
    TEST_ASSERT_GREATER_THAN(0, len);
    TEST_ASSERT_EQUAL_STRING("$aws/things/br--A/shadow/name/iparams/update", buf);
}

/* Suffix validator **********************************************************/

void test_bridge_suffix_validator(void)
{
    /* Accepted forms. */
    TEST_ASSERT_TRUE(bridge_internal_valid_suffix("A"));
    TEST_ASSERT_TRUE(bridge_internal_valid_suffix("a"));
    TEST_ASSERT_TRUE(bridge_internal_valid_suffix("0"));
    TEST_ASSERT_TRUE(bridge_internal_valid_suffix("abc_123"));
    TEST_ASSERT_TRUE(bridge_internal_valid_suffix("UPPER_lower_0123456789"));
    /* 32 chars exactly. */
    TEST_ASSERT_TRUE(bridge_internal_valid_suffix("01234567890123456789012345678901"));

    /* Rejected. */
    TEST_ASSERT_FALSE(bridge_internal_valid_suffix(NULL));
    TEST_ASSERT_FALSE(bridge_internal_valid_suffix(""));
    TEST_ASSERT_FALSE(bridge_internal_valid_suffix("has-hyphen")); /* hyphen disallowed */
    TEST_ASSERT_FALSE(bridge_internal_valid_suffix("has.dot"));
    TEST_ASSERT_FALSE(bridge_internal_valid_suffix("has space"));
    TEST_ASSERT_FALSE(bridge_internal_valid_suffix("has/slash"));
    /* 33 chars too long. */
    TEST_ASSERT_FALSE(bridge_internal_valid_suffix("012345678901234567890123456789012"));
}

/* Topic parsers *************************************************************/

void test_bridge_parse_child_from_from_cloud_topic(void)
{
    char child[64];
    const char *topic = "rainmaker/bridges/brdg/children/brdg--A/from_cloud";
    int n = bridge_internal_parse_child_from_from_cloud_topic(topic, strlen(topic), child, sizeof(child));
    TEST_ASSERT_GREATER_THAN(0, n);
    TEST_ASSERT_EQUAL_STRING("brdg--A", child);

    /* Multi-segment child name with hyphens / underscores. */
    topic = "rainmaker/bridges/brdg/children/brdg--abc_123/from_cloud";
    n = bridge_internal_parse_child_from_from_cloud_topic(topic, strlen(topic), child, sizeof(child));
    TEST_ASSERT_GREATER_THAN(0, n);
    TEST_ASSERT_EQUAL_STRING("brdg--abc_123", child);

    /* Malformed: too few segments. */
    topic = "rainmaker/bridges/brdg";
    TEST_ASSERT_EQUAL(-1, bridge_internal_parse_child_from_from_cloud_topic(topic, strlen(topic), child, sizeof(child)));

    /* Buffer too small. */
    topic = "rainmaker/bridges/brdg/children/brdg--ALONGCHILDNAME/from_cloud";
    char small[4];
    TEST_ASSERT_EQUAL(-1, bridge_internal_parse_child_from_from_cloud_topic(topic, strlen(topic), small, sizeof(small)));

    /* Null pointer guards. */
    TEST_ASSERT_EQUAL(-1, bridge_internal_parse_child_from_from_cloud_topic(NULL, 0, child, sizeof(child)));
    TEST_ASSERT_EQUAL(-1, bridge_internal_parse_child_from_from_cloud_topic(topic, strlen(topic), NULL, sizeof(child)));
    TEST_ASSERT_EQUAL(-1, bridge_internal_parse_child_from_from_cloud_topic(topic, strlen(topic), child, 0));
}

void test_bridge_parse_child_and_shadow_from_params_topic(void)
{
    char child[64];
    char shadow[64];
    const char *topic = "rainmaker/bridges/brdg/children/brdg--A/user/params-grp/params";
    int n = bridge_internal_parse_child_and_shadow_from_params_topic(topic, strlen(topic),
            child, sizeof(child), shadow, sizeof(shadow));
    TEST_ASSERT_GREATER_THAN(0, n);
    TEST_ASSERT_EQUAL_STRING("brdg--A", child);
    TEST_ASSERT_EQUAL_STRING("params-grp", shadow);

    /* With subgroup. */
    topic = "rainmaker/bridges/brdg/children/brdg--XYZ/user/params-grp-sg1/params";
    n = bridge_internal_parse_child_and_shadow_from_params_topic(topic, strlen(topic),
            child, sizeof(child), shadow, sizeof(shadow));
    TEST_ASSERT_GREATER_THAN(0, n);
    TEST_ASSERT_EQUAL_STRING("brdg--XYZ", child);
    TEST_ASSERT_EQUAL_STRING("params-grp-sg1", shadow);

    /* Malformed: missing /params suffix. */
    topic = "rainmaker/bridges/brdg/children/brdg--A/user/params-grp";
    TEST_ASSERT_EQUAL(-1, bridge_internal_parse_child_and_shadow_from_params_topic(topic, strlen(topic),
                      child, sizeof(child), shadow, sizeof(shadow)));

    /* Malformed: too few segments. */
    topic = "rainmaker/bridges/brdg";
    TEST_ASSERT_EQUAL(-1, bridge_internal_parse_child_and_shadow_from_params_topic(topic, strlen(topic),
                      child, sizeof(child), shadow, sizeof(shadow)));
}

/* Public API argument validation ********************************************/

void test_bridge_public_api_arg_validation(void)
{
    osal_event_loop_create_default();

    /* Without init, public API must reject. */
    TEST_ASSERT_EQUAL(ESP_RMAKER_INVALID_STATE,
                      esp_rmaker_bridge_add_child("A", "id-1"));
    TEST_ASSERT_EQUAL(ESP_RMAKER_INVALID_STATE,
                      esp_rmaker_bridge_remove_child(NULL));
    TEST_ASSERT_EQUAL(ESP_RMAKER_INVALID_STATE,
                      esp_rmaker_bridge_child_mark_online(NULL, true));

    /* init is idempotent. */
    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, bridge_internal_init());
    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, bridge_internal_init());

    /* Bad suffix / local_id rejected without attempting publish. */
    TEST_ASSERT_EQUAL(ESP_RMAKER_INVALID_ARG,
                      esp_rmaker_bridge_add_child(NULL, "id"));
    TEST_ASSERT_EQUAL(ESP_RMAKER_INVALID_ARG,
                      esp_rmaker_bridge_add_child("", "id"));
    TEST_ASSERT_EQUAL(ESP_RMAKER_INVALID_ARG,
                      esp_rmaker_bridge_add_child("bad-hyphen", "id"));
    TEST_ASSERT_EQUAL(ESP_RMAKER_INVALID_ARG,
                      esp_rmaker_bridge_add_child("A", NULL));
    TEST_ASSERT_EQUAL(ESP_RMAKER_INVALID_ARG,
                      esp_rmaker_bridge_add_child("A", ""));

    /* A local_id longer than an event field can hold is rejected. */
    char long_id[ESP_RMAKER_BRIDGE_LOCAL_ID_BUF_SIZE + 1];
    memset(long_id, 'x', sizeof(long_id) - 1);
    long_id[sizeof(long_id) - 1] = '\0';
    TEST_ASSERT_EQUAL(ESP_RMAKER_INVALID_ARG,
                      esp_rmaker_bridge_add_child("A", long_id));

    /* remove_child on NULL handle. */
    TEST_ASSERT_EQUAL(ESP_RMAKER_INVALID_ARG,
                      esp_rmaker_bridge_remove_child(NULL));

    /* mark_online on NULL handle. */
    TEST_ASSERT_EQUAL(ESP_RMAKER_INVALID_ARG,
                      esp_rmaker_bridge_child_mark_online(NULL, true));

    /* Introspection of NULL handle is NULL. */
    TEST_ASSERT_NULL(esp_rmaker_bridge_child_thing_name(NULL));
    TEST_ASSERT_NULL(esp_rmaker_bridge_child_bridge_local_id(NULL));

    osal_event_loop_delete_default();
}

/* Bridge event capture ******************************************************/

#define TEST_BR_EV_ADDED      (1 << 0)
#define TEST_BR_EV_REMOVED    (1 << 1)
#define TEST_BR_EV_ADD_FAILED (1 << 2)
#define TEST_BR_EV_WAIT_TICKS osal_ticks_from_ms(2000)

static osal_event_group_handle_t __br_events;
static esp_rmaker_event_bridge_child_removed_t __br_removed_event;
static char __br_spy_payload[512];
static int __br_spy_count;

static osal_err_t __br_spy_publish(osal_mqtt_event_loop_channel_t *channel, const char *topic, size_t topic_len,
                                   void *data, size_t data_len, osal_mqtt_QoS_t qos, bool retain)
{
    (void)channel;
    (void)topic;
    (void)topic_len;
    (void)qos;
    (void)retain;
    __br_spy_count++;
    __br_spy_payload[0] = '\0';
    if (data != NULL && data_len < sizeof(__br_spy_payload)) {
        memcpy(__br_spy_payload, data, data_len);
        __br_spy_payload[data_len] = '\0';
    }
    return OSAL_ERR_OK;
}

static void __br_event_handler(void *arg, osal_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    if (id == RMAKER_EVENT_BRIDGE_CHILD_ADDED) {
        osal_event_group_set_bits(__br_events, TEST_BR_EV_ADDED);
    } else if (id == RMAKER_EVENT_BRIDGE_CHILD_REMOVED) {
        /* The SDK freed the child before this runs, so the strings must be inside the event. */
        memcpy(&__br_removed_event, data, sizeof(__br_removed_event));
        osal_event_group_set_bits(__br_events, TEST_BR_EV_REMOVED);
    } else if (id == RMAKER_EVENT_BRIDGE_CHILD_ADD_FAILED) {
        osal_event_group_set_bits(__br_events, TEST_BR_EV_ADD_FAILED);
    }
}

void test_bridge_removed_event_carries_strings(void)
{
    memset(&__br_removed_event, 0, sizeof(__br_removed_event));
    osal_event_loop_create_default();
    bridge_internal_deinit();
    esp_rmaker_config_t config = { .enable_time_sync = false };
    esp_rmaker_node_t *node = esp_rmaker_node_init(&config, "tnode", "ttype");
    TEST_ASSERT_NOT_NULL(node);
    esp_rmaker_bridge_child_handle_t child = bridge_internal_test_seed_child("ev", "lid-ev", "parent--ev");
    TEST_ASSERT_NOT_NULL(child);

    __br_events = osal_event_group_create();
    TEST_ASSERT_NOT_NULL(__br_events);
    osal_event_handler_register(RMAKER_EVENT, OSAL_EVENT_ID_ANY, __br_event_handler, NULL);

    /* Capture phase: nothing may assert until the real impl is restored. */
    osal_mqtt_impl_t saved_impl = esp_rmaker_mqtt_impl;
    esp_rmaker_mqtt_impl.publish = __br_spy_publish;
    __br_spy_count = 0;
    esp_rmaker_error_t remove_err = esp_rmaker_bridge_remove_child(child);
    /* Run the queued remove, as the work queue does */
    esp_rmaker_runtime_gate_set_active(true);
    bridge_internal_test_run_remove_child("lid-ev");
    esp_rmaker_runtime_gate_set_active(false);
    esp_rmaker_mqtt_impl = saved_impl;

    osal_event_group_bits_t bits = osal_event_group_wait_bits(__br_events, TEST_BR_EV_REMOVED, false, true,
                                   TEST_BR_EV_WAIT_TICKS);
    esp_rmaker_event_bridge_child_removed_t removed = __br_removed_event;

    /* Tear down before asserting - see test_notify_send_push_routes_by_update_id. */
    osal_event_handler_unregister(RMAKER_EVENT, OSAL_EVENT_ID_ANY, __br_event_handler);
    osal_event_group_delete(__br_events);
    __br_events = NULL;
    esp_rmaker_node_deinit(node);
    bridge_internal_deinit();
    osal_event_loop_delete_default();

    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, remove_err);
    TEST_ASSERT_EQUAL(1, __br_spy_count);
    TEST_ASSERT_TRUE(bits & TEST_BR_EV_REMOVED);
    TEST_ASSERT_EQUAL_STRING("lid-ev", removed.bridge_local_id);
    TEST_ASSERT_EQUAL_STRING("parent--ev", removed.child_thing_name);
}
