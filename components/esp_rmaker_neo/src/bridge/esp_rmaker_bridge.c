/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file esp_rmaker_bridge.c
 * @brief Bridge subsystem entry points and child registry.
 */

/* Public + internal headers */
#include "esp_rmaker_bridge.h"
#include "bridge/bridge_internal.h"
#include "bridge/bridge_child_nvs.h"
#include "bridge/bridge_child_triggers_nvs.h"
#include "constants/bridge.h"
#include "constants/identity.h"
#include "node_config_pending.h"
#include "core_internal.h"
#include "node_internal.h"
#include "services/automation.h"
#include "services/schedules.h"
#include "timeseries.h"

#include "network/mqtt_topics.h"
#include "network/mqtt_channels.h"
#include "network/state_changes.h"
#include "network/cloud/events.h"
#include "network/cloud/manager.h"

#include "esp_rmaker_common_events.h"
#include "esp_rmaker_credentials.h"
#include "esp_rmaker_work_queue.h"
#include "esp_rmaker_runtime_gate.h"
#include "osal_event_loop.h"
#include "retry/manager.h"

/* Crypto + hex utilities for NVS key derivation. */
#include "util/esp_rmaker_crypto.h"
#include "util/esp_rmaker_convert_hex.h"

/* Platform */
#include "osal_log.h"
#include "osal_mem_alloc.h"
#include "osal_scheduler.h"
#include "osal_semaphore.h"
#include "osal_task.h"
#include "osal_ticks.h"

#include "sdkconfig.h"

#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <stdlib.h>

static const char *TAG = "rmng_br_core";

/* Base delay of the child cloud-info retry; it is also the first reply timeout, like self */
#define RMAKER_BRIDGE_CLOUD_INFO_BASE_DELAY_MS 5000

/* Events of the child cloud-info bundle */
#define RMAKER_BRIDGE_CLOUD_INFO_EVENTS ((uint16_t)((1 << RMAKER_CLOUD_EVENT_FLAG_POS_getGroupInfo) | \
    (1 << RMAKER_CLOUD_EVENT_FLAG_POS_getSchedVer) | (1 << RMAKER_CLOUD_EVENT_FLAG_POS_getTriggerVer)))

/* Slot pool ******************************************************************/

/**
 * @brief One slot in the bridge child pool.
 *
 * The pool is sized at compile time by ``CONFIG_ESP_RMAKER_NEO_BRIDGE_MAX_CHILDREN``.
 * Each slot statically owns both the child handle (so its address is
 * stable forever) and the topic ctx that downstream subsystems hold
 * by pointer. The ``in_use`` flag is the slot's lifecycle bit and is
 * aliased into ``ctx.valid`` so consumers can detect teardown without
 * any explicit purge step.
 */
struct __bridge_child_slot {
    bool in_use;                          /**< Set while the slot is live. */
    struct esp_rmaker_bridge_child child; /**< Stable child handle address. */
    _esp_rmaker_node_t node;              /**< Per-child node (info/attrs/
                                               tags/devices/topic_ctx).
                                               ``node.topic_ctx.valid`` is
                                               aliased to ``in_use``. */
};

/* Allocated once at ``bridge_internal_init`` (prefers SPIRAM via
 * OSAL_CALLOC_EXTRAM) and freed at ``bridge_internal_deinit``. Held
 * as a heap pointer rather than a static array because at large
 * CONFIG_ESP_RMAKER_NEO_BRIDGE_MAX_CHILDREN the per-slot embedded node makes this
 * the dominant static-DRAM consumer, overflowing internal RAM. The array
 * is allocated exactly once for the bridge's lifetime, so slot addresses
 * (``&slot.child`` / ``&node.topic_ctx``) stay stable for as long as
 * downstream holds them - same guarantee the static array gave. */
static struct __bridge_child_slot *__child_pool = NULL;

/* Topic-ctx ops *************************************************************/

static int __child_write_thing_name(void *priv, char *buf, size_t buf_size)
{
    struct esp_rmaker_bridge_child *c = (struct esp_rmaker_bridge_child *)priv;
    if (!c || !c->thing_name) {
        return -1;
    }
    int written = snprintf(buf, buf_size, "%s", c->thing_name);
    return (written > 0 && (size_t)written < buf_size) ? written : -1;
}

static int __child_write_group_info_str(void *priv, char *buf, size_t buf_size)
{
    struct esp_rmaker_bridge_child *c = (struct esp_rmaker_bridge_child *)priv;
    const char *gi = (c && c->group_info_str) ? c->group_info_str : "";
    int written = snprintf(buf, buf_size, "%s", gi);
    return (written >= 0 && (size_t)written < buf_size) ? written : -1;
}

const esp_rmaker_topic_ops_t bridge_child_topic_ops = {
    .write_thing_name = __child_write_thing_name,
    .write_group_info_str = __child_write_group_info_str,
};

/* Module state ***************************************************************/

static bool __initialized = false;

/** Tracks whether a disconnect has occurred since last connect. The
 *  MQTT-connected handler is a no-op on first connect (initial cloud-info
 *  bundles are driven by the commit-devices path); only an actual reconnect
 *  needs to re-fan-out per-child events. */
static bool __has_disconnected = false;

/** Guard for the child pool and per-child mutable fields. */
static osal_semaphore_handle_t __children_mutex = NULL;

/** One retry for every child bundle that has no usable reply */
static retry_manager_context_t __cloud_info_retry;

static esp_rmaker_error_t __cloud_info_retry_work_fn(void *unused);

static void __remove_child_task(void *arg);

/** Set by the last self getGroupInfo reply: the bridge has a primary group */
static bool __self_has_primary = false;

/** A registration job is in the work queue */
static bool __register_queued = false;

/** Fires when the backoff delay of the first waiting child ends */
static osal_scheduler_task_handle_t __register_timer = NULL;

static void __register_work(void *unused);
static void __register_kick(void);

typedef enum {
    __CLEANUP_QUEUED, /**< Waits for the cloud subscription. */
    __CLEANUP_SENT,   /**< removeChild waits for its bridgeAck. */
    __CLEANUP_PARKED, /**< Failed; retries on the next self getGroupInfo or after the maximum retry delay. */
} __cleanup_state_t;

/** removeChild for a child that the node freed before this boot's registration; RAM-only */
typedef struct __cleanup {
    struct __cleanup *next;
    __cleanup_state_t state;
    osal_tick_type_t parked_ticks;
    char *thing_name;
    char *local_id;
} __cleanup_t;

static __cleanup_t *__cleanups = NULL;
static size_t __cleanup_count = 0;

#if CONFIG_ESP_RMAKER_NEO_HOST_CTRL
/** Single registered per-child event observer + its private cookie.
 *  Today only the remote-layer bridge handler registers here. */
static bridge_internal_child_event_cb_t __child_event_cb = NULL;
static void *__child_event_cb_priv = NULL;
#endif

/** Resolve the slot containing the given child handle. */
static inline struct __bridge_child_slot *__slot_of(struct esp_rmaker_bridge_child *c)
{
    return (struct __bridge_child_slot *)((char *)c - offsetof(struct __bridge_child_slot, child));
}

static void __lock(void)
{
    if (__children_mutex) {
        osal_semaphore_take(__children_mutex, OSAL_MAX_DELAY);
    }
}

static void __unlock(void)
{
    if (__children_mutex) {
        osal_semaphore_give(__children_mutex);
    }
}

/* Validation helpers *********************************************************/

/* NVS key derivation: SHA-256(bridge_local_id), first 7 bytes,
 * hex-encoded -> 14 chars + NUL. Stable across reboots; collision risk
 * with SHA-256 truncation to 56 bits is negligible for the bounded
 * child pool. */
#define __NVS_KEY_RAW_BYTES 7

esp_rmaker_error_t bridge_internal_compute_nvs_key(const char *bridge_local_id, char *out, size_t out_size)
{
    if (!bridge_local_id || bridge_local_id[0] == '\0' || !out || out_size < RMAKER_NVS_KEY_LEN_MAX + 1) {
        return ESP_RMAKER_INVALID_ARG;
    }
    uint8_t hash[RMAKER_CRYPTO_SHA256_HASH_LEN];
    esp_rmaker_error_t err = esp_rmaker_crypto_gen_sha256(
                                 (const uint8_t *)bridge_local_id, strlen(bridge_local_id), hash);
    if (err != ESP_RMAKER_OK) {
        return err;
    }
    /* 7 bytes -> 14 hex chars + NUL fits in 15-char NVS key cap. */
    return esp_rmaker_convert_bytes_to_hex(hash, __NVS_KEY_RAW_BYTES, out, out_size);
}

esp_rmaker_error_t bridge_internal_compute_param_nvs_key(const char *bridge_local_id, const char *device_id,
        const char *param_id, char *out, size_t out_size)
{
    if (!bridge_local_id || bridge_local_id[0] == '\0' || !device_id || !param_id || !out ||
            out_size < RMAKER_NVS_KEY_LEN_MAX + 1) {
        return ESP_RMAKER_INVALID_ARG;
    }
    size_t local_len = strlen(bridge_local_id) + 1;
    size_t device_len = strlen(device_id) + 1;
    size_t param_len = strlen(param_id) + 1;
    size_t len = local_len + device_len + param_len;
    char *input = OSAL_MALLOC_EXTRAM(len);
    if (!input) {
        return ESP_RMAKER_NO_MEM;
    }
    /* NUL separators keep "a/b" + "c" and "a" + "b/c" apart */
    memcpy(input, bridge_local_id, local_len);
    memcpy(input + local_len, device_id, device_len);
    memcpy(input + local_len + device_len, param_id, param_len);
    uint8_t hash[RMAKER_CRYPTO_SHA256_HASH_LEN];
    esp_rmaker_error_t err = esp_rmaker_crypto_gen_sha256((const uint8_t *)input, len, hash);
    free(input);
    if (err != ESP_RMAKER_OK) {
        return err;
    }
    return esp_rmaker_convert_bytes_to_hex(hash, __NVS_KEY_RAW_BYTES, out, out_size);
}

