/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file bridge_events.c
 * @brief Bridge control-plane events.
 *
 * Outbound: ``addChild`` / ``removeChild`` published on the bridge
 * ``to_cloud`` topic with a generated ``request_id`` correlator, after
 * registering a ::__pending_entry_t in the pending table.
 *
 * Inbound: ``bridgeAck`` dispatched here, correlated by ``request_id``,
 * with kind-specific success / failure handling. Failure paths fire the
 * public ::RMAKER_EVENT_BRIDGE_CHILD_ADD_FAILED /
 * ::RMAKER_EVENT_BRIDGE_CHILD_REMOVE_FAILED events.
 */

#include "esp_rmaker_bridge.h"
#include "esp_rmaker_event_loop.h"
#include "bridge/bridge_internal.h"

#include "constants/identity.h"
#include "constants/bridge.h"

#include "network/common.h"
#include "network/cloud/manager.h"
#include "network/cloud/events.h"
#include "network/mqtt_topics.h"
#include "network/mqtt_channels.h"
#include "esp_rmaker_mqtt_channels.h"

#include "esp_rmaker_work_queue.h"

#include "osal_log.h"
#include "osal_mem_alloc.h"
#include "osal_event_loop.h"
#include "osal_random.h"
#include "osal_scheduler.h"
#include "osal_semaphore.h"
#include "osal_task.h"
#include "osal_ticks.h"

#include "sdkconfig.h"

#include "json_generator.h"
#include "json_parser.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "rmng_br_events";

/* Cross-module helpers from bridge.c */
extern void bridge_internal_lock(void);
extern void bridge_internal_unlock(void);
extern void bridge_handle_ack_success_add(const char *bridge_local_id, const char *child_suffix, const char *child_thing_name);
extern void bridge_handle_ack_failure_add(const char *bridge_local_id, const char *child_suffix, const char *error);
extern void bridge_handle_ack_success_remove_by_local_id(const char *bridge_local_id);
extern void bridge_handle_ack_failure_remove_by_local_id(const char *bridge_local_id, const char *error);
extern void bridge_handle_cleanup_ack(const char *bridge_local_id, bool ok);

/* Pending request table *****************************************************
 *
 * Each outbound addChild / removeChild registers an entry keyed by the
 * generated ``request_id`` before publish. The inbound bridgeAck
 * dispatcher takes the entry by request_id and routes by kind. This
 * removes the dependency on payload-shape heuristics (``child_thing_name``
 * present vs absent) and slot-state guessing that the previous design
 * used, and lets failure responses surface as
 * ::RMAKER_EVENT_BRIDGE_CHILD_ADD_FAILED /
 * ::RMAKER_EVENT_BRIDGE_CHILD_REMOVE_FAILED with structured payloads.
 *
 * Sized at compile time to ``1 + CONFIG_ESP_RMAKER_NEO_BRIDGE_MAX_CHILDREN``:
 * worst case is one inflight op per slot.
 *
 * Entries older than ::__PEND_EXPIRY_S expire when an ack never arrives
 * (cloud bug, network drop after publish-ok, etc.). An expired add fails
 * with "timeout", and the SDK retries it. The sweep runs on each register and from a periodic timer.
 */

typedef enum {
    __PEND_KIND_ADD,
    __PEND_KIND_REMOVE,
} __pend_kind_t;

typedef struct {
    bool used;
    __pend_kind_t kind;
    char request_id[RMAKER_BRIDGE_REQUEST_ID_BUF_SIZE];
    char bridge_local_id[RMAKER_BRIDGE_LOCAL_ID_BUF_SIZE];
    union {
        struct {
            char child_suffix[RMAKER_BRIDGE_CHILD_SUFFIX_BUF_SIZE];
        } add;
        struct {
            char child_thing_name[RMAKER_THING_NAME_BUFFER_SIZE];
            bool cleanup; /**< The node freed the child before the cloud registered it on this boot. */
        } remove;
    } u;
    osal_tick_type_t inserted_ticks;  /**< Monotonic; wall time jumps at SNTP sync. */
} __pending_entry_t;

