#include "audio_analysis.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

// The ESP32-C3 has no FPU, so everything that runs per sample or per FFT bin
// (DC removal, windowing, FFT, bin power, band sums, power smoothing, dB
// conversion) is integer-only; soft-float log10f alone cost thousands of
// cycles per call. Float only appears in the AGC and onset arithmetic on the
// ~10 aggregate dB values per hop.

#define N       AUDIO_ANALYSIS_FFT_SIZE
#define M       (N / 2)             // complex FFT size (real-input trick, see below)
#define HOP     AUDIO_ANALYSIS_HOP
#define BANDS   AUDIO_ANALYSIS_BANDS
#define HOP_S   ((float)HOP / AUDIO_ANALYSIS_SAMPLE_RATE)
#define BIN_HZ  ((float)AUDIO_ANALYSIS_SAMPLE_RATE / N)

// -------------------------------------------------------------------------
// Tunables
// -------------------------------------------------------------------------

#define BAND_LO_HZ              60.0f
#define BAND_HI_HZ              8000.0f

// EMA on band/level power before converting to dB (per hop), alpha =
// 2^-SHIFT. Low-frequency bands only span 2-3 FFT bins, so single-hop power
// is very noisy.
#define POWER_SMOOTH_SHIFT      1

// AGC: each signal (overall level and each band) is normalized against its
// own recent range, in dB: the AGC_LO_PCT..AGC_HI_PCT percentiles of the
// last ~4 s map to 0..1, never less than AGC_MIN_SPAN_DB apart.
//
// Percentiles rather than following the min/max: a single bang is a few
// samples out of 125 and barely moves the 95th percentile (the previous
// peak follower jumped to it and compressed the music after it for
// seconds), and the span follows how much the music actually varies (the
// previous fixed 20 dB minimum span kept steady, compressed music at
// 0.1-0.4). On the tuning recordings every clip now has a median
// of 0.44-0.59 and p90 of 0.92-0.98. 2 s let a bang back in; a 10 dB
// minimum span squeezed steady music again.
#define AGC_DECIMATE            2        // one history entry per 2 hops (32 ms)...
#define AGC_LO_PCT              10
#define AGC_HI_PCT              95
#define AGC_MIN_SPAN_DB         6.0f
#define AGC_Q                   64.0f    // history stored in 1/64 dB above DB_FLOOR

// Noise floor per band for onset detection (see ONSET below): drops quickly
// toward quieter input, creeps up slowly under sustained sound.
#define NOISE_FLOOR_FALL_ALPHA  0.2f
#define NOISE_FLOOR_RISE_DB_S   0.5f
#define NOISE_FLOOR_MARGIN_DB   3.0f

// Onset detection: spectral flux — the rise in each band's power vs.
// ONSET_LAG hops ago, in dB (scale-invariant, so it behaves the same at any
// volume), summed over all bands. All bands rather than just bass because
// small speakers reproduce almost nothing below ~200 Hz. Each band is
// clamped to its AGC floor first, so bands sitting in noise contribute
// nothing. A beat fires when the flux crosses an adaptive threshold
// (median + K*MAD of the last ~1 s), with an absolute minimum. Median/MAD
// rather than mean/std because a single loud hit (a clap is 10x a typical
// music onset) would otherwise inflate the threshold for a full second.
#define ONSET_K                 3.0f
// Noise alone (room, or a dense music bed with no attacks) produces flux
// peaks up to ~10-14 dB at p99; real attacks measured 23-50 (music) and
// 45-185 (claps).
#define ONSET_MIN_DB            12.0f
#define BEAT_REFRACTORY_S       0.2f     // caps at 300 BPM...
#define BEAT_OVERRIDE_RATIO     2.0f     // ...unless the new peak is this much stronger
#define ONSET_MIN_HISTORY_S     0.25f    // history needed before the threshold is trusted

// Silence ("deadband"): effects react only to *sustained* sound in the
// midrange (PRESENCE_LO_BAND..PRESENCE_HI_BAND, 376 Hz – 4.3 kHz) above an
// absolute threshold. The room turns active once at least PRESENCE_ON_HOPS
// of the last 64 hops (~1 s) were above PRESENCE_DB, and silent again once
// that falls to PRESENCE_OFF_HOPS. Uses the unsmoothed level so a click only
// counts for the hops it actually lasts.
//
// Why the midrange: typing on a desk near the controller reaches the mic
// mostly as 60–200 Hz thumps that fill most of every second at a level
// similar to quiet music, so no full-band threshold or duration rule
// separates them. Measured in the midrange, typing stayed at the room's
// noise floor (median -86 dBFS, p90 -80) while music at normal volume sat
// at -50 to -62 (tuning recordings, 2026-09-29). Spectral
// flatness was tried first and did not separate them: room hum and desk
// thumps make every spectrum look "tonal". The mic's self-noise and room
// are ~constant, so an absolute threshold is fine.
#define PRESENCE_LO_BAND        3        // 376 Hz
#define PRESENCE_HI_BAND        6        // ..4340 Hz (inclusive)
#define PRESENCE_DB             (-72.0f)
#define PRESENCE_ON_HOPS        48       // 75%: up to ~0.75 s to react when music starts
#define PRESENCE_OFF_HOPS       16       // 25%

