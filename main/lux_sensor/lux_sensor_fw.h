#pragma once

#include "esp_err.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize the I2C bus, bring up the VEML7700, and start polling it.
 *
 * Fails soft: if the sensor doesn't respond (unpopulated on this board rev),
 * logs a warning and returns an error, but lux_sensor_get_lux() remains safe
 * to call (returns 0 and lux_sensor_is_present() reports false).
 */
esp_err_t lux_sensor_init(void);

/**
 * @brief Return the most recent smoothed lux reading.
 *
 * Returns 0.0 if the sensor is not present or no reading has completed yet.
 */
float lux_sensor_get_lux(void);

/**
 * @brief Return true if the VEML7700 was detected and is being polled.
 */
bool lux_sensor_is_present(void);

#ifdef __cplusplus
}
#endif
