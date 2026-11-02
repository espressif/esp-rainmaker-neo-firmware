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
 *   - Remove during a pending add, with a publish spy and injected bridgeAcks.
 *   - Expiry of a pending add that gets no bridgeAck.
 *   - Local create before the cloud, and the registration job: gate, backoff, holds and cap.
 */

#include "unity.h"
#include "test_rmaker_neo_prototypes.h"

#include "sdkconfig.h"

#include "esp_rmaker_bridge.h"
#include "bridge/bridge_internal.h"
#include "core_internal.h"
#include "network/mqtt_topics.h"
#include "local_config.h"
#include "esp_rmaker_runtime_gate.h"
#include "node_internal.h"
#include "bridge/bridge_child_scheds_nvs.h"
#include "services/schedules.h"

#include "esp_rmaker_core.h"
#include "esp_rmaker_event_loop.h"
#include "esp_rmaker_mqtt_impl.h"
#include "json_parser.h"
#include "osal_event_group.h"
#include "osal_event_loop.h"
#include "osal_task.h"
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
    TEST_ASSERT_NULL(esp_rmaker_bridge_child_find(NULL));
    TEST_ASSERT_EQUAL(ESP_RMAKER_BRIDGE_CHILD_UNREGISTERED, esp_rmaker_bridge_child_get_cloud_state(NULL));

    /* create needs an output handle. */
    TEST_ASSERT_EQUAL(ESP_RMAKER_INVALID_ARG, esp_rmaker_bridge_child_create("A", "id", NULL));

    osal_event_loop_delete_default();
}

/* Bridge event capture ******************************************************/

#define TEST_BR_EV_ADDED      (1 << 0)
#define TEST_BR_EV_REMOVED    (1 << 1)
#define TEST_BR_EV_ADD_FAILED (1 << 2)
#define TEST_BR_EV_WAIT_TICKS osal_ticks_from_ms(2000)

static osal_event_group_handle_t __br_events;
static esp_rmaker_event_bridge_child_removed_t __br_removed_event;
static esp_rmaker_event_bridge_child_failed_t __br_failed_event;
static char __br_spy_payload[512];
static int __br_spy_count;
static int __br_spy_fail_after; /* Publishes after this count fail; 0 = none fails */

static osal_err_t __br_spy_publish(osal_mqtt_event_loop_channel_t *channel, const char *topic, size_t topic_len,
                                   void *data, size_t data_len, osal_mqtt_QoS_t qos, bool retain)
{
    (void)channel;
    (void)topic;
    (void)topic_len;
    (void)qos;
    (void)retain;
    if (__br_spy_fail_after > 0 && __br_spy_count >= __br_spy_fail_after) {
        return OSAL_ERR_FAIL;
    }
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
        memcpy(&__br_failed_event, data, sizeof(__br_failed_event));
        osal_event_group_set_bits(__br_events, TEST_BR_EV_ADD_FAILED);
    }
}

/* Opens the registration gate: cloud subscription, self group reply and a primary group */
static void __br_open_gate(void)
{
    esp_rmaker_core_subscribed_to_cloud();
    esp_rmaker_topic_ctx_self_group_confirmed(esp_rmaker_core_connection_gen());
    bridge_internal_self_group_updated(true);
}

static void __br_close_gate(void)
{
    bridge_internal_self_group_updated(false);
    esp_rmaker_topic_ctx_self_group_confirmed(0);
    esp_rmaker_core_unsubscribed_from_cloud();
}

/* Runs the registration job, as the work queue does */
static void __br_run_register(void)
{
    esp_rmaker_runtime_gate_set_active(true);
    bridge_internal_test_run_register();
    esp_rmaker_runtime_gate_set_active(false);
}

/* Starts a node and the bridge with a publish spy; nothing may assert until __br_end */
static esp_rmaker_node_t *__br_begin(osal_mqtt_impl_t *saved_impl)
{
    memset(&__br_removed_event, 0, sizeof(__br_removed_event));
    memset(&__br_failed_event, 0, sizeof(__br_failed_event));
    osal_event_loop_create_default();
    bridge_internal_deinit();
    esp_rmaker_config_t config = { .enable_time_sync = false };
    esp_rmaker_node_t *node = esp_rmaker_node_init(&config, "tnode", "ttype");
    TEST_ASSERT_NOT_NULL(node);
    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, bridge_internal_init());

    __br_events = osal_event_group_create();
    TEST_ASSERT_NOT_NULL(__br_events);
    osal_event_handler_register(RMAKER_EVENT, OSAL_EVENT_ID_ANY, __br_event_handler, NULL);

    *saved_impl = esp_rmaker_mqtt_impl;
    esp_rmaker_mqtt_impl.publish = __br_spy_publish;
    __br_spy_count = 0;
    __br_spy_fail_after = 0;
    return node;
}

