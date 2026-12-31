/*
 * SPDX-FileCopyrightText: 2025-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file esp_rmaker_standard_services.h
 * @brief ESP RainMaker standard services
 */

#ifndef __ESP_RMAKER_STANDARD_SERVICES_H__
#define __ESP_RMAKER_STANDARD_SERVICES_H__

/* Includes *******************************************************/

/* Standard includes. */
#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

/* Error includes. */
#include "esp_rmaker_error_types.h"

/* System control includes */
#include "esp_rmaker_system_ctrl.h"

/* Configuration includes */
#include "sdkconfig.h"

/* Pre-processor definitions *******************************************************/

/* Standard service count */
#define RMAKER_STANDARD_SERVICE_COUNT 2

/* Type definitions *******************************************************/

/** Standard service disable function type */
typedef esp_rmaker_error_t (*esp_rmaker_standard_service_disable_func)(void);

/** System service flags. Selects which params the System service exposes. */
typedef enum {
    SYSTEM_SERV_FLAG_REBOOT        = (1 << 0),
    SYSTEM_SERV_FLAG_NETWORK_RESET = (1 << 1),
    SYSTEM_SERV_FLAG_FACTORY_RESET = (1 << 2),
} esp_rmaker_system_serv_flag_t;

/** All System service flags. */
#define SYSTEM_SERV_FLAGS_ALL (SYSTEM_SERV_FLAG_REBOOT | \
        SYSTEM_SERV_FLAG_NETWORK_RESET | SYSTEM_SERV_FLAG_FACTORY_RESET)

/** System service configuration */
typedef struct {
    uint16_t flags;                 /*!< OR of esp_rmaker_system_serv_flag_t; at least one required */
    uint8_t  reboot_seconds;        /*!< Reboot delay (s); passed to esp_rmaker_system_ctrl_reboot */
    uint8_t  reset_seconds;         /*!< Network/factory reset delay (s) */
    int8_t   reset_reboot_seconds;  /*!< Reboot delay (s) after reset; negative means no reboot */
    esp_rmaker_system_ctrl_network_reset_fn_t network_reset_fn; /*!< Network credentials reset fn; required (non-NULL) if NETWORK_RESET or FACTORY_RESET flag is set; also registered as the default if none is */
} esp_rmaker_system_serv_config_t;


/* Public function declarations *******************************************************/

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Enable Timezone Service
 *
 * This enables the ESP RainMaker standard timezone service which can be used to set
 * timezone, either in POSIX or location string format. Please refer the specifications
 * for additional details.
 *
 * @return ESP_RMAKER_OK on success
 * @return error on failure
 */
esp_rmaker_error_t esp_rmaker_timezone_service_enable(void);

/**
 * @brief Disable Timezone Service
 *
 * This disables the ESP RainMaker standard timezone service.
 *
 * @return ESP_RMAKER_OK on success
 * @return error on failure
 */
esp_rmaker_error_t esp_rmaker_timezone_service_disable(void);

/**
 * @brief Enable System Service
 *
 * This enables the ESP RainMaker standard System service which exposes Reboot,
 * Network-Reset and/or Factory-Reset params (selected via config->flags). Writing
 * true to a param triggers the corresponding esp_rmaker_system_ctrl_* action.
 *
 * @param[in] config System service configuration. Must not be NULL and must have
 *                    at least one flag set.
 *
 * @return ESP_RMAKER_OK on success
 * @return error on failure
 */
esp_rmaker_error_t esp_rmaker_system_service_enable(const esp_rmaker_system_serv_config_t *config);

/**
 * @brief Disable System Service
 *
 * This disables the ESP RainMaker standard System service.
 *
 * @return ESP_RMAKER_OK on success
 * @return error on failure
 */
esp_rmaker_error_t esp_rmaker_system_service_disable(void);

/* --- Standard Local Control Service --- */

/**
 * @brief Set custom PoP for Local Control Service.
 *
 * This allows setting a custom Proof of Possession (PoP) for the local control
 * service instead of the internally generated one. This is useful when you want
 * to use the same PoP that was used for provisioning.
 *
 * @note This must be called before esp_rmaker_local_ctrl_service_enable() for it to take effect.
 *       If not called, a random PoP will be generated and stored in NVS.
 *
 * @param[in] pop NULL terminated PoP string (typically 8 characters alphanumeric).
 *                Pass NULL to clear any previously set custom PoP.
 *
 * @return ESP_RMAKER_OK on success
 * @return ESP_RMAKER_INVALID_ARG if pop is empty string
 * @return ESP_RMAKER_NO_MEM if memory allocation fails
 */
esp_rmaker_error_t esp_rmaker_local_ctrl_set_pop(const char *pop);

#if CONFIG_ESP_RMAKER_NEO_HOST_CTRL
/**
 * @brief Set the TCP port for the local control HTTP server before the service is enabled.
 *
 * Intended for POSIX device-sim and automated tests: the host assigns a free port per instance
 * and sends it over the remote protocol before services are added. If not called,
 * CONFIG_ESP_RMAKER_NEO_LOCAL_CTRL_HTTP_PORT is used.
 *
 * @note The port is applied when the service starts. If the local endpoints service is
 *       already running, this stops it first so the new port takes effect on the next
 *       enable; the service is not restarted for you.
 *
 * @param[in] port TCP port (1..65535).
 *
 * @return ESP_RMAKER_OK on success
 * @return ESP_RMAKER_INVALID_ARG if port is out of range
 * @return the error from esp_rmaker_chal_resp_service_disable() or
 *         esp_rmaker_local_ctrl_service_disable() if a running service could not be stopped
 */