bool bridge_internal_valid_suffix(const char *s)
{
    if (s == NULL || s[0] == '\0') {
        return false;
    }
    size_t n = strlen(s);
    if (n > 32) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        bool ok = (c >= 'a' && c <= 'z') ||
                  (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') ||
                  c == '_';
        if (!ok) {
            return false;
        }
    }
    return true;
}

/* Registry ops (lock-held) ***************************************************/

static struct esp_rmaker_bridge_child *__find_by_local_id_locked(const char *bridge_local_id)
{
    if (!__child_pool) {
        return NULL;
    }
    for (size_t i = 0; i < CONFIG_ESP_RMAKER_NEO_BRIDGE_MAX_CHILDREN; i++) {
        struct __bridge_child_slot *s = &__child_pool[i];
        if (!s->in_use) {
            continue;
        }
        if (s->child.bridge_local_id && strcmp(s->child.bridge_local_id, bridge_local_id) == 0) {
            return &s->child;
        }
    }
    return NULL;
}

static struct esp_rmaker_bridge_child *__find_by_thing_name_locked(const char *thing_name)
{
    if (!__child_pool) {
        return NULL;
    }
    for (size_t i = 0; i < CONFIG_ESP_RMAKER_NEO_BRIDGE_MAX_CHILDREN; i++) {
        struct __bridge_child_slot *s = &__child_pool[i];
        if (!s->in_use) {
            continue;
        }
        if (s->child.thing_name && strcmp(s->child.thing_name, thing_name) == 0) {
            return &s->child;
        }
    }
    return NULL;
}

static struct esp_rmaker_bridge_child *__find_by_nvs_key_locked(const char *nvs_key)
{
    if (!__child_pool) {
        return NULL;
    }
    for (size_t i = 0; i < CONFIG_ESP_RMAKER_NEO_BRIDGE_MAX_CHILDREN; i++) {
        struct __bridge_child_slot *s = &__child_pool[i];
        if (!s->in_use) {
            continue;
        }
        if (strcmp(s->child.nvs_key, nvs_key) == 0) {
            return &s->child;
        }
    }
    return NULL;
}

static struct esp_rmaker_bridge_child *__alloc_child_locked(const char *child_suffix, const char *bridge_local_id)
{
    if (!__child_pool) {
        return NULL;
    }
    struct __bridge_child_slot *slot = NULL;
    for (size_t i = 0; i < CONFIG_ESP_RMAKER_NEO_BRIDGE_MAX_CHILDREN; i++) {
        if (!__child_pool[i].in_use) {
            slot = &__child_pool[i];
            break;
        }
    }
    if (!slot) {
        OSAL_LOGE(TAG, "Bridge child pool exhausted (%d slots)", CONFIG_ESP_RMAKER_NEO_BRIDGE_MAX_CHILDREN);
        return NULL;
    }

    struct esp_rmaker_bridge_child *c = &slot->child;
    memset(c, 0, sizeof(*c));
    c->child_suffix = OSAL_STRDUP_EXTRAM(child_suffix);
    c->bridge_local_id = OSAL_STRDUP_EXTRAM(bridge_local_id);
    c->group_info_str = OSAL_STRDUP_EXTRAM("");
    if (!c->child_suffix || !c->bridge_local_id || !c->group_info_str) {
        free(c->child_suffix);
        free(c->bridge_local_id);
        free(c->group_info_str);
        memset(c, 0, sizeof(*c));
        return NULL;
    }
    c->sched_progress.pending_version = -1;
    c->trigger_progress.pending_version = -1;

    /* Derive the NVS key once now; same id -> same key across reboots. */
    if (bridge_internal_compute_nvs_key(bridge_local_id, c->nvs_key, sizeof(c->nvs_key)) != ESP_RMAKER_OK) {
        OSAL_LOGE(TAG, "Failed to compute NVS key for child '%s'", bridge_local_id);
        free(c->child_suffix);
        free(c->bridge_local_id);
        free(c->group_info_str);
        memset(c, 0, sizeof(*c));
        return NULL;
    }

    _esp_rmaker_node_init(&slot->node);
    slot->node.topic_ctx = (esp_rmaker_topic_ctx_t) {
        .ops = &bridge_child_topic_ops,
        .priv = c,
        .valid = &slot->in_use,
    };
    /* Publish the slot only after every field is populated; ``in_use``
     * is the validity flag downstream consumers read. */
    slot->in_use = true;
    return c;
}

static void __free_child_locked(struct esp_rmaker_bridge_child *target)
{
    if (!target) {
        return;
    }
    struct __bridge_child_slot *slot = __slot_of(target);
    if (!slot->in_use) {
        return;
    }
    /* Invalidate first so any concurrent state/timeseries publish sees
     * the ctx as gone before we tear the priv strings down. */
    slot->in_use = false;
    free(target->thing_name);
    free(target->bridge_local_id);
    free(target->child_suffix);
    free(target->group_info_str);
    memset(target, 0, sizeof(*target));
    /* Tear down per-child node contents. Leave node.topic_ctx populated;
     * validity flag (in_use, just cleared) governs use. */
    _esp_rmaker_node_reset(&slot->node);
}

/* True if the cloud registered the child and the child does not wait for its remove */
static bool __registered_locked(struct esp_rmaker_bridge_child *c)
{
    return __slot_of(c)->in_use && c->cloud_state == ESP_RMAKER_BRIDGE_CHILD_REGISTERED &&
           c->state == ESP_RMAKER_BRIDGE_CHILD_STATE_ACTIVE;
}

/* Erases the persisted data of a child that goes away for good, then frees it; returns its node */
static const esp_rmaker_node_t *__erase_and_free_locked(struct esp_rmaker_bridge_child *c)
{
    const esp_rmaker_node_t *node = bridge_internal_child_node(c);
    /* The in-RAM trigger list goes with the node reset in __free_child_locked */
    (void)bridge_child_triggers_nvs_erase(c);
    esp_rmaker_schedule_service_erase_node(node);
    (void)esp_rmaker_node_clear_stored_values(node);
    __free_child_locked(c);
    return node;
}

static char *__compute_child_thing_name(const char *suffix)
{
    char *self = NULL;
    if (esp_rmaker_credentials_get_thing_name(&self) != ESP_RMAKER_OK || !self) {
        return NULL;
    }
    size_t need = strlen(self) + 2 /* "--" */ + strlen(suffix) + 1;
    char *out = (char *)OSAL_CALLOC_EXTRAM(need, sizeof(char));
    if (out) {
        snprintf(out, need, "%s--%s", self, suffix);
    }
    free(self);
    return out;
}

/* bridge_to_cloud.c hooks (forward decls; defined in bridge_to_cloud.c) ******/

esp_rmaker_error_t bridge_to_cloud_publish_add_child(struct esp_rmaker_bridge_child *child);
esp_rmaker_error_t bridge_to_cloud_publish_remove_child(struct esp_rmaker_bridge_child *child);
esp_rmaker_error_t bridge_to_cloud_publish_cleanup_remove(const char *thing_name, const char *local_id);
esp_rmaker_error_t bridge_to_cloud_init(void);
void bridge_to_cloud_deinit(void);
void bridge_handle_ack_failure_add(const char *bridge_local_id, const char *child_suffix, const char *error);

/* bridge_subscriber.c hooks (forward decls) **********************************/

esp_rmaker_error_t bridge_subscriber_subscribe_all(uint8_t *out_issued);
esp_rmaker_error_t bridge_subscriber_unsubscribe_all(uint8_t *out_issued);

/* Internal contract impl ****************************************************/

esp_rmaker_error_t bridge_internal_subscribe(uint8_t *out_issued)
{
    return bridge_subscriber_subscribe_all(out_issued);
}

esp_rmaker_error_t bridge_internal_unsubscribe(uint8_t *out_issued)
{
    return bridge_subscriber_unsubscribe_all(out_issued);
}

void bridge_internal_for_each_registered_child(bridge_internal_child_visitor_t visitor, void *priv)
{
    if (!visitor || !__child_pool) {
        return;
    }
    __lock();
    for (size_t i = 0; i < CONFIG_ESP_RMAKER_NEO_BRIDGE_MAX_CHILDREN; i++) {
        if (__registered_locked(&__child_pool[i].child)) {
            (void)visitor(&__child_pool[i].child, priv);
        }
    }
    __unlock();
}

esp_rmaker_bridge_child_handle_t bridge_internal_find_by_thing_name(const char *thing_name)
{
    if (!thing_name) {
        return NULL;
    }
    __lock();
    struct esp_rmaker_bridge_child *c = __find_by_thing_name_locked(thing_name);
    struct esp_rmaker_bridge_child *hit = (c && __registered_locked(c)) ? c : NULL;
    __unlock();
    return hit;
}

esp_rmaker_bridge_child_handle_t bridge_internal_find_by_local_id(const char *bridge_local_id)
{
    if (!bridge_local_id) {
        return NULL;
    }
    __lock();
    struct esp_rmaker_bridge_child *c = __find_by_local_id_locked(bridge_local_id);
    __unlock();
    return c;
}

bool bridge_internal_remove_pending_by_local_id(const char *bridge_local_id)
{
    if (!bridge_local_id) {
        return false;
    }
    __lock();
    struct esp_rmaker_bridge_child *c = __find_by_local_id_locked(bridge_local_id);
    bool pending = c && c->state == ESP_RMAKER_BRIDGE_CHILD_STATE_REMOVING;
    __unlock();
    return pending;
}

esp_rmaker_bridge_child_handle_t bridge_internal_find_by_nvs_key(const char *nvs_key)
{
    if (!nvs_key || !nvs_key[0]) {
        return NULL;
    }
    __lock();
    struct esp_rmaker_bridge_child *c = __find_by_nvs_key_locked(nvs_key);
    __unlock();
    return c;
}

