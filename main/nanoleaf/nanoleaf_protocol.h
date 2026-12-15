#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Nanoleaf command codes
#define NANOLEAF_CMD_ASSIGN_SHORT_ID       0x01
#define NANOLEAF_CMD_SET_EDGE_PIN          0x02
#define NANOLEAF_CMD_READ_LONG_ID          0x03
#define NANOLEAF_CMD_FADE_COLOR            0x08
#define NANOLEAF_CMD_CALL_UNCONFIGURED     0x09
#define NANOLEAF_CMD_CHECK_PRESENCE        0x0A
#define NANOLEAF_CMD_SET_BRIGHTNESS        0x0B
#define NANOLEAF_CMD_READ_INFO             0x0C

// Response codes
#define NANOLEAF_RESP_ACK                 0x80
#define NANOLEAF_RESP_READ_LONG_ID        0x83
#define NANOLEAF_RESP_READ_INFO           0x8C

// Broadcast short ID (all tiles)
#define NANOLEAF_SHORT_ID_ALL             0xFF

// Response timeout. Replies arrive within ~2 ms; 20 ms is at least one tick.
#define NANOLEAF_RESPONSE_TIMEOUT_MS      20

/**
 * @brief Calculate CRC16/XModem checksum (poly 0x1021, init 0x0000)
 *
 * @param data Pointer to data buffer
 * @param len Length of data
 * @return CRC16 value
 */
uint16_t nanoleaf_calculate_crc16(const uint8_t *data, size_t len);

/**
 * @brief Send command 0x01 - Assign short ID by long ID
 *
 * @param long_id 8-byte long ID of tile
 * @param short_id Short ID to assign (0-11)
 * @return ESP_OK on success
 */
esp_err_t nanoleaf_cmd_assign_short_id(const uint8_t *long_id, uint8_t short_id);

/**
 * @brief Send command 0x02 - Set Edge Pin
 *
 * @param short_id Short ID of tile (or 0xFF for all)
 * @param edge_pin_mask Bitmask for edge pins (0x01/0x02/0x04)
 * @return ESP_OK on success
 */
esp_err_t nanoleaf_cmd_set_edge_pin(uint8_t short_id, uint8_t edge_pin_mask);

/**
 * @brief Send command 0x03 - Read Long ID if selected
 *
 * @param long_id_out Output buffer for 8-byte long ID
 * @return ESP_OK on success
 */
esp_err_t nanoleaf_cmd_read_long_id(uint8_t *long_id_out);

/**
 * @brief Send command 0x08 - Fade Tile to Color
 *
 * @param short_id Short ID of tile (or 0xFF for all)
 * @param r Red value (0-255)
 * @param g Green value (0-255)
 * @param b Blue value (0-255)
 * @param w White value (0-255)
 * @param fade_time_ms Fade time in milliseconds (0-65535)
 * @return ESP_OK on success
 */
esp_err_t nanoleaf_cmd_fade_color(uint8_t short_id, uint8_t r, uint8_t g, uint8_t b, uint8_t w, uint16_t fade_time_ms);

/**
 * @brief Send command 0x09 - Call for unconfigured tiles
 *
 * @param has_response Output: true if tile responded
 * @return ESP_OK on success (even if no response)
 */
esp_err_t nanoleaf_cmd_call_unconfigured(bool *has_response);

/**
 * @brief Send command 0x0A - Check tile presence
 *
 * @param short_id Short ID of tile to check
 * @param is_present Output: true if tile is present
 * @return ESP_OK on success
 */
esp_err_t nanoleaf_cmd_check_presence(uint8_t short_id, bool *is_present);

/**
 * @brief Send command 0x0B - Set Brightness
 *
 * @param short_id Short ID of tile (or 0xFF for all)
 * @param brightness Brightness value (0-255)
 * @return ESP_OK on success
 */
esp_err_t nanoleaf_cmd_set_brightness(uint8_t short_id, uint8_t brightness);

/**
 * @brief Send command 0x0C - Read tile info
 *
 * @param short_id Short ID of tile
 * @param info_out Output buffer for version info (19 bytes)
 * @return ESP_OK on success
 */
esp_err_t nanoleaf_cmd_read_info(uint8_t short_id, uint8_t *info_out);

#ifdef __cplusplus
}
#endif

