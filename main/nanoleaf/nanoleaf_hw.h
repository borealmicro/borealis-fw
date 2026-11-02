#pragma once

#include "esp_err.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize UART for Nanoleaf communication
 *
 * @return ESP_OK on success
 * @return error code on failure
 */
esp_err_t nanoleaf_uart_init(void);

/**
 * @brief Send data over UART
 *
 * @param data Pointer to data buffer
 * @param len Length of data to send
 * @return ESP_OK on success
 * @return error code on failure
 */
esp_err_t nanoleaf_uart_send(const uint8_t *data, size_t len);

/**
 * @brief Receive data from UART with timeout
 *
 * @param data Pointer to receive buffer
 * @param len Maximum length to receive
 * @param timeout_ms Timeout in milliseconds
 * @return Number of bytes received (0 on timeout), or -1 on error
 */
int nanoleaf_uart_receive(uint8_t *data, size_t len, uint32_t timeout_ms);

/**
 * @brief Flush UART RX buffer
 *
 * @return ESP_OK on success
 */
esp_err_t nanoleaf_uart_flush(void);

/**
 * @brief Drive the controller edge pin HIGH (output mode) to select the root tile
 */
esp_err_t nanoleaf_edge_pin_select(void);

/**
 * @brief Return the controller edge pin to its normal state: output LOW (deselected).
 */
esp_err_t nanoleaf_edge_pin_release(void);

/**
 * @brief Switch the controller edge pin to a floating input.
 *        Only used during root-tile edge detection so the tile can drive the line.
 */
esp_err_t nanoleaf_edge_pin_float(void);

/**
 * @brief Return true if the controller edge pin is being driven HIGH by a tile.
 *        Used to detect when a tile's edge faces the controller rather than another tile.
 */
bool nanoleaf_edge_pin_is_driven(void);

#ifdef __cplusplus
}
#endif