// Tempo tracking: fits a steady beat grid to the onsets, so effects can
// fire on the real beat rather than on every onset (off-beat hi-hats and
// syncopation make raw onsets roughly double-time), and keep time through a
// quiet beat.
//
//   novelty  each hop's onset above the median of the last ~1 s, less
//            TEMPO_NOVELTY_FLOOR_DB (0 in silence)
//   tempo    peak of a leaky autocorrelation of the novelty over the last
//            ~4 s (TEMPO_ACF_SHIFT), between TEMPO_MIN_BPM and TEMPO_MAX_BPM.
//            Each lag also scores half of the lag twice as long (a real beat
//            period repeats at 2x, a half-beat off-beat pattern less so), and
//            is weighted by a log-normal prior around TEMPO_PRIOR_BPM, which
//            settles the octave (half/double-time) ambiguity.
//   phase    a comb over the last TEMPO_COMB_BEATS beats of novelty finds
//            where the beats fall; a phase-locked counter is nudged toward it
//            (TEMPO_PHASE_GAIN) and fires a tracked beat each time it wraps.
//   lock     tracked beats only fire while the smoothed confidence (how far
//            the peak stands above the average autocorrelation) is above
//            TEMPO_LOCK_ON, until it falls below TEMPO_LOCK_OFF. A different
//            tempo must win TEMPO_SWITCH_VOTES estimates in a row to replace
//            the current one, unless the current one still scores at least
//            TEMPO_KEEP_RATIO of the best.
#define TEMPO_NOVELTY_FLOOR_DB  2.0f     // rises this small are noise (a bed alone peaks ~2 dB)
// 75-190 BPM: a slow song is then tracked at double time, which still looks
// right on lights, while half-time on dance music looks sluggish. With 60 as
// the minimum, a live track at 133 BPM with a strong two-beat (kick/snare)
// pattern flipped to 66.
#define TEMPO_MIN_BPM           75.0f
#define TEMPO_MAX_BPM           190.0f
#define TEMPO_NOVELTY_MAX       2047     // 128 dB; keeps the uint32 autocorrelation from overflowing
#define TEMPO_PRIOR_BPM         120.0f
#define TEMPO_PRIOR_OCTAVES     1.0f     // prior's standard deviation, in octaves
#define TEMPO_ACF_SHIFT         8        // autocorrelation leak 2^-8 per hop (~4 s)
#define TEMPO_EVERY_HOPS        8        // re-estimate tempo and phase every 128 ms
#define TEMPO_CONF_ALPHA        0.3f
#define TEMPO_LOCK_ON           0.30f
#define TEMPO_LOCK_OFF          0.15f
#define TEMPO_SAME_TOL          0.05f    // within 5%: refine the current tempo
#define TEMPO_KEEP_RATIO        0.8f
#define TEMPO_SWITCH_VOTES      4        // ~0.5 s
#define TEMPO_PERIOD_ALPHA      0.25f
#define TEMPO_PHASE_GAIN        0.1f
#define TEMPO_PHASE_HOLD        0.25f    // comb bonus for the current phase (hysteresis)
#define TEMPO_PHASE_OUTLIER     0.2f     // errors beyond this (beats) are ignored...
#define TEMPO_PHASE_JUMP_VOTES  8        // ...unless they persist this many estimates (~1 s)
#define TEMPO_RESET_SILENT_S    3.0f     // forget the tempo after this much silence

// The SPH0645 outputs a large transient and DC settling for a few hundred ms
// after power-up (band levels are still falling at 0.5 s). Ignore it so it
// doesn't seed the AGC and onset history.
#define WARMUP_S                1.0f

// -------------------------------------------------------------------------
// Derived constants
// -------------------------------------------------------------------------

// 0 dBFS reference: power of a full-scale 18-bit sine (A = 2^17) through the
// Hann window, summed over its main lobe (bin values A*N/4 and 2 x A*N/8):
// (A*N/4)^2 * 1.5 = 1.5 * 2^48. The pipeline scales the spectrum by
// 2^11 (input) / M (per-stage halving) = 8 in amplitude, 2^6 in power, so the
// reference is 1.5 * 2^54. As log2 in Q16: (54 + log2(1.5)) * 65536.
#define LOG2_REF_Q16            3577280
#define INPUT_SHIFT             12       // 18-bit samples -> 30 bits before windowing
#define DB_PER_LOG2             3.01029996f          // 10*log10(2)
#define LOG2_TABLE_BITS         5