#ifdef CONFIG_ESP_RMAKER_NEO_BRIDGE_MAX_CHILDREN
#define __PEND_MAX (1 + CONFIG_ESP_RMAKER_NEO_BRIDGE_MAX_CHILDREN)
#else
#define __PEND_MAX 4
#endif

#define __PEND_EXPIRY_S 60
#define __PEND_SWEEP_PERIOD_MS 10000

/* Allocated once in bridge_to_cloud_init (prefers SPIRAM) and never freed -
 * lives for the process lifetime. At large CONFIG_ESP_RMAKER_NEO_BRIDGE_MAX_CHILDREN
 * each ~340-byte entry x __PEND_MAX makes this a sizeable static-DRAM
 * consumer; heap-allocating keeps it out of internal RAM. Allocated
 * *before* the mutex, so ``__pending_mutex != NULL`` implies
 * ``__pending != NULL`` - and every accessor already bails when the mutex
 * is NULL, so no further guards are needed. */
static __pending_entry_t *__pending = NULL;
static osal_semaphore_handle_t __pending_mutex = NULL;
static osal_scheduler_task_handle_t __sweep_timer = NULL;

static inline void __plock(void)
{
    if (__pending_mutex) {
        osal_semaphore_take(__pending_mutex, OSAL_MAX_DELAY);
    }
}

static inline void __punlock(void)
{
    if (__pending_mutex) {
        osal_semaphore_give(__pending_mutex);
    }
}

static inline bool __pend_is_expired_locked(const __pending_entry_t *e, osal_tick_type_t now_ticks,
        osal_tick_type_t expiry_ticks)
{
    return e->used && (osal_tick_type_t)(now_ticks - e->inserted_ticks) > expiry_ticks;
}

/* Takes one expired entry into out; returns false when none is left. */
static bool __pend_take_expired(osal_tick_type_t now_ticks, __pending_entry_t *out)
{
    osal_tick_type_t expiry_ticks = osal_ticks_from_ms(__PEND_EXPIRY_S * 1000);
    bool found = false;
    __plock();
    for (size_t i = 0; i < __PEND_MAX; i++) {
        if (__pend_is_expired_locked(&__pending[i], now_ticks, expiry_ticks)) {
            *out = __pending[i];
            __pending[i].used = false;
            found = true;
            break;
        }
    }
    __punlock();
    return found;
}

void bridge_to_cloud_expire_pending(osal_tick_type_t now_ticks)
{
    if (!__pending_mutex) {
        return;
    }
    __pending_entry_t e;
    while (__pend_take_expired(now_ticks, &e)) {
        OSAL_LOGW(TAG, "Expiring pending bridge request request_id=%s local_id=%s (no ack within %ds)",
                  e.request_id, e.bridge_local_id, __PEND_EXPIRY_S);
        /* An expired remove needs no event: REMOVED was already posted at publish time. */
        if (e.kind == __PEND_KIND_ADD) {
            bridge_handle_ack_failure_add(e.bridge_local_id, e.u.add.child_suffix, "timeout");
        } else if (e.u.remove.cleanup) {
            bridge_handle_cleanup_ack(e.bridge_local_id, false);
        }
    }
}

static void __sweep_work(void *unused)
{
    (void)unused;
    bridge_to_cloud_expire_pending(osal_task_get_tick_count());
}

/* Runs in timer context, so it only checks for expiry and hands the sweep to the work queue. */
static void __sweep_timer_cb(void *unused)
{
    (void)unused;
    osal_tick_type_t now_ticks = osal_task_get_tick_count();
    osal_tick_type_t expiry_ticks = osal_ticks_from_ms(__PEND_EXPIRY_S * 1000);
    bool expired = false;
    __plock();
    for (size_t i = 0; i < __PEND_MAX && !expired; i++) {
        expired = __pend_is_expired_locked(&__pending[i], now_ticks, expiry_ticks);
    }
    __punlock();
    if (expired) {
        (void)esp_rmaker_work_queue_add_task(__sweep_work, NULL);
    }
}

