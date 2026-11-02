#pragma once

// Audio feature extraction for audio-reactive scenes.
//
// Pure C with no ESP-IDF dependencies, so the exact same code runs on the
// device and on a host machine for offline tuning against recorded .wav
// files.
//
// Feed it one hop of raw I2S words at a time; each call analyses the latest
// FFT_SIZE samples (current hop + previous hop, 50% overlap) and returns one
// audio_features_t.
//
// Stage-by-stage description, with the reasoning behind each tunable:
// docs/audio-analysis.md.

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AUDIO_ANALYSIS_SAMPLE_RATE    16000
#define AUDIO_ANALYSIS_FFT_SIZE       512
#define AUDIO_ANALYSIS_HOP            256     // 16 ms at 16 kHz
#define AUDIO_ANALYSIS_BANDS          8       // log-spaced, 60 Hz – 8 kHz
#define AUDIO_ANALYSIS_ONSET_HISTORY  64      // ~1 s of onset values for the adaptive threshold
#define AUDIO_ANALYSIS_ONSET_LAG      2       // compare against the spectrum 2 hops (32 ms) back
#define AUDIO_ANALYSIS_DB_FLOOR       (-120.0f) // lowest reported dBFS (also used during warm-up)
#define AUDIO_ANALYSIS_AGC_WINDOW     125     // auto-gain history per signal (x 32 ms = 4 s)
#define AUDIO_ANALYSIS_TEMPO_HIST     256     // novelty history for beat phase (~4.1 s)
#define AUDIO_ANALYSIS_TEMPO_LAGS     104     // autocorrelation lags kept (2x the longest beat period)

typedef struct {
    // False during the warm-up after init (mic settling); everything else
    // is then zero / DB_FLOOR / silent.
    bool  ready;

    // Raw measurements in dBFS (0 dB = full-scale sine). Mostly for tuning.
    float level_db;
    float band_db[AUDIO_ANALYSIS_BANDS];

    // Auto-gain-normalized to [0, 1] against each signal's own recent
    // floor/peak — tracks relative loudness regardless of volume/distance.
    float level;
    float bands[AUDIO_ANALYSIS_BANDS];

    // Onset (beat) detection.
    float onset;            // spectral flux: per-band dB rise over ONSET_LAG hops, summed
    float onset_threshold;  // adaptive threshold onset had to cross
    float beat_strength;    // peak onset / threshold on a beat hop, else 0
    bool  beat;             // true on the hop after an onset peak (16 ms late)

    // Tempo tracking: a steady beat grid fitted to the onsets. Unlike `beat`,
    // tracked beats skip off-beat onsets and keep time through a quiet beat.
    float tempo_bpm;        // 0 until locked on to a steady tempo
    float tempo_confidence; // how periodic the onsets are, 0-1
    float beat_phase;       // 0 at a tracked beat, rising to 1 just before the next
    bool  tempo_beat;       // a tracked beat falls on this hop (only while locked)

    // No sustained sound (brief clicks like typing don't count). Effects
    // should idle rather than react — normalized values are then just
    // amplified noise or stray clicks.
    bool  silent;
} audio_features_t;

typedef struct {
    float    floor_db;                               // noise floor (for onset detection)
    uint16_t hist[AUDIO_ANALYSIS_AGC_WINDOW];         // ring buffer, 1/64 dB above DB_FLOOR
    uint16_t sorted[AUDIO_ANALYSIS_AGC_WINDOW];       // same values, sorted
    uint8_t  count;
    uint8_t  idx;
} audio_agc_t;

// Lookup tables, built by audio_analysis_init().
typedef struct {
    int32_t     window[AUDIO_ANALYSIS_FFT_SIZE];        // Hann, Q31
    int32_t     cos[AUDIO_ANALYSIS_FFT_SIZE / 2];       // Q31 twiddles
    int32_t     sin[AUDIO_ANALYSIS_FFT_SIZE / 2];
    uint16_t    band_lo[AUDIO_ANALYSIS_BANDS];          // first FFT bin of each band
    uint16_t    band_hi[AUDIO_ANALYSIS_BANDS];          // one past the last bin
} audio_analysis_tables_t;

