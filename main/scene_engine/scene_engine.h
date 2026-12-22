#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include "esp_err.h"
#include "nanoleaf_fw.h"
#include "audio_engine_fw.h"

#ifdef __cplusplus
extern "C" {
#endif

// -------------------------------------------------------------------------
// Limits and constants
// -------------------------------------------------------------------------

#define SCENE_ENGINE_MAX_PARAMS       8
#define SCENE_ENGINE_PALETTE_MAX      8
#define SCENE_ENGINE_FPS_DEFAULT     30
#define SCENE_ENGINE_NAME_MAX        32
#define SCENE_ENGINE_TYPE_MAX        24

// Scene IDs 1–99 are reserved for built-in scenes.
// User scenes use IDs starting at SCENE_USER_ID_START.
#define SCENE_BUILTIN_ID_MAX        99
#define SCENE_USER_ID_START       1000
// Built-in scenes are const (flash). Each user scene slot is a ~296-byte
// scene_t in BSS, so raising this eats into Matter commissioning headroom.
#define SCENE_REGISTRY_MAX_USER     10

// Realtime (DDP) streaming ends after this long without data.
#define SCENE_REALTIME_TIMEOUT_MS  2500

// -------------------------------------------------------------------------
// Scene parameter
// -------------------------------------------------------------------------

typedef enum {
    PARAM_FLOAT = 0,
    PARAM_INT,
    PARAM_BOOL,
} scene_param_type_t;

typedef struct {
    char                name[16];
    scene_param_type_t  type;
    union {
        float   f;
        int32_t i;
        bool    b;
    } value;
} scene_param_t;

// -------------------------------------------------------------------------
// Scene definition
// -------------------------------------------------------------------------

typedef struct {
    uint32_t       scene_id;
    char           name[SCENE_ENGINE_NAME_MAX];
    char           engine_type[SCENE_ENGINE_TYPE_MAX]; // "gradient_wave", "pulse", etc.
    bool           unused;     // was 'enabled'; kept so scenes saved in NVS still load
    bool           builtin;    // built-in scenes cannot be deleted

    // Palette: up to SCENE_ENGINE_PALETTE_MAX entries, each RGBW
    uint8_t        palette[SCENE_ENGINE_PALETTE_MAX][4]; // [index][r, g, b, w]
    uint8_t        palette_count;

    // Typed parameter set — indexed by name
    scene_param_t  params[SCENE_ENGINE_MAX_PARAMS];
    uint8_t        param_count;
} scene_t;

// -------------------------------------------------------------------------
// Runtime context (opaque to callers; defined in scene_runtime.h)
// -------------------------------------------------------------------------

#define SCENE_TILE_STATE_BYTES  4

typedef struct scene_runtime_ctx {
    uint32_t start_time_ms;
    uint32_t frame_count;
    uint8_t  tile_state[NANOLEAF_MAX_TILES][SCENE_TILE_STATE_BYTES];
    float    tile_float[NANOLEAF_MAX_TILES];
    float    tile_phase[NANOLEAF_MAX_TILES];
    float    fx[16];              // effect-private scratch, zeroed on activation

    // Audio — refreshed every frame for engines that use audio, zero otherwise.
    audio_snapshot_t audio;
    bool             audio_beat;          // a raw onset beat arrived since the previous frame
    bool             audio_tempo_beat;    // a tracked (on-tempo) beat arrived since the previous frame
    uint32_t         audio_beats_seen;    // engine bookkeeping for the two flags above
    uint32_t         audio_tempo_beats_seen;
} scene_runtime_ctx_t;

// -------------------------------------------------------------------------
// Effect function pointer and descriptors
// -------------------------------------------------------------------------

// Each effect receives the scene definition (read-only), its runtime context
// (read-write, persistent across frames), and the current monotonic timestamp.
// Effects must use scene_write_tile / scene_write_all (not nanoleaf_set_tile
// directly) so that global power and brightness are applied correctly.
// The tile mutex is already held by the scene engine task when effects run.
typedef esp_err_t (*scene_update_fn_t)(
    const scene_t         *scene,
    scene_runtime_ctx_t   *ctx,
    uint32_t               timestamp_ms
);

// One tunable parameter of an effect. The effect reads its value through
// this descriptor (scene_param_float/int/bool below), and GET /api/v1/engines
// publishes it, so the default and range live in exactly one place and
// clients can build their UI from it.
typedef struct {
    const char        *name;         // key in scene parameters (at most 15 chars)
    const char        *label;        // short UI label
    const char        *description;  // one sentence for UI help text
    scene_param_type_t type;
    float              def;          // default (bool: 0 or 1)
    float              min, max;     // allowed range (ignored for bool)
    float              step;         // suggested UI step (ignored for bool)
    const char        *unit;         // display unit, e.g. "s", "Hz", "°"; "" if none
    bool               percent;      // show as a percentage of max (stored 0-max)
} scene_param_desc_t;

// An effect ("engine"), as listed by GET /api/v1/engines.
typedef struct {
    const char               *engine_type;       // stable ID stored in scenes
    const char               *name;              // display name
    const char               *description;
    bool                      uses_audio;        // the mic runs while such a scene is active
    bool                      per_panel;         // scenes hold a painting (scene_painting.h)
    uint8_t                   palette_min;       // allowed palette sizes
    uint8_t                   palette_max;
    const char               *palette_hint;      // how the effect uses the palette
    const uint8_t           (*default_palette)[3];
    uint8_t                   default_palette_count;
    const scene_param_desc_t *params;
    uint8_t                   param_count;
    scene_update_fn_t         update;
} scene_engine_desc_t;

#define SCENE_ARRAY_LEN(a) ((uint8_t)(sizeof(a) / sizeof((a)[0])))

// -------------------------------------------------------------------------
// Scene engine API
// -------------------------------------------------------------------------

/**
 * @brief Initialise the scene engine.
 *
 * Registers all built-in scenes, loads user scenes from NVS, and starts
 * the FreeRTOS render task. Must be called after nanoleaf_init().
 */
esp_err_t scene_engine_init(void);

/**
 * @brief Activate a scene by ID.
 *
 * Stops the current scene, resets runtime state, and begins rendering
 * the requested scene on the next frame.
 *
 * @return ESP_OK, ESP_ERR_NOT_FOUND, or ESP_ERR_INVALID_STATE.
 */
esp_err_t scene_engine_activate(uint32_t scene_id);

/**
 * @brief Deactivate the current scene (stop rendering, leave tiles as-is).
 */
esp_err_t scene_engine_deactivate(void);

// -------------------------------------------------------------------------
// Realtime mode
//
// While a stream (DDP) sends frames, the engine shows them instead of the
// scene or the direct colour, and the mic is off. The active scene and
// colour are kept. Global brightness and power still apply, so the lights
// stay off while off. Realtime ends SCENE_REALTIME_TIMEOUT_MS after the
// last data. Activating a scene or setting a colour ends it too, and the
// stream is then ignored until it pauses for the timeout, so people can take
// the lights back from a sender that is still running.
// -------------------------------------------------------------------------

/**
 * @brief Show a streamed frame: `pixels` RGB triplets in pixel order (see
 * scene_engine_pixel_order()). Starts or extends realtime mode. The engine
 * shows the newest frame on its next tick; older ones are dropped.
 */
void scene_engine_realtime_frame(const uint8_t *rgb, size_t pixels);

/**
 * @brief Extend realtime mode without a new frame (stream data that hasn't
 * completed a frame yet).
 */
void scene_engine_realtime_keepalive(void);

/** @brief Whether a stream is being shown. */
bool scene_engine_realtime_active(void);

/**
 * @brief The streamed pixel order: which of `net`'s tiles (indexes into
 * net->tiles) are pixels 0, 1, 2… Left to right, then bottom to top, by tile
 * centre; tiles without a position come last. Returns the number of pixels,
 * 0 if out of memory.
 */
size_t scene_engine_pixel_order(const nanoleaf_network_t *net, uint16_t *tiles, size_t max);

/**
 * @brief Start writing to the tiles. Until this is called the engine draws
 * nothing, so the tiles don't show the built-in default before the saved
 * state is loaded. Call once the saved colour, scene, brightness and power
 * have been applied.
 */
void scene_engine_start_output(void);

/**
 * @brief Stop or resume writing to the tiles, so something else can use them
 * (the status display, during setup). State changes made while suspended
 * still apply and show once output resumes.
 */
void scene_engine_set_output_suspended(bool suspended);

/**
 * @brief Return the descriptor for engine_type, or NULL if unknown.
 */
const scene_engine_desc_t *scene_engine_find_engine(const char *engine_type);

/**
 * @brief Return all engine descriptors, in display order.
 */
const scene_engine_desc_t *const *scene_engine_get_engines(size_t *count);

/**
 * @brief Find a parameter descriptor by name, or NULL.
 */
const scene_param_desc_t *scene_engine_find_param(const scene_engine_desc_t *engine, const char *name);

/**
 * @brief Return the currently active scene ID, or 0 if no scene is active.
 */
uint32_t scene_engine_get_active_id(void);

/**
 * @brief Return the measured FPS over the last ~16 frames (exponential average).
 */
float scene_engine_get_fps(void);

// -------------------------------------------------------------------------
// Power and brightness
// -------------------------------------------------------------------------

/**
 * @brief Turn the lights on or off.
 *
 * When off, the scene engine continues running (time advances, state is
 * preserved) but all tiles are driven to zero brightness. Turning on
 * resumes the scene instantly with no reset.
 *
 * When no scene is active, turning off sends an immediate broadcast to
 * blank all tiles.
 */
void scene_engine_set_power(bool on);

/** @brief Return the current power state. */
bool scene_engine_get_power(void);

/**
 * @brief Set the global brightness scale [0–255].
 *
 * Applied as a multiplier on top of whatever brightness each effect
 * produces. A value of 255 is full brightness (no change). Setting 0
 * is equivalent to turning off but does not affect the power flag.
 */
void scene_engine_set_brightness(uint8_t brightness);

/** @brief Return the current global brightness [0–255]. */
uint8_t scene_engine_get_brightness(void);

// -------------------------------------------------------------------------
// Direct colour control
// -------------------------------------------------------------------------

/**
 * @brief Set a static colour on all tiles directly, deactivating any running scene.
 *
 * Writes r/g/b immediately to all tiles and stores the colour as the
 * "direct colour" that is restored whenever a scene is later deactivated.
 * Does not affect global brightness or power state.
 *
 * Called from the HTTP /lights/color endpoint and from the Matter
 * ColorControl / ColorTemperature attribute handlers.
 */
void scene_engine_set_color(uint8_t r, uint8_t g, uint8_t b);

/**
 * @brief Show what the light showed before it restarted: the scene that was
 * running, or else the direct colour. Brightness and power aren't included
 * (Matter keeps those).
 *
 * @return false if nothing was saved (first boot, or after a factory reset).
 */
bool scene_engine_restore(void);

/**
 * @brief Return the current direct colour (last value set via scene_engine_set_color).
 */
void scene_engine_get_color(uint8_t *r, uint8_t *g, uint8_t *b);

/**
 * @brief The one colour that best represents what the tiles show: the
 * running scene's most vivid palette colour, or the direct colour when no
 * scene runs. For controllers that can only show a single colour (Matter,
 * Home Assistant).
 */
void scene_engine_get_display_color(uint8_t *r, uint8_t *g, uint8_t *b);

// -------------------------------------------------------------------------
// State-change notification
// -------------------------------------------------------------------------

typedef void (*scene_engine_notify_fn_t)(void);

#define SCENE_ENGINE_MAX_NOTIFY_CBS 4

/**
 * @brief Register a callback fired after light state changes — power,
 * brightness, direct colour, or active scene — regardless of which layer
 * made the call (Matter, button or HTTP API).
 *
 * Up to SCENE_ENGINE_MAX_NOTIFY_CBS callbacks may be registered (the
 * Matter attribute bridge, auto-brightness and the WLED WebSocket). Each is
 * invoked with no arguments; callbacks should call the scene_engine_get_*() accessors to
 * read the new state. Calls are made with no internal locks held.
 */
void scene_engine_add_notify_cb(scene_engine_notify_fn_t cb);

// -------------------------------------------------------------------------
// Tile write helpers — effects must use these instead of nanoleaf_set_tile
// -------------------------------------------------------------------------

/**
 * @brief Write a colour to one tile, with global power and brightness applied.
 *
 * Drop-in replacement for nanoleaf_set_tile() inside effect update functions.
 */
esp_err_t scene_write_tile(uint16_t short_id,
                            uint8_t r, uint8_t g, uint8_t b,
                            uint8_t brightness);

/**
 * @brief Like scene_write_tile(), but send only what differs from what the
 * tile last got. For effects that mostly stand still.
 */
esp_err_t scene_update_tile(uint16_t short_id,
                             uint8_t r, uint8_t g, uint8_t b,
                             uint8_t brightness);

/**
 * @brief Broadcast one colour to all tiles, with global power and brightness applied.
 *
 * Drop-in replacement for nanoleaf_set_all() inside effect update functions.
 */
esp_err_t scene_write_all(uint8_t r, uint8_t g, uint8_t b,
                           uint8_t w, uint8_t brightness);

// -------------------------------------------------------------------------
// Parameter helpers (inline — usable from effect implementations)
// -------------------------------------------------------------------------

// Look up a scene's value for a parameter. Missing values give the
// descriptor's default; stored values are converted to the descriptor's
// type (older firmware guessed int vs. float from the JSON number) and
// clamped to its range.
static inline const scene_param_t *scene_param_find(const scene_t *s, const char *name)
{
    for (int i = 0; i < s->param_count; i++) {
        if (strcmp(s->params[i].name, name) == 0) return &s->params[i];
    }
    return NULL;
}

static inline float scene_param_float(const scene_t *s, const scene_param_desc_t *d)
{
    const scene_param_t *p = scene_param_find(s, d->name);
    float v = d->def;
    if (p != NULL) {
        v = p->type == PARAM_FLOAT ? p->value.f
          : p->type == PARAM_INT   ? (float)p->value.i
          :                          (p->value.b ? 1.0f : 0.0f);
    }
    return v < d->min ? d->min : (v > d->max ? d->max : v);
}

static inline int32_t scene_param_int(const scene_t *s, const scene_param_desc_t *d)
{
    float v = scene_param_float(s, d);
    return (int32_t)(v < 0.0f ? v - 0.5f : v + 0.5f);
}

static inline bool scene_param_bool(const scene_t *s, const scene_param_desc_t *d)
{
    const scene_param_t *p = scene_param_find(s, d->name);
    if (p == NULL) return d->def != 0.0f;
    return p->type == PARAM_BOOL  ? p->value.b
         : p->type == PARAM_INT   ? p->value.i != 0
         :                          p->value.f != 0.0f;
}

#ifdef __cplusplus
}
#endif
