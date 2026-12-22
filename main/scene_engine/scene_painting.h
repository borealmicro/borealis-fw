#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// A painting: one colour per panel, for scenes of the "painted" engine.
//
// Colours are kept by where the panel is, not which panel it is: short IDs
// change with every discovery, and Shapes panels have no ID of their own. The
// position is the panel's centre as the layout reports it, relative to the
// panel the controller is on, so moving the controller to another panel moves
// the painting too.

#define SCENE_PAINTING_UNIT_M 0.005f // position resolution; panels are 4 cm or more apart

// Stored in NVS as is: don't change the layout.
typedef struct __attribute__((packed)) {
    int16_t x, y; // in SCENE_PAINTING_UNIT_M
    uint8_t r, g, b;
} scene_painted_panel_t;

/** @brief Make the entry for a panel centred at (x_m, y_m). */
scene_painted_panel_t scene_painting_entry(float x_m, float y_m, const uint8_t rgb[3]);

/**
 * @brief The colour for a panel centred at (x_m, y_m): that of the nearest
 * painted panel, so panels added later blend in with their surroundings.
 * Black if nothing is painted.
 */
void scene_painting_color_at(const scene_painted_panel_t *panels, size_t count,
                             float x_m, float y_m, uint8_t rgb[3]);

#ifdef __cplusplus
}
#endif