// Full analyser state including its tables (~14 KB). Exposed so callers
// control where it lives — the audio engine allocates it only while the mic
// runs. Treat the fields as private.
typedef struct {
    audio_analysis_tables_t t;
    int32_t     prev_hop[AUDIO_ANALYSIS_HOP];
    int32_t     fft_re[AUDIO_ANALYSIS_FFT_SIZE / 2];
    int32_t     fft_im[AUDIO_ANALYSIS_FFT_SIZE / 2];

    uint64_t    level_pow;
    uint64_t    band_pow[AUDIO_ANALYSIS_BANDS];
    audio_agc_t level_agc;
    audio_agc_t band_agc[AUDIO_ANALYSIS_BANDS];

    float       onset_db_hist[AUDIO_ANALYSIS_ONSET_LAG][AUDIO_ANALYSIS_BANDS];
    uint16_t    onset_hist[AUDIO_ANALYSIS_ONSET_HISTORY];   // ring buffer, 1/16 dB units
    uint16_t    onset_sorted[AUDIO_ANALYSIS_ONSET_HISTORY]; // same values, sorted
    uint16_t    onset_count;
    uint16_t    onset_idx;
    uint16_t    hops_since_beat;
    uint64_t    presence;          // 1 bit per hop: above the silence threshold
    bool        active;            // sustained sound (not silent)
    float       prev_onset;
    float       prev2_onset;
    float       prev_threshold;
    float       last_beat_strength;

    // Tempo tracking
    float       tempo_prior[AUDIO_ANALYSIS_TEMPO_LAGS];      // weight per lag (0 outside range)
    uint16_t    nov_hist[AUDIO_ANALYSIS_TEMPO_HIST];         // novelty ring buffer, 1/16 dB units
    uint16_t    nov_idx;
    uint32_t    acf[AUDIO_ANALYSIS_TEMPO_LAGS];              // leaky autocorrelation of novelty
    float       period;            // beat period in hops (0 = none yet)
    float       phase;             // beats since the last tracked beat, 0-1
    float       confidence;        // smoothed
    float       cand_period;       // competing period while deciding whether to switch
    uint8_t     cand_votes;
    uint8_t     jump_votes;        // consecutive large phase errors
    bool        locked;
    uint16_t    silent_hops;
    uint16_t    hops_since_tempo_beat;
    uint32_t    hops;
} audio_analysis_t;

/**
 * @brief Reset the analyser and build its tables (a few ms on the C3).
 * Call before the first hop and whenever capture restarts.
 */
void audio_analysis_init(audio_analysis_t *a);

/**
 * @brief Analyse one hop of audio.
 *
 * @param a        Analyser state.
 * @param samples  AUDIO_ANALYSIS_HOP raw 32-bit I2S words at
 *                 AUDIO_ANALYSIS_SAMPLE_RATE (MSB-justified, as read from
 *                 the SPH0645 — see audio_engine_hw.h).
 * @param out      Features for this hop. For the first 1 s after init
 *                 (mic power-up settling) this reports all-zero + silent.
 */
void audio_analysis_process(audio_analysis_t *a, const int32_t *samples, audio_features_t *out);

/** @brief Nominal band edges in Hz (AUDIO_ANALYSIS_BANDS + 1 values). */
void audio_analysis_band_edges_hz(float edges[AUDIO_ANALYSIS_BANDS + 1]);

#ifdef AUDIO_ANALYSIS_PROFILE
// Profiling builds only: cumulative clock ticks spent in each stage of
// audio_analysis_process(). The build defining AUDIO_ANALYSIS_PROFILE must
// provide audio_analysis_profile_clock() (e.g. the CPU cycle counter).
typedef struct {
    uint32_t prep;       // DC removal, window, packing
    uint32_t fft;
    uint32_t power;      // spectrum unpacking + band sums
    uint32_t levels;     // smoothing, dB, AGC, silence
    uint32_t onset;
    uint32_t threshold;  // median/MAD + beat decision
    uint32_t tempo;
    uint32_t hops;
} audio_analysis_profile_t;

extern audio_analysis_profile_t audio_analysis_profile;
uint32_t audio_analysis_profile_clock(void);
#endif

#ifdef __cplusplus
}
#endif