#define REFRACTORY_HOPS         ((uint16_t)(BEAT_REFRACTORY_S / HOP_S + 0.5f))
#define WARMUP_HOPS             ((uint32_t)(WARMUP_S / HOP_S + 0.5f))
#define ONSET_MIN_HISTORY_HOPS  ((uint16_t)(ONSET_MIN_HISTORY_S / HOP_S + 0.5f))
#define HOPS_PER_MIN            (60.0f / HOP_S)
#define TEMPO_LAG_MIN           ((int)(HOPS_PER_MIN / TEMPO_MAX_BPM + 0.999f))
#define TEMPO_LAG_MAX           ((int)(HOPS_PER_MIN / TEMPO_MIN_BPM))
#define TEMPO_RESET_HOPS        ((uint16_t)(TEMPO_RESET_SILENT_S / HOP_S + 0.5f))
#define TEMPO_HIST_MASK         (AUDIO_ANALYSIS_TEMPO_HIST - 1)

// Each lag's autocorrelation settles at up to 2^TEMPO_ACF_SHIFT x the largest
// product; 2^8 x 2047^2 < 2^32.
_Static_assert((1ull << TEMPO_ACF_SHIFT) * TEMPO_NOVELTY_MAX * TEMPO_NOVELTY_MAX < (1ull << 32),
               "tempo autocorrelation can overflow");

_Static_assert((AUDIO_ANALYSIS_TEMPO_HIST & TEMPO_HIST_MASK) == 0, "TEMPO_HIST must be a power of 2");

// -------------------------------------------------------------------------
// Optional per-stage cycle profiling (see audio_analysis.h)
// -------------------------------------------------------------------------

#ifdef AUDIO_ANALYSIS_PROFILE
audio_analysis_profile_t audio_analysis_profile;
#define PROF_START()      uint32_t prof_t_ = audio_analysis_profile_clock()
#define PROF_MARK(stage)  do { uint32_t n_ = audio_analysis_profile_clock(); \
                               audio_analysis_profile.stage += n_ - prof_t_; prof_t_ = n_; } while (0)
#else
#define PROF_START()      do { } while (0)
#define PROF_MARK(stage)  do { } while (0)
#endif

// -------------------------------------------------------------------------
// Tables. The large ones live in audio_analysis_t (built by init) rather
// than in static RAM, so a caller that frees the analyser gets all of it back.
// -------------------------------------------------------------------------

// log2(1 + i/32) in Q16
static const uint32_t k_log2_frac[(1 << LOG2_TABLE_BITS) + 1] = {
    0, 2909, 5732, 8473, 11136, 13727, 16248, 18704,
    21098, 23433, 25711, 27936, 30109, 32234, 34312, 36346,
    38336, 40286, 42196, 44068, 45904, 47705, 49472, 51207,
    52911, 54584, 56229, 57845, 59434, 60997, 62534, 64047,
    65536,
};

static float band_edge_hz(int i)
{
    return BAND_LO_HZ * powf(BAND_HI_HZ / BAND_LO_HZ, (float)i / BANDS);
}

static uint16_t hz_to_bin_ceil(float hz)
{
    return (uint16_t)ceilf(hz / BIN_HZ);
}

// Float trig (double is far slower in software on the C3) scaled to Q31 in
// double: float can't represent 2^31 - 1, and float trig is accurate to
// ~1e-7, far beyond what the FFT needs.
static int32_t to_q31(float v)
{
    return (int32_t)lrint((double)v * 2147483647.0);
}

static void build_tables(audio_analysis_tables_t *t)
{
    const float pi = 3.14159265358979f;
    for (int i = 0; i < N; i++) {
        t->window[i] = to_q31(0.5f * (1.0f - cosf(2.0f * pi * i / N)));
    }
    for (int i = 0; i < N / 2; i++) {
        t->cos[i] = to_q31(cosf(2.0f * pi * i / N));
        t->sin[i] = to_q31(sinf(2.0f * pi * i / N));
    }
    // A bin belongs to a band if its centre frequency lies in [lo, hi).
    for (int b = 0; b < BANDS; b++) {
        t->band_lo[b] = hz_to_bin_ceil(band_edge_hz(b));
        t->band_hi[b] = hz_to_bin_ceil(band_edge_hz(b + 1));
    }
    t->band_hi[BANDS - 1] = N / 2;   // Nyquist bin excluded
}

// High 32 bits of a signed 32x32 product: a single mulh on RV32IM. With a
// Q31 factor this computes a * f / 2.
static inline int32_t mulh(int32_t a, int32_t b)
{
    return (int32_t)(((int64_t)a * b) >> 32);
}

// -------------------------------------------------------------------------
// FFT: in-place M-point radix-2 DIT on int32 with Q31 twiddles, halving at
// every stage (output = FFT / M). Halving keeps every value within the
// input's magnitude, and mulh gives the halved twiddle product for free —
// no 64-bit arithmetic in the butterfly. The input is scaled up to ~30 bits
// first, so precision is still far below the mic's noise floor.
//
// The N real samples are packed as M = N/2 complex values (even samples in
// re, odd in im) and the N-point spectrum is recovered afterwards in
// band_power() — half the work of an N-point complex FFT on real data.
// -------------------------------------------------------------------------