esp_rmaker_node_t *bridge_internal_child_node(esp_rmaker_bridge_child_handle_t child)
{
    if (!child) {
        return NULL;
    }
    return (esp_rmaker_node_t *)&__slot_of(child)->node;
}

esp_rmaker_bridge_child_handle_t bridge_internal_child_from_node(const esp_rmaker_node_t *node)
{
    if (!node || !__child_pool) {
        return NULL;
    }
    /* Slot-embedded nodes live inside __child_pool; reject anything outside. */
    for (size_t i = 0; i < CONFIG_ESP_RMAKER_NEO_BRIDGE_MAX_CHILDREN; i++) {
        if ((const _esp_rmaker_node_t *)node == &__child_pool[i].node) {
            return __child_pool[i].in_use ? &__child_pool[i].child : NULL;
        }
    }
    return NULL;
}

esp_rmaker_bridge_child_handle_t bridge_internal_child_from_ctx(const esp_rmaker_topic_ctx_t *ctx)
{
    if (!ctx || ctx == &esp_rmaker_topic_ctx_self || !__child_pool) {
        return NULL;
    }
    /* Slot ctx pointers now live inside each slot's embedded node. */
    for (size_t i = 0; i < CONFIG_ESP_RMAKER_NEO_BRIDGE_MAX_CHILDREN; i++) {
        if (&__child_pool[i].node.topic_ctx == ctx) {
            return __child_pool[i].in_use ? &__child_pool[i].child : NULL;
        }
    }
    return NULL;
}

void bridge_internal_for_each_registered_node(esp_rmaker_node_visitor_t visitor, void *priv)
{
    if (!visitor || !__child_pool) {
        return;
    }
    __lock();
    for (size_t i = 0; i < CONFIG_ESP_RMAKER_NEO_BRIDGE_MAX_CHILDREN; i++) {
        if (__registered_locked(&__child_pool[i].child)) {
            (void)visitor((esp_rmaker_node_t *)&__child_pool[i].node, priv);
        }
    }
    __unlock();
}

void bridge_internal_for_each_local_node(esp_rmaker_node_visitor_t visitor, void *priv)
{
    if (!visitor || !__child_pool) {
        return;
    }
    __lock();
    for (size_t i = 0; i < CONFIG_ESP_RMAKER_NEO_BRIDGE_MAX_CHILDREN; i++) {
        if (__child_pool[i].in_use) {
            (void)visitor((esp_rmaker_node_t *)&__child_pool[i].node, priv);
        }
    }
    __unlock();
}

bool bridge_internal_ctx_registered(const esp_rmaker_topic_ctx_t *ctx)
{
    esp_rmaker_bridge_child_handle_t child = bridge_internal_child_from_ctx(ctx);
    return child && child->cloud_state == ESP_RMAKER_BRIDGE_CHILD_REGISTERED &&
           child->state == ESP_RMAKER_BRIDGE_CHILD_STATE_ACTIVE;
}

bool bridge_internal_child_register_stopped(esp_rmaker_bridge_child_handle_t child)
{
    if (!child) {
        return false;
    }
    __lock();
    bool stopped = __slot_of(child)->in_use && child->register_hold == ESP_RMAKER_BRIDGE_REGISTER_HOLD_STOP;
    __unlock();
    return stopped;
}

bool bridge_internal_child_defer_node_config(esp_rmaker_bridge_child_handle_t child)
{
    if (!child) {
        return false;
    }
    __lock();
    bool defer = !__registered_locked(child);
    if (defer) {
        child->node_config_wanted = true;
    }
    __unlock();
    return defer;
}

const char *bridge_internal_child_local_id(esp_rmaker_bridge_child_handle_t child)
{
    return child ? child->bridge_local_id : NULL;
}

const char *bridge_internal_child_group_info_str(esp_rmaker_bridge_child_handle_t child)
{
    return child ? child->group_info_str : NULL;
}

esp_rmaker_error_t bridge_internal_child_set_group_info_str(esp_rmaker_bridge_child_handle_t child, const char *new_str)
{
    if (!child) {
        return ESP_RMAKER_INVALID_ARG;
    }
    char *dup = OSAL_STRDUP_EXTRAM(new_str ? new_str : "");
    if (!dup) {
        return ESP_RMAKER_NO_MEM;
    }
    __lock();
    free(child->group_info_str);
    child->group_info_str = dup;
    __unlock();
    return ESP_RMAKER_OK;
}

const char *bridge_internal_child_nvs_key(esp_rmaker_bridge_child_handle_t child)
{
    return child ? child->nvs_key : NULL;
}

esp_rmaker_bridge_version_progress_t *bridge_internal_child_version_progress(
    esp_rmaker_bridge_child_handle_t child, bridge_version_kind_t kind)
{
    if (!child) {
        return NULL;
    }
    return (kind == BRIDGE_VERSION_KIND_SCHED) ? &child->sched_progress : &child->trigger_progress;
}

bool bridge_internal_child_group_setup_done(esp_rmaker_bridge_child_handle_t child)
{
    if (!child) {
        return false;
    }
    __lock();
    bool v = child->group_setup_done;
    __unlock();
    return v;
}

bool bridge_internal_child_devices_committed(esp_rmaker_bridge_child_handle_t child)
{
    if (!child) {
        return false;
    }
    __lock();
    bool v = child->devices_committed;
    __unlock();
    return v;
}

void bridge_internal_child_set_group_setup_done(esp_rmaker_bridge_child_handle_t child, bool done)
{
    if (!child) {
        return;
    }
    __lock();
    child->group_setup_done = done;
    __unlock();
}

void bridge_internal_child_cloud_info_replied(esp_rmaker_bridge_child_handle_t child, uint16_t events)
{
    if (!child) {
        return;
    }
    __lock();
    if (__slot_of(child)->in_use) {
        child->cloud_info_missing &= (uint16_t)~events;
    }
    __unlock();
}

uint16_t bridge_internal_child_cloud_info_missing(esp_rmaker_bridge_child_handle_t child)
{
    if (!child) {
        return 0;
    }
    __lock();
    uint16_t missing = __slot_of(child)->in_use ? child->cloud_info_missing : 0;
    __unlock();
    return missing;
}

/* Test-only helpers ********************************************************/

esp_rmaker_error_t bridge_internal_test_run_cloud_info_retry(void)
{
    return __cloud_info_retry_work_fn(NULL);
}

void bridge_internal_test_run_remove_child(const char *bridge_local_id)
{
    char *local_id = bridge_local_id ? OSAL_STRDUP_EXTRAM(bridge_local_id) : NULL;
    if (local_id) {
        __remove_child_task(local_id);
    }
}

void bridge_internal_test_run_register(void)
{
    __register_work(NULL);
}

void bridge_internal_test_end_register_backoff(void)
{
    __lock();
    for (size_t i = 0; __child_pool && i < CONFIG_ESP_RMAKER_NEO_BRIDGE_MAX_CHILDREN; i++) {
        struct esp_rmaker_bridge_child *c = &__child_pool[i].child;
        c->register_failed_ticks -= osal_ticks_from_ms(c->register_delay_s * 1000);
    }
    __unlock();
}

esp_rmaker_bridge_child_handle_t bridge_internal_test_seed_child(
    const char *child_suffix, const char *bridge_local_id, const char *thing_name)
{
    if (!child_suffix || !bridge_local_id || !thing_name) {
        return NULL;
    }
    if (!bridge_internal_valid_suffix(child_suffix)) {
        return NULL;
    }
    if (!__initialized) {
        if (bridge_internal_init() != ESP_RMAKER_OK) {
            return NULL;
        }
    }
    __lock();
    if (__find_by_local_id_locked(bridge_local_id) != NULL) {
        __unlock();
        return NULL;
    }
    struct esp_rmaker_bridge_child *c = __alloc_child_locked(child_suffix, bridge_local_id);
    if (!c) {
        __unlock();
        return NULL;
    }
    /* Promote straight to REGISTERED; the public path waits for bridgeAck. */
    c->thing_name = OSAL_STRDUP_EXTRAM(thing_name);
    if (!c->thing_name) {
        __free_child_locked(c);
        __unlock();
        return NULL;
    }
    c->cloud_state = ESP_RMAKER_BRIDGE_CHILD_REGISTERED;
    __unlock();
    return c;
}

esp_rmaker_error_t bridge_internal_test_free_pool(void)
{
    if (__initialized) {
        return ESP_RMAKER_INVALID_STATE;
    }
    free(__child_pool);
    __child_pool = NULL;
    return ESP_RMAKER_OK;
}


/* Per-child ON-CONNECT pathway *********************************************/

/**
 * @brief Send the per-child cloud-event 3-bundle on the child's ctx.
 *
 * Mirrors self's ::esp_rmaker_get_cloud_info but child-scoped: only the
 * three events whose responses are per-Thing (getGroupInfo, getSchedVer,
 * getTriggerVer). getAlexaEn / getGVAEn are intentionally omitted -
 * those are group-global, and the bridge's own response applies to all
 * children in the group.
 */
static void __send_child_cloud_info(esp_rmaker_bridge_child_handle_t child)
{
    const esp_rmaker_topic_ctx_t *ctx = esp_rmaker_node_topic_ctx(bridge_internal_child_node(child));
    if (!ctx) {
        return;
    }
    esp_rmaker_cloud_event_t events[3] = {0};
    esp_rmaker_cloud_event_t *p = events;
    esp_rmaker_error_t err;

    err = esp_rmaker_cloud_event_getGroupInfo(p++);
    if (err != ESP_RMAKER_OK) {
        OSAL_LOGE(TAG, "child on-connect: getGroupInfo build failed: %d", err);
        return;
    }
    err = esp_rmaker_cloud_event_getSchedVer(p++);
    if (err != ESP_RMAKER_OK) {
        OSAL_LOGE(TAG, "child on-connect: getSchedVer build failed: %d", err);
        return;
    }
    err = esp_rmaker_cloud_event_getTriggerVer(p);
    if (err != ESP_RMAKER_OK) {
        OSAL_LOGE(TAG, "child on-connect: getTriggerVer build failed: %d", err);
        return;
    }

    /* Set before the send, so that a failed send is also sent again */
    __lock();
    if (__slot_of(child)->in_use) {
        child->cloud_info_missing = RMAKER_BRIDGE_CLOUD_INFO_EVENTS;
    }
    __unlock();

    err = esp_rmaker_cloud_manager_send(ctx, events, sizeof(events) / sizeof(events[0]), MQTT_CHANNEL_SUB_CLOUD_MANAGER_BRIDGE_CHILD_CLOUD_INFO);
    if (err != ESP_RMAKER_OK) {
        OSAL_LOGE(TAG, "child on-connect: cloud_manager_send failed: %d", err);
    }
}