/* Restores the real publish, waits for the events in wait_bits and tears down; returns the event bits */
static osal_event_group_bits_t __br_end(esp_rmaker_node_t *node, const osal_mqtt_impl_t *saved_impl,
                                        osal_event_group_bits_t wait_bits)
{
    esp_rmaker_mqtt_impl = *saved_impl;
    __br_spy_fail_after = 0;
    __br_close_gate();
    osal_event_group_bits_t bits = wait_bits ?
                                   osal_event_group_wait_bits(__br_events, wait_bits, false, false, TEST_BR_EV_WAIT_TICKS) :
                                   osal_event_group_get_bits(__br_events);

    /* Tear down before asserting - see test_notify_send_push_routes_by_update_id. */
    osal_event_handler_unregister(RMAKER_EVENT, OSAL_EVENT_ID_ANY, __br_event_handler);
    osal_event_group_delete(__br_events);
    __br_events = NULL;
    esp_rmaker_node_deinit(node);
    bridge_internal_deinit();
    osal_event_loop_delete_default();
    return bits;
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

/* Remove during a pending add ***********************************************/

/* Copies the string value of key in the last spied publish into out. */
static bool __br_spy_field(const char *key, char *out, size_t out_size)
{
    char pattern[32];
    snprintf(pattern, sizeof(pattern), "\"%s\":\"", key);
    const char *start = strstr(__br_spy_payload, pattern);
    if (!start) {
        return false;
    }
    key = start + strlen(pattern);
    const char *end = strchr(key, '"');
    if (!end || (size_t)(end - key) >= out_size) {
        return false;
    }
    memcpy(out, key, end - key);
    out[end - key] = '\0';
    return true;
}

static bool __br_spy_request_id(char *out, size_t out_size)
{
    return __br_spy_field("request_id", out, out_size);
}

static void __br_inject_ack(const char *ack_json)
{
    jparse_ctx_t jctx;
    if (json_parse_start(&jctx, ack_json, strlen(ack_json)) == 0) {
        (void)bridge_internal_dispatch_from_cloud_event("bridgeAck", &jctx);
        json_parse_end(&jctx);
    }
}

/* Injects a bridgeAck for the last spied addChild; status "success" names the child thing */
static void __br_ack_last_add(const char *status, const char *error)
{
    char request_id[32] = {0};
    char local_id[ESP_RMAKER_BRIDGE_LOCAL_ID_BUF_SIZE] = {0};
    (void)__br_spy_request_id(request_id, sizeof(request_id));
    (void)__br_spy_field("child_local_id", local_id, sizeof(local_id));
    const char *thing = esp_rmaker_bridge_child_thing_name(esp_rmaker_bridge_child_find(local_id));
    char ack[256];
    snprintf(ack, sizeof(ack), "{\"request_id\":\"%s\",\"status\":\"%s\",\"child_node_id\":\"%s\",\"error\":\"%s\"}",
             request_id, status, thing ? thing : "", error);
    __br_inject_ack(ack);
}

typedef struct {
    esp_rmaker_error_t add_err;
    esp_rmaker_error_t remove_err;
    int publishes_before_ack;
    int publishes_after_ack;
    bool got_request_id;
    bool last_publish_names_child;
    bool child_gone;
    char thing_name[ESP_RMAKER_THING_NAME_BUFFER_SIZE];
    osal_event_group_bits_t bits;
    esp_rmaker_event_bridge_child_removed_t removed;
} __br_remove_pending_result_t;

/* Adds a child, registers it, removes it before the ack, then injects an ack with ack_status. */
static void __br_remove_during_pending_add(const char *ack_status, __br_remove_pending_result_t *r)
{
    memset(r, 0, sizeof(*r));
    osal_mqtt_impl_t saved_impl;
    esp_rmaker_node_t *node = __br_begin(&saved_impl);

    char request_id[32] = {0};
    char thing_name[128] = {0};
    r->add_err = esp_rmaker_bridge_add_child("rp", "lid-rp");
    __br_open_gate();
    __br_run_register();
    r->got_request_id = __br_spy_request_id(request_id, sizeof(request_id));
    esp_rmaker_bridge_child_handle_t child = bridge_internal_find_by_local_id("lid-rp");
    if (child && esp_rmaker_bridge_child_thing_name(child)) {
        snprintf(thing_name, sizeof(thing_name), "%s", esp_rmaker_bridge_child_thing_name(child));
    }
    r->remove_err = esp_rmaker_bridge_remove_child_by_local_id("lid-rp");
    r->publishes_before_ack = __br_spy_count;

    char ack[256];
    snprintf(ack, sizeof(ack), "{\"request_id\":\"%s\",\"status\":\"%s\",\"child_node_id\":\"%s\",\"error\":\"x\"}",
             request_id, ack_status, thing_name);
    __br_inject_ack(ack);
    r->publishes_after_ack = __br_spy_count;
    r->last_publish_names_child = thing_name[0] != '\0' && strstr(__br_spy_payload, thing_name) != NULL;
    r->child_gone = bridge_internal_find_by_local_id("lid-rp") == NULL;

    /* Events post in order, so ADDED or ADD_FAILED would arrive before REMOVED. */
    r->bits = __br_end(node, &saved_impl, TEST_BR_EV_REMOVED);
    r->removed = __br_removed_event;
    snprintf(r->thing_name, sizeof(r->thing_name), "%s", thing_name);
}

void test_bridge_remove_during_pending_add_then_ack_success(void)
{
    __br_remove_pending_result_t r;
    __br_remove_during_pending_add("success", &r);

    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, r.add_err);
    TEST_ASSERT_TRUE(r.got_request_id);
    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, r.remove_err);
    /* The remove waits for the add ack: only addChild went out. */
    TEST_ASSERT_EQUAL(1, r.publishes_before_ack);
    /* The success ack sends removeChild for the new cloud child. */
    TEST_ASSERT_EQUAL(2, r.publishes_after_ack);
    TEST_ASSERT_TRUE(r.last_publish_names_child);
    TEST_ASSERT_TRUE(r.child_gone);
    TEST_ASSERT_TRUE(r.bits & TEST_BR_EV_REMOVED);
    TEST_ASSERT_FALSE(r.bits & TEST_BR_EV_ADDED);
    TEST_ASSERT_FALSE(r.bits & TEST_BR_EV_ADD_FAILED);
    TEST_ASSERT_EQUAL_STRING("lid-rp", r.removed.bridge_local_id);
    TEST_ASSERT_EQUAL_STRING(r.thing_name, r.removed.child_thing_name);
}