static void fft_int32(const audio_analysis_tables_t *t, int32_t *re, int32_t *im)
{
    for (int i = 1, j = 0; i < M; i++) {
        int bit = M >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) {
            int32_t t = re[i]; re[i] = re[j]; re[j] = t;
            t = im[i]; im[i] = im[j]; im[j] = t;
        }
    }

    for (int len = 2; len <= M; len <<= 1) {
        int half = len >> 1;
        int step = N / len;              // twiddle tables are for N points
        for (int i = 0; i < M; i += len) {
            for (int k = 0; k < half; k++) {
                int32_t c = t->cos[k * step];
                int32_t s = t->sin[k * step];    // twiddle e^(-j*2*pi*k/len) = c - j*s
                int32_t *ar = &re[i + k], *ai = &im[i + k];
                int32_t *br = &re[i + k + half], *bi = &im[i + k + half];
                int32_t tr = mulh(*br, c) + mulh(*bi, s);   // (b * twiddle) / 2
                int32_t ti = mulh(*bi, c) - mulh(*br, s);
                int32_t hr = *ar >> 1, hi = *ai >> 1;
                *ar = hr + tr;
                *ai = hi + ti;
                *br = hr - tr;
                *bi = hi - ti;
            }
        }
    }
}

// -------------------------------------------------------------------------
// Helpers
// -------------------------------------------------------------------------

// Sum of |X[k]|^2 over bins [lo, hi) of the N-point spectrum, recovered
// from the M-point FFT Z of the packed signal:
//   X[k] = (Z[k] + conj(Z[M-k])) / 2 + W^k * (-j) * (Z[k] - conj(Z[M-k])) / 2,
//   W = e^(-j*2*pi/N).
// Valid for 1 <= k < M. The halves are taken before adding so nothing
// exceeds int32; the sum is bounded by Parseval (< 2^60 at full scale).
static uint64_t band_power(const audio_analysis_tables_t *t, const int32_t *re, const int32_t *im,
                           int lo, int hi)
{
    uint64_t p = 0;
    for (int k = lo; k < hi; k++) {
        int32_t ar = re[k], ai = im[k];
        int32_t br = re[M - k], bi = im[M - k];
        int32_t er = (ar >> 1) + (br >> 1);      // (Z[k] + conj(Z[M-k])) / 2
        int32_t ei = (ai >> 1) - (bi >> 1);
        int32_t dr = ai + bi, di = br - ar;      // -j * (Z[k] - conj(Z[M-k]))
        int32_t c = t->cos[k], s = t->sin[k];    // W^k = c - j*s
        int64_t xr = er + mulh(dr, c) + mulh(di, s);
        int64_t xi = ei + mulh(di, c) - mulh(dr, s);
        p += (uint64_t)(xr * xr + xi * xi);
    }
    return p;
}

// 10*log10(p / REF) without soft-float log10f: log2 from the leading-bit
// position plus a linearly interpolated table for the fraction (error
// < 0.001 dB), then one float multiply.
static float power_db(uint64_t p)
{
    if (p == 0) return AUDIO_ANALYSIS_DB_FLOOR;
    int e = 63 - __builtin_clzll(p);
    uint32_t frac = (uint32_t)((p << (63 - e)) >> 32) & 0x7FFFFFFF;  // 31 fraction bits
    const int shift = 31 - LOG2_TABLE_BITS;
    uint32_t idx = frac >> shift;
    uint32_t rem = frac & ((1u << shift) - 1);
    int32_t lo = (int32_t)k_log2_frac[idx], hi = (int32_t)k_log2_frac[idx + 1];
    int32_t log2_q16 = (e << 16) + lo + (int32_t)(((int64_t)(hi - lo) * rem) >> shift);
    float db = (float)(log2_q16 - LOG2_REF_Q16) * (DB_PER_LOG2 / 65536.0f);
    return db < AUDIO_ANALYSIS_DB_FLOOR ? AUDIO_ANALYSIS_DB_FLOOR : db;
}

static uint64_t smooth_power(uint64_t s, uint64_t p)
{
    return s - (s >> POWER_SMOOTH_SHIFT) + (p >> POWER_SMOOTH_SHIFT);
}

// Onset history is stored in 1/16 dB steps so the threshold's median/MAD
// sorts are integer compares (float compares are software-emulated on the C3).
#define ONSET_Q  16.0f

