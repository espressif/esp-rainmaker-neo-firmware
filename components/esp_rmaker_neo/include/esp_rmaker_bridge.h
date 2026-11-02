/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file esp_rmaker_bridge.h
 * @brief Bridge support for the ESP RainMaker Neo SDK.
 *
 * A bridge node is a standard RainMaker Neo node that, in addition to its own
 * functionality, proxies cloud connectivity for a set of bridged child
 * devices. Children do not have their own MQTT connection or certificate;
 * cloud-side IoT Rules rewrite all child traffic onto a bridge-owned
 * namespace, and the bridge multiplexes that traffic over a single MQTT
 * connection.
 *
 * The SDK is intentionally agnostic to *how* bridging happens on the
 * bridge-side protocol (Zigbee, Matter, BLE-mesh, proprietary RF, etc.).
 * This header exposes only:
 *  - the lifecycle of a child (create/remove) and its cloud registration;
 *  - marking a child reachable/unreachable;
 *  - introspection of child handles.
 *
 * A child exists locally from ``esp_rmaker_bridge_child_create()``: its node,
 * devices, parameter writes and NVS work with no cloud. The SDK registers the child in the
 * cloud when the cloud subscription is live and the bridge has a group, and retries
 * after a failure. Only cloud traffic waits for the registration. See the bridge
 * page of the specs (``docs/en/specs/bridge.md``) for the lifecycle and the errors.
 *
 * Child param/iparam state reporting and inbound cloud->child param
 * delivery reuse the existing data-model APIs. Create virtual
 * devices / endpoints under the bridge node, attach them to a child
 * handle, then call ::esp_rmaker_state_mark_for_update on their params
 * as you would for self. Inbound writes addressed to the child are
 * applied to the same virtual devices by the SDK's normal param-write
 * dispatch - no per-child callback is exposed.
 *
 * All entry points in this header require ``CONFIG_ESP_RMAKER_NEO_BRIDGE_ENABLE=y``.
 */

#ifndef __ESP_RMAKER_BRIDGE_H__
#define __ESP_RMAKER_BRIDGE_H__

#include "sdkconfig.h"

#ifdef CONFIG_ESP_RMAKER_NEO_BRIDGE_ENABLE

/* Includes *******************************************************/

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_rmaker_error_types.h"
#include "esp_rmaker_node.h"

/* Child suffix ******************************************************************/

/**
 * @brief Maximum length of the caller-supplied ``child_suffix``
 *        (excluding NUL). The suffix format is documented on
 *        ::esp_rmaker_bridge_child_create.
 */
#define ESP_RMAKER_BRIDGE_CHILD_SUFFIX_LEN_MAX   32

/**
 * @brief Buffer size for a NUL-terminated child suffix.
 */
#define ESP_RMAKER_BRIDGE_CHILD_SUFFIX_BUF_SIZE  (ESP_RMAKER_BRIDGE_CHILD_SUFFIX_LEN_MAX + 1)

/* Bridge-local identifier *******************************************************/

/**
 * @brief Maximum length of the bridge-vendor ``bridge_local_id``
 *        (excluding NUL). Sized generously for vendor schemes such as
 *        Zigbee EUI-64 (16 hex chars) plus a vendor prefix.
 */
#define ESP_RMAKER_BRIDGE_LOCAL_ID_LEN_MAX       64

/**
 * @brief Buffer size for a NUL-terminated ``bridge_local_id``.
 */
#define ESP_RMAKER_BRIDGE_LOCAL_ID_BUF_SIZE      (ESP_RMAKER_BRIDGE_LOCAL_ID_LEN_MAX + 1)

/**
 * @brief Buffer size for a bridge-child failure error string; longer strings are cut.
 */
#define ESP_RMAKER_BRIDGE_ERROR_BUF_SIZE         64

/* Public types ***************************************************/

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Opaque handle for a bridged child device.
 *
 * Returned by ::esp_rmaker_bridge_child_create, or in the
 * ``RMAKER_EVENT_BRIDGE_CHILD_ADDED`` event payload, and used as the
 * identifier for all subsequent per-child operations.
 */
typedef struct esp_rmaker_bridge_child *esp_rmaker_bridge_child_handle_t;