void test_bridge_remove_during_pending_add_then_ack_failure(void)
{
    __br_remove_pending_result_t r;
    __br_remove_during_pending_add("failure", &r);

    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, r.add_err);
    TEST_ASSERT_TRUE(r.got_request_id);
    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, r.remove_err);
    /* No cloud child exists, so nothing more is published. */
    TEST_ASSERT_EQUAL(1, r.publishes_before_ack);
    TEST_ASSERT_EQUAL(1, r.publishes_after_ack);
    TEST_ASSERT_TRUE(r.child_gone);
    TEST_ASSERT_TRUE(r.bits & TEST_BR_EV_REMOVED);
    TEST_ASSERT_FALSE(r.bits & TEST_BR_EV_ADDED);
    TEST_ASSERT_FALSE(r.bits & TEST_BR_EV_ADD_FAILED);
    TEST_ASSERT_EQUAL_STRING("lid-rp", r.removed.bridge_local_id);
    /* The cloud never created the child, so the event has no thing name. */
    TEST_ASSERT_EQUAL_STRING("", r.removed.child_thing_name);
}

/* Pending add expiry ********************************************************/

typedef struct {
    esp_rmaker_error_t add_err;
    esp_rmaker_error_t remove_err;
    bool kept_before_expiry;
    bool child_gone;
    esp_rmaker_bridge_child_cloud_state_t state_after;
    int publishes;
    int publishes_after_backoff;
    bool last_is_remove;
    osal_event_group_bits_t bits;
    esp_rmaker_event_bridge_child_failed_t failed;
    esp_rmaker_event_bridge_child_removed_t removed;
} __br_expiry_result_t;

/* Adds a child that gets no ack, optionally removes it, then runs the sweep past the ack timeout. */
static void __br_add_then_expire(bool remove_first, __br_expiry_result_t *r)
{
    memset(r, 0, sizeof(*r));
    osal_mqtt_impl_t saved_impl;
    esp_rmaker_node_t *node = __br_begin(&saved_impl);

    r->add_err = esp_rmaker_bridge_add_child("to", "lid-to");
    __br_open_gate();
    __br_run_register();
    if (remove_first) {
        r->remove_err = esp_rmaker_bridge_remove_child_by_local_id("lid-to");
    }
    osal_tick_type_t now = osal_task_get_tick_count();
    bridge_to_cloud_expire_pending(now);
    r->kept_before_expiry = bridge_internal_find_by_local_id("lid-to") != NULL;
    bridge_to_cloud_expire_pending(now + osal_ticks_from_ms(61 * 1000));
    r->child_gone = bridge_internal_find_by_local_id("lid-to") == NULL;
    r->state_after = esp_rmaker_bridge_child_get_cloud_state(esp_rmaker_bridge_child_find("lid-to"));
    __br_run_register();
    r->publishes = __br_spy_count;
    bridge_internal_test_end_register_backoff();
    __br_run_register();
    r->publishes_after_backoff = __br_spy_count;
    r->last_is_remove = strstr(__br_spy_payload, "child_local_id") == NULL;

    r->bits = __br_end(node, &saved_impl, TEST_BR_EV_REMOVED | TEST_BR_EV_ADD_FAILED);
    r->failed = __br_failed_event;
    r->removed = __br_removed_event;
}

void test_bridge_pending_add_expires_with_timeout(void)
{
    __br_expiry_result_t r;
    __br_add_then_expire(false, &r);

    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, r.add_err);
    TEST_ASSERT_TRUE(r.kept_before_expiry);
    /* The child stays and waits for its backoff delay, then sends addChild again. */
    TEST_ASSERT_FALSE(r.child_gone);
    TEST_ASSERT_EQUAL(ESP_RMAKER_BRIDGE_CHILD_UNREGISTERED, r.state_after);
    TEST_ASSERT_EQUAL(1, r.publishes);
    TEST_ASSERT_EQUAL(2, r.publishes_after_backoff);
    TEST_ASSERT_TRUE(r.bits & TEST_BR_EV_ADD_FAILED);
    TEST_ASSERT_FALSE(r.bits & TEST_BR_EV_REMOVED);
    TEST_ASSERT_EQUAL_STRING("lid-to", r.failed.bridge_local_id);
    TEST_ASSERT_EQUAL_STRING("to", r.failed.child_suffix);
    TEST_ASSERT_EQUAL_STRING("timeout", r.failed.error);
}

void test_bridge_remove_during_pending_add_then_timeout(void)
{
    __br_expiry_result_t r;
    __br_add_then_expire(true, &r);

    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, r.add_err);
    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, r.remove_err);
    TEST_ASSERT_TRUE(r.kept_before_expiry);
    TEST_ASSERT_TRUE(r.child_gone);
    /* The cloud may have created the child before the timeout, so the SDK sends removeChild */
    TEST_ASSERT_EQUAL(2, r.publishes_after_backoff);
    TEST_ASSERT_TRUE(r.last_is_remove);
    /* The app asked for the removal, so the timeout reports REMOVED and not ADD_FAILED. */
    TEST_ASSERT_TRUE(r.bits & TEST_BR_EV_REMOVED);
    TEST_ASSERT_FALSE(r.bits & TEST_BR_EV_ADD_FAILED);
    TEST_ASSERT_EQUAL_STRING("lid-to", r.removed.bridge_local_id);
}

/* Local create and registration *********************************************/