// The onset history is also kept sorted (updated in O(n) per hop), so the
// median is a lookup and the MAD is one outward walk from the median: values
// on each side are already ordered by their distance from it.
static uint16_t sorted_mad(const uint16_t *v, int n, uint16_t med)
{
    int lo = n / 2 - 1, hi = n / 2;      // v[n/2] is the median (distance 0)
    uint16_t d = 0;
    for (int taken = 0; taken <= n / 2; taken++) {
        uint16_t dl = lo >= 0 ? (uint16_t)(med - v[lo]) : UINT16_MAX;
        uint16_t dh = hi < n  ? (uint16_t)(v[hi] - med) : UINT16_MAX;
        if (dl <= dh) { d = dl; lo--; } else { d = dh; hi++; }
    }
    return d;
}

static void sorted_replace(uint16_t *v, int n, bool remove, uint16_t old, uint16_t val)
{
    if (remove) {
        int i = 0;
        while (v[i] != old) i++;
        memmove(&v[i], &v[i + 1], (size_t)(n - 1 - i) * sizeof(v[0]));
        n--;
    }
    int j = n;
    while (j > 0 && v[j - 1] > val) { v[j] = v[j - 1]; j--; }
    v[j] = val;
}

static float clamp01(float x)
{
    return x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x);
}

static float agc_update(audio_agc_t *g, float x_db, bool first, bool record)
{
    // Noise floor (used by onset detection, not for normalization).
    if (first) g->floor_db = x_db;
    if (x_db < g->floor_db) {
        g->floor_db += (x_db - g->floor_db) * NOISE_FLOOR_FALL_ALPHA;
    } else {
        g->floor_db = fminf(g->floor_db + NOISE_FLOOR_RISE_DB_S * HOP_S, x_db);
    }

    // Percentile window (kept sorted, like the onset history).
    if (record || g->count == 0) {
        float q = (x_db - AUDIO_ANALYSIS_DB_FLOOR) * AGC_Q + 0.5f;
        uint16_t v = (uint16_t)(q < 0.0f ? 0.0f : (q > UINT16_MAX ? UINT16_MAX : q));
        bool full = g->count == AUDIO_ANALYSIS_AGC_WINDOW;
        sorted_replace(g->sorted, g->count, full, g->hist[g->idx], v);
        g->hist[g->idx] = v;
        g->idx = (uint8_t)((g->idx + 1) % AUDIO_ANALYSIS_AGC_WINDOW);
        if (!full) g->count++;
    }
    int n = g->count;
    float lo = g->sorted[(n - 1) * AGC_LO_PCT / 100] / AGC_Q + AUDIO_ANALYSIS_DB_FLOOR;
    float hi = g->sorted[(n - 1) * AGC_HI_PCT / 100] / AGC_Q + AUDIO_ANALYSIS_DB_FLOOR;
    return clamp01((x_db - lo) / fmaxf(hi - lo, AGC_MIN_SPAN_DB));
}

// -------------------------------------------------------------------------
// Public API
// -------------------------------------------------------------------------

// -------------------------------------------------------------------------
// Tempo tracking
// -------------------------------------------------------------------------

static void tempo_init(audio_analysis_t *a)
{
    // Prior over [LAG_MIN - 1, LAG_MAX + 1] so the peak's neighbours can be
    // interpolated; zero elsewhere.
    for (int lag = TEMPO_LAG_MIN - 1; lag <= TEMPO_LAG_MAX + 1; lag++) {
        float oct = log2f(HOPS_PER_MIN / (float)lag / TEMPO_PRIOR_BPM) / TEMPO_PRIOR_OCTAVES;
        a->tempo_prior[lag] = expf(-0.5f * oct * oct);
    }
}

static void tempo_reset(audio_analysis_t *a)
{
    memset(a->acf, 0, sizeof(a->acf));
    a->period     = 0.0f;
    a->phase      = 0.0f;
    a->confidence = 0.0f;
    a->cand_votes = 0;
    a->jump_votes = 0;
    a->locked     = false;
}

static float tempo_score(const audio_analysis_t *a, int lag)
{
    if (lag < 1 || 2 * lag >= AUDIO_ANALYSIS_TEMPO_LAGS) return 0.0f;
    return ((float)a->acf[lag] + 0.5f * (float)a->acf[2 * lag]) * a->tempo_prior[lag];
}

static uint16_t nov_at(const audio_analysis_t *a, int hops_ago)
{
    return a->nov_hist[(a->nov_idx - hops_ago) & TEMPO_HIST_MASK];
}

