#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// Wi-Fi setup over Bluetooth, for joining a network without Matter.
//
// Setup mode is a separate boot: Matter's own Bluetooth commissioning and
// this provisioning service can't share the radio, so a request (double-click
// on a factory-reset light) saves a flag and restarts, and the next boot runs
// the provisioning service instead of Matter. On success the credentials are
// saved where Matter's connectivity manager reads them, and the light
// restarts into normal operation on that network — still open for Matter
// commissioning over Wi-Fi.
//
// The service is ESP-IDF's wifi_provisioning over BLE (security 1, no proof
// of possession), so Espressif's provisioning apps and libraries work with
// it. It advertises as "Borealis XXXX", the last four hex digits of the
// device ID, which is also the default device name.

/**
 * @brief Whether this boot should run setup mode. Clears the request, so a
 * crash or power cut during setup falls back to a normal boot.
 */
bool wifi_setup_take_request(void);

/** @brief Save a setup-mode request and restart into it. Doesn't return. */
void wifi_setup_request_and_restart(void);

/**
 * @brief Run setup mode: advertise the provisioning service, show progress on
 * the tiles, and restart once the light has joined a network or after ten
 * minutes without one. Call instead of starting Matter, after
 * nanoleaf_init(), device_name_init() and status_display_init(). Doesn't
 * return.
 */
void wifi_setup_run(void);

#ifdef __cplusplus
}
#endif
