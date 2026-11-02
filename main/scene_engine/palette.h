#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "scene_engine.h"

#ifdef __cplusplus
extern "C" {
#endif

// -------------------------------------------------------------------------
// Palette colour type
// -------------------------------------------------------------------------

typedef struct {
    uint8_t r, g, b, w;
} palette_color_t;

// -------------------------------------------------------------------------
// Interpolation and sampling
// -------------------------------------------------------------------------

/**
 * @brief Linearly interpolate between two colours in RGB space.
 *
 * @param a  Start colour (t = 0).
 * @param b  End colour   (t = 1).
 * @param t  Blend factor in [0, 1].
 */
palette_color_t palette_lerp(palette_color_t a, palette_color_t b, float t);

/**
 * @brief Sample a scene palette at position t ∈ [0, 1].
 *
 * The palette is treated as evenly-spaced colour stops. With wrap=true
 * the palette loops; with wrap=false t is clamped to [0, 1].
 *
 * @param scene  Scene whose palette[] and palette_count to use.
 * @param t      Sample position [0, 1].
 * @param wrap   If true, t is wrapped (seamless loop). If false, clamped.
 */
palette_color_t palette_sample(const scene_t *scene, float t, bool wrap);

#ifdef __cplusplus
}
#endif