/* Sends the bundle again to each committed child with a missing reply; stops when none is left */
static esp_rmaker_error_t __cloud_info_retry_work_fn(void *unused)
{
    (void)unused;
    if (!esp_rmaker_should_do_work() || !__child_pool) {
        return ESP_RMAKER_OK;
    }
    bool resent = false;
    for (size_t i = 0; i < CONFIG_ESP_RMAKER_NEO_BRIDGE_MAX_CHILDREN; i++) {
        struct __bridge_child_slot *s = &__child_pool[i];
        __lock();
        bool due = __registered_locked(&s->child) && s->child.devices_committed && s->child.cloud_info_missing != 0;
        __unlock();
        if (due) {
            __send_child_cloud_info(&s->child);
            resent = true;
        }
    }
    if (resent) {
        retry_manager_resume_context(&__cloud_info_retry);
    }
    return ESP_RMAKER_OK;
}

/* Restarts the reply timeout at the base delay */
static void __cloud_info_retry_restart_task(void *unused)
{
    (void)unused;
    retry_manager_stop_context(&__cloud_info_retry);
    retry_manager_resume_context(&__cloud_info_retry);
}

static void bridge_internal_child_on_connect_task(void *child_arg)
{
    esp_rmaker_bridge_child_handle_t child = (esp_rmaker_bridge_child_handle_t)child_arg;
    if (!child) {
        return;
    }
    const esp_rmaker_topic_ctx_t *ctx = esp_rmaker_node_topic_ctx(bridge_internal_child_node(child));
    if (!ctx) {
        return;
    }
    /* Each connect starts a new version/details handshake */
    esp_rmaker_cloud_events_reset_version_progress(ctx);

    __send_child_cloud_info(child);
    __cloud_info_retry_restart_task(NULL);

    /* Rehydrate this child's automation triggers from NVS now that its
     * devices are committed (trigger paths reference child params). A
     * subsequent cloud getTriggerDetails will overwrite as needed. */
    (void)esp_rmaker_automation_service_reload_for_node(bridge_internal_child_node(child));
}

/* Visitor for the MQTT-connect fan-out. Skips children whose devices
 * haven't been committed yet - until commit_devices, the local view is
 * incomplete and a cloud-info round-trip (which the cloud uses to
 * confirm group / sched / trigger state) would race against the
 * incoming params. */
static esp_rmaker_error_t __on_connect_visitor(esp_rmaker_bridge_child_handle_t child, void *unused)
{
    (void)unused;
    if (!child || !child->devices_committed) {
        return ESP_RMAKER_OK;
    }
    /* Republish online - parent reconnect must re-affirm child reachability,
     * otherwise cloud (which marks the child offline on parent disconnect) stays
     * out-of-sync. Online is the per-node flag (single source of truth). Mirrors
     * self's path in esp_rmaker_check_and_report_online_status. */
    const esp_rmaker_node_t *cnode = bridge_internal_child_node(child);
    if (esp_rmaker_state_mark_for_update_online_for_node(cnode, esp_rmaker_node_is_online(cnode)) == ESP_RMAKER_OK) {
        bridge_internal_dispatch_child_event(child, BRIDGE_CHILD_EVENT_ONLINE);
    }
    osal_err_t qerr = esp_rmaker_work_queue_add_task(bridge_internal_child_on_connect_task, (void *)child);
    return (qerr == OSAL_ERR_OK) ? ESP_RMAKER_OK : ESP_RMAKER_FAIL;
}

/**
 * @brief Bridge's handler for ``RMAKER_MQTT_EVENT_CONNECTED`` /
 *        ``RMAKER_MQTT_EVENT_DISCONNECTED``.
 *
 * Recovery-only: the cloud-info bundle for first-connect is driven by
 * ``commit_devices``. This handler only fires the fan-out when a real
 * disconnect has occurred since the last connect - preventing redundant
 * publishes on the initial connect.
 */
static void __bridge_on_mqtt_state(void *unused_arg, osal_event_base_t base, int32_t id, void *unused_data)
{
    (void)unused_arg;
    (void)base;
    (void)unused_data;
    if (!__initialized) {
        return;
    }
    if (id == RMAKER_MQTT_EVENT_DISCONNECTED) {
        __has_disconnected = true;
        return;
    }
    if (id != RMAKER_MQTT_EVENT_CONNECTED) {
        return;
    }
    if (!__has_disconnected) {
        /* First connect: send again the bundles that commit_devices sent before the connection */
        esp_rmaker_work_queue_add_task(__cloud_info_retry_restart_task, NULL);
        return;
    }
    __has_disconnected = false;
    bridge_internal_for_each_registered_child(__on_connect_visitor, NULL);
}

/* Bridge response handlers (called from bridge_events.c) ********************/

#include "esp_rmaker_event_loop.h"
#include "osal_event_loop.h"

static void __post_event(int32_t event_id, const void *data, size_t data_len)
{
    osal_event_post(RMAKER_EVENT, event_id, (void *)data, data_len, OSAL_MAX_DELAY);
}

/* Copies src into an event field; NULL gives "". */
static void __event_str(char *dst, size_t dst_size, const char *src)
{
    snprintf(dst, dst_size, "%s", src ? src : "");
}

static void __post_removed(const char *thing_name, const char *bridge_local_id)
{
    esp_rmaker_event_bridge_child_removed_t event;
    __event_str(event.child_thing_name, sizeof(event.child_thing_name), thing_name);
    __event_str(event.bridge_local_id, sizeof(event.bridge_local_id), bridge_local_id);
    __post_event(RMAKER_EVENT_BRIDGE_CHILD_REMOVED, &event, sizeof(event));
}

static void __post_failed(int32_t event_id, const char *child_suffix, const char *bridge_local_id, const char *error)
{
    esp_rmaker_event_bridge_child_failed_t event;
    __event_str(event.child_suffix, sizeof(event.child_suffix), child_suffix);
    __event_str(event.bridge_local_id, sizeof(event.bridge_local_id), bridge_local_id);
    __event_str(event.error, sizeof(event.error), error);
    __post_event(event_id, &event, sizeof(event));
}

/* Sends the removeChild that remove_child deferred; on failure the child stays registered. */
static bool __publish_deferred_remove(struct esp_rmaker_bridge_child *c)
{
    esp_rmaker_error_t err = bridge_to_cloud_publish_remove_child(c);
    if (err == ESP_RMAKER_OK) {
        return true;
    }
    OSAL_LOGW(TAG, "Deferred removeChild publish failed: %d", (int)err);
    char local_id[RMAKER_BRIDGE_LOCAL_ID_BUF_SIZE];
    __lock();
    c->state = ESP_RMAKER_BRIDGE_CHILD_STATE_ACTIVE;
    __event_str(local_id, sizeof(local_id), c->bridge_local_id);
    __unlock();
    __post_failed(RMAKER_EVENT_BRIDGE_CHILD_REMOVE_FAILED, NULL, local_id, "publish failed");
    return false;
}

/* Cleanup queue **************************************************************/

static __cleanup_t *__cleanup_find_locked(const char *local_id)
{
    for (__cleanup_t *e = __cleanups; e; e = e->next) {
        if (strcmp(e->local_id, local_id) == 0) {
            return e;
        }
    }
    return NULL;
}

static void __cleanup_unlink_locked(__cleanup_t *target)
{
    for (__cleanup_t **pp = &__cleanups; *pp; pp = &(*pp)->next) {
        if (*pp == target) {
            *pp = target->next;
            free(target->thing_name);
            free(target->local_id);
            free(target);
            __cleanup_count--;
            return;
        }
    }
}

static void __cleanup_add_locked(const char *thing_name, const char *local_id)
{
    if (!thing_name || !local_id || __cleanup_find_locked(local_id)) {
        return;
    }
    if (__cleanup_count >= CONFIG_ESP_RMAKER_NEO_BRIDGE_MAX_CHILDREN) {
        OSAL_LOGW(TAG, "Cleanup queue full; the cloud may keep child %s", thing_name);
        return;
    }
    __cleanup_t *e = OSAL_CALLOC_EXTRAM(1, sizeof(*e));
    char *thing_dup = OSAL_STRDUP_EXTRAM(thing_name);
    char *local_dup = OSAL_STRDUP_EXTRAM(local_id);
    if (!e || !thing_dup || !local_dup) {
        OSAL_LOGW(TAG, "No memory for the cleanup of child %s; the cloud may keep it", thing_name);
        free(e);
        free(thing_dup);
        free(local_dup);
        return;
    }
    e->state = __CLEANUP_QUEUED;
    e->thing_name = thing_dup;
    e->local_id = local_dup;
    e->next = __cleanups;
    __cleanups = e;
    __cleanup_count++;
}

static void __cleanup_free_all_locked(void)
{
    while (__cleanups) {
        __cleanup_unlink_locked(__cleanups);
    }
}

static bool __cleanup_due_locked(const __cleanup_t *e, osal_tick_type_t now, uint32_t *wait_ms)
{
    if (e->state == __CLEANUP_QUEUED) {
        return true;
    }
    if (e->state != __CLEANUP_PARKED) {
        return false;
    }
    uint32_t delay_ms = CONFIG_ESP_RMAKER_NEO_BRIDGE_REGISTER_RETRY_MAX_S * 1000;
    uint32_t gone_ms = osal_ms_from_ticks(now - e->parked_ticks);
    if (gone_ms >= delay_ms) {
        return true;
    }
    *wait_ms = delay_ms - gone_ms;
    return false;
}