/** Cloud registration state of a bridged child. */
typedef enum {
    ESP_RMAKER_BRIDGE_CHILD_UNREGISTERED = 0, /**< Not registered; the SDK registers it when it can. */
    ESP_RMAKER_BRIDGE_CHILD_REGISTERING,      /**< addChild sent; waiting for the bridgeAck. */
    ESP_RMAKER_BRIDGE_CHILD_REGISTERED,       /**< The cloud confirmed the child. */
} esp_rmaker_bridge_child_cloud_state_t;

/**
 * @brief Event data for ::RMAKER_EVENT_BRIDGE_CHILD_ADDED.
 */
typedef struct {
    esp_rmaker_bridge_child_handle_t child;                     /**< Handle of the registered child. */
    char child_thing_name[ESP_RMAKER_THING_NAME_BUFFER_SIZE]; /**< Thing name, ``<bridge thing name>--<suffix>``. */
    char bridge_local_id[ESP_RMAKER_BRIDGE_LOCAL_ID_BUF_SIZE];    /**< Identifier supplied by the bridge. */
} esp_rmaker_event_bridge_child_added_t;

/**
 * @brief Event data for ::RMAKER_EVENT_BRIDGE_CHILD_REMOVED.
 */
typedef struct {
    char child_thing_name[ESP_RMAKER_THING_NAME_BUFFER_SIZE]; /**< Removed child thing name, or "" if the cloud did not register the child on this boot. */
    char bridge_local_id[ESP_RMAKER_BRIDGE_LOCAL_ID_BUF_SIZE];    /**< Identifier supplied by the bridge. */
} esp_rmaker_event_bridge_child_removed_t;

/**
 * @brief Event data for the bridge-child failure events.
 */
typedef struct {
    char child_suffix[ESP_RMAKER_BRIDGE_CHILD_SUFFIX_BUF_SIZE];      /**< Suffix the caller requested (add) or "" (remove). */
    char bridge_local_id[ESP_RMAKER_BRIDGE_LOCAL_ID_BUF_SIZE]; /**< Identifier supplied by the bridge. */
    char error[ESP_RMAKER_BRIDGE_ERROR_BUF_SIZE];              /**< Error string from the cloud, or "timeout". */
} esp_rmaker_event_bridge_child_failed_t;

/**
 * @brief Event data for ::RMAKER_EVENT_BRIDGE_CHILD_GROUP_INFO_UPDATED.
 */
typedef struct {
    esp_rmaker_bridge_child_handle_t child;   /**< Child whose group info changed. */
    const char *group_info_str;               /**< New group info string (``<primary>[-<sg>-...]``). */
} esp_rmaker_event_bridge_child_group_info_t;

/* Public functions ***********************************************/

/**
 * @brief Create a bridged child locally and return its handle at once.
 *
 * The child gets its thing name, ``<bridge thing name>--<suffix>``, and its node at once.
 * Build its devices on ::esp_rmaker_bridge_child_node. This needs no MQTT connection,
 * no cloud subscription and no user. Valid after ``esp_rmaker_node_init()``.
 *
 * The SDK registers the child in the cloud by itself; ``RMAKER_EVENT_BRIDGE_CHILD_ADDED``
 * reports success. ``RMAKER_EVENT_BRIDGE_CHILD_ADD_FAILED`` reports one failed attempt:
 * the child stays, and the SDK retries.
 *
 * @param[in]  child_suffix     The suffix of the thing name. Must match ``[A-Za-z0-9_]+``, max
 *                              ::ESP_RMAKER_BRIDGE_CHILD_SUFFIX_LEN_MAX characters. A hyphen is not permitted.
 * @param[in]  bridge_local_id  The bridge-protocol identifier of the child (e.g. Zigbee EUI-64).
 *                              Max ::ESP_RMAKER_BRIDGE_LOCAL_ID_LEN_MAX characters.
 * @param[out] out_child        The child handle.
 *
 * @return ESP_RMAKER_OK for a new child.
 * @return ESP_RMAKER_ALREADY_EXISTS if the ``bridge_local_id`` is known; ``*out_child`` is the existing child.
 *         A child that stopped after a registration error starts to register again.
 * @return ESP_RMAKER_INVALID_ARG if the suffix or the local ID is not valid, or another child has the suffix.
 * @return ESP_RMAKER_INVALID_STATE if the bridge is not initialised, the bridge thing name is not known,
 *         or a child with this ``bridge_local_id`` waits for its remove.
 * @return ESP_RMAKER_NO_MEM if no child slot is free (``CONFIG_ESP_RMAKER_NEO_BRIDGE_MAX_CHILDREN``).
 */
