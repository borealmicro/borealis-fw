#include "effect_pulse.h"
#include "effect_util.h"
#include "../palette.h"
#include <nanoleaf_fw.h>
#include <math.h>

// Pulse algorithm:
//
// A sinusoidal brightness envelope sweeps all tiles simultaneously.
//
//   amplitude(t) = (1 + sin(2π * speed * t + phase)) / 2   ∈ [0, 1]
//   brightness   = lerp(min_bright, max_bright, amplitude)
//
// With radial=true each tile's sine phase is offset proportionally to its
// distance from the layout centroid, producing an expanding-ring effect.
// The colour is sampled from the palette at position amplitude, so the
// palette cycles as the brightness pulses.

// Parameters: read through these descriptors, and published by GET
// /api/v1/engines.
enum {
    P_SPEED,
    P_MIN_BRIGHT,
    P_MAX_BRIGHT,
    P_RADIAL,
    P_DELAY_SCALE,
};

static const scene_param_desc_t k_params[] = {
    [P_SPEED] = { "speed", "Speed",
        "Pulses per second",
        PARAM_FLOAT, 0.5f, 0.02f, 3.0f, 0.01f, "Hz" },
    [P_MIN_BRIGHT] = { "min_bright", "Minimum brightness",
        "Brightness at the bottom of each pulse",
        PARAM_INT, 20.0f, 0.0f, 255.0f, 1.0f, "", true },
    [P_MAX_BRIGHT] = { "max_bright", "Maximum brightness",
        "Brightness at the top of each pulse",
        PARAM_INT, 255.0f, 0.0f, 255.0f, 1.0f, "", true },
    [P_RADIAL] = { "radial", "Radiate from centre",
        "Pulses start at the centre of the layout and travel outward",
        PARAM_BOOL, 0.0f, 0.0f, 1.0f, 1.0f, "" },
    [P_DELAY_SCALE] = { "delay_scale", "Radiate delay",
        "How far behind the centre the outer tiles pulse (with Radiate from centre)",
        PARAM_FLOAT, 0.4f, 0.0f, 2.0f, 0.05f, "" },
};

static esp_err_t effect_pulse_update(const scene_t *scene, scene_runtime_ctx_t *ctx, uint32_t ts_ms)
{
    float   speed       = scene_param_float(scene, &k_params[P_SPEED]);
    int32_t min_b       = scene_param_int(scene, &k_params[P_MIN_BRIGHT]);
    int32_t max_b       = scene_param_int(scene, &k_params[P_MAX_BRIGHT]);
    bool    radial      = scene_param_bool(scene, &k_params[P_RADIAL]);
    float   delay_scale = scene_param_float(scene, &k_params[P_DELAY_SCALE]);

    float base_phase = 2.0f * 3.14159265f * effect_cycle_frac(ts_ms - ctx->start_time_ms, speed);

    const nanoleaf_network_t *net = nanoleaf_get_network();

    // Compute layout centroid once per frame (not per tile) for radial mode
    float cx = 0.0f, cy = 0.0f;
    if (radial) effect_layout_centroid(net, &cx, &cy);

    for (int i = 0; i < net->count; i++) {
        const nanoleaf_tile_t *t = &net->tiles[i];

        float phase = base_phase;
        if (radial && t->positioned) {
            float dx  = t->x - cx;
            float dy  = t->y - cy;
            float dist = sqrtf(dx * dx + dy * dy);
            // Phase lags with distance so the pulse radiates outward
            phase -= 2.0f * 3.14159265f * dist * delay_scale;
        }

        float amplitude = (1.0f + sinf(phase)) * 0.5f; // [0, 1]

        // Brightness follows amplitude
        float bri_f = (float)min_b + amplitude * (float)(max_b - min_b);
        uint8_t bri = (uint8_t)(bri_f < 0 ? 0 : (bri_f > 255 ? 255 : bri_f));

        // Colour sampled from palette at amplitude position
        palette_color_t c = palette_sample(scene, amplitude, false);

        esp_err_t err = scene_write_tile(t->short_id, c.r, c.g, c.b, bri);
        if (err != ESP_OK) return err;
    }

    return ESP_OK;
}

static const uint8_t k_default_palette[][3] = {
    {   0, 100, 255 },
    {   0, 200, 255 },
};

const scene_engine_desc_t effect_pulse_desc = {
    .engine_type           = "pulse",
    .name                  = "Pulse",
    .description           = "Brightness breathes in and out, optionally radiating from the centre.",
    .uses_audio            = false,
    .palette_min           = 1,
    .palette_max           = 8,
    .palette_hint          = "Each pulse sweeps from the first colour to the last",
    .default_palette       = k_default_palette,
    .default_palette_count = SCENE_ARRAY_LEN(k_default_palette),
    .params                = k_params,
    .param_count           = SCENE_ARRAY_LEN(k_params),
    .update                = effect_pulse_update,
};
