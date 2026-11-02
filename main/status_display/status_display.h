#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// What the light shows about its own state, on the onboard status LED and —
// during setup — on the tiles.
//
// Status LED, highest priority first:
//   factory reset armed   fast flicker (10 Hz)
//   Matter setup          single short flash, once per second
//   app (Bluetooth) setup double flash, once per second
//   no Wi-Fi              1 s on, 1 s off
//   otherwise             on while the light is on
//
// Tiles during either setup method: breathing azure (Matter) or Boreal Micro
// mint (app setup) while waiting, a red
// flash when an attempt fails, green when setup succeeds. The scene engine's
// output is suspended meanwhile and restored afterwards.

/** @brief Set up the LED on led_gpio (active high). Call once, early. */
void status_display_init(int led_gpio);

/** @brief The light's power state, shown on the LED when nothing else is. */
void status_display_set_power(bool on);

/** @brief Whether the light has an IP address on its Wi-Fi network. */
void status_display_set_wifi_connected(bool connected);

/** @brief The button has been held long enough to factory reset on release. */
void status_display_set_factory_reset_armed(void);

typedef enum {
    STATUS_SETUP_NONE = 0,
    STATUS_SETUP_APP,     // Wi-Fi setup over Bluetooth from the Borealis app
    STATUS_SETUP_MATTER,  // Matter commissioning of a factory-reset light
} status_setup_method_t;

/** @brief The setup method being shown, or STATUS_SETUP_NONE. */
status_setup_method_t status_display_get_setup(void);

/**
 * @brief Enter or leave setup display: the LED pattern for the method, and
 * its breathing colour on the tiles. STATUS_SETUP_NONE returns the tiles to the
 * scene engine.
 */
void status_display_set_setup(status_setup_method_t method);

/** @brief Flash the tiles red for a moment, then keep waiting. */
void status_display_setup_failed(void);

/**
 * @brief Show green on the tiles; if leave_after_ms > 0, leave setup display
 * that long afterwards.
 */
void status_display_setup_succeeded(int leave_after_ms);

#ifdef __cplusplus
}
#endif
