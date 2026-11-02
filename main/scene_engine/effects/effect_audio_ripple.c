#include "effect_audio_ripple.h"
#include "effect_util.h"
#include "../palette.h"
#include <nanoleaf_fw.h>
#include <math.h>

// Audio ripple algorithm:
//
// Each beat starts a ring at the layout centroid that expands outward and
// fades. Tiles glow faintly with the music's loudness in between.
//
//   ring radius    r = speed * age                (in layout radii)
//   ring intensity    amp * exp(-age / decay) * exp(-((d - r) / width)^2)
//                     for a tile at distance d from the centroid
//   beats             tracked tempo beats while locked (and tempo_sync is
//                     on), otherwise raw onsets with strength >= beat_threshold
//   amp               tracked beat: 0.7 + 0.3 * loudness
//                     raw onset:    0.6 + 0.1 * (beat strength - 1), capped at 1
//   glow              level_weight * loudness (smoothed like audio_pulse)
//   v                 max(glow, strongest ring at the tile)
//   colour            that ring's palette entry, or the latest ring's for glow
//   brightness        lerp(min_bright, max_bright, v ^ 2.2)
//
// Distances are divided by the distance of the farthest tile, so speed and
// width mean the same on any layout. Unpositioned tiles sit at the centre.
// In silence no rings start, existing ones finish, and the glow fades.

#define RIPPLE_MAX_RINGS 4
#define RIPPLE_GAMMA     2.2f
#define RIPPLE_ATTACK_S  0.05f
#define RIPPLE_RELEASE_S 0.4f

typedef struct {
    float loud;                         // smoothed loudness
    float colour;                       // palette entry of the latest ring
    float age[RIPPLE_MAX_RINGS];        // seconds since the ring started
    float amp[RIPPLE_MAX_RINGS];        // 0 = slot free
    float hue[RIPPLE_MAX_RINGS];        // palette entry
} ripple_state_t;

_Static_assert(sizeof(ripple_state_t) <= sizeof(((scene_runtime_ctx_t *)0)->fx),
               "ripple state must fit in ctx->fx");

static palette_color_t entry(const scene_t *scene, float idx)
{
    int n = scene->palette_count > 0 ? scene->palette_count : 1;
    float t = n > 1 ? idx / (float)(n - 1) : 0.0f;
    return palette_sample(scene, t, false);
}

// Parameters: read through these descriptors, and published by GET
// /api/v1/engines.
enum {
    P_MIN_BRIGHT,
    P_MAX_BRIGHT,
    P_SPEED,
    P_WIDTH,
    P_DECAY,
    P_BEAT_THRESHOLD,
    P_LEVEL_WEIGHT,
    P_TEMPO_SYNC,
};

static const scene_param_desc_t k_params[] = {
    [P_MIN_BRIGHT] = { "min_bright", "Minimum brightness",
        "Brightness between beats in silence",
        PARAM_INT, 10.0f, 0.0f, 255.0f, 1.0f, "", true },
    [P_MAX_BRIGHT] = { "max_bright", "Maximum brightness",
        "Brightness at a ring's crest",
        PARAM_INT, 255.0f, 0.0f, 255.0f, 1.0f, "", true },
    [P_SPEED] = { "speed", "Ring speed",
        "How fast rings travel, in layout widths (centre to edge) per second",
        PARAM_FLOAT, 1.5f, 0.2f, 5.0f, 0.1f, "/s" },
    [P_WIDTH] = { "width", "Ring width",
        "Ring thickness, as a fraction of the centre-to-edge distance",
        PARAM_FLOAT, 0.5f, 0.05f, 2.0f, 0.05f, "" },
    [P_DECAY] = { "decay", "Ring fade",
        "How quickly a ring fades",
        PARAM_FLOAT, 0.6f, 0.05f, 3.0f, 0.05f, "s" },
    [P_BEAT_THRESHOLD] = { "beat_threshold", "Beat sensitivity",
        "Weakest onset that starts a ring before the tempo locks (higher = only strong hits)",
        PARAM_FLOAT, 1.3f, 1.0f, 10.0f, 0.1f, "" },
    [P_LEVEL_WEIGHT] = { "level_weight", "Glow",
        "How brightly tiles glow with the music's loudness between rings",
        PARAM_FLOAT, 0.35f, 0.0f, 1.0f, 0.05f, "" },
    [P_TEMPO_SYNC] = { "tempo_sync", "Sync to tempo",
        "Once a steady tempo is found, react to the beat itself rather than every onset",
        PARAM_BOOL, 1.0f, 0.0f, 1.0f, 1.0f, "" },
};

