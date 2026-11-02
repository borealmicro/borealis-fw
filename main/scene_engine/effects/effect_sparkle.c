#include "effect_sparkle.h"
#include "effect_util.h"
#include "../palette.h"
#include <nanoleaf_fw.h>
#include <math.h>

// Sparkle algorithm:
//
// ctx->tile_float[i] stores the current intensity [0, 1] of tile i.
//   On each frame: intensity *= decay  (fade toward 0)
//   With probability "rate": intensity = 1.0 and a random palette colour
//   is selected (stored packed in ctx->tile_state[i][0..2] = r,g,b).
//
// This produces a starfield / glitter effect that is independent of layout —
// it works with any number of tiles in any arrangement.

// Parameters: read through these descriptors, and published by GET
// /api/v1/engines.
enum {
    P_RATE,
    P_DECAY,
};

static const scene_param_desc_t k_params[] = {
    [P_RATE] = { "rate", "Sparkle rate",
        "Chance of each tile sparkling on each frame",
        PARAM_FLOAT, 0.05f, 0.0f, 0.5f, 0.005f, "" },
    [P_DECAY] = { "decay", "Fade",
        "Brightness kept on each frame (higher fades slower)",
        PARAM_FLOAT, 0.85f, 0.5f, 0.99f, 0.01f, "" },
};

static esp_err_t effect_sparkle_update(const scene_t *scene, scene_runtime_ctx_t *ctx, uint32_t ts_ms)
{
    (void)ts_ms;

    float   rate  = scene_param_float(scene, &k_params[P_RATE]);
    float   decay = scene_param_float(scene, &k_params[P_DECAY]);

    const nanoleaf_network_t *net = nanoleaf_get_network();

    for (int i = 0; i < net->count; i++) {
        // Per-tile PRNG — deterministic given phase + frame_count
        uint32_t rng = (uint32_t)(ctx->tile_phase[i] * 65536.0f)
                     ^ (ctx->frame_count * 2654435761u)
                     ^ ((uint32_t)i * 16777619u);

        uint32_t rv1 = effect_lcg_next(&rng);
        float    rnd = (float)(rv1 & 0xFFFF) / 65535.0f;

        if (rnd < rate) {
            // Fire this tile: pick a random palette colour
            uint32_t rv2  = effect_lcg_next(&rng);
            float    t    = (float)(rv2 & 0xFFFF) / 65535.0f;
            palette_color_t c = palette_sample(scene, t, false);
            ctx->tile_state[i][0] = c.r;
            ctx->tile_state[i][1] = c.g;
            ctx->tile_state[i][2] = c.b;
            ctx->tile_float[i]    = 1.0f;
        } else {
            ctx->tile_float[i] *= decay;
        }

        float intensity = ctx->tile_float[i];
        uint8_t r = (uint8_t)(ctx->tile_state[i][0] * intensity);
        uint8_t g = (uint8_t)(ctx->tile_state[i][1] * intensity);
        uint8_t b = (uint8_t)(ctx->tile_state[i][2] * intensity);

        esp_err_t err = scene_write_tile(net->tiles[i].short_id, r, g, b, 255);
        if (err != ESP_OK) return err;
    }

    return ESP_OK;
}

static const uint8_t k_default_palette[][3] = {
    { 255, 255, 255 },
    { 255, 180,   0 },
    {   0, 200, 255 },
    { 220,  60, 255 },
};

const scene_engine_desc_t effect_sparkle_desc = {
    .engine_type           = "sparkle",
    .name                  = "Sparkle",
    .description           = "Tiles randomly flash a palette colour and fade.",
    .uses_audio            = false,
    .palette_min           = 1,
    .palette_max           = 8,
    .palette_hint          = "Each sparkle picks a random colour",
    .default_palette       = k_default_palette,
    .default_palette_count = SCENE_ARRAY_LEN(k_default_palette),
    .params                = k_params,
    .param_count           = SCENE_ARRAY_LEN(k_params),
    .update                = effect_sparkle_update,
};