static void __sweep_timer_arm(void)
{
    if (__sweep_timer) {
        return;
    }
    if (osal_scheduler_schedule_task_periodic(&__sweep_timer, __PEND_SWEEP_PERIOD_MS, __sweep_timer_cb, NULL) != OSAL_ERR_OK) {
        OSAL_LOGW(TAG, "Pending sweep timer not armed; expiry runs only on the next request");
        __sweep_timer = NULL;
    }
}

static esp_rmaker_error_t __pend_register_add(const char *request_id, const char *bridge_local_id, const char *child_suffix)
{
    if (!__pending_mutex || !request_id || !bridge_local_id || !child_suffix) {
        return ESP_RMAKER_INVALID_ARG;
    }
    bridge_to_cloud_expire_pending(osal_task_get_tick_count());
    __sweep_timer_arm();
    __plock();
    int free_idx = -1;
    for (size_t i = 0; i < __PEND_MAX; i++) {
        if (!__pending[i].used) {
            free_idx = (int)i;
            break;
        }
    }
    if (free_idx < 0) {
        __punlock();
        OSAL_LOGE(TAG, "Pending bridge-request table full; cannot register request_id=%s", request_id);
        return ESP_RMAKER_NO_MEM;
    }
    __pending_entry_t *e = &__pending[free_idx];
    memset(e, 0, sizeof(*e));
    e->used = true;
    e->kind = __PEND_KIND_ADD;
    snprintf(e->request_id, sizeof(e->request_id), "%s", request_id);
    snprintf(e->bridge_local_id, sizeof(e->bridge_local_id), "%s", bridge_local_id);
    snprintf(e->u.add.child_suffix, sizeof(e->u.add.child_suffix), "%s", child_suffix);
    e->inserted_ticks = osal_task_get_tick_count();
    __punlock();
    return ESP_RMAKER_OK;
}

static esp_rmaker_error_t __pend_register_remove(const char *request_id, const char *bridge_local_id,
        const char *child_thing_name, bool cleanup)
{
    if (!__pending_mutex || !request_id || !bridge_local_id || !child_thing_name) {
        return ESP_RMAKER_INVALID_ARG;
    }
    bridge_to_cloud_expire_pending(osal_task_get_tick_count());
    __sweep_timer_arm();
    __plock();
    int free_idx = -1;
    for (size_t i = 0; i < __PEND_MAX; i++) {
        if (!__pending[i].used) {
            free_idx = (int)i;
            break;
        }
    }
    if (free_idx < 0) {
        __punlock();
        OSAL_LOGE(TAG, "Pending bridge-request table full; cannot register request_id=%s", request_id);
        return ESP_RMAKER_NO_MEM;
    }
    __pending_entry_t *e = &__pending[free_idx];
    memset(e, 0, sizeof(*e));
    e->used = true;
    e->kind = __PEND_KIND_REMOVE;
    snprintf(e->request_id, sizeof(e->request_id), "%s", request_id);
    snprintf(e->bridge_local_id, sizeof(e->bridge_local_id), "%s", bridge_local_id);
    snprintf(e->u.remove.child_thing_name, sizeof(e->u.remove.child_thing_name), "%s", child_thing_name);
    e->u.remove.cleanup = cleanup;
    e->inserted_ticks = osal_task_get_tick_count();
    __punlock();
    return ESP_RMAKER_OK;
}

static bool __pend_take_by_request_id(const char *request_id, __pending_entry_t *out)
{
    if (!__pending_mutex || !request_id || !out) {
        return false;
    }
    __plock();
    for (size_t i = 0; i < __PEND_MAX; i++) {
        if (__pending[i].used && strcmp(__pending[i].request_id, request_id) == 0) {
            *out = __pending[i];
            __pending[i].used = false;
            __punlock();
            return true;
        }
    }
    __punlock();
    return false;
}

