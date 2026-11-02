#include "effect_fireplace.h"
#include "effect_util.h"
#include "../palette.h"
#include <nanoleaf_fw.h>
#include <math.h>

// Fireplace effect.
//
// Each tile independently tracks a slowly-changing heat target drawn from a
// fire distribution [0.25, 0.90], biased toward orange with occasional bright
// spikes.  Actual heat follows via exponential smoothing so transitions are
// always gradual — no per-frame noise, no parameter balance required.
//
// ctx->tile_float[i]    – current heat [0, 1]
// ctx->tile_state[i][0] – frames remaining on current target
// ctx->tile_state[i][1] – current target × 255

// Pick a new fire-shaped heat target and hold duration for tile i.
static void pick_target(int i, uint32_t frame, float phase,
                        bool positioned, float tile_y,
                        uint8_t *target_out, uint8_t *hold_out)
{
    uint32_t rng = (uint32_t)(phase * 65536.0f)
                 ^ (frame * 2654435761u + (uint32_t)i * 16777619u);
    uint32_t rv1 = effect_lcg_next(&rng);
    uint32_t rv2 = effect_lcg_next(&rng);

    float t = (float)(rv1 & 0xFFFF) / 65535.0f;

    // 2/3 of picks: normal fire [0.30, 0.75]
    // 1/3 of picks: bright spark [0.60, 0.90]
    float target;
    if ((rv1 >> 16) < 43690u)
        target = 0.30f + t * 0.45f;
    else
        target = 0.60f + t * 0.30f;

    // Higher tiles run cooler (flames die as they rise)
    if (positioned && tile_y > 0.0f) {
        float penalty = tile_y * 0.3f;
        if (penalty > 0.35f) penalty = 0.35f;
        target *= (1.0f - penalty);
    }

    *target_out = (uint8_t)(target * 255.0f);
    // Hold for 20–51 frames (0.67–1.7 s at 30 fps)
    *hold_out = (uint8_t)(20 + (rv2 & 0x1F));
}

// Parameters: read through these descriptors, and published by GET
// /api/v1/engines.
enum {
    P_SPEED,
};

static const scene_param_desc_t k_params[] = {
    [P_SPEED] = { "speed", "Flicker speed",
        "How quickly the flames change",
        PARAM_FLOAT, 1.0f, 0.2f, 6.0f, 0.1f, "" },
};

static esp_err_t effect_fireplace_update(const scene_t *scene, scene_runtime_ctx_t *ctx, uint32_t ts_ms)
{
    (void)ts_ms;

    float   speed = scene_param_float(scene, &k_params[P_SPEED]);

    const nanoleaf_network_t *net = nanoleaf_get_network();
    int n = net->count;
    if (n == 0) return ESP_OK;

    // Fraction of remaining gap closed per frame.
    // At speed=1 and 30 fps this gives a ~20-frame (~0.67 s) time constant.
    float smooth = 0.05f * speed;
    if (smooth < 0.01f) smooth = 0.01f;
    if (smooth > 0.30f) smooth = 0.30f;

    for (int i = 0; i < n; i++) {
        const nanoleaf_tile_t *tile = &net->tiles[i];

        if (ctx->frame_count == 0 || ctx->tile_state[i][0] == 0) {
            pick_target(i, ctx->frame_count, ctx->tile_phase[i],
                        tile->positioned, tile->y,
                        &ctx->tile_state[i][1], &ctx->tile_state[i][0]);

            // Snap to target on the very first frame so the fire is
            // immediately visible rather than fading up from zero.
            if (ctx->frame_count == 0)
                ctx->tile_float[i] = (float)ctx->tile_state[i][1] / 255.0f;
        } else {
            ctx->tile_state[i][0]--;
        }

        float target = (float)ctx->tile_state[i][1] / 255.0f;
        ctx->tile_float[i] += (target - ctx->tile_float[i]) * smooth;

        palette_color_t c = palette_sample(scene, ctx->tile_float[i], false);
        esp_err_t err = scene_write_tile(tile->short_id, c.r, c.g, c.b, 255);
        if (err != ESP_OK) return err;
    }

    return ESP_OK;
}

static const uint8_t k_default_palette[][3] = {
    {   0,   0,   0 },
    { 180,  10,   0 },
    { 255,  80,   0 },
    { 255, 200,   0 },
    { 255, 255, 200 },
};

const scene_engine_desc_t effect_fireplace_desc = {
    .engine_type           = "fireplace",
    .name                  = "Fireplace",
    .description           = "Warm, flickering flames; higher tiles burn cooler.",
    .uses_audio            = false,
    .palette_min           = 2,
    .palette_max           = 8,
    .palette_hint          = "Coolest colour first, hottest last",
    .default_palette       = k_default_palette,
    .default_palette_count = SCENE_ARRAY_LEN(k_default_palette),
    .params                = k_params,
    .param_count           = SCENE_ARRAY_LEN(k_params),
    .update                = effect_fireplace_update,
};