void test_bridge_create_without_cloud(void)
{
    osal_mqtt_impl_t saved_impl;
    esp_rmaker_node_t *node = __br_begin(&saved_impl);

    esp_rmaker_bridge_child_handle_t child = NULL;
    esp_rmaker_bridge_child_handle_t again = NULL;
    esp_rmaker_bridge_child_handle_t other = NULL;
    esp_rmaker_error_t create_err = esp_rmaker_bridge_child_create("cr", "lid-cr", &child);
    char thing[ESP_RMAKER_THING_NAME_BUFFER_SIZE] = {0};
    snprintf(thing, sizeof(thing), "%s", esp_rmaker_bridge_child_thing_name(child) ? esp_rmaker_bridge_child_thing_name(child) : "");
    bool has_node = esp_rmaker_bridge_child_node(child) != NULL;
    esp_rmaker_bridge_child_cloud_state_t state = esp_rmaker_bridge_child_get_cloud_state(child);
    bool found = esp_rmaker_bridge_child_find("lid-cr") == child;
    esp_rmaker_error_t again_err = esp_rmaker_bridge_child_create("cr", "lid-cr", &again);
    esp_rmaker_error_t add_err = esp_rmaker_bridge_add_child("cr", "lid-cr");
    esp_rmaker_error_t dup_suffix_err = esp_rmaker_bridge_child_create("cr", "lid-other", &other);
    __br_run_register();
    int publishes = __br_spy_count;

    __br_end(node, &saved_impl, 0);

    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, create_err);
    TEST_ASSERT_NOT_NULL(child);
    TEST_ASSERT_NOT_NULL(strstr(thing, "--cr"));
    TEST_ASSERT_EQUAL_STRING("--cr", thing + strlen(thing) - strlen("--cr"));
    TEST_ASSERT_TRUE(has_node);
    TEST_ASSERT_EQUAL(ESP_RMAKER_BRIDGE_CHILD_UNREGISTERED, state);
    TEST_ASSERT_TRUE(found);
    TEST_ASSERT_EQUAL(ESP_RMAKER_ALREADY_EXISTS, again_err);
    TEST_ASSERT_EQUAL_PTR(child, again);
    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, add_err);
    TEST_ASSERT_EQUAL(ESP_RMAKER_INVALID_ARG, dup_suffix_err);
    TEST_ASSERT_NULL(other);
    /* No cloud subscription and no group, so no addChild. */
    TEST_ASSERT_EQUAL(0, publishes);
}

void test_bridge_register_waits_for_gate(void)
{
    osal_mqtt_impl_t saved_impl;
    esp_rmaker_node_t *node = __br_begin(&saved_impl);

    esp_rmaker_bridge_child_handle_t child = NULL;
    esp_rmaker_error_t create_err = esp_rmaker_bridge_child_create("gt", "lid-gt", &child);
    __br_run_register();
    int no_cloud = __br_spy_count;
    esp_rmaker_core_subscribed_to_cloud();
    __br_run_register();
    int no_group = __br_spy_count;
    esp_rmaker_topic_ctx_self_group_confirmed(esp_rmaker_core_connection_gen());
    bridge_internal_self_group_updated(false);
    __br_run_register();
    int no_primary = __br_spy_count;
    bridge_internal_self_group_updated(true);
    __br_run_register();
    int open = __br_spy_count;
    char local_id[ESP_RMAKER_BRIDGE_LOCAL_ID_BUF_SIZE] = {0};
    bool named = __br_spy_field("child_local_id", local_id, sizeof(local_id));
    esp_rmaker_bridge_child_cloud_state_t state = esp_rmaker_bridge_child_get_cloud_state(child);
    __br_run_register();
    int in_flight = __br_spy_count;

    __br_end(node, &saved_impl, 0);

    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, create_err);
    TEST_ASSERT_EQUAL(0, no_cloud);
    TEST_ASSERT_EQUAL(0, no_group);
    TEST_ASSERT_EQUAL(0, no_primary);
    TEST_ASSERT_EQUAL(1, open);
    TEST_ASSERT_TRUE(named);
    TEST_ASSERT_EQUAL_STRING("lid-gt", local_id);
    TEST_ASSERT_EQUAL(ESP_RMAKER_BRIDGE_CHILD_REGISTERING, state);
    /* A child that waits for its ack is not sent again. */
    TEST_ASSERT_EQUAL(1, in_flight);
}

typedef struct {
    int first;
    int before_release;
    int after_release;
    esp_rmaker_bridge_child_cloud_state_t state;
    osal_event_group_bits_t bits;
    esp_rmaker_event_bridge_child_failed_t failed;
} __br_error_result_t;

/* Registers a child, fails it with error, then runs the job again before and after release() */
static void __br_register_error(const char *error, void (*release)(void), __br_error_result_t *r)
{
    memset(r, 0, sizeof(*r));
    osal_mqtt_impl_t saved_impl;
    esp_rmaker_node_t *node = __br_begin(&saved_impl);

    esp_rmaker_bridge_child_handle_t child = NULL;
    (void)esp_rmaker_bridge_child_create("er", "lid-er", &child);
    __br_open_gate();
    __br_run_register();
    r->first = __br_spy_count;
    __br_ack_last_add("failure", error);
    r->state = esp_rmaker_bridge_child_get_cloud_state(child);
    bridge_internal_test_end_register_backoff();
    __br_run_register();
    r->before_release = __br_spy_count;
    release();
    __br_run_register();
    r->after_release = __br_spy_count;

    r->bits = __br_end(node, &saved_impl, TEST_BR_EV_ADD_FAILED);
    r->failed = __br_failed_event;
}

static void __br_release_none(void)
{
}

static void __br_release_group(void)
{
    bridge_internal_self_group_updated(true);
}

