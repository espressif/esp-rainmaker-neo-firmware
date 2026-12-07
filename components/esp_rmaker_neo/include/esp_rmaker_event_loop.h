/*
 * SPDX-FileCopyrightText: 2025-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file esp_rmaker_event_loop.h
 * @brief Public interface for the event loop for the ESP RainMaker Neo SDK.
 */

#ifndef __ESP_RMAKER_EVENT_LOOP_H__
#define __ESP_RMAKER_EVENT_LOOP_H__

/* Include common events **********************************************************/

#include "esp_rmaker_common_events.h"

/* Includes **********************************************************************/

/* Platform common includes */
#include "osal_event_loop.h"

/* Constants **********************************************************************/

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Event loop base event.
 */
OSAL_EVENT_DECLARE_BASE(RMAKER_EVENT);

#ifdef __cplusplus
}
#endif

/**
 * @brief Events posted on the ``RMAKER_EVENT`` base.
 */
typedef enum {
    /** Wildcard: register a handler with this id to receive every RMAKER_EVENT. */
    RMAKER_EVENT_BASE_ANY = OSAL_EVENT_ID_ANY,

    /* Core Events *****************************************************************/

    /** Core initialized.
     * Event data will be NULL.
     */
    RMAKER_EVENT_INIT_DONE,

    /** Core started.
     * Event data will be NULL.
     */
    RMAKER_EVENT_CORE_STARTED,

    /* Local control Events *************************************************************/

    /** Local control started.
     * Event data will contain the service name.
     */
    RMAKER_EVENT_LOCAL_CTRL_STARTED,

    /** Local control stopped.
     * No event data will be provided.
     */
    RMAKER_EVENT_LOCAL_CTRL_STOPPED,

    /* Bridge Events ***************************************************************/

    /** The cloud registered a bridged child. Posted once per registration, that is, once per boot.
     * Event data: ``esp_rmaker_event_bridge_child_added_t *`` (see esp_rmaker_bridge.h).
     */
    RMAKER_EVENT_BRIDGE_CHILD_ADDED,

    /** A bridged child Thing has been removed from the cloud.
     * Event data: ``esp_rmaker_event_bridge_child_removed_t *``.
     */
    RMAKER_EVENT_BRIDGE_CHILD_REMOVED,

    /** One registration attempt of a bridged child failed (error response or timeout).
     * The child stays, and the SDK retries; see the bridge page of the specs for the retry.
     * Event data: ``esp_rmaker_event_bridge_child_failed_t *``.
     */
    RMAKER_EVENT_BRIDGE_CHILD_ADD_FAILED,

    /** Remove-child cloud request failed (error response or timeout).
     * Event data: ``esp_rmaker_event_bridge_child_failed_t *``.
     */
    RMAKER_EVENT_BRIDGE_CHILD_REMOVE_FAILED,

    /** A bridged child's group / subgroup info has been updated from the cloud.
     * Event data: ``esp_rmaker_event_bridge_child_group_info_t *``.
     */
    RMAKER_EVENT_BRIDGE_CHILD_GROUP_INFO_UPDATED,

    /* Claiming Events *************************************************************/

    /** Claiming has started.
     * Only posted when claiming is enabled and the node is not already claimed.
     * Event data will be NULL.
     */
    RMAKER_EVENT_CLAIM_STARTED,

    /** Claiming was successful; the certificate and node ID have been persisted.
     * Event data will be NULL.
     */
    RMAKER_EVENT_CLAIM_SUCCESSFUL,

    /** Claiming failed, or was aborted by the phone app.
     * Event data will be NULL.
     */
    RMAKER_EVENT_CLAIM_FAILED,

    /* MQTT Host Migration Events **************************************************/

    /** The node did not connect to the migration target host within CONFIG_ESP_RMAKER_NEO_MQTT_HOST_MIGRATION_TIMEOUT.
     * The MQTT retries continue, and the factory partition does not change.
     * A running image that is pending verify rolls back instead, and does not post this event.
     * Event data will be NULL.
     */
    RMAKER_EVENT_MQTT_HOST_MIGRATION_TIMEOUT,

    /* Group Events ****************************************************************/

    /** The node's own group or subgroups changed: it joined a group, moved, or left its group.
     * Posted after the new value is stored, so esp_rmaker_get_stored_group_id() and
     * esp_rmaker_get_stored_subgroups() already return it. Not posted when the cloud confirms an
     * unchanged value, which includes the group info that follows every connection.
     * Event data will be NULL.
     */
    RMAKER_EVENT_GROUP_INFO_UPDATED,

} esp_rmaker_event_t;

#endif /* __ESP_RMAKER_EVENT_LOOP_H__ */