static void __pend_drop_by_request_id(const char *request_id)
{
    if (!__pending_mutex || !request_id) {
        return;
    }
    __plock();
    for (size_t i = 0; i < __PEND_MAX; i++) {
        if (__pending[i].used && strcmp(__pending[i].request_id, request_id) == 0) {
            __pending[i].used = false;
            break;
        }
    }
    __punlock();
}

/* Helpers *******************************************************************/

static void __make_short_request_id(char out[RMAKER_BRIDGE_REQUEST_ID_BUF_SIZE])
{
    uint8_t bytes[RMAKER_BRIDGE_REQUEST_ID_LEN / 2];
    osal_random_fill(bytes, sizeof(bytes));
    static const char *hex = "0123456789abcdef";
    for (size_t b = 0; b < sizeof(bytes); b++) {
        out[2 * b]     = hex[(bytes[b] >> 4) & 0xF];
        out[2 * b + 1] = hex[bytes[b] & 0xF];
    }
    out[RMAKER_BRIDGE_REQUEST_ID_LEN] = '\0';
}

static char *__build_add_child_payload(const char *request_id, const char *suffix, const char *bridge_local_id)
{
    char buf[256];
    json_gen_str_t j;
    json_gen_str_start(&j, buf, sizeof(buf), NULL, NULL);
    json_gen_start_object(&j);
    json_gen_obj_set_string(&j, "request_id", (char *)request_id);
    json_gen_obj_set_string(&j, "child_suffix", (char *)suffix);
    json_gen_obj_set_string(&j, "child_local_id", (char *)bridge_local_id);
    json_gen_end_object(&j);
    if (json_gen_str_end(&j) < 0) {
        OSAL_LOGE(TAG, "Failed to generate the bridge request JSON.");
        return NULL;
    }
    return OSAL_STRDUP_EXTRAM(buf);
}

static char *__build_remove_child_payload(const char *request_id, const char *child_thing_name)
{
    char buf[256];
    json_gen_str_t j;
    json_gen_str_start(&j, buf, sizeof(buf), NULL, NULL);
    json_gen_start_object(&j);
    json_gen_obj_set_string(&j, "request_id", (char *)request_id);
    json_gen_obj_set_string(&j, "child_node_id", (char *)child_thing_name);
    json_gen_end_object(&j);
    if (json_gen_str_end(&j) < 0) {
        OSAL_LOGE(TAG, "Failed to generate the bridge request JSON.");
        return NULL;
    }
    return OSAL_STRDUP_EXTRAM(buf);
}

/* Public hooks to bridge.c **************************************************/

esp_rmaker_error_t bridge_to_cloud_init(void)
{
    if (!__pending_mutex) {
        /* Allocate the table before the mutex so a live mutex implies a
         * live table. */
        __pending = (__pending_entry_t *)OSAL_CALLOC_EXTRAM(
                        __PEND_MAX, sizeof(__pending_entry_t));
        if (!__pending) {
            OSAL_LOGE(TAG, "Failed to allocate pending-request table (%d entries)",
                      __PEND_MAX);
            return ESP_RMAKER_NO_MEM;
        }
        __pending_mutex = osal_semaphore_create_mutex();
        if (!__pending_mutex) {
            OSAL_LOGE(TAG, "Failed to create pending-request mutex");
            free(__pending);
            __pending = NULL;
            return ESP_RMAKER_FAIL;
        }
    }
    OSAL_LOGI(TAG, "bridge_events init OK");
    return ESP_RMAKER_OK;
}

void bridge_to_cloud_deinit(void)
{
    if (__sweep_timer) {
        (void)osal_scheduler_cancel_task(&__sweep_timer);
    }
    if (!__pending_mutex) {
        return;
    }
    /* The children go away with the bridge, so their requests must not expire into events later. */
    __plock();
    for (size_t i = 0; i < __PEND_MAX; i++) {
        __pending[i].used = false;
    }
    __punlock();
}