static void __br_release_create(void)
{
    esp_rmaker_bridge_child_handle_t child = NULL;
    (void)esp_rmaker_bridge_child_create("er", "lid-er", &child);
}

void test_bridge_register_backoff_error_retries(void)
{
    __br_error_result_t r;
    __br_register_error("internal_error", __br_release_none, &r);

    TEST_ASSERT_EQUAL(1, r.first);
    TEST_ASSERT_EQUAL(ESP_RMAKER_BRIDGE_CHILD_UNREGISTERED, r.state);
    /* The backoff delay is over, so the job sends addChild again. */
    TEST_ASSERT_EQUAL(2, r.before_release);
    TEST_ASSERT_TRUE(r.bits & TEST_BR_EV_ADD_FAILED);
    TEST_ASSERT_EQUAL_STRING("lid-er", r.failed.bridge_local_id);
    TEST_ASSERT_EQUAL_STRING("internal_error", r.failed.error);
}

void test_bridge_register_backoff_waits_for_delay(void)
{
    osal_mqtt_impl_t saved_impl;
    esp_rmaker_node_t *node = __br_begin(&saved_impl);

    esp_rmaker_bridge_child_handle_t child = NULL;
    (void)esp_rmaker_bridge_child_create("bo", "lid-bo", &child);
    __br_open_gate();
    __br_run_register();
    __br_ack_last_add("failure", "thing_create_failed");
    __br_run_register();
    int during_delay = __br_spy_count;
    uint32_t first_delay = child->register_delay_s;
    bridge_internal_test_end_register_backoff();
    __br_run_register();
    __br_ack_last_add("failure", "thing_create_failed");
    uint32_t second_delay = child->register_delay_s;

    __br_end(node, &saved_impl, 0);

    TEST_ASSERT_EQUAL(1, during_delay);
    TEST_ASSERT_EQUAL_UINT32(CONFIG_ESP_RMAKER_NEO_BRIDGE_REGISTER_RETRY_MIN_S, first_delay);
    TEST_ASSERT_EQUAL_UINT32(CONFIG_ESP_RMAKER_NEO_BRIDGE_REGISTER_RETRY_MIN_S * 2 <
                             CONFIG_ESP_RMAKER_NEO_BRIDGE_REGISTER_RETRY_MAX_S ?
                             CONFIG_ESP_RMAKER_NEO_BRIDGE_REGISTER_RETRY_MIN_S * 2 :
                             CONFIG_ESP_RMAKER_NEO_BRIDGE_REGISTER_RETRY_MAX_S, second_delay);
}

void test_bridge_register_not_associated_waits_for_group(void)
{
    __br_error_result_t r;
    __br_register_error("bridge_not_associated", __br_release_group, &r);

    TEST_ASSERT_EQUAL(1, r.first);
    TEST_ASSERT_EQUAL(ESP_RMAKER_BRIDGE_CHILD_UNREGISTERED, r.state);
    /* No timer retry: only a self getGroupInfo with a primary group sends again. */
    TEST_ASSERT_EQUAL(1, r.before_release);
    TEST_ASSERT_EQUAL(2, r.after_release);
    TEST_ASSERT_TRUE(r.bits & TEST_BR_EV_ADD_FAILED);
    TEST_ASSERT_EQUAL_STRING("bridge_not_associated", r.failed.error);
}

void test_bridge_register_suffix_in_use_stops(void)
{
    __br_error_result_t r;
    __br_register_error("child_suffix_in_use", __br_release_create, &r);

    TEST_ASSERT_EQUAL(1, r.first);
    TEST_ASSERT_EQUAL(ESP_RMAKER_BRIDGE_CHILD_UNREGISTERED, r.state);
    /* Stopped: only a new create for the same local ID sends again. */
    TEST_ASSERT_EQUAL(1, r.before_release);
    TEST_ASSERT_EQUAL(2, r.after_release);
    TEST_ASSERT_EQUAL_STRING("child_suffix_in_use", r.failed.error);
}

/* Injects a bridgeAck with status for the last spied publish */
static void __br_ack_last(const char *status)
{
    char request_id[32] = {0};
    (void)__br_spy_request_id(request_id, sizeof(request_id));
    char ack[128];
    snprintf(ack, sizeof(ack), "{\"request_id\":\"%s\",\"status\":\"%s\",\"error\":\"internal_error\"}", request_id, status);
    __br_inject_ack(ack);
}

/* True if the last spied publish is a removeChild for thing */
static bool __br_last_is_remove_of(const char *thing)
{
    char node_id[ESP_RMAKER_THING_NAME_BUFFER_SIZE] = {0};
    return __br_spy_field("child_node_id", node_id, sizeof(node_id)) && strcmp(node_id, thing) == 0 &&
           strstr(__br_spy_payload, "child_local_id") == NULL;
}