static esp_err_t effect_audio_ripple_update(const scene_t *scene, scene_runtime_ctx_t *ctx, uint32_t ts_ms)
{
    (void)ts_ms;

    int32_t min_b   = scene_param_int(scene, &k_params[P_MIN_BRIGHT]);
    int32_t max_b   = scene_param_int(scene, &k_params[P_MAX_BRIGHT]);
    float   speed   = scene_param_float(scene, &k_params[P_SPEED]);
    float   width   = scene_param_float(scene, &k_params[P_WIDTH]);
    float   decay   = scene_param_float(scene, &k_params[P_DECAY]);
    float   min_str = scene_param_float(scene, &k_params[P_BEAT_THRESHOLD]);
    float   weight  = scene_param_float(scene, &k_params[P_LEVEL_WEIGHT]);
    bool    sync    = scene_param_bool(scene, &k_params[P_TEMPO_SYNC]);

    const float frame_s = 1.0f / SCENE_ENGINE_FPS_DEFAULT;
    ripple_state_t *st = (ripple_state_t *)ctx->fx;
    const audio_snapshot_t *au = &ctx->audio;
    bool live = au->active && !au->silent;

    // Loudness glow
    float target = live ? au->level : 0.0f;
    float tau = target > st->loud ? RIPPLE_ATTACK_S : RIPPLE_RELEASE_S;
    st->loud += (target - st->loud) * effect_env_coef(tau, frame_s);

    // Age rings; free the ones that have left the layout or faded out
    for (int k = 0; k < RIPPLE_MAX_RINGS; k++) {
        if (st->amp[k] <= 0.0f) continue;
        st->age[k] += frame_s;
        float r = speed * st->age[k];
        if (r > 1.0f + 2.0f * width || st->age[k] > 5.0f * decay) st->amp[k] = 0.0f;
    }

    // New ring on a beat, replacing the oldest if all slots are busy
    bool tracked = sync && au->tempo_bpm > 0.0f;
    bool beat = tracked ? ctx->audio_tempo_beat
                        : ctx->audio_beat && au->last_beat_strength >= min_str;
    if (live && beat) {
        int slot = 0;
        for (int k = 0; k < RIPPLE_MAX_RINGS; k++) {
            if (st->amp[k] <= 0.0f) { slot = k; break; }
            if (st->age[k] > st->age[slot]) slot = k;
        }
        int n = scene->palette_count > 0 ? scene->palette_count : 1;
        st->colour = fmodf(st->colour + 1.0f, (float)n);
        float amp = tracked ? 0.7f + 0.3f * au->level
                            : 0.6f + 0.1f * (au->last_beat_strength - 1.0f);
        st->amp[slot] = amp > 1.0f ? 1.0f : amp;
        st->age[slot] = 0.0f;
        st->hue[slot] = st->colour;
    }

    // Per-ring fade, computed once per frame
    float fade[RIPPLE_MAX_RINGS], radius[RIPPLE_MAX_RINGS];
    for (int k = 0; k < RIPPLE_MAX_RINGS; k++) {
        fade[k]   = st->amp[k] > 0.0f ? st->amp[k] * expf(-st->age[k] / decay) : 0.0f;
        radius[k] = speed * st->age[k];
    }

    // Layout centroid and extent
    const nanoleaf_network_t *net = nanoleaf_get_network();
    float cx, cy;
    effect_layout_centroid(net, &cx, &cy);
    float extent = 0.0f;
    for (int i = 0; i < net->count; i++) {
        if (!net->tiles[i].positioned) continue;
        float dx = net->tiles[i].x - cx, dy = net->tiles[i].y - cy;
        extent = fmaxf(extent, sqrtf(dx * dx + dy * dy));
    }
    float inv_extent = extent > 0.0f ? 1.0f / extent : 0.0f;

    palette_color_t glow_c = entry(scene, st->colour);
    float glow = weight * st->loud;

    for (int i = 0; i < net->count; i++) {
        const nanoleaf_tile_t *t = &net->tiles[i];
        float d = 0.0f;
        if (t->positioned) {
            float dx = t->x - cx, dy = t->y - cy;
            d = sqrtf(dx * dx + dy * dy) * inv_extent;
        }

        float v = glow;
        palette_color_t c = glow_c;
        for (int k = 0; k < RIPPLE_MAX_RINGS; k++) {
            if (fade[k] <= 0.0f) continue;
            float x = (d - radius[k]) / width;
            float ring = fade[k] * expf(-x * x);
            if (ring > v) {
                v = ring;
                c = entry(scene, st->hue[k]);
            }
        }
        v = v > 1.0f ? 1.0f : v;

        float bri_f = (float)min_b + powf(v, RIPPLE_GAMMA) * (float)(max_b - min_b);
        uint8_t bri = (uint8_t)(bri_f < 0 ? 0 : (bri_f > 255 ? 255 : bri_f));

        esp_err_t err = scene_write_tile(t->short_id, c.r, c.g, c.b, bri);
        if (err != ESP_OK) return err;
    }

    return ESP_OK;
}

static const uint8_t k_default_palette[][3] = {
    {   0, 200, 255 },
    { 255,  32, 160 },
    { 255, 170,   0 },
    { 140,  60, 255 },
};

const scene_engine_desc_t effect_audio_ripple_desc = {
    .engine_type           = "audio_ripple",
    .name                  = "Beat ripple",
    .description           = "Each beat sends a ring of colour outward from the centre of the layout. Uses the microphone.",
    .uses_audio            = true,
    .palette_min           = 1,
    .palette_max           = 8,
    .palette_hint          = "Each ring takes the next colour in turn",
    .default_palette       = k_default_palette,
    .default_palette_count = SCENE_ARRAY_LEN(k_default_palette),
    .params                = k_params,
    .param_count           = SCENE_ARRAY_LEN(k_params),
    .update                = effect_audio_ripple_update,
};