esp_rmaker_error_t bridge_to_cloud_publish_add_child(struct esp_rmaker_bridge_child *child)
{
    if (!child) {
        return ESP_RMAKER_INVALID_ARG;
    }

    bridge_internal_lock();
    char *suffix = child->child_suffix ? OSAL_STRDUP_EXTRAM(child->child_suffix) : NULL;
    char *local_id = child->bridge_local_id ? OSAL_STRDUP_EXTRAM(child->bridge_local_id) : NULL;
    bridge_internal_unlock();
    if (!suffix || !local_id) {
        free(suffix); free(local_id);
        return ESP_RMAKER_NO_MEM;
    }

    char request_id[RMAKER_BRIDGE_REQUEST_ID_BUF_SIZE];
    __make_short_request_id(request_id);

    /* Register pending entry BEFORE publish so the inbound ack can never
     * arrive before the entry exists. */
    esp_rmaker_error_t reg_err = __pend_register_add(request_id, local_id, suffix);
    if (reg_err != ESP_RMAKER_OK) {
        free(suffix); free(local_id);
        return reg_err;
    }

    char *payload = __build_add_child_payload(request_id, suffix, local_id);
    free(suffix); free(local_id);
    if (!payload) {
        __pend_drop_by_request_id(request_id);
        return ESP_RMAKER_NO_MEM;
    }

    esp_rmaker_cloud_event_t event;
    esp_rmaker_cloud_event_addChild(&event, payload);
    esp_rmaker_error_t err = esp_rmaker_cloud_manager_send_bridge(&event, 1, MQTT_CHANNEL_SUB_CLOUD_MANAGER_BRIDGE_ADD_CHILD);

    if (err != ESP_RMAKER_OK) {
        __pend_drop_by_request_id(request_id);
    }

    free(payload);
    return err;
}

/* Registers the pending entry and publishes removeChild for thing_name */
static esp_rmaker_error_t __publish_remove(const char *thing_name, const char *local_id, bool cleanup)
{
    char request_id[RMAKER_BRIDGE_REQUEST_ID_BUF_SIZE];
    __make_short_request_id(request_id);

    esp_rmaker_error_t err = __pend_register_remove(request_id, local_id, thing_name, cleanup);
    if (err != ESP_RMAKER_OK) {
        return err;
    }
    char *payload = __build_remove_child_payload(request_id, thing_name);
    if (!payload) {
        __pend_drop_by_request_id(request_id);
        return ESP_RMAKER_NO_MEM;
    }
    esp_rmaker_cloud_event_t event;
    esp_rmaker_cloud_event_removeChild(&event, payload);
    err = esp_rmaker_cloud_manager_send_bridge(&event, 1, MQTT_CHANNEL_SUB_CLOUD_MANAGER_BRIDGE_REMOVE_CHILD);
    free(payload);
    if (err != ESP_RMAKER_OK) {
        __pend_drop_by_request_id(request_id);
    }
    return err;
}

esp_rmaker_error_t bridge_to_cloud_publish_cleanup_remove(const char *thing_name, const char *local_id)
{
    if (!thing_name || !local_id) {
        return ESP_RMAKER_INVALID_ARG;
    }
    return __publish_remove(thing_name, local_id, true);
}

esp_rmaker_error_t bridge_to_cloud_publish_remove_child(struct esp_rmaker_bridge_child *child)
{
    if (!child) {
        return ESP_RMAKER_INVALID_ARG;
    }

    bridge_internal_lock();
    char *thing_name = child->thing_name ? OSAL_STRDUP_EXTRAM(child->thing_name) : NULL;
    char *local_id = child->bridge_local_id ? OSAL_STRDUP_EXTRAM(child->bridge_local_id) : NULL;
    bridge_internal_unlock();
    if (!thing_name || !local_id) {
        free(thing_name); free(local_id);
        return ESP_RMAKER_INVALID_STATE;
    }

    esp_rmaker_error_t err = __publish_remove(thing_name, local_id, false);
    if (err == ESP_RMAKER_OK) {
        /* Optimistic: drop the registry entry and fire the REMOVED
         * event immediately. The cloud's bridgeAck is correlated
         * separately via the pending table by request_id; success is
         * informational, non-success surfaces as
         * ::RMAKER_EVENT_BRIDGE_CHILD_REMOVE_FAILED (the app must
         * reconcile because the local REMOVED was already fired). */
        bridge_handle_ack_success_remove_by_local_id(local_id);
    }
    free(thing_name); free(local_id);
    return err;
}

