#pragma once

#include "esp_err.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Bring up the I2C master bus and attach the VEML7700 device.
 *
 * @return ESP_OK on success (device acked its address).
 */
esp_err_t lux_sensor_hw_init(void);

/**
 * @brief Write a 16-bit VEML7700 register (LSB first, per datasheet).
 */
esp_err_t lux_sensor_hw_write_reg(uint8_t reg, uint16_t value);

/**
 * @brief Read a 16-bit VEML7700 register (LSB first, per datasheet).
 */
esp_err_t lux_sensor_hw_read_reg(uint8_t reg, uint16_t *value_out);

#ifdef __cplusplus
}
#endif