static void __cleanup_park(const char *local_id)
{
    __lock();
    __cleanup_t *e = __cleanup_find_locked(local_id);
    if (e && e->state == __CLEANUP_SENT) {
        e->state = __CLEANUP_PARKED;
        e->parked_ticks = osal_task_get_tick_count();
    }
    __unlock();
}

/* Frees a child that the cloud did not register on this boot; an earlier boot may have, so queue a removeChild */
static const esp_rmaker_node_t *__free_unregistered_locked(struct esp_rmaker_bridge_child *c)
{
    /* After a stop error the thing name can belong to another child, which removeChild would remove */
    if (c->register_hold != ESP_RMAKER_BRIDGE_REGISTER_HOLD_STOP) {
        __cleanup_add_locked(c->thing_name, c->bridge_local_id);
    }
    return __erase_and_free_locked(c);
}

/* Sends removeChild for the due cleanups, up to the in-flight cap */
static void __cleanup_send(void)
{
    char thing_name[RMAKER_THING_NAME_BUFFER_SIZE];
    char local_id[RMAKER_BRIDGE_LOCAL_ID_BUF_SIZE];
    for (;;) {
        osal_tick_type_t now = osal_task_get_tick_count();
        size_t sent = 0;
        __cleanup_t *next = NULL;
        __lock();
        for (__cleanup_t *e = __cleanups; e; e = e->next) {
            uint32_t wait_ms;
            if (e->state == __CLEANUP_SENT) {
                sent++;
            } else if (!next && __cleanup_due_locked(e, now, &wait_ms)) {
                next = e;
            }
        }
        if (!next || sent >= CONFIG_ESP_RMAKER_NEO_BRIDGE_REGISTER_MAX_IN_FLIGHT) {
            __unlock();
            return;
        }
        next->state = __CLEANUP_SENT;
        __event_str(thing_name, sizeof(thing_name), next->thing_name);
        __event_str(local_id, sizeof(local_id), next->local_id);
        __unlock();
        if (bridge_to_cloud_publish_cleanup_remove(thing_name, local_id) != ESP_RMAKER_OK) {
            OSAL_LOGW(TAG, "Cleanup removeChild publish failed for %s", thing_name);
            __cleanup_park(local_id);
            return;
        }
    }
}

/* Called from bridge_events.c when a cleanup removeChild gets its bridgeAck or expires */
void bridge_handle_cleanup_ack(const char *bridge_local_id, bool ok);
void bridge_handle_cleanup_ack(const char *bridge_local_id, bool ok)
{
    if (!bridge_local_id || !__initialized) {
        return;
    }
    if (!ok) {
        __cleanup_park(bridge_local_id);
        return;
    }
    __lock();
    __cleanup_t *e = __cleanup_find_locked(bridge_local_id);
    if (e && e->state == __CLEANUP_SENT) {
        __cleanup_unlink_locked(e);
    }
    __unlock();
    __register_kick();
}

/* Registration ***************************************************************/

/* Queues one registration job; a job already in the queue covers this request too */
static void __register_kick(void)
{
    if (!__initialized || __atomic_exchange_n(&__register_queued, true, __ATOMIC_ACQ_REL)) {
        return;
    }
    if (esp_rmaker_work_queue_add_task(__register_work, NULL) != ESP_RMAKER_OK) {
        __atomic_store_n(&__register_queued, false, __ATOMIC_RELEASE);
    }
}

static void __register_timer_cb(void *unused)
{
    (void)unused;
    __register_kick();
}

/* The bridgeAck needs the from_cloud subscription, and the cloud rejects addChild while the bridge has no group */
static bool __register_gate_open(void)
{
    return __atomic_load_n(&__self_has_primary, __ATOMIC_ACQUIRE) && esp_rmaker_cloud_manager_is_listening() &&
           esp_rmaker_topic_ctx_group_usable(&esp_rmaker_topic_ctx_self);
}

/* True if the child can send addChild now; else sets *wait_ms when its backoff delay ends later */
static bool __register_ready_locked(struct esp_rmaker_bridge_child *c, osal_tick_type_t now, uint32_t *wait_ms)
{
    if (!__slot_of(c)->in_use || c->cloud_state != ESP_RMAKER_BRIDGE_CHILD_UNREGISTERED ||
            c->state != ESP_RMAKER_BRIDGE_CHILD_STATE_ACTIVE ||
            c->register_hold != ESP_RMAKER_BRIDGE_REGISTER_HOLD_NONE) {
        return false;
    }
    uint32_t delay_ms = c->register_delay_s * 1000;
    osal_tick_type_t gone = now - c->register_failed_ticks;
    if (gone >= osal_ticks_from_ms(delay_ms)) {
        return true;
    }
    uint32_t gone_ms = osal_ms_from_ticks(gone);
    *wait_ms = delay_ms > gone_ms ? delay_ms - gone_ms : 1;
    return false;
}

/* Sets the next step of a child after a failed addChild, by the error */
static void __register_failed_locked(struct esp_rmaker_bridge_child *c, const char *error)
{
    c->cloud_state = ESP_RMAKER_BRIDGE_CHILD_UNREGISTERED;
    if (strcmp(error, "bridge_not_associated") == 0) {
        c->register_hold = ESP_RMAKER_BRIDGE_REGISTER_HOLD_GROUP;
        c->register_delay_s = 0;
    } else if (strcmp(error, "child_suffix_in_use") == 0 || strcmp(error, "invalid_suffix") == 0 ||
               strcmp(error, "missing_child_local_id") == 0 || strcmp(error, "child_node_id mismatch") == 0) {
        c->register_hold = ESP_RMAKER_BRIDGE_REGISTER_HOLD_STOP;
        c->register_delay_s = 0;
    } else {
        uint32_t delay_s = c->register_delay_s ? c->register_delay_s * 2 : CONFIG_ESP_RMAKER_NEO_BRIDGE_REGISTER_RETRY_MIN_S;
        c->register_delay_s = delay_s < CONFIG_ESP_RMAKER_NEO_BRIDGE_REGISTER_RETRY_MAX_S ?
                              delay_s : CONFIG_ESP_RMAKER_NEO_BRIDGE_REGISTER_RETRY_MAX_S;
        c->register_failed_ticks = osal_task_get_tick_count();
    }
}

/* Arms the timer for the first child whose backoff delay ends */
static void __register_timer_arm(void)
{
    osal_tick_type_t now = osal_task_get_tick_count();
    uint32_t first_ms = UINT32_MAX;
    __lock();
    for (size_t i = 0; i < CONFIG_ESP_RMAKER_NEO_BRIDGE_MAX_CHILDREN; i++) {
        uint32_t wait_ms = UINT32_MAX;
        (void)__register_ready_locked(&__child_pool[i].child, now, &wait_ms);
        first_ms = wait_ms < first_ms ? wait_ms : first_ms;
    }
    for (__cleanup_t *e = __cleanups; e; e = e->next) {
        uint32_t wait_ms = UINT32_MAX;
        (void)__cleanup_due_locked(e, now, &wait_ms);
        first_ms = wait_ms < first_ms ? wait_ms : first_ms;
    }
    __unlock();
    if (first_ms == UINT32_MAX) {
        return;
    }
    osal_err_t err = __register_timer ? osal_scheduler_reset_timer(__register_timer, first_ms) :
                     osal_scheduler_schedule_task(&__register_timer, first_ms, __register_timer_cb, NULL);
    if (err != OSAL_ERR_OK) {
        OSAL_LOGW(TAG, "Registration retry timer not armed: %d", (int)err);
    }
}

static void __register_publish(struct esp_rmaker_bridge_child *c)
{
    esp_rmaker_error_t err = bridge_to_cloud_publish_add_child(c);
    if (err == ESP_RMAKER_OK) {
        return;
    }
    OSAL_LOGW(TAG, "addChild publish failed: %d", (int)err);
    char local_id[RMAKER_BRIDGE_LOCAL_ID_BUF_SIZE];
    char suffix[RMAKER_BRIDGE_CHILD_SUFFIX_BUF_SIZE];
    __lock();
    __event_str(local_id, sizeof(local_id), c->bridge_local_id);
    __event_str(suffix, sizeof(suffix), c->child_suffix);
    __unlock();
    bridge_handle_ack_failure_add(local_id, suffix, "publish failed");
}

/* Sends addChild for each child that can register, up to the in-flight cap */
static void __register_work(void *unused)
{
    (void)unused;
    __atomic_store_n(&__register_queued, false, __ATOMIC_RELEASE);
    if (!__initialized || !esp_rmaker_should_do_work() || !esp_rmaker_cloud_manager_is_listening()) {
        return;
    }
    /* removeChild needs no group, only the subscription for the bridgeAck */
    __cleanup_send();
    if (!__register_gate_open()) {
        __register_timer_arm();
        return;
    }
    struct esp_rmaker_bridge_child *picked[CONFIG_ESP_RMAKER_NEO_BRIDGE_REGISTER_MAX_IN_FLIGHT];
    size_t n_picked = 0;
    size_t in_flight = 0;
    osal_tick_type_t now = osal_task_get_tick_count();
    __lock();
    for (size_t i = 0; i < CONFIG_ESP_RMAKER_NEO_BRIDGE_MAX_CHILDREN; i++) {
        if (__child_pool[i].in_use && __child_pool[i].child.cloud_state == ESP_RMAKER_BRIDGE_CHILD_REGISTERING) {
            in_flight++;
        }
    }
    for (size_t i = 0; i < CONFIG_ESP_RMAKER_NEO_BRIDGE_MAX_CHILDREN &&
            in_flight + n_picked < CONFIG_ESP_RMAKER_NEO_BRIDGE_REGISTER_MAX_IN_FLIGHT; i++) {
        struct esp_rmaker_bridge_child *c = &__child_pool[i].child;
        uint32_t wait_ms;
        if (__register_ready_locked(c, now, &wait_ms)) {
            c->cloud_state = ESP_RMAKER_BRIDGE_CHILD_REGISTERING;
            picked[n_picked++] = c;
        }
    }
    __unlock();
    for (size_t i = 0; i < n_picked; i++) {
        __register_publish(picked[i]);
    }
    __register_timer_arm();
}

