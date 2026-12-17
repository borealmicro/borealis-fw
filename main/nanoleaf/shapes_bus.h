#pragma once

// Nanoleaf Shapes panel bus: one half-duplex wire, 1 Mbaud 8N1. The
// controller starts every exchange. The board's buffers release the wire by
// themselves once TX is idle, and block our own echo. Every exchange waits for the pause panels need after the
// last one. Not thread safe: the caller serialises.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SHAPES_CMD_ROOT_DETECT    0x00  // tells each panel which side faces us
#define SHAPES_CMD_LAYOUT_DETECT  0x80  // replies with the layout string
#define SHAPES_CMD_POLL           0xC0  // replies with 2 bytes per panel
#define SHAPES_CMD_COLOURS        0xE0  // a chunk per panel, last panel first
#define SHAPES_CMD_NODE           0xF8  // to one panel, by its 16-bit id
#define SHAPES_CMD_GLOBAL         0xFC  // to every panel

#define SHAPES_NODE_GET_VERSION   0x81
#define SHAPES_NODE_GET_UID       0x82

#define SHAPES_SET_BRIGHTNESS     0x04

#define SHAPES_LAYOUT_END         0x40  // last byte of the layout string
#define SHAPES_POLL_CHANGED       0xCC  // ends a poll reply after a panel came or went

/**
 * @brief Set up the UART. Leaves the wire released.
 */
esp_err_t shapes_bus_init(void);

/**
 * @brief Send a command that has no reply.
 */
esp_err_t shapes_bus_send(const uint8_t *cmd, size_t len);

/**
 * @brief Send a command and read its reply.
 *
 * Returns when `enough` bytes or the byte `end` (-1 for none) has arrived,
 * along with any that followed straight after; when the wire has been quiet
 * for `gap_ms` since the last byte; or when nothing came for `wait_ms`.
 *
 * @return Bytes read, up to `cap`; 0 for no reply.
 */
size_t shapes_bus_request(const uint8_t *cmd, size_t len, uint8_t *reply, size_t cap,
                          size_t enough, int end, uint32_t wait_ms, uint32_t gap_ms);

/**
 * @brief Check the CRC-16/ARC (low byte first) that ends a version or UID.
 *        `len` includes its two bytes.
 */
bool shapes_bus_crc_ok(const uint8_t *data, size_t len);

#ifdef __cplusplus
}
#endif