// Re-estimate tempo, confidence and phase. Returns true if the phase
// correction wrapped past a beat.
static bool tempo_estimate(audio_analysis_t *a)
{
    float best = 0.0f, sum = 0.0f;
    int   best_lag = 0;
    for (int lag = TEMPO_LAG_MIN; lag <= TEMPO_LAG_MAX; lag++) {
        float sc = tempo_score(a, lag);
        if (sc > best) { best = sc; best_lag = lag; }
        sum += (float)a->acf[lag];
    }
    if (best_lag == 0) return false;

    // Confidence: the peak's height above the average lag, relative to the
    // zero-lag energy (1 for a perfectly regular pulse, ~0 for noise).
    float mean = sum / (float)(TEMPO_LAG_MAX - TEMPO_LAG_MIN + 1);
    float conf = clamp01(((float)a->acf[best_lag] - mean) / ((float)a->acf[0] - mean + 1.0f));
    a->confidence += (conf - a->confidence) * TEMPO_CONF_ALPHA;

    // Fractional lag by parabolic interpolation (1 hop is ~4 BPM at 120).
    float s0 = tempo_score(a, best_lag - 1), s2 = tempo_score(a, best_lag + 1);
    float den = s0 - 2.0f * best + s2;
    float frac = den < 0.0f ? 0.5f * (s0 - s2) / den : 0.0f;
    float lag = (float)best_lag + fmaxf(-0.5f, fminf(0.5f, frac));

    bool resync = false;
    if (a->period <= 0.0f) {
        a->period = lag;
        resync = true;
    } else if (fabsf(lag / a->period - 1.0f) < TEMPO_SAME_TOL) {
        a->period += (lag - a->period) * TEMPO_PERIOD_ALPHA;
        a->cand_votes = 0;
    } else {
        int cur = (int)(a->period + 0.5f);
        float keep = fmaxf(tempo_score(a, cur), fmaxf(tempo_score(a, cur - 1), tempo_score(a, cur + 1)));
        if (keep >= TEMPO_KEEP_RATIO * best) {
            a->cand_votes = 0;
        } else {
            if (a->cand_votes > 0 && fabsf(lag / a->cand_period - 1.0f) < TEMPO_SAME_TOL) {
                a->cand_votes++;
            } else {
                a->cand_period = lag;
                a->cand_votes  = 1;
            }
            if (a->cand_votes >= TEMPO_SWITCH_VOTES) {
                a->period     = lag;
                a->cand_votes = 0;
                resync        = true;
            }
        }
    }

    // Phase: which offset p (hops since the last beat) lines up the most
    // novelty over every whole beat in the history. The offset matching the
    // current phase gets a bonus, so a competing pulse (often the off-beat)
    // must be clearly stronger to take over; a persistent one then does so
    // with a clean jump rather than dragging the phase through the gap.
    int   period_hops = (int)(a->period + 0.5f);
    int   beats = (int)((AUDIO_ANALYSIS_TEMPO_HIST - period_hops) / a->period);
    int   cur_p = (int)(a->phase * a->period + 0.5f) % period_hops;
    int   offs[AUDIO_ANALYSIS_TEMPO_HIST / TEMPO_LAG_MIN + 1];   // beat k's offset (soft-float, so once)
    for (int k = 0; k < beats; k++) offs[k] = (int)(k * a->period + 0.5f);
    float best_c = -1.0f;
    int   best_p = 0;
    for (int p = 0; p < period_hops; p++) {
        uint32_t c = 0;
        for (int k = 0; k < beats; k++) c += nov_at(a, p + offs[k]);
        int dp = abs(p - cur_p);
        if (dp > period_hops / 2) dp = period_hops - dp;
        float cf = (float)c * (dp <= 1 ? 1.0f + TEMPO_PHASE_HOLD : 1.0f);
        if (cf > best_c) { best_c = cf; best_p = p; }
    }
    float err = (float)best_p / a->period - a->phase;
    err -= floorf(err + 0.5f);                          // wrap to [-0.5, 0.5)
    if (resync || !a->locked) {
        a->phase += err;
        a->jump_votes = 0;
    } else if (fabsf(err) <= TEMPO_PHASE_OUTLIER) {
        a->phase += TEMPO_PHASE_GAIN * err;
        a->jump_votes = 0;
    } else if (++a->jump_votes >= TEMPO_PHASE_JUMP_VOTES) {
        a->phase += err;
        a->jump_votes = 0;
    }

    if (!a->locked && a->confidence >= TEMPO_LOCK_ON) a->locked = true;
    else if (a->locked && a->confidence < TEMPO_LOCK_OFF) a->locked = false;

    if (a->phase >= 1.0f) { a->phase -= 1.0f; return true; }
    if (a->phase < 0.0f)  a->phase += 1.0f;
    return false;
}