void test_bridge_remove_unregistered_sends_cleanup(void)
{
    osal_mqtt_impl_t saved_impl;
    esp_rmaker_node_t *node = __br_begin(&saved_impl);

    esp_rmaker_bridge_child_handle_t child = NULL;
    esp_rmaker_bridge_child_handle_t again = NULL;
    (void)esp_rmaker_bridge_child_create("rm", "lid-rm", &child);
    char thing[ESP_RMAKER_THING_NAME_BUFFER_SIZE];
    snprintf(thing, sizeof(thing), "%s", esp_rmaker_bridge_child_thing_name(child));
    esp_rmaker_error_t remove_err = esp_rmaker_bridge_remove_child(child);
    esp_rmaker_error_t create_while_removing = esp_rmaker_bridge_child_create("rm", "lid-rm", &again);
    bridge_internal_test_run_remove_child("lid-rm");
    bool gone = esp_rmaker_bridge_child_find("lid-rm") == NULL;
    int publishes_at_remove = __br_spy_count;
    /* The node may not know that an earlier boot registered the child, so the SDK sends removeChild */
    __br_open_gate();
    __br_run_register();
    int publishes_online = __br_spy_count;
    bool sent_remove = __br_last_is_remove_of(thing);
    esp_rmaker_error_t create_while_sent = esp_rmaker_bridge_child_create("rm", "lid-rm", &again);
    __br_ack_last("success");
    esp_rmaker_error_t create_after_ack = esp_rmaker_bridge_child_create("rm", "lid-rm", &again);

    osal_event_group_bits_t bits = __br_end(node, &saved_impl, TEST_BR_EV_REMOVED);
    esp_rmaker_event_bridge_child_removed_t removed = __br_removed_event;

    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, remove_err);
    TEST_ASSERT_EQUAL(ESP_RMAKER_INVALID_STATE, create_while_removing);
    TEST_ASSERT_TRUE(gone);
    TEST_ASSERT_EQUAL(0, publishes_at_remove);
    TEST_ASSERT_EQUAL(1, publishes_online);
    TEST_ASSERT_TRUE(sent_remove);
    TEST_ASSERT_EQUAL(ESP_RMAKER_INVALID_STATE, create_while_sent);
    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, create_after_ack);
    TEST_ASSERT_TRUE(bits & TEST_BR_EV_REMOVED);
    TEST_ASSERT_EQUAL_STRING("lid-rm", removed.bridge_local_id);
    TEST_ASSERT_EQUAL_STRING("", removed.child_thing_name);
}

/* Fails the addChild of a child with error and removes the child; returns the publishes after the cleanup job */
static int __br_remove_after_add_error(const char *error, bool while_registering, bool *sent_remove)
{
    osal_mqtt_impl_t saved_impl;
    esp_rmaker_node_t *node = __br_begin(&saved_impl);

    esp_rmaker_bridge_child_handle_t child = NULL;
    (void)esp_rmaker_bridge_child_create("sr", "lid-sr", &child);
    char thing[ESP_RMAKER_THING_NAME_BUFFER_SIZE];
    snprintf(thing, sizeof(thing), "%s", esp_rmaker_bridge_child_thing_name(child));
    __br_open_gate();
    __br_run_register();
    if (while_registering) {
        (void)esp_rmaker_bridge_remove_child(child);
        __br_ack_last_add("failure", error);
    } else {
        __br_ack_last_add("failure", error);
        (void)esp_rmaker_bridge_remove_child(child);
        bridge_internal_test_run_remove_child("lid-sr");
    }
    __br_run_register();
    int publishes = __br_spy_count;
    *sent_remove = __br_last_is_remove_of(thing);

    __br_end(node, &saved_impl, TEST_BR_EV_REMOVED);
    return publishes;
}

void test_bridge_remove_after_stop_sends_no_cleanup(void)
{
    bool after_sent = true;
    bool during_sent = true;
    int after = __br_remove_after_add_error("child_suffix_in_use", false, &after_sent);
    int during = __br_remove_after_add_error("child_suffix_in_use", true, &during_sent);

    /* The thing name belongs to another child, so only the addChild goes out */
    TEST_ASSERT_EQUAL(1, after);
    TEST_ASSERT_FALSE(after_sent);
    TEST_ASSERT_EQUAL(1, during);
    TEST_ASSERT_FALSE(during_sent);
}

void test_bridge_remove_after_add_failure_sends_cleanup(void)
{
    bool after_sent = false;
    bool during_sent = false;
    int after = __br_remove_after_add_error("internal_error", false, &after_sent);
    int during = __br_remove_after_add_error("internal_error", true, &during_sent);

    /* The cloud may have registered the child, so removeChild follows the addChild */
    TEST_ASSERT_EQUAL(2, after);
    TEST_ASSERT_TRUE(after_sent);
    TEST_ASSERT_EQUAL(2, during);
    TEST_ASSERT_TRUE(during_sent);
}

void test_bridge_cleanup_needs_only_the_subscription(void)
{
    osal_mqtt_impl_t saved_impl;
    esp_rmaker_node_t *node = __br_begin(&saved_impl);

    esp_rmaker_bridge_child_handle_t child = NULL;
    (void)esp_rmaker_bridge_child_create("of", "lid-of", &child);
    char thing[ESP_RMAKER_THING_NAME_BUFFER_SIZE];
    snprintf(thing, sizeof(thing), "%s", esp_rmaker_bridge_child_thing_name(child));
    (void)esp_rmaker_bridge_remove_child(child);
    bridge_internal_test_run_remove_child("lid-of");
    __br_run_register();
    int offline = __br_spy_count;
    /* Subscription live, but no group: removeChild goes, addChild would not */
    esp_rmaker_core_subscribed_to_cloud();
    __br_run_register();
    int subscribed = __br_spy_count;
    bool sent_remove = __br_last_is_remove_of(thing);

    __br_end(node, &saved_impl, 0);

    TEST_ASSERT_EQUAL(0, offline);
    TEST_ASSERT_EQUAL(1, subscribed);
    TEST_ASSERT_TRUE(sent_remove);
}