esp_rmaker_error_t esp_rmaker_bridge_child_create(
    const char *child_suffix,
    const char *bridge_local_id,
    esp_rmaker_bridge_child_handle_t *out_child);

/**
 * @brief Get the child for @p bridge_local_id, or NULL.
 */
esp_rmaker_bridge_child_handle_t esp_rmaker_bridge_child_find(
    const char *bridge_local_id);

/**
 * @brief Get the cloud registration state of @p child.
 */
esp_rmaker_bridge_child_cloud_state_t esp_rmaker_bridge_child_get_cloud_state(
    esp_rmaker_bridge_child_handle_t child);

/**
 * @brief Create a bridged child, as ::esp_rmaker_bridge_child_create, with no handle.
 *
 * Get the handle with ::esp_rmaker_bridge_child_find, or in ``RMAKER_EVENT_BRIDGE_CHILD_ADDED``.
 *
 * @param[in] child_suffix     As for ::esp_rmaker_bridge_child_create.
 * @param[in] bridge_local_id  As for ::esp_rmaker_bridge_child_create.
 *
 * @return ESP_RMAKER_OK for a new child, and also for a known ``bridge_local_id``.
 * @return Otherwise the errors of ::esp_rmaker_bridge_child_create.
 */
esp_rmaker_error_t esp_rmaker_bridge_add_child(
    const char *child_suffix,
    const char *bridge_local_id);

/**
 * @brief Request removal of a bridged child.
 *
 * Asynchronous. For a child that the cloud did not register on this boot, the SDK frees the
 * child locally and posts ``RMAKER_EVENT_BRIDGE_CHILD_REMOVED`` with an empty thing name.
 * An earlier boot may have registered it, so the SDK also sends ``removeChild`` when the
 * cloud subscription is live. That request is kept in RAM only: a reboot before the
 * subscription is live loses it, and the cloud keeps the child.
 *
 * For a registered child, the SDK posts ``RMAKER_EVENT_BRIDGE_CHILD_REMOVED``
 * **optimistically**, immediately after the ``removeChild`` cloud
 * publish succeeds - before the cloud's ``bridgeAck`` arrives. The
 * subsequent ``bridgeAck`` is correlated by ``request_id``: on success
 * it is informational only; on non-success (cloud-side failure) the SDK
 * additionally posts ``RMAKER_EVENT_BRIDGE_CHILD_REMOVE_FAILED``.
 *
 * Consequence: if the cloud fails the remove, the application sees both
 * ``REMOVED`` (local teardown already happened) and ``REMOVE_FAILED``
 * (cloud disagrees). The application is responsible for reconciling -
 * e.g. re-issuing ``add_child`` if the child must remain registered.
 *
 * After the ``REMOVED`` event fires, the handle is no longer valid.
 *
 * @note A failed publish posts only ``RMAKER_EVENT_BRIDGE_CHILD_REMOVE_FAILED``; the child stays registered.
 * @note A child that waits for its add ``bridgeAck`` is removed when that ack arrives; ``_ADDED`` is not posted.
 *
 * @param[in] child  Child handle.
 *
 * @return ESP_RMAKER_OK if the request was enqueued.
 */
esp_rmaker_error_t esp_rmaker_bridge_remove_child(
    esp_rmaker_bridge_child_handle_t child);

/**
 * @brief Request removal of a bridged child by its ``bridge_local_id``.
 *
 * @note Same outcome events as ::esp_rmaker_bridge_remove_child.
 *
 * @param[in] bridge_local_id  Identifier given to ::esp_rmaker_bridge_child_create.
 *
 * @return ESP_RMAKER_OK if the request was enqueued, ESP_RMAKER_NOT_FOUND if the SDK does not know the child.
 */