static void tempo_update(audio_analysis_t *a, uint16_t novelty, bool silent, audio_features_t *out)
{
    a->nov_idx = (uint16_t)((a->nov_idx + 1) & TEMPO_HIST_MASK);
    a->nov_hist[a->nov_idx] = novelty;
    // Lag 0 (energy, for confidence) and the lags tempo_score() reads.
    a->acf[0] = a->acf[0] - (a->acf[0] >> TEMPO_ACF_SHIFT) + (uint32_t)novelty * novelty;
    for (int lag = TEMPO_LAG_MIN - 1; lag < AUDIO_ANALYSIS_TEMPO_LAGS; lag++) {
        uint32_t prod = (uint32_t)novelty * nov_at(a, lag);
        a->acf[lag] = a->acf[lag] - (a->acf[lag] >> TEMPO_ACF_SHIFT) + prod;
    }

    a->silent_hops = silent ? (uint16_t)(a->silent_hops < UINT16_MAX ? a->silent_hops + 1 : UINT16_MAX) : 0;
    if (a->silent_hops == TEMPO_RESET_HOPS) tempo_reset(a);
    if (a->hops_since_tempo_beat < UINT16_MAX) a->hops_since_tempo_beat++;

    bool wrapped = false;
    if (a->period > 0.0f) {
        a->phase += 1.0f / a->period;
        if (a->phase >= 1.0f) { a->phase -= 1.0f; wrapped = true; }
    }
    if (!silent && a->acf[0] > 0 && a->hops % TEMPO_EVERY_HOPS == 0) wrapped |= tempo_estimate(a);

    // At most one tracked beat per half period, so a phase correction just
    // after a beat can't fire a second one.
    if (wrapped && a->locked && !silent && a->hops_since_tempo_beat >= 0.5f * a->period) {
        out->tempo_beat = true;
        a->hops_since_tempo_beat = 0;
    }
    out->tempo_bpm        = a->locked ? HOPS_PER_MIN / a->period : 0.0f;
    out->tempo_confidence = a->confidence;
    out->beat_phase       = a->locked ? a->phase : 0.0f;
}

void audio_analysis_init(audio_analysis_t *a)
{
    memset(a, 0, sizeof(*a));
    build_tables(&a->t);
    tempo_init(a);
}

void audio_analysis_band_edges_hz(float edges[AUDIO_ANALYSIS_BANDS + 1])
{
    for (int i = 0; i <= BANDS; i++) edges[i] = band_edge_hz(i);
}