void test_bridge_cleanup_failure_retries_on_group_reply(void)
{
    osal_mqtt_impl_t saved_impl;
    esp_rmaker_node_t *node = __br_begin(&saved_impl);

    esp_rmaker_bridge_child_handle_t child = NULL;
    (void)esp_rmaker_bridge_child_create("cf", "lid-cf", &child);
    (void)esp_rmaker_bridge_remove_child(child);
    bridge_internal_test_run_remove_child("lid-cf");
    esp_rmaker_core_subscribed_to_cloud();
    __br_run_register();
    __br_ack_last("failure");
    __br_run_register();
    int parked = __br_spy_count;
    /* A reconnect brings a self getGroupInfo reply, also with no primary group */
    bridge_internal_self_group_updated(false);
    __br_run_register();
    int after_reply = __br_spy_count;

    __br_end(node, &saved_impl, 0);

    TEST_ASSERT_EQUAL(1, parked);
    TEST_ASSERT_EQUAL(2, after_reply);
}

void test_bridge_recreate_drops_queued_cleanup(void)
{
    osal_mqtt_impl_t saved_impl;
    esp_rmaker_node_t *node = __br_begin(&saved_impl);

    esp_rmaker_bridge_child_handle_t child = NULL;
    (void)esp_rmaker_bridge_child_create("rc", "lid-rc", &child);
    (void)esp_rmaker_bridge_remove_child(child);
    bridge_internal_test_run_remove_child("lid-rc");
    /* The device came back before the bridge was online */
    esp_rmaker_error_t create_err = esp_rmaker_bridge_child_create("rc", "lid-rc", &child);
    __br_open_gate();
    __br_run_register();
    int publishes = __br_spy_count;
    char local_id[ESP_RMAKER_BRIDGE_LOCAL_ID_BUF_SIZE] = {0};
    bool sent_add = __br_spy_field("child_local_id", local_id, sizeof(local_id));

    __br_end(node, &saved_impl, 0);

    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, create_err);
    /* Only addChild goes out; no removeChild for the child that came back */
    TEST_ASSERT_EQUAL(1, publishes);
    TEST_ASSERT_TRUE(sent_add);
    TEST_ASSERT_EQUAL_STRING("lid-rc", local_id);
}

/* Pending state report updates of the node */
static size_t __br_state_update_count(const esp_rmaker_node_t *node)
{
    esp_rmaker_node_lock(node);
    size_t count = ((_esp_rmaker_node_t *)node)->state_update.count;
    esp_rmaker_node_unlock(node);
    return count;
}

void test_bridge_commit_and_online_wait_for_registration(void)
{
    osal_mqtt_impl_t saved_impl;
    esp_rmaker_node_t *node = __br_begin(&saved_impl);

    esp_rmaker_bridge_child_handle_t child = NULL;
    (void)esp_rmaker_bridge_child_create("cm", "lid-cm", &child);
    const esp_rmaker_node_t *cnode = esp_rmaker_bridge_child_node(child);
    esp_rmaker_error_t commit_err = esp_rmaker_bridge_child_commit_devices(child);
    esp_rmaker_error_t online_err = esp_rmaker_bridge_child_mark_online(child, true);
    esp_rmaker_error_t ncfg_err = esp_rmaker_report_node_config_for_child(child);
    bool ncfg_before = ((_esp_rmaker_node_t *)cnode)->pending_cfg.pending;
    size_t updates_before = __br_state_update_count(cnode);
    bool online_flag = esp_rmaker_node_is_online(cnode);

    __br_open_gate();
    __br_run_register();
    int publishes_before_ack = __br_spy_count;
    __br_ack_last_add("success", "");
    esp_rmaker_bridge_child_cloud_state_t state = esp_rmaker_bridge_child_get_cloud_state(child);
    bool ncfg_after = ((_esp_rmaker_node_t *)cnode)->pending_cfg.pending;
    size_t updates_after = __br_state_update_count(cnode);

    osal_event_group_bits_t bits = __br_end(node, &saved_impl, TEST_BR_EV_ADDED);

    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, commit_err);
    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, online_err);
    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, ncfg_err);
    TEST_ASSERT_TRUE(online_flag);
    /* Before the ack, nothing waits to be published and only addChild went out. */
    TEST_ASSERT_FALSE(ncfg_before);
    TEST_ASSERT_EQUAL(0, updates_before);
    TEST_ASSERT_EQUAL(1, publishes_before_ack);
    /* The ack queues the node config and the online update. */
    TEST_ASSERT_EQUAL(ESP_RMAKER_BRIDGE_CHILD_REGISTERED, state);
    TEST_ASSERT_TRUE(ncfg_after);
    TEST_ASSERT_GREATER_THAN(0, updates_after);
    TEST_ASSERT_TRUE(bits & TEST_BR_EV_ADDED);
}

void test_bridge_register_in_flight_cap(void)
{
    const int cap = CONFIG_ESP_RMAKER_NEO_BRIDGE_REGISTER_MAX_IN_FLIGHT;
    osal_mqtt_impl_t saved_impl;
    esp_rmaker_node_t *node = __br_begin(&saved_impl);

    int created = 0;
    for (int i = 0; i < cap + 2; i++) {
        char suffix[16];
        char local_id[24];
        snprintf(suffix, sizeof(suffix), "cap%d", i);
        snprintf(local_id, sizeof(local_id), "lid-cap%d", i);
        esp_rmaker_bridge_child_handle_t child = NULL;
        created += esp_rmaker_bridge_child_create(suffix, local_id, &child) == ESP_RMAKER_OK;
    }
    __br_open_gate();
    __br_run_register();
    int first = __br_spy_count;
    __br_run_register();
    int full = __br_spy_count;
    __br_ack_last_add("success", "");
    __br_run_register();
    int after_ack = __br_spy_count;

    __br_end(node, &saved_impl, 0);

    TEST_ASSERT_EQUAL(cap + 2, created);
    TEST_ASSERT_EQUAL(cap, first);
    TEST_ASSERT_EQUAL(cap, full);
    /* One ack frees one place. */
    TEST_ASSERT_EQUAL(cap + 1, after_ack);
}

