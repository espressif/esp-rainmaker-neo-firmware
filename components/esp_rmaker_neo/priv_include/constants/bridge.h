/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file bridge.h
 * @brief Bridge-protocol size constants (request_id, child_suffix,
 *        bridge_local_id).
 *
 * Centralised so the bridge-events publisher, the bridgeAck dispatcher
 * (request_id-correlated pending table), and the public API surface all
 * agree on lengths. Bridge identity overlaps with generic Thing-name
 * identity but adds its own protocol-level identifiers.
 */

#ifndef __CONSTANTS_BRIDGE_H__
#define __CONSTANTS_BRIDGE_H__

#include <assert.h>

#include "esp_rmaker_bridge.h"

/* Request ID correlator *********************************************************/

/**
 * @brief Length of the bridge-protocol ``request_id`` correlator
 *        (excluding NUL), in hex characters.
 *
 * Used in addChild / removeChild outbound payloads and matched against
 * the ``bridgeAck`` payload's ``request_id`` field on the inbound path.
 * Must be even because the generator fills half as many random bytes
 * and writes one hex pair per byte.
 */
#define RMAKER_BRIDGE_REQUEST_ID_LEN         8

/**
 * @brief Buffer size for a NUL-terminated ``request_id``.
 */
#define RMAKER_BRIDGE_REQUEST_ID_BUF_SIZE    (RMAKER_BRIDGE_REQUEST_ID_LEN + 1)

_Static_assert((RMAKER_BRIDGE_REQUEST_ID_LEN % 2) == 0,
               "RMAKER_BRIDGE_REQUEST_ID_LEN must be even (hex pairs)");

/* Child suffix and bridge-local identifier ***********************************/

#define RMAKER_BRIDGE_CHILD_SUFFIX_LEN_MAX   ESP_RMAKER_BRIDGE_CHILD_SUFFIX_LEN_MAX
#define RMAKER_BRIDGE_CHILD_SUFFIX_BUF_SIZE  ESP_RMAKER_BRIDGE_CHILD_SUFFIX_BUF_SIZE
#define RMAKER_BRIDGE_LOCAL_ID_LEN_MAX       ESP_RMAKER_BRIDGE_LOCAL_ID_LEN_MAX
#define RMAKER_BRIDGE_LOCAL_ID_BUF_SIZE      ESP_RMAKER_BRIDGE_LOCAL_ID_BUF_SIZE
#define RMAKER_BRIDGE_ERROR_BUF_SIZE         ESP_RMAKER_BRIDGE_ERROR_BUF_SIZE

#endif /* __CONSTANTS_BRIDGE_H__ */