void bridge_internal_self_group_updated(bool has_primary)
{
    __atomic_store_n(&__self_has_primary, has_primary, __ATOMIC_RELEASE);
    if (!__initialized) {
        return;
    }
    /* A new connection or group ends the waits and the backoff delays */
    __lock();
    for (__cleanup_t *e = __cleanups; e; e = e->next) {
        if (e->state == __CLEANUP_PARKED) {
            e->state = __CLEANUP_QUEUED;
        }
    }
    for (size_t i = 0; has_primary && i < CONFIG_ESP_RMAKER_NEO_BRIDGE_MAX_CHILDREN; i++) {
        struct esp_rmaker_bridge_child *c = &__child_pool[i].child;
        if (c->register_hold == ESP_RMAKER_BRIDGE_REGISTER_HOLD_GROUP) {
            c->register_hold = ESP_RMAKER_BRIDGE_REGISTER_HOLD_NONE;
        }
        c->register_delay_s = 0;
    }
    __unlock();
    __register_kick();
}

/* Publishes what waited for the registration: node config, online and the cloud-info bundle */
static void __publish_registered(struct esp_rmaker_bridge_child *c, bool committed, bool node_config)
{
    const esp_rmaker_node_t *node = bridge_internal_child_node(c);
    if (node_config && node_config_pending_add(node) == ESP_RMAKER_OK) {
        esp_rmaker_core_kick_node_config_retry();
    }
    /* Send the timeseries data that waited for the registration */
    timeseries_kick();
    if (committed) {
        (void)__on_connect_visitor(c, NULL);
    } else if (esp_rmaker_node_is_online(node) && esp_rmaker_state_mark_for_update_online_for_node(node, true) == ESP_RMAKER_OK) {
        bridge_internal_dispatch_child_event(c, BRIDGE_CHILD_EVENT_ONLINE);
    }
}

/* Called from bridge_events.c when a successful bridgeAck arrives for an addChild.
 * Sets the child REGISTERED and fires RMAKER_EVENT_BRIDGE_CHILD_ADDED. */
void bridge_handle_ack_success_add(const char *bridge_local_id, const char *child_suffix, const char *child_thing_name);
void bridge_handle_ack_success_add(const char *bridge_local_id, const char *child_suffix, const char *child_thing_name)
{
    if (!bridge_local_id || !child_thing_name) {
        return;
    }
    __lock();
    struct esp_rmaker_bridge_child *c = __find_by_local_id_locked(bridge_local_id);
    if (!c || c->cloud_state != ESP_RMAKER_BRIDGE_CHILD_REGISTERING) {
        /* The slot vanished or changed state between publish and ack */
        OSAL_LOGD(TAG, "bridgeAck add: no registering child for local_id=%s", bridge_local_id);
        __unlock();
        return;
    }
    if (!c->thing_name || strcmp(c->thing_name, child_thing_name) != 0) {
        OSAL_LOGE(TAG, "bridgeAck add: cloud thing=%s, local thing=%s", child_thing_name, c->thing_name ? c->thing_name : "");
        __unlock();
        bridge_handle_ack_failure_add(bridge_local_id, child_suffix, "child_node_id mismatch");
        return;
    }
    c->cloud_state = ESP_RMAKER_BRIDGE_CHILD_REGISTERED;
    c->register_delay_s = 0;
    bool removing = c->state == ESP_RMAKER_BRIDGE_CHILD_STATE_REMOVING;
    __unlock();
    /* The ack frees one in-flight place */
    __register_kick();
    if (removing) {
        OSAL_LOGI(TAG, "success_add: removal requested during add; removing thing=%s", child_thing_name);
        if (__publish_deferred_remove(c)) {
            return;
        }
    }

    __lock();
    if (!__registered_locked(c)) {
        __unlock();
        return;
    }
    bool committed = c->devices_committed;
    bool node_config = committed || c->node_config_wanted;
    c->node_config_wanted = false;
    OSAL_LOGI(TAG, "success_add: registered thing=%s", child_thing_name);

    esp_rmaker_event_bridge_child_added_t event = { .child = c };
    __event_str(event.child_thing_name, sizeof(event.child_thing_name), c->thing_name);
    __event_str(event.bridge_local_id, sizeof(event.bridge_local_id), c->bridge_local_id);
    __unlock();

    __post_event(RMAKER_EVENT_BRIDGE_CHILD_ADDED, &event, sizeof(event));

    /* The bridge filters are wildcards subscribed once at bridge init, so inbound delivery is already armed */
    bridge_internal_dispatch_child_event(c, BRIDGE_CHILD_EVENT_STATE_STARTED_LISTENING);
    __publish_registered(c, committed, node_config);
}

/* Called from bridge_events.c when a non-success bridgeAck, an ack timeout or a failed publish
 * ends an addChild. The child stays; RMAKER_EVENT_BRIDGE_CHILD_ADD_FAILED reports the attempt. */
void bridge_handle_ack_failure_add(const char *bridge_local_id, const char *child_suffix, const char *error)
{
    if (!bridge_local_id) {
        return;
    }
    const char *err_str = error ? error : "";
    bool removed = false;
    bool failed = false;
    const esp_rmaker_node_t *gone_node = NULL;
    __lock();
    struct esp_rmaker_bridge_child *c = __find_by_local_id_locked(bridge_local_id);
    if (c && c->cloud_state == ESP_RMAKER_BRIDGE_CHILD_REGISTERING) {
        removed = c->state == ESP_RMAKER_BRIDGE_CHILD_STATE_REMOVING;
        failed = !removed;
        __register_failed_locked(c, err_str);
        if (removed) {
            gone_node = __free_unregistered_locked(c);
        }
    } else if (c) {
        OSAL_LOGD(TAG, "addChild failure for child not registering (state=%d local_id=%s)",
                  (int)c->cloud_state, bridge_local_id);
    }
    __unlock();

    if (gone_node) {
        node_config_pending_remove(gone_node);
    }
    if (removed) {
        /* The app already asked to remove this child, so report the removal and not the add failure. */
        __post_removed(NULL, bridge_local_id);
    } else if (failed) {
        __post_failed(RMAKER_EVENT_BRIDGE_CHILD_ADD_FAILED, child_suffix, bridge_local_id, err_str);
    }
    __register_kick();
}

/* Called from bridge_events.c when a non-success bridgeAck is correlated
 * to a remove request. The local teardown already fired ``REMOVED`` at
 * publish-time, so this only emits the ``REMOVE_FAILED`` event for the
 * app to reconcile (see esp_rmaker_bridge.h on remove_child). */
void bridge_handle_ack_failure_remove_by_local_id(const char *bridge_local_id, const char *error);
void bridge_handle_ack_failure_remove_by_local_id(const char *bridge_local_id, const char *error)
{
    if (!bridge_local_id) {
        return;
    }
    __post_failed(RMAKER_EVENT_BRIDGE_CHILD_REMOVE_FAILED, NULL, bridge_local_id, error);
}

/* Optimistic remove (called immediately after publish success). The
 * cloud's bridgeAck is correlated separately by request_id; success is
 * informational, failure surfaces as RMAKER_EVENT_BRIDGE_CHILD_REMOVE_FAILED. */
void bridge_handle_ack_success_remove_by_local_id(const char *bridge_local_id);
void bridge_handle_ack_success_remove_by_local_id(const char *bridge_local_id)
{
    if (!bridge_local_id) {
        return;
    }
    __lock();
    struct esp_rmaker_bridge_child *c = __find_by_local_id_locked(bridge_local_id);
    if (!c) {
        __unlock();
        return;
    }

    char thing_name[RMAKER_THING_NAME_BUFFER_SIZE];
    char local_id[RMAKER_BRIDGE_LOCAL_ID_BUF_SIZE];
    __event_str(thing_name, sizeof(thing_name), c->thing_name);
    __event_str(local_id, sizeof(local_id), c->bridge_local_id);
    /* Downstream state ctx + timeseries entries reap themselves when they see ``valid`` go false */
    const esp_rmaker_node_t *gone_node = __erase_and_free_locked(c);
    __unlock();

    /* The pending list holds the same node pointer; it has its own mutex */
    node_config_pending_remove(gone_node);

    __post_removed(thing_name, local_id);
}

/* Public API *****************************************************************/

