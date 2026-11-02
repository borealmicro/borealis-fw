#include "effect_audio_pulse.h"
#include "effect_util.h"
#include "../palette.h"
#include <math.h>

// Audio pulse algorithm:
//
// All tiles follow the music through two envelopes:
//
//   loud  = level smoothed with a fast attack and a slower release
//   flash = 1 on a beat, then decays over flash_release. While tempo
//           tracking is locked (and tempo_sync is on) that is every tracked
//           beat; otherwise raw onsets with strength >= beat_threshold.
//   v     = max(level_weight * loud, flash)
//   colour     = palette sampled at v
//   brightness = lerp(min_bright, max_bright, v ^ 2.2)
//
// The level is deliberately smoothed rather than peak-held: it swings between
// 0 and 1 many times a second, and following its peaks kept the tiles near
// full brightness. level_weight < 1 leaves the top of the range for beats.
// Gamma 2.2 makes equal steps in v look like equal steps in brightness; the
// LED PWM is linear and the eye is much more sensitive at the low end.
//
// The response is applied here, per frame, rather than in the audio analysis
// so each effect can choose its own. In silence (or while the mic is still
// settling) both envelopes decay to the quiet end at min_bright.
//
// ctx->fx[0] holds the loudness envelope, ctx->fx[1] the flash envelope.

#define PULSE_GAMMA 2.2f

// Parameters: read through these descriptors, and published by GET
// /api/v1/engines.
enum {
    P_MIN_BRIGHT,
    P_MAX_BRIGHT,
    P_ATTACK,
    P_RELEASE,
    P_LEVEL_WEIGHT,
    P_BEAT_FLASH,
    P_BEAT_THRESHOLD,
    P_FLASH_RELEASE,
    P_TEMPO_SYNC,
};

static const scene_param_desc_t k_params[] = {
    [P_MIN_BRIGHT] = { "min_bright", "Minimum brightness",
        "Brightness when quiet or silent",
        PARAM_INT, 15.0f, 0.0f, 255.0f, 1.0f, "", true },
    [P_MAX_BRIGHT] = { "max_bright", "Maximum brightness",
        "Brightness at the loudest moments and on beats",
        PARAM_INT, 255.0f, 0.0f, 255.0f, 1.0f, "", true },
    [P_ATTACK] = { "attack", "Attack",
        "How quickly brightness rises with the music",
        PARAM_FLOAT, 0.05f, 0.01f, 0.5f, 0.01f, "s" },
    [P_RELEASE] = { "release", "Release",
        "How quickly brightness falls after a loud moment",
        PARAM_FLOAT, 0.3f, 0.05f, 2.0f, 0.05f, "s" },
    [P_LEVEL_WEIGHT] = { "level_weight", "Loudness range",
        "How bright loudness alone can get; the rest is kept for beats",
        PARAM_FLOAT, 0.7f, 0.0f, 1.0f, 0.05f, "" },
    [P_BEAT_FLASH] = { "beat_flash", "Flash on beats",
        "Flash to full brightness on each beat",
        PARAM_BOOL, 1.0f, 0.0f, 1.0f, 1.0f, "" },
    [P_BEAT_THRESHOLD] = { "beat_threshold", "Beat sensitivity",
        "Weakest onset that flashes before the tempo locks (higher = only strong hits)",
        PARAM_FLOAT, 1.5f, 1.0f, 10.0f, 0.1f, "" },
    [P_FLASH_RELEASE] = { "flash_release", "Flash fade",
        "How quickly a beat flash fades",
        PARAM_FLOAT, 0.15f, 0.05f, 1.0f, 0.05f, "s" },
    [P_TEMPO_SYNC] = { "tempo_sync", "Sync to tempo",
        "Once a steady tempo is found, react to the beat itself rather than every onset",
        PARAM_BOOL, 1.0f, 0.0f, 1.0f, 1.0f, "" },
};

static esp_err_t effect_audio_pulse_update(const scene_t *scene, scene_runtime_ctx_t *ctx, uint32_t ts_ms)
{
    (void)ts_ms;

    int32_t min_b     = scene_param_int(scene, &k_params[P_MIN_BRIGHT]);
    int32_t max_b     = scene_param_int(scene, &k_params[P_MAX_BRIGHT]);
    float   attack    = scene_param_float(scene, &k_params[P_ATTACK]);
    float   release   = scene_param_float(scene, &k_params[P_RELEASE]);
    float   weight    = scene_param_float(scene, &k_params[P_LEVEL_WEIGHT]);
    bool    flash_on  = scene_param_bool(scene, &k_params[P_BEAT_FLASH]);
    float   min_str   = scene_param_float(scene, &k_params[P_BEAT_THRESHOLD]);
    float   flash_rel = scene_param_float(scene, &k_params[P_FLASH_RELEASE]);
    bool    sync      = scene_param_bool(scene, &k_params[P_TEMPO_SYNC]);

    const float frame_s = 1.0f / SCENE_ENGINE_FPS_DEFAULT;
    const audio_snapshot_t *au = &ctx->audio;
    bool live = au->active && !au->silent;

    float loud  = ctx->fx[0];
    float flash = ctx->fx[1] * (1.0f - effect_env_coef(flash_rel, frame_s));

    float target = live ? au->level : 0.0f;
    loud += (target - loud) * effect_env_coef(target > loud ? attack : release, frame_s);

    bool tracked = sync && au->tempo_bpm > 0.0f;
    bool beat = tracked ? ctx->audio_tempo_beat
                        : ctx->audio_beat && au->last_beat_strength >= min_str;
    if (live && flash_on && beat) flash = 1.0f;
    ctx->fx[0] = loud;
    ctx->fx[1] = flash;

    float v = fmaxf(weight * loud, flash);
    v = v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);

    float bri_f = (float)min_b + powf(v, PULSE_GAMMA) * (float)(max_b - min_b);
    uint8_t bri = (uint8_t)(bri_f < 0 ? 0 : (bri_f > 255 ? 255 : bri_f));
    palette_color_t c = palette_sample(scene, v, false);

    return scene_write_all(c.r, c.g, c.b, c.w, bri);
}

static const uint8_t k_default_palette[][3] = {
    {  32,   0,  64 },
    { 255,  32, 128 },
    { 255, 170,  60 },
};

const scene_engine_desc_t effect_audio_pulse_desc = {
    .engine_type           = "audio_pulse",
    .name                  = "Music pulse",
    .description           = "All tiles follow the music's loudness and flash on the beat. Uses the microphone.",
    .uses_audio            = true,
    .palette_min           = 1,
    .palette_max           = 8,
    .palette_hint          = "First colour when quiet, last when loud",
    .default_palette       = k_default_palette,
    .default_palette_count = SCENE_ARRAY_LEN(k_default_palette),
    .params                = k_params,
    .param_count           = SCENE_ARRAY_LEN(k_params),
    .update                = effect_audio_pulse_update,
};