esp_rmaker_error_t esp_rmaker_bridge_remove_child_by_local_id(
    const char *bridge_local_id);

/**
 * @brief Mark a bridged child reachable or unreachable on the
 *        bridge-side network.
 *
 * Stores the value in all cloud states. For a registered child, also queues an
 * iparams shadow update with ``{state:{reported:{online: <online>}}}``; the SDK
 * publishes the stored value at registration. Use this when the child is
 * still attached (do not call ::esp_rmaker_bridge_remove_child for
 * transient unreachability).
 *
 * @param[in] child   Child handle.
 * @param[in] online  True if reachable, false otherwise.
 *
 * @return ESP_RMAKER_OK on success, otherwise error code.
 */
esp_rmaker_error_t esp_rmaker_bridge_child_mark_online(
    esp_rmaker_bridge_child_handle_t child,
    bool online);

/**
 * @brief Get the thing name of a child, ``<bridge thing name>--<suffix>``.
 *
 * Valid from ::esp_rmaker_bridge_child_create; the cloud registers the child with this name.
 *
 * @param[in] child  Child handle.
 *
 * @return Pointer to a null-terminated string owned by the SDK, or NULL
 *         if ``child`` is invalid. The string is valid until the child
 *         is removed.
 */
const char *esp_rmaker_bridge_child_thing_name(
    esp_rmaker_bridge_child_handle_t child);

/**
 * @brief Get the bridge-protocol identifier for a child.
 *
 * @param[in] child  Child handle.
 *
 * @return Pointer to the bridge_local_id string the child was registered
 *         with, owned by the SDK; or NULL if ``child`` is invalid.
 */
const char *esp_rmaker_bridge_child_bridge_local_id(
    esp_rmaker_bridge_child_handle_t child);

/**
 * @brief Report the per-child node configuration to the cloud.
 *
 * Builds the slice of the node config that belongs to ``child``, hashes it, and
 * publishes ``setNodeConfig`` on the child's MQTT topic only if the
 * checksum differs from the value persisted in the per-child NVS record.
 *
 * @note Before registration, the call returns ESP_RMAKER_OK; the SDK publishes at registration.
 *
 * @param[in] child Child handle, in any cloud state.
 * @return ESP_RMAKER_OK on success.
 */
esp_rmaker_error_t esp_rmaker_report_node_config_for_child(
    esp_rmaker_bridge_child_handle_t child);

/**
 * @brief Get the per-child node handle for ``child``.
 *
 * Each bridge child owns its own ::esp_rmaker_node_t.
 * Use this handle with the standard node helpers to populate the child,
 * from ::esp_rmaker_bridge_child_create on.
 *
 * The returned handle is stable for the slot's lifetime; freeing the
 * child invalidates the contents but the pointer itself is reused on the
 * next slot allocation.
 *
 * @param[in] child Child handle.
 * @return Node handle, or NULL if ``child`` is NULL.
 */
esp_rmaker_node_t *esp_rmaker_bridge_child_node(
    esp_rmaker_bridge_child_handle_t child);

/**
 * @brief Commit the current set of virtual devices/endpoints attached
 *        to ``child`` and (re-)publish its node configuration to the
 *        cloud.
 *
 * Call after attaching the child's virtual devices. The SDK builds the
 * per-child node config slice, hashes it,
 * and if the checksum differs from the per-child NVS record publishes
 * ``setNodeConfig`` on the child's MQTT topic.
 *
 * @note Valid in all cloud states. Before registration, the SDK publishes at registration.
 *
 * @param[in] child  Child handle.
 * @return ESP_RMAKER_OK on enqueue; the eventual publish outcome is
 *         signalled via the standard cloud-event ack callback.
 */
esp_rmaker_error_t esp_rmaker_bridge_child_commit_devices(
    esp_rmaker_bridge_child_handle_t child);

#ifdef __cplusplus
}
#endif


#endif /* CONFIG_ESP_RMAKER_NEO_BRIDGE_ENABLE */

#endif /* __ESP_RMAKER_BRIDGE_H__ */
