#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NANOLEAF_MAX_TILES         32
#define NANOLEAF_MAX_EDGES_PER_TILE 6   // covers triangle (3), square (4), hexagon (6)

#define NANOLEAF_NO_NEIGHBOR          0x00
#define NANOLEAF_SHORT_ID_CONTROLLER  0xFE
#define NANOLEAF_NO_EDGE              0x00

typedef struct {
    uint8_t  long_id[8];
    uint8_t  short_id;
    uint8_t  neighbor_short_id[NANOLEAF_MAX_EDGES_PER_TILE];
    uint8_t  neighbor_edge[NANOLEAF_MAX_EDGES_PER_TILE];
    uint8_t  r, g, b, w;
    uint8_t  brightness;

    // Spatial positioning — populated by nanoleaf_compute_positions()
    float    x, y;          // world-space centroid in metres
    float    phase_offset;  // stable per-tile random phase in [0, 2π] for effect variation
    uint8_t  n_edges;       // number of sides: 3 = triangle, 4 = square, 6 = hexagon
    float    side_m;        // physical side length in metres
    uint16_t rotation;      // tile rotation in degrees (multiple of 360°/n_edges for most shapes,
                            //   60° for triangles). Edge 0 is at 270° when rotation = 0.
    bool     positioned;    // true after nanoleaf_compute_positions() succeeds
} nanoleaf_tile_t;

typedef struct {
    nanoleaf_tile_t tiles[NANOLEAF_MAX_TILES];
    uint8_t         count;
} nanoleaf_network_t;

/**
 * @brief Initialize UART, discover all tiles, compute spatial positions,
 *        and start the tile monitor, which discovers tiles plugged in later
 *        and notices when they are unplugged. Succeeds with no tiles connected.
 */
esp_err_t nanoleaf_init(void);

/**
 * @brief Re-run tile discovery, assigning short IDs, mapping edge topology
 *        and computing positions. Holds the tile bus mutex throughout.
 */
esp_err_t nanoleaf_discover_tiles(void);

/**
 * @brief Return whether discovery currently holds the tile bus, so callers
 *        that fail to take the tile lock can skip quietly.
 */
bool nanoleaf_is_discovering(void);

/**
 * @brief Return a counter bumped every time the tile network changes (tiles
 *        discovered, rediscovered or disconnected). Compare against a stored
 *        value to know when to rebuild per-tile state.
 */
uint32_t nanoleaf_get_generation(void);

/**
 * @brief Compute world-space x/y positions for all tiles using the adjacency graph.
 *
 * Uses BFS from tile 0 (root). The root tile is placed at (0, 0) with rotation = 0°
 * adjusted for whichever edge faces the controller. Each neighbour's rotation is
 * derived from its back-edge. Must be called after nanoleaf_discover_tiles().
 *
 * Edge numbering is CCW on the controller/back face (CW from the viewer).
 * At rotation = 0° edge 0 points at 270° (physical bottom). Each additional degree
 * of rotation turns the tile CW from the viewer. x/y are in metres.
 */
esp_err_t nanoleaf_compute_positions(void);

/**
 * @brief Set colour and brightness of all tiles simultaneously (broadcast).
 */
esp_err_t nanoleaf_set_all(uint8_t r, uint8_t g, uint8_t b, uint8_t w, uint8_t brightness);

/**
 * @brief Set colour of a single tile by short ID (brightness unchanged).
 */
esp_err_t nanoleaf_set_tile(uint8_t short_id, uint8_t r, uint8_t g, uint8_t b, uint8_t brightness);

/**
 * @brief Like nanoleaf_set_tile(), but send only what differs from the
 * tile's last written colour and brightness. For realtime streaming, where
 * the serial bus is the bottleneck. The tile must be known.
 */
esp_err_t nanoleaf_update_tile(uint8_t short_id, uint8_t r, uint8_t g, uint8_t b, uint8_t brightness);

/**
 * @brief Return a read-only pointer to the current tile network state.
 */
const nanoleaf_network_t *nanoleaf_get_network(void);

/**
 * @brief Acquire the tile bus mutex.
 *
 * Must be held around any sequence of nanoleaf_set_tile / nanoleaf_set_all calls
 * that must not be interleaved with the keepalive task or scene engine.
 * Timeout: 50 ms. Returns false if the mutex could not be acquired.
 */
bool nanoleaf_tile_lock(void);

/**
 * @brief Release the tile bus mutex.
 */
void nanoleaf_tile_unlock(void);

#ifdef __cplusplus
}
#endif