void test_bridge_child_schedules_run_before_registration(void)
{
    const char *json = "[{\"enabled\":true,\"id\":\"Keep\",\"triggers\":[{\"rsec\":3600}],"
                       "\"validity\":{},\"action\":{\"x\":1}}]";
    osal_mqtt_impl_t saved_impl;
    esp_rmaker_node_t *node = __br_begin(&saved_impl);
    esp_rmaker_error_t start_err = esp_rmaker_schedule_service_on_start();

    /* Store a schedule for the child, then drop the slot as a reboot does */
    esp_rmaker_bridge_child_handle_t child = NULL;
    (void)esp_rmaker_bridge_child_create("sc", "lid-sc", &child);
    esp_rmaker_error_t store_err = child ? bridge_child_scheds_nvs_set(child, json) : ESP_RMAKER_FAIL;
    bridge_internal_deinit();
    (void)bridge_internal_init();

    child = NULL;
    esp_rmaker_error_t create_err = esp_rmaker_bridge_child_create("sc", "lid-sc", &child);
    const esp_rmaker_node_t *cnode = esp_rmaker_bridge_child_node(child);
    esp_rmaker_node_lock(cnode);
    size_t count = ((_esp_rmaker_node_t *)cnode)->schedule.count;
    esp_rmaker_node_unlock(cnode);
    esp_rmaker_bridge_child_cloud_state_t state = esp_rmaker_bridge_child_get_cloud_state(child);

    /* A local remove erases the stored schedule */
    (void)esp_rmaker_bridge_remove_child(child);
    bridge_internal_test_run_remove_child("lid-sc");
    __br_end(node, &saved_impl, TEST_BR_EV_REMOVED);

    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, start_err);
    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, store_err);
    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, create_err);
    TEST_ASSERT_EQUAL(ESP_RMAKER_BRIDGE_CHILD_UNREGISTERED, state);
    TEST_ASSERT_EQUAL(1, count);
}

void test_bridge_child_ctx_usable_after_registration(void)
{
    osal_mqtt_impl_t saved_impl;
    esp_rmaker_node_t *node = __br_begin(&saved_impl);

    esp_rmaker_bridge_child_handle_t child = NULL;
    (void)esp_rmaker_bridge_child_create("us", "lid-us", &child);
    const esp_rmaker_topic_ctx_t *ctx = esp_rmaker_node_topic_ctx(esp_rmaker_bridge_child_node(child));
    bool usable_before = esp_rmaker_topic_ctx_group_usable(ctx);
    __br_open_gate();
    __br_run_register();
    bool usable_registering = esp_rmaker_topic_ctx_group_usable(ctx);
    __br_ack_last_add("success", "");
    bool usable_after = esp_rmaker_topic_ctx_group_usable(ctx);

    __br_end(node, &saved_impl, 0);

    /* Timeseries and notifications of the child wait for the registration */
    TEST_ASSERT_FALSE(usable_before);
    TEST_ASSERT_FALSE(usable_registering);
    TEST_ASSERT_TRUE(usable_after);
}

void test_bridge_register_backoff_resets_on_group_reply(void)
{
    osal_mqtt_impl_t saved_impl;
    esp_rmaker_node_t *node = __br_begin(&saved_impl);

    esp_rmaker_bridge_child_handle_t child = NULL;
    (void)esp_rmaker_bridge_child_create("rs", "lid-rs", &child);
    __br_open_gate();
    __br_run_register();
    __br_ack_last_add("failure", "timeout");
    __br_run_register();
    int during_delay = __br_spy_count;
    bridge_internal_self_group_updated(true);
    uint32_t delay_after_reply = child->register_delay_s;
    __br_run_register();
    int after_reply = __br_spy_count;

    __br_end(node, &saved_impl, 0);

    TEST_ASSERT_EQUAL(1, during_delay);
    TEST_ASSERT_EQUAL_UINT32(0, delay_after_reply);
    TEST_ASSERT_EQUAL(2, after_reply);
}

void test_bridge_remove_during_add_publish_failure_keeps_child(void)
{
    osal_mqtt_impl_t saved_impl;
    esp_rmaker_node_t *node = __br_begin(&saved_impl);

    esp_rmaker_bridge_child_handle_t child = NULL;
    (void)esp_rmaker_bridge_child_create("pf", "lid-pf", &child);
    (void)esp_rmaker_bridge_child_commit_devices(child);
    __br_open_gate();
    __br_run_register();
    esp_rmaker_error_t remove_err = esp_rmaker_bridge_remove_child(child);
    /* The addChild went out; the deferred removeChild fails */
    __br_spy_fail_after = 1;
    __br_ack_last_add("success", "");
    bool kept = esp_rmaker_bridge_child_find("lid-pf") == child;
    esp_rmaker_bridge_child_cloud_state_t state = esp_rmaker_bridge_child_get_cloud_state(child);
    bool ncfg_pending = ((_esp_rmaker_node_t *)esp_rmaker_bridge_child_node(child))->pending_cfg.pending;

    osal_event_group_bits_t bits = __br_end(node, &saved_impl, TEST_BR_EV_ADDED);

    TEST_ASSERT_EQUAL(ESP_RMAKER_OK, remove_err);
    TEST_ASSERT_TRUE(kept);
    TEST_ASSERT_EQUAL(ESP_RMAKER_BRIDGE_CHILD_REGISTERED, state);
    /* The child stays registered, so the app gets ADDED and the cloud gets the node config */
    TEST_ASSERT_TRUE(bits & TEST_BR_EV_ADDED);
    TEST_ASSERT_TRUE(ncfg_pending);
}
