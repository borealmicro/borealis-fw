#pragma once

#include <stdbool.h>
#include <cJSON.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// WLED compatibility: makes the controller discoverable by apps that stream
// DDP only to WLED controllers, such as iLightShow. It advertises
// _wled._tcp and answers the part of WLED's JSON API they use. The pixels
// themselves arrive through the DDP receiver (ddp.h). Off by default, as
// other WLED software then finds the controller too. See docs/ddp.md.

/** @brief Load the stored setting. Call once, before the functions below. */
void wled_compat_init(void);

bool wled_compat_get_enabled(void);

/** @brief Turn it on or off: persisted, and takes effect straight away. */
esp_err_t wled_compat_set_enabled(bool enabled);

/**
 * @brief Bring the _wled._tcp mDNS service in line with the setting and the
 *        IPv4 address. Call when the address changes.
 *
 * Does nothing if it already matches, so it can be called again to retry.
 */
void wled_compat_update_mdns(void);

/**
 * @brief Stop advertising before the device name changes.
 *
 * Call it before changing any other mDNS service: after a change, the mDNS
 * library announces again and meanwhile drops goodbyes, so apps would keep
 * listing the old name. Then call wled_compat_name_changed().
 */
void wled_compat_withdraw_mdns(void);

/** @brief Advertise under the new device name, and tell WebSocket clients. */
void wled_compat_name_changed(void);

/**
 * @brief Build the reply to a GET for a WLED JSON API path.
 *
 * @param uri  Request URI ("/json", "/json/info", "/presets.json", ...); a query is ignored.
 * @return The reply, which the caller deletes, or NULL if the path isn't
 *         supported.
 */
cJSON *wled_compat_get_json(const char *uri);

/**
 * @brief Apply a WLED state object sent by a client: "on", "bri" and the
 *        first segment's effect and first colour. Effects are our scenes,
 *        and effect 0 or a colour stops the running one. Other fields
 *        (palettes, presets, effect settings) are ignored.
 */
void wled_compat_apply_state(const cJSON *state);

#ifdef __cplusplus
}
#endif