void audio_analysis_process(audio_analysis_t *a, const int32_t *samples, audio_features_t *out)
{
    PROF_START();
    int32_t *re = a->fft_re;
    int32_t *im = a->fft_im;

    memset(out, 0, sizeof(*out));
    if (a->hops < WARMUP_HOPS) {
        for (int i = 0; i < HOP; i++) a->prev_hop[i] = samples[i] >> 14;
        a->hops++;
        out->level_db = AUDIO_ANALYSIS_DB_FLOOR;
        for (int b = 0; b < BANDS; b++) out->band_db[b] = AUDIO_ANALYSIS_DB_FLOOR;
        out->silent = true;
        return;
    }
    bool first = (a->hops++ == WARMUP_HOPS);
    out->ready = true;

    // Frame = previous hop + this hop, as 18-bit values. Remove DC (the
    // SPH0645 sits at roughly -12% of full scale), window, and pack even/odd
    // samples into re/im for the half-size FFT.
    int32_t sum = 0;                     // 512 x 18-bit values fit in int32
    for (int i = 0; i < HOP; i++) sum += a->prev_hop[i] + (samples[i] >> 14);
    int32_t mean = sum / N;
    for (int i = 0; i < N; i += 2) {
        int32_t x0 = (i < HOP ? a->prev_hop[i]     : samples[i - HOP] >> 14)     - mean;
        int32_t x1 = (i < HOP ? a->prev_hop[i + 1] : samples[i + 1 - HOP] >> 14) - mean;
        re[i / 2] = mulh(x0 << INPUT_SHIFT, a->t.window[i]);
        im[i / 2] = mulh(x1 << INPUT_SHIFT, a->t.window[i + 1]);
    }
    for (int i = 0; i < HOP; i++) a->prev_hop[i] = samples[i] >> 14;
    PROF_MARK(prep);

    fft_int32(&a->t, re, im);
    PROF_MARK(fft);

    uint64_t band_p[BANDS];
    uint64_t total_p = 0;
    for (int b = 0; b < BANDS; b++) {
        band_p[b] = band_power(&a->t, re, im, a->t.band_lo[b], a->t.band_hi[b]);
        total_p += band_p[b];
    }
    PROF_MARK(power);

    // Levels: smoothed power -> dB -> AGC.
    if (first) {
        a->level_pow = total_p;
        for (int b = 0; b < BANDS; b++) a->band_pow[b] = band_p[b];
    } else {
        a->level_pow = smooth_power(a->level_pow, total_p);
        for (int b = 0; b < BANDS; b++) a->band_pow[b] = smooth_power(a->band_pow[b], band_p[b]);
    }

    out->level_db = power_db(a->level_pow);
    bool record = (a->hops % AGC_DECIMATE) == 0;
    out->level    = agc_update(&a->level_agc, out->level_db, first, record);
    for (int b = 0; b < BANDS; b++) {
        out->band_db[b] = power_db(a->band_pow[b]);
        out->bands[b]   = agc_update(&a->band_agc[b], out->band_db[b], first, record);
    }

    // Silence: fraction of the last 64 hops with midrange sound above the threshold.
    uint64_t mid_p = 0;
    for (int b = PRESENCE_LO_BAND; b <= PRESENCE_HI_BAND; b++) mid_p += band_p[b];
    float mid_db = power_db(mid_p);
    a->presence = (a->presence << 1) | (mid_db > PRESENCE_DB ? 1u : 0u);
    int present = __builtin_popcountll(a->presence);
    if (!a->active && present >= PRESENCE_ON_HOPS) a->active = true;
    else if (a->active && present <= PRESENCE_OFF_HOPS) a->active = false;
    out->silent = !a->active;
    PROF_MARK(levels);

    // Onset: summed per-band rise vs. ONSET_LAG hops ago. Uses unsmoothed
    // power so transients stay sharp.
    float onset = 0.0f;
    for (int b = 0; b < BANDS; b++) {
        float db = fmaxf(power_db(band_p[b]), a->band_agc[b].floor_db + NOISE_FLOOR_MARGIN_DB);
        float (*hist)[BANDS] = a->onset_db_hist;
        if (first) {
            for (int i = 0; i < AUDIO_ANALYSIS_ONSET_LAG; i++) hist[i][b] = db;
        }
        // Rise over the max of the last ONSET_LAG hops (not just the oldest):
        // random up/down fluctuation in a noisy band rarely counts, while a
        // real attack still clears both.
        float ref = hist[0][b];
        for (int i = 1; i < AUDIO_ANALYSIS_ONSET_LAG; i++) ref = fmaxf(ref, hist[i][b]);
        float rise = db - ref;
        if (rise > 0.0f) onset += rise;
        for (int i = AUDIO_ANALYSIS_ONSET_LAG - 1; i > 0; i--) hist[i][b] = hist[i - 1][b];
        hist[0][b] = db;
    }

    PROF_MARK(onset);

    // Adaptive threshold from the history *before* this hop.
    float threshold = ONSET_MIN_DB;
    uint16_t med = 0;
    if (a->onset_count > 0) {
        int n = a->onset_count;
        med = a->onset_sorted[n / 2];
        uint16_t mad = sorted_mad(a->onset_sorted, n, med);
        threshold = fmaxf(ONSET_MIN_DB, (med + ONSET_K * mad) / ONSET_Q);
    }

    float onset_q = onset * ONSET_Q + 0.5f;
    uint16_t oq = (uint16_t)(onset_q > UINT16_MAX ? UINT16_MAX : onset_q);
    bool full = a->onset_count == AUDIO_ANALYSIS_ONSET_HISTORY;
    sorted_replace(a->onset_sorted, a->onset_count, full, a->onset_hist[a->onset_idx], oq);
    a->onset_hist[a->onset_idx] = oq;
    a->onset_idx = (uint16_t)((a->onset_idx + 1) % AUDIO_ANALYSIS_ONSET_HISTORY);
    if (a->onset_count < AUDIO_ANALYSIS_ONSET_HISTORY) a->onset_count++;

    bool warmed = a->onset_count >= ONSET_MIN_HISTORY_HOPS;
    if (a->hops_since_beat < UINT16_MAX) a->hops_since_beat++;

    out->onset           = onset;
    out->onset_threshold = threshold;

    // Peak-pick one hop late: the previous hop is a beat if it was a local
    // maximum above its threshold. Costs 16 ms of latency, but the flux
    // takes ONSET_LAG hops to rise, so the first hop over the threshold is
    // usually far below the peak — firing there reports a meaningless
    // strength and lets the refractory period swallow the real peak.
    bool peak = a->prev_onset > a->prev_threshold &&
                a->prev_onset > a->prev2_onset &&
                a->prev_onset >= onset;
    // Gate on the instantaneous level too, not just the held silent flag,
    // so noise can't fire beats during the hold time after sound stops.
    bool audible = mid_db > PRESENCE_DB;
    float strength = a->prev_onset / a->prev_threshold;
    // Within the refractory period, only a much stronger peak may fire, so a
    // weak noise bump just before a kick can't mask the kick itself.
    bool clear = a->hops_since_beat >= REFRACTORY_HOPS ||
                 strength > BEAT_OVERRIDE_RATIO * a->last_beat_strength;
    if (peak && warmed && audible && !out->silent && clear) {
        out->beat             = true;
        out->beat_strength    = strength;
        a->hops_since_beat    = 0;
        a->last_beat_strength = strength;
    }
    a->prev2_onset    = a->prev_onset;
    a->prev_onset     = onset;
    a->prev_threshold = threshold;
    PROF_MARK(threshold);

    uint16_t nov_floor = (uint16_t)(med + TEMPO_NOVELTY_FLOOR_DB * ONSET_Q);
    uint16_t novelty = (audible && !out->silent && oq > nov_floor) ? (uint16_t)(oq - nov_floor) : 0;
    if (novelty > TEMPO_NOVELTY_MAX) novelty = TEMPO_NOVELTY_MAX;
    tempo_update(a, novelty, out->silent, out);
    PROF_MARK(tempo);
#ifdef AUDIO_ANALYSIS_PROFILE
    audio_analysis_profile.hops++;
#endif
}