/* bridgeAck dispatch ********************************************************/

esp_rmaker_error_t bridge_internal_dispatch_from_cloud_event(const char *event_name, jparse_ctx_t *p_jctx)
{
    if (event_name == NULL || p_jctx == NULL) {
        return ESP_RMAKER_INVALID_ARG;
    }
    if (strcmp(event_name, "bridgeAck") != 0) {
        return ESP_RMAKER_NOT_FOUND;
    }

    char request_id[RMAKER_BRIDGE_REQUEST_ID_BUF_SIZE] = {0};
    if (json_obj_get_string(p_jctx, "request_id", request_id, sizeof(request_id)) != 0) {
        OSAL_LOGW(TAG, "bridgeAck missing request_id; cannot correlate");
        return ESP_RMAKER_OK;
    }

    __pending_entry_t entry;
    if (!__pend_take_by_request_id(request_id, &entry)) {
        /* Most common cause: cloud retry / duplicate ack, expired entry
         * swept already, or a stale ack after restart. Harmless. */
        OSAL_LOGD(TAG, "bridgeAck for unknown request_id=%s; ignoring", request_id);
        return ESP_RMAKER_OK;
    }

    char status[12] = {0};
    json_obj_get_string(p_jctx, "status", status, sizeof(status));
    bool ok = (strcmp(status, "success") == 0);

    char error_buf[RMAKER_BRIDGE_ERROR_BUF_SIZE] = {0};
    if (!ok) {
        json_obj_get_string(p_jctx, "error", error_buf, sizeof(error_buf));
    }

    switch (entry.kind) {
    case __PEND_KIND_ADD: {
        if (!ok) {
            OSAL_LOGW(TAG, "addChild failed (request_id=%s local_id=%s suffix=%s error='%s')",
                      request_id, entry.bridge_local_id, entry.u.add.child_suffix, error_buf);
            bridge_handle_ack_failure_add(entry.bridge_local_id, entry.u.add.child_suffix, error_buf);
            return ESP_RMAKER_OK;
        }
        char child_thing_name[RMAKER_THING_NAME_BUFFER_SIZE] = {0};
        if (json_obj_get_string(p_jctx, "child_node_id", child_thing_name, sizeof(child_thing_name)) != 0) {
            OSAL_LOGW(TAG, "addChild bridgeAck success missing child_node_id (request_id=%s)", request_id);
            bridge_handle_ack_failure_add(entry.bridge_local_id, entry.u.add.child_suffix, "missing child_node_id");
            return ESP_RMAKER_OK;
        }
        bridge_handle_ack_success_add(entry.bridge_local_id, entry.u.add.child_suffix, child_thing_name);
        break;
    }
    case __PEND_KIND_REMOVE:
        if (entry.u.remove.cleanup) {
            OSAL_LOGI(TAG, "removeChild cleanup ack (request_id=%s thing=%s status=%s)",
                      request_id, entry.u.remove.child_thing_name, status);
            bridge_handle_cleanup_ack(entry.bridge_local_id, ok);
        } else if (!ok) {
            OSAL_LOGW(TAG, "removeChild failed (request_id=%s local_id=%s thing=%s error='%s'); local teardown already fired",
                      request_id, entry.bridge_local_id, entry.u.remove.child_thing_name, error_buf);
            bridge_handle_ack_failure_remove_by_local_id(entry.bridge_local_id, error_buf);
        } else {
            OSAL_LOGI(TAG, "removeChild ack (request_id=%s thing=%s)",
                      request_id, entry.u.remove.child_thing_name);
        }
        break;
    }
    return ESP_RMAKER_OK;
}
