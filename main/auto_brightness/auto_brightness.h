#pragma once

#include "esp_err.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief One point in the lux-to-brightness curve.
 *
 * The curve is an ordered (ascending by lux) list of these, linearly
 * interpolated between points and clamped flat beyond the first/last. Two
 * consecutive points sharing the same lux value represent a hard step
 * (brightness jumps instantly at that lux) — the standard trick used by
 * curve/EQ editors, rather than a separate step flag.
 */
typedef struct {
    float   lux;
    uint8_t brightness; // 0-255
} auto_brightness_point_t;

#define AUTO_BRIGHTNESS_MAX_POINTS 16

/**
 * @brief Initialize auto-brightness: load persisted settings from NVS,
 * subscribe to scene-engine state changes (to detect manual brightness
 * overrides). auto_brightness_start() starts it.
 *
 * Must be called after scene_engine_init() and lux_sensor_init(). Safe to
 * call even if the lux sensor failed to init — the control loop simply
 * stays idle until lux_sensor_is_present() reports true.
 */
esp_err_t auto_brightness_init(void);

/**
 * @brief Start following the light. Call once Matter has restored its saved
 * brightness, which would otherwise count as a manual change and turn
 * auto-brightness off.
 */
esp_err_t auto_brightness_start(void);

/**
 * @brief Enable or disable auto-brightness. Persisted to NVS.
 *
 * While enabled, the control loop maps ambient lux to the scene engine's
 * global brightness via the current curve. Any brightness change that didn't
 * originate from this module (Matter, HTTP API) is treated as a
 * manual override and automatically disables auto-brightness — mirrors how a
 * physical dimmer knob would take over from an "auto" mode.
 */
void auto_brightness_set_enabled(bool enabled);

/** @brief Return whether auto-brightness is currently enabled. */
bool auto_brightness_get_enabled(void);

/**
 * @brief Replace the lux-to-brightness curve. Persisted to NVS.
 *
 * @param points Ascending by lux; equal consecutive lux values are allowed
 *               (a step).
 * @param count  Number of points, in [2, AUTO_BRIGHTNESS_MAX_POINTS].
 * @return ESP_OK, or ESP_ERR_INVALID_ARG if count is out of range or lux
 *         values are not ascending.
 */
esp_err_t auto_brightness_set_curve(const auto_brightness_point_t *points, uint8_t count);

/**
 * @brief Copy the current curve into [points_out].
 *
 * @param max_count Capacity of points_out.
 * @return Number of points written (<= max_count).
 */
uint8_t auto_brightness_get_curve(auto_brightness_point_t *points_out, uint8_t max_count);

#ifdef __cplusplus
}
#endif
