#include "effect_gradient_wave.h"
#include "effect_util.h"
#include "../palette.h"
#include <nanoleaf_fw.h>
#include <math.h>

// Colour model:
//
//   t(tile) = x*cos(θ) + y*sin(θ)   — projected position along wave direction
//
//   palette_pos = frac(t * scale + frac(elapsed_seconds * speed))
//
// This gives a continuously scrolling palette mapped across the spatial layout.
// When tiles are not positioned, the tile array index is used as a fallback
// coordinate so the effect still looks reasonable on unlaid-out panels.

// Parameters: read through these descriptors, and published by GET
// /api/v1/engines.
enum {
    P_SPEED,
    P_SCALE,
    P_DIRECTION_DEG,
};

static const scene_param_desc_t k_params[] = {
    [P_SPEED] = { "speed", "Speed",
        "How fast the colours scroll, in palette lengths per second",
        PARAM_FLOAT, 0.3f, 0.0f, 2.0f, 0.01f, "/s" },
    [P_SCALE] = { "scale", "Scale",
        "How many palette repeats fit across the layout",
        PARAM_FLOAT, 1.0f, 0.1f, 5.0f, 0.1f, "" },
    [P_DIRECTION_DEG] = { "direction_deg", "Direction",
        "Direction the wave travels (0 = right, 90 = up)",
        PARAM_FLOAT, 0.0f, 0.0f, 360.0f, 1.0f, "°" },
};

static esp_err_t effect_gradient_wave_update(const scene_t *scene, scene_runtime_ctx_t *ctx, uint32_t ts_ms)
{
    float speed         = scene_param_float(scene, &k_params[P_SPEED]);
    float scale         = scene_param_float(scene, &k_params[P_SCALE]);
    float dir_deg       = scene_param_float(scene, &k_params[P_DIRECTION_DEG]);

    float dir_rad = dir_deg * (3.14159265f / 180.0f);
    float cos_d   = cosf(dir_rad);
    float sin_d   = sinf(dir_rad);
    float scroll  = effect_cycle_frac(ts_ms - ctx->start_time_ms, speed);

    const nanoleaf_network_t *net = nanoleaf_get_network();

    for (int i = 0; i < net->count; i++) {
        const nanoleaf_tile_t *t = &net->tiles[i];

        float projected;
        if (t->positioned) {
            projected = t->x * cos_d + t->y * sin_d;
        } else {
            // Fallback: treat tile index as a 1-D coordinate
            projected = (float)i * 0.5f;
        }

        float palette_pos = projected * scale + scroll;
        // Wrap to [0, 1) for seamless looping
        palette_pos = palette_pos - floorf(palette_pos);
        if (palette_pos < 0.0f) palette_pos += 1.0f;

        palette_color_t c = palette_sample(scene, palette_pos, true);

        esp_err_t err = scene_write_tile(t->short_id, c.r, c.g, c.b, 255);
        if (err != ESP_OK) return err;
    }

    return ESP_OK;
}

static const uint8_t k_default_palette[][3] = {
    {   0, 255, 170 },
    {   0, 136, 255 },
    { 170,   0, 255 },
};

const scene_engine_desc_t effect_gradient_wave_desc = {
    .engine_type           = "gradient_wave",
    .name                  = "Gradient wave",
    .description           = "The palette scrolls smoothly across the layout.",
    .uses_audio            = false,
    .palette_min           = 2,
    .palette_max           = 8,
    .palette_hint          = "Colours scroll across the layout in order",
    .default_palette       = k_default_palette,
    .default_palette_count = SCENE_ARRAY_LEN(k_default_palette),
    .params                = k_params,
    .param_count           = SCENE_ARRAY_LEN(k_params),
    .update                = effect_gradient_wave_update,
};