esp_rmaker_error_t esp_rmaker_local_ctrl_set_http_port_from_host_ctrl(int port);
#endif /* CONFIG_ESP_RMAKER_NEO_HOST_CTRL */

/**
 * @brief Enable Local Control Service
 *
 * This enables the ESP RainMaker standard local control service, which allows users to
 * control their device without internet connection.
 *
 * @note Called before the start task starts the local endpoints, it records the request, and
 *       the start task starts the service once the node ID and the network are available.
 *       Called after that step, it starts at once. RMAKER_EVENT_LOCAL_CTRL_STARTED is posted
 *       when the service starts.
 *
 * @return ESP_RMAKER_OK on success
 * @return error on failure
 */
esp_rmaker_error_t esp_rmaker_local_ctrl_service_enable(void);

/**
 * @brief Disable Local Control Service
 *
 * This disables the ESP RainMaker standard local control service.
 *
 * @return ESP_RMAKER_OK on success
 * @return error on failure
 */
esp_rmaker_error_t esp_rmaker_local_ctrl_service_disable(void);

/**
 * @brief Handler for an application-defined local control endpoint.
 *
 * Same contract as a protocomm request handler: decode `inbuf`, allocate the
 * response into `*outbuf` (freed by the transport), set `*outlen`, return 0 on
 * success. Any other return value fails the request and ends the session.
 */
typedef int (*esp_rmaker_local_ctrl_ep_handler_t)(uint32_t session_id, const uint8_t *inbuf, ssize_t inlen,
        uint8_t **outbuf, ssize_t *outlen, void *priv_data);

/**
 * @brief Register an application-defined endpoint on the Local Control service.
 *
 * The endpoint is served by the same secured protocomm HTTP instance as the
 * standard `get_params` / `set_params` / `get_config` endpoints, so the phone app
 * reaches it through its existing local-control session. Typical use: a camera
 * exposing WebRTC signaling (`webrtc_signal`) over the LAN.
 *
 * @note Call from the RMAKER_EVENT_LOCAL_CTRL_STARTED handler; disabling the service removes the endpoint.
 * @note Keep `priv_data` valid until the service stops: remove does not wait for a running handler.
 * @note Do not call add or remove at the same time as each other or as the service enable or disable.
 * @note The endpoint uses the configured session security, and the handler runs on the HTTP server task.
 *
 * @param[in] ep_name Endpoint name (URI path component under the HTTP server).
 * @param[in] handler Request handler.
 * @param[in] priv_data Passed back to the handler on every request.
 *
 * @return ESP_RMAKER_OK on success
 * @return ESP_RMAKER_INVALID_ARG on NULL/empty name or NULL handler
 * @return ESP_RMAKER_INVALID_STATE if the service is not running
 * @return ESP_RMAKER_NO_MEM when the endpoint table is full or allocation fails
 * @return ESP_RMAKER_FAIL if protocomm refused the endpoint, for example a duplicate name
 */
esp_rmaker_error_t esp_rmaker_local_ctrl_add_endpoint(const char *ep_name, esp_rmaker_local_ctrl_ep_handler_t handler,
        void *priv_data);

/**
 * @brief Unregister an endpoint added with esp_rmaker_local_ctrl_add_endpoint().
 *
 * @param[in] ep_name Endpoint name.
 *
 * @return ESP_RMAKER_OK on success
 * @return ESP_RMAKER_NOT_FOUND if no such endpoint is registered
 */
esp_rmaker_error_t esp_rmaker_local_ctrl_remove_endpoint(const char *ep_name);

/**
 * @brief Enable the Challenge-Response endpoint
 *
 * Registers the ch_resp endpoint on the local endpoints service instance
 * (starting the instance if needed) and reflects it in the advertised
 * capabilities. Independent of local control: any combination of the two
 * endpoint sets may be active.
 *
 * @note Called before the start task starts the local endpoints, it records the request and
 *       the start task starts the endpoint; see esp_rmaker_local_ctrl_service_enable().
 * @note Refused (ESP_RMAKER_INVALID_STATE) while a client-issued disable is
 *       persisted; that state is cleared only by a factory reset. A deferred request is
 *       refused at start time, with a warning.
 *
 * @return ESP_RMAKER_OK on success
 * @return error on failure
 */
esp_rmaker_error_t esp_rmaker_chal_resp_service_enable(void);

/**
 * @brief Disable the Challenge-Response endpoint
 *
 * Removes the ch_resp endpoint; the service instance is stopped when no
 * endpoint set remains active.
 *
 * @return ESP_RMAKER_OK on success
 * @return error on failure
 */
esp_rmaker_error_t esp_rmaker_chal_resp_service_disable(void);

/**
 * @brief Check whether the Challenge-Response endpoint is enabled
 *
 * @return true if the ch_resp endpoint is registered or requested, false otherwise.
 */
bool esp_rmaker_chal_resp_service_is_enabled(void);

#ifdef __cplusplus
}
#endif

#endif /* __ESP_RMAKER_STANDARD_SERVICES_H__ */