esp_rmaker_error_t bridge_internal_init(void)
{
    if (__initialized) {
        return ESP_RMAKER_OK;
    }

    __children_mutex = osal_semaphore_create_mutex();
    if (!__children_mutex) {
        OSAL_LOGE(TAG, "Failed to create bridge children mutex");
        return ESP_RMAKER_FAIL;
    }

    /* Slot pool - prefer SPIRAM. calloc gives the same zero-init the old
     * static array had (in_use=false, node.lock=NULL, etc). Allocated once
     * and kept for the process lifetime: deinit clears the slots but does
     * NOT free the array, so subsystems that iterate the pool during the
     * reset/teardown sequence (which runs *after* bridge deinit) never see
     * a dangling NULL. A re-init reuses the existing allocation. */
    if (!__child_pool) {
        __child_pool = (struct __bridge_child_slot *)OSAL_CALLOC_EXTRAM(
                           CONFIG_ESP_RMAKER_NEO_BRIDGE_MAX_CHILDREN, sizeof(struct __bridge_child_slot));
        if (!__child_pool) {
            OSAL_LOGE(TAG, "Failed to allocate bridge child pool (%d slots)",
                      CONFIG_ESP_RMAKER_NEO_BRIDGE_MAX_CHILDREN);
            osal_semaphore_delete(__children_mutex);
            __children_mutex = NULL;
            return ESP_RMAKER_NO_MEM;
        }
    }

    /* Arms the per-child NVS record lock; without it the load-modify-store in every
     * bridge_child_nvs_set_* runs unsynchronised (its __lock() is NULL-guarded). */
    esp_rmaker_error_t err = bridge_child_nvs_init();
    if (err != ESP_RMAKER_OK) {
        OSAL_LOGE(TAG, "bridge_child_nvs_init failed: %d", err);
        free(__child_pool);
        __child_pool = NULL;
        osal_semaphore_delete(__children_mutex);
        __children_mutex = NULL;
        return err;
    }

    err = bridge_to_cloud_init();
    if (err != ESP_RMAKER_OK) {
        OSAL_LOGE(TAG, "bridge_to_cloud_init failed: %d", err);
        free(__child_pool);
        __child_pool = NULL;
        osal_semaphore_delete(__children_mutex);
        __children_mutex = NULL;
        return err;
    }

    __cloud_info_retry = (retry_manager_context_t) {
        .backoff = {
            .base_delay_ms = RMAKER_BRIDGE_CLOUD_INFO_BASE_DELAY_MS,
            .reset_on_success = false,
            .ctx = ESP_RMAKER_BACKOFF_DEFAULT_RETRY_CONTEXT(),
        },
        .task = {
            .func = __cloud_info_retry_work_fn,
            .priv_data = NULL,
        },
    };

    /* Subscribe to MQTT connection events so we re-issue the per-child cloud-info
     * bundle on every reconnect. */
    osal_err_t reg_err = osal_event_handler_register(RMAKER_COMMON_EVENT, RMAKER_MQTT_EVENT_CONNECTED, __bridge_on_mqtt_state, NULL);
    if (reg_err != OSAL_ERR_OK) {
        OSAL_LOGE(TAG, "Failed to register bridge MQTT connect handler: %d", reg_err);
        free(__child_pool);
        __child_pool = NULL;
        osal_semaphore_delete(__children_mutex);
        __children_mutex = NULL;
        return ESP_RMAKER_FAIL;
    }
    reg_err = osal_event_handler_register(RMAKER_COMMON_EVENT, RMAKER_MQTT_EVENT_DISCONNECTED, __bridge_on_mqtt_state, NULL);
    if (reg_err != OSAL_ERR_OK) {
        OSAL_LOGE(TAG, "Failed to register bridge MQTT disconnect handler: %d", reg_err);
        (void)osal_event_handler_unregister(RMAKER_COMMON_EVENT, RMAKER_MQTT_EVENT_CONNECTED, __bridge_on_mqtt_state);
        free(__child_pool);
        __child_pool = NULL;
        osal_semaphore_delete(__children_mutex);
        __children_mutex = NULL;
        return ESP_RMAKER_FAIL;
    }
    __has_disconnected = false;

    OSAL_LOGI(TAG, "Bridge subsystem init OK");
    __initialized = true;
    return ESP_RMAKER_OK;
}

esp_rmaker_error_t bridge_internal_deinit(void)
{
    if (!__initialized) {
        return ESP_RMAKER_OK;
    }
    retry_manager_stop_context(&__cloud_info_retry);
    if (__register_timer) {
        (void)osal_scheduler_cancel_task(&__register_timer);
    }
    __atomic_store_n(&__self_has_primary, false, __ATOMIC_RELEASE);
    __atomic_store_n(&__register_queued, false, __ATOMIC_RELEASE);
    bridge_to_cloud_deinit();
    /* Free all live child slots first. The mutex is still alive at this
     * point so the existing free path is safe. */
    __lock();
    __cleanup_free_all_locked();
    for (size_t i = 0; i < CONFIG_ESP_RMAKER_NEO_BRIDGE_MAX_CHILDREN; i++) {
        if (__child_pool[i].in_use) {
            __free_child_locked(&__child_pool[i].child);
        }
    }
    /* Destroy each slot's per-node lock. Created lazily on first add by
     * _esp_rmaker_node_init and preserved across reuse; this is the only
     * place they are torn down. NULL for slots that were never used. */
    for (size_t i = 0; i < CONFIG_ESP_RMAKER_NEO_BRIDGE_MAX_CHILDREN; i++) {
        if (__child_pool[i].node.lock) {
            osal_semaphore_delete(__child_pool[i].node.lock);
            __child_pool[i].node.lock = NULL;
        }
    }
    /* Keep __child_pool allocated: teardown reads it after deinit, and the next init reuses it. */
    __unlock();

    (void)osal_event_handler_unregister(RMAKER_COMMON_EVENT, RMAKER_MQTT_EVENT_CONNECTED, __bridge_on_mqtt_state);
    (void)osal_event_handler_unregister(RMAKER_COMMON_EVENT, RMAKER_MQTT_EVENT_DISCONNECTED, __bridge_on_mqtt_state);

    if (__children_mutex) {
        osal_semaphore_delete(__children_mutex);
        __children_mutex = NULL;
    }
    __has_disconnected = false;
    __initialized = false;
    OSAL_LOGI(TAG, "Bridge subsystem deinit OK");
    return ESP_RMAKER_OK;
}

esp_rmaker_error_t esp_rmaker_bridge_child_create(const char *child_suffix, const char *bridge_local_id,
        esp_rmaker_bridge_child_handle_t *out_child)
{
    if (!__initialized) {
        return ESP_RMAKER_INVALID_STATE;
    }
    if (!bridge_internal_valid_suffix(child_suffix) || bridge_local_id == NULL || bridge_local_id[0] == '\0' ||
            strlen(bridge_local_id) > RMAKER_BRIDGE_LOCAL_ID_LEN_MAX || !out_child) {
        return ESP_RMAKER_INVALID_ARG;
    }
    char *thing_name = __compute_child_thing_name(child_suffix);
    if (!thing_name) {
        OSAL_LOGE(TAG, "create: bridge thing name not known");
        return ESP_RMAKER_INVALID_STATE;
    }

    __lock();
    __cleanup_t *cleanup = __cleanup_find_locked(bridge_local_id);
    if (cleanup && cleanup->state == __CLEANUP_SENT) {
        __unlock();
        free(thing_name);
        OSAL_LOGW(TAG, "create: the removeChild of this bridge_local_id waits for its ack; create again later");
        return ESP_RMAKER_INVALID_STATE;
    }
    if (cleanup) {
        /* The device came back, so the cloud keeps the child */
        __cleanup_unlink_locked(cleanup);
    }
    struct esp_rmaker_bridge_child *known = __find_by_local_id_locked(bridge_local_id);
    if (known) {
        bool waits_remove = known->state == ESP_RMAKER_BRIDGE_CHILD_STATE_REMOVING;
        /* A known child that stopped after a registration error starts to register again */
        bool restart = !waits_remove && known->register_hold == ESP_RMAKER_BRIDGE_REGISTER_HOLD_STOP;
        if (restart) {
            known->register_hold = ESP_RMAKER_BRIDGE_REGISTER_HOLD_NONE;
        }
        __unlock();
        free(thing_name);
        if (waits_remove) {
            OSAL_LOGW(TAG, "create: bridge_local_id waits for its remove; create again after REMOVED");
            return ESP_RMAKER_INVALID_STATE;
        }
        if (restart) {
            __register_kick();
        }
        *out_child = known;
        return ESP_RMAKER_ALREADY_EXISTS;
    }
    if (__find_by_thing_name_locked(thing_name)) {
        __unlock();
        OSAL_LOGE(TAG, "create: another child has the suffix '%s'", child_suffix);
        free(thing_name);
        return ESP_RMAKER_INVALID_ARG;
    }
    struct esp_rmaker_bridge_child *c = __alloc_child_locked(child_suffix, bridge_local_id);
    if (!c) {
        __unlock();
        free(thing_name);
        return ESP_RMAKER_NO_MEM;
    }
    c->thing_name = thing_name;
    __unlock();

    /* Child schedules from NVS run with no cloud */
    esp_rmaker_schedule_service_on_child_added(c);
    __register_kick();
    *out_child = c;
    return ESP_RMAKER_OK;
}

esp_rmaker_error_t esp_rmaker_bridge_add_child(const char *child_suffix, const char *bridge_local_id)
{
    esp_rmaker_bridge_child_handle_t child = NULL;
    esp_rmaker_error_t err = esp_rmaker_bridge_child_create(child_suffix, bridge_local_id, &child);
    if (err == ESP_RMAKER_ALREADY_EXISTS) {
        OSAL_LOGI(TAG, "add_child: bridge_local_id already known; ignoring");
        return ESP_RMAKER_OK;
    }
    return err;
}

esp_rmaker_bridge_child_handle_t esp_rmaker_bridge_child_find(const char *bridge_local_id)
{
    return __initialized ? bridge_internal_find_by_local_id(bridge_local_id) : NULL;
}

esp_rmaker_bridge_child_cloud_state_t esp_rmaker_bridge_child_get_cloud_state(esp_rmaker_bridge_child_handle_t child)
{
    if (!__initialized || !child) {
        return ESP_RMAKER_BRIDGE_CHILD_UNREGISTERED;
    }
    __lock();
    esp_rmaker_bridge_child_cloud_state_t state = __slot_of(child)->in_use ? child->cloud_state :
            ESP_RMAKER_BRIDGE_CHILD_UNREGISTERED;
    __unlock();
    return state;
}

/* Lets the app remove a child again after a failed removeChild publish */
static void __remove_child_undo(const char *local_id)
{
    __lock();
    struct esp_rmaker_bridge_child *c = __find_by_local_id_locked(local_id);
    if (c) {
        c->state = ESP_RMAKER_BRIDGE_CHILD_STATE_ACTIVE;
    }
    __unlock();
}

/* Runs on the work queue, where child replies and registrations also run.
 * A registered child gets removeChild; any other child is freed locally. */
