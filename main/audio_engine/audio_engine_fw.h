#pragma once

#include "audio_analysis.h"
#include "esp_err.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AUDIO_ENGINE_BANDS  AUDIO_ANALYSIS_BANDS

/**
 * Latest audio analysis results (updated every 16 ms while the mic runs).
 * See main/audio_analysis/audio_analysis.h for how each value is derived.
 */
typedef struct {
    bool     active;          // mic capturing and past its ~1 s settling time
    bool     silent;          // room below the silence threshold — effects should idle
    uint32_t timestamp_ms;    // esp_timer time of the latest analysis
    float    level;           // overall loudness, auto-gain normalized to [0, 1]
    float    level_db;        // overall level in dBFS
    float    bands[AUDIO_ENGINE_BANDS];  // per-band loudness [0, 1], 60 Hz (0) to 8 kHz (7)
    uint32_t beat_count;      // monotonic, never reset — diff against a stored value
    uint32_t last_beat_ms;    // esp_timer time of the latest beat
    float    last_beat_strength;  // onset / threshold for that beat (>1; ~10+ is a hard hit)

    // Tempo tracking: a steady beat grid fitted to the onsets. Tracked beats
    // skip off-beat onsets and keep time through a quiet beat.
    float    tempo_bpm;           // 0 until locked on to a steady tempo
    float    tempo_confidence;    // 0-1
    float    beat_phase;          // 0 at a tracked beat, rising to 1 just before the next
    uint32_t tempo_beat_count;    // monotonic, like beat_count
    uint32_t last_tempo_beat_ms;
    uint16_t analysis_us;     // average analysis time per 16 ms hop (diagnostics)
} audio_snapshot_t;

/**
 * @brief Initialise the audio engine. Allocates nothing: the audio task and
 * its memory only exist while the mic is enabled. Call once at boot.
 */
esp_err_t audio_engine_init(void);

/**
 * @brief Enable or disable the microphone.
 *
 * Enabling starts the audio task (~24 KB of heap in total while running);
 * disabling makes it release the mic and its memory and exit. Only that
 * task touches the I2S channel. Safe to call from any task. If there isn't
 * enough heap to run the mic and still leave the network its reserve, the
 * mic stays off, audio_engine_is_low_memory() reports it and the task keeps
 * retrying.
 *
 * Intended to be driven by scene_engine activate/deactivate based on
 * whether the active scene's engine_type consumes audio, so the mic is
 * only capturing while an audio-reactive scene is actually running.
 */
void audio_engine_set_enabled(bool enabled);

/** @brief Return whether the mic is currently initialized and reading successfully. */
bool audio_engine_is_present(void);

/**
 * @brief Return whether the mic is enabled but not running because the heap
 * is too low to start it (or got too low while it ran) without starving the
 * network. The audio task retries every few seconds until there is room.
 */
bool audio_engine_is_low_memory(void);

/**
 * @brief Allow the mic to start: Wi-Fi is up and the BLE stack released.
 * Until then (or for at most a minute after boot) an audio scene restored at
 * boot waits, so the mic doesn't take the heap Wi-Fi needs to connect.
 */
void audio_engine_set_boot_ready(void);

/** @brief Copy out the latest analysis results. Safe from any task. */
void audio_engine_get_snapshot(audio_snapshot_t *out);

#ifdef __cplusplus
}
#endif