static void __remove_child_task(void *arg)
{
    char *local_id = arg;
    const esp_rmaker_node_t *gone_node = NULL;
    __lock();
    struct esp_rmaker_bridge_child *c = __initialized ? __find_by_local_id_locked(local_id) : NULL;
    bool pending = c && c->state == ESP_RMAKER_BRIDGE_CHILD_STATE_REMOVING;
    bool registered = pending && c->cloud_state == ESP_RMAKER_BRIDGE_CHILD_REGISTERED;
    if (pending && !registered) {
        gone_node = __free_unregistered_locked(c);
    }
    __unlock();
    if (gone_node) {
        node_config_pending_remove(gone_node);
        __post_removed(NULL, local_id);
        __register_kick();
    } else if (registered) {
        esp_rmaker_error_t err = esp_rmaker_should_do_work() ? bridge_to_cloud_publish_remove_child(c) : ESP_RMAKER_INVALID_STATE;
        if (err != ESP_RMAKER_OK) {
            OSAL_LOGE(TAG, "remove_child: removeChild publish failed: %d", err);
            __remove_child_undo(local_id);
            bridge_handle_ack_failure_remove_by_local_id(local_id, "publish failed");
        }
    }
    free(local_id);
}

/* Marks the child for removal; sets *queue when the caller must queue the remove after the unlock. */
static esp_rmaker_error_t __request_remove_locked(struct esp_rmaker_bridge_child *child, bool *queue)
{
    *queue = false;
    if (!__slot_of(child)->in_use || child->state == ESP_RMAKER_BRIDGE_CHILD_STATE_REMOVING) {
        return ESP_RMAKER_INVALID_STATE;
    }
    child->state = ESP_RMAKER_BRIDGE_CHILD_STATE_REMOVING;
    /* While REGISTERING, the add ack decides: success publishes the remove, failure frees the child. */
    *queue = child->cloud_state != ESP_RMAKER_BRIDGE_CHILD_REGISTERING;
    return ESP_RMAKER_OK;
}

/* Queues the remove of a child that waits for it; on failure the child stays */
static esp_rmaker_error_t __queue_remove(const char *local_id)
{
    char *arg = OSAL_STRDUP_EXTRAM(local_id);
    if (!arg) {
        __remove_child_undo(local_id);
        return ESP_RMAKER_NO_MEM;
    }
    if (esp_rmaker_work_queue_add_task(__remove_child_task, arg) != ESP_RMAKER_OK) {
        __remove_child_undo(local_id);
        free(arg);
        return ESP_RMAKER_FAIL;
    }
    return ESP_RMAKER_OK;
}

esp_rmaker_error_t esp_rmaker_bridge_remove_child(esp_rmaker_bridge_child_handle_t child)
{
    if (!__initialized) {
        return ESP_RMAKER_INVALID_STATE;
    }
    if (!child) {
        return ESP_RMAKER_INVALID_ARG;
    }

    bool queue;
    char local_id[RMAKER_BRIDGE_LOCAL_ID_BUF_SIZE];
    __lock();
    esp_rmaker_error_t err = __request_remove_locked(child, &queue);
    if (queue) {
        __event_str(local_id, sizeof(local_id), child->bridge_local_id);
    }
    __unlock();

    return queue ? __queue_remove(local_id) : err;
}

esp_rmaker_error_t esp_rmaker_bridge_remove_child_by_local_id(const char *bridge_local_id)
{
    if (!__initialized) {
        return ESP_RMAKER_INVALID_STATE;
    }
    if (!bridge_local_id) {
        return ESP_RMAKER_INVALID_ARG;
    }

    bool queue = false;
    esp_rmaker_error_t err = ESP_RMAKER_NOT_FOUND;
    __lock();
    struct esp_rmaker_bridge_child *c = __find_by_local_id_locked(bridge_local_id);
    if (c) {
        err = __request_remove_locked(c, &queue);
    }
    __unlock();

    return queue ? __queue_remove(bridge_local_id) : err;
}

esp_rmaker_error_t esp_rmaker_bridge_child_mark_online(esp_rmaker_bridge_child_handle_t child, bool online)
{
    if (!__initialized) {
        return ESP_RMAKER_INVALID_STATE;
    }
    if (!child) {
        return ESP_RMAKER_INVALID_ARG;
    }

    __lock();
    if (!__slot_of(child)->in_use) {
        __unlock();
        return ESP_RMAKER_INVALID_STATE;
    }
    /* Downstream layers key off the slot's stable node pointer and its validity flag */
    const esp_rmaker_node_t *node = (const esp_rmaker_node_t *)&__slot_of(child)->node;
    /* Set under the lock, so that a registration publishes this value or this call does */
    esp_rmaker_node_set_online_for_node(node, online);
    bool registered = __registered_locked(child);
    __unlock();

    if (!registered) {
        return ESP_RMAKER_OK;
    }

    /* Routes through the standard state-report pipeline; emitted as a
     * top-level "online": <bool> on both the named and indexed shadows
     * of the child's Thing. */
    esp_rmaker_error_t err = esp_rmaker_state_mark_for_update_online_for_node(node, online);
    if (err == ESP_RMAKER_OK) {
        bridge_internal_dispatch_child_event(child, BRIDGE_CHILD_EVENT_ONLINE);
    }
    return err;
}

esp_rmaker_error_t bridge_internal_child_get_report_synthetics(const esp_rmaker_node_t *node, bool *online, uint8_t *ncfg_hash, bool *has_ncfg)
{
    if (!node || !online || !ncfg_hash || !has_ncfg) {
        return ESP_RMAKER_INVALID_ARG;
    }
    esp_rmaker_bridge_child_handle_t child = bridge_internal_child_from_node(node);
    if (!child) {
        return ESP_RMAKER_NOT_FOUND;
    }
    /* Reachability comes from the per-node online flag. */
    *online = esp_rmaker_node_is_online(node);

    /* ncfg_ver is the persisted node-config checksum (change-token). */
    *has_ncfg = false;
    bridge_child_nvs_record_t r;
    if (bridge_child_nvs_load(child, &r) == ESP_RMAKER_OK && r.ncfg_checksum_set) {
        memcpy(ncfg_hash, r.ncfg_checksum, BRIDGE_CHILD_NCFG_CHECKSUM_LEN);
        *has_ncfg = true;
    }
    return ESP_RMAKER_OK;
}

const char *esp_rmaker_bridge_child_thing_name(esp_rmaker_bridge_child_handle_t child)
{
    return child ? child->thing_name : NULL;
}

const char *esp_rmaker_bridge_child_bridge_local_id(esp_rmaker_bridge_child_handle_t child)
{
    return child ? child->bridge_local_id : NULL;
}

esp_rmaker_node_t *esp_rmaker_bridge_child_node(esp_rmaker_bridge_child_handle_t child)
{
    return bridge_internal_child_node(child);
}

esp_rmaker_error_t esp_rmaker_bridge_child_commit_devices(esp_rmaker_bridge_child_handle_t child)
{
    if (!__initialized) {
        return ESP_RMAKER_INVALID_STATE;
    }
    if (!child) {
        return ESP_RMAKER_INVALID_ARG;
    }
    __lock();
    if (!__slot_of(child)->in_use) {
        __unlock();
        return ESP_RMAKER_INVALID_STATE;
    }
    /* Mark devices committed - gates the cloud-info fan-out and the
     * MQTT-reconnect visitor. From this point on, the local view is
     * complete enough that a cloud-info round-trip is meaningful. */
    child->devices_committed = true;
    /* Reset the session-fresh "group setup done" bit so that a follow-up
     * commit (e.g. after attaching more devices/params) re-triggers a
     * full state report once the cloud-info bundle's getGroupInfo
     * response comes back. Without this reset, the second commit only
     * publishes deltas and any param added against a never-reported
     * device stays invisible to the cloud. */
    child->group_setup_done = false;
    bool registered = __registered_locked(child);
    const esp_rmaker_node_t *node = bridge_internal_child_node(child);
    __unlock();
    if (!registered) {
        /* Trigger paths need the devices; the registration publishes the node config and the cloud info */
        (void)esp_rmaker_automation_service_reload_for_node(node);
        return ESP_RMAKER_OK;
    }
    /* (Re-)insert into the pending list. If the node is already pending,
     * the add clears the inflight flag, so a republish on the next
     * retry tick picks up freshly attached devices/endpoints even when
     * a prior publish is mid-flight. */
    esp_rmaker_error_t err = node_config_pending_add(node);
    if (err != ESP_RMAKER_OK) {
        return err;
    }
    /* Kick the shared retry context so the publish goes out promptly
     * instead of waiting for the next scheduled tick. */
    esp_rmaker_core_kick_node_config_retry();

    /* Fire the cloud-info bundle. On fresh add this is the initial
     * publish; on re-commit it picks up new params from newly-attached
     * devices. */
    (void)__on_connect_visitor(child, NULL);
    return ESP_RMAKER_OK;
}

/* Per-child event observer **************************************************
 *
 * Real implementation only when the remote layer is built. Non-remote
 * builds use the header's macro stubs (mirrors the ``event_flags.h``
 * stub strategy), so callers compile uniformly with zero overhead. */

#if CONFIG_ESP_RMAKER_NEO_HOST_CTRL

void bridge_internal_register_event_observer(bridge_internal_child_event_cb_t cb, void *priv)
{
    __child_event_cb = cb;
    __child_event_cb_priv = priv;
}

void bridge_internal_dispatch_child_event(esp_rmaker_bridge_child_handle_t child,
        bridge_internal_child_event_kind_t kind)
{
    if (!child) {
        return;
    }
    bridge_internal_child_event_cb_t cb = __child_event_cb;
    void *priv = __child_event_cb_priv;
    if (cb) {
        cb(child, kind, priv);
    }
}

#endif /* CONFIG_ESP_RMAKER_NEO_HOST_CTRL */

/* Internal accessors for bridge_to_cloud.c **********************************/

/* Lock/unlock exposure for sibling translation units. */
void bridge_internal_lock(void);
void bridge_internal_unlock(void);
void bridge_internal_lock(void)
{
    __lock();
}
void bridge_internal_unlock(void)
{
    __unlock();
}
