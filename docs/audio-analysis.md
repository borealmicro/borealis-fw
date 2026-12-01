# Audio Analysis

How microphone audio becomes the levels and beats that drive audio-reactive scenes.

- **Code:** `main/audio_engine` (mic capture, task lifecycle, snapshot) and `main/audio_analysis` (all signal processing)
- **Mic:** SPH0645 on I2S, 16 kHz, left slot, 18 significant bits
- **Output:** `audio_snapshot_t` (`audio_engine_fw.h`), also exposed as `GET /api/v1/audio` ([HTTP API](http-api.md#audio))
- **Cost:** ~1 ms per 16 ms of audio (~6% CPU on the ESP32-C3) while music plays, ~0.9 ms in silence; ~24 KB of heap while the mic runs, none otherwise
- **Tuning:** see [Tuning and verification](#tuning-and-verification)

Constant names below are the tunables at the top of `audio_analysis.c`, where each one also has a comment explaining its value. Keep this page in sync when they change.

```
mic ─► capture ─► pre-processing ─► levels (AGC) ────────────┐
       (on only       16 ms steps,     0–1 per band + overall │
        for audio     FFT, 8 bands                            ├─► snapshot ─► scene engine ─► effect
        scenes)                   ─► silence gate ────────────┤   (every      (30 FPS,       (visual
                                     (deadband, midrange)     │    16 ms)      beat count)    shaping)
                                  ─► beat detection ──────────┤
                                     └─► tempo tracking ──────┘
                                         (steady beat grid)
```

---

## 1. Capture

| Rule | Why |
|------|-----|
| The mic runs only while an audio-reactive scene is active **and** the lights are on | Privacy, and no CPU or RAM spent otherwise. `scene_engine.c` calls `audio_engine_set_enabled()` on every scene, colour and power change. |
| The audio task and its memory are created when the mic turns on and freed when it turns off | During Matter BLE commissioning only ~11–16 KB of heap is free. An always-on 4 KB task stack was enough to make pairing fail (`PacketBuffer: pool EMPTY`). After pairing, ~84 KB is free. |
| The mic only starts when, after its ~24 KB, at least 20 KB of heap stays free (`HEAP_RESERVE_START` in `audio_engine_fw.c`), and the ~14 KB analyser fits in one block. It stops again if free heap falls below 10 KB (`HEAP_RESERVE_RUN`). Otherwise it retries every 5 s and the API reports `mic_low_memory` | Starting the mic with too little heap left starved Wi-Fi and lwIP: the REST API stopped answering while the panels kept reacting. And with too little heap for the analyser, it used to fail silently and leave audio scenes dark. |
| At boot the mic waits until Wi-Fi is up and the BLE stack has been released (`audio_engine_set_boot_ready()`, called from `app_main.cpp`), or 60 s at most (`BOOT_HOLD_MAX_MS`) | A light set up from the Borealis app (no Matter fabric) used to keep BLE loaded for good, leaving ~32 KB free. It now releases BLE once on Wi-Fi, which brings free heap to ~80 KB with the mic running. A scene restored at boot started the mic before that, and Wi-Fi connected with ~2 KB free. |
| The first 1 s after the mic starts is ignored (`WARMUP_S`) | The SPH0645 outputs a large transient and settles its DC offset for several hundred ms after power-up. |

The I2S slot mask is set to left explicitly (`audio_engine_hw.c`). On the ESP32-C3/C6, ESP-IDF's mono default captures both slots, which doubles the sample count and interleaves silence.

---

## 2. Pre-processing (every 16 ms)

| Step | Detail |
|------|--------|
| Steps and window | A new 256-sample step (16 ms) each time; each analysis covers the last 512 samples (32 ms, 50% overlap) |
| DC removal | The window's mean is subtracted (the mic sits at about −12% of full scale) |
| Window and FFT | Hann window; 512-point real FFT done as a 256-point complex FFT in integer maths (the C3 has no FPU) |
| Range | 60 Hz–8 kHz (`BAND_LO_HZ`, `BAND_HI_HZ`). Below 60 Hz is only DC drift and room rumble. |
| Bands | 8 bands, spaced evenly on a log scale: 60, 111, 204, 376, 693, 1277, 2354, 4340, 8000 Hz |

Levels are in dBFS, where 0 dB is a full-scale sine. A quiet room reads about −78 dBFS; music at normal listening volume about −46 dBFS.

---

## 3. Levels (auto-gain, 0–1)

Each band, and the overall level, is normalized against its own recent range, so effects follow *relative* loudness whatever the volume or distance.

| Stage | Constant | Behaviour |
|-------|----------|-----------|
| Smoothing | `POWER_SMOOTH_SHIFT` | Power averaged over ~2 steps. The bass bands span only 2–3 FFT bins and jump around a lot per step. |
| History | `AUDIO_ANALYSIS_AGC_WINDOW` (125), `AGC_DECIMATE` (2) | The last ~4 s of each signal's dB level, one entry per 32 ms, kept sorted |
| Range | `AGC_LO_PCT` (10), `AGC_HI_PCT` (95) | The quietest 10% of that history maps to 0, the loudest 5% to 1 |
| Minimum span | `AGC_MIN_SPAN_DB` (6 dB) | The range is never narrower than this, so near-constant sound isn't stretched to full scale |

Normalized value = (level − p10) / max(p95 − p10, 6 dB), clamped to 0–1.

**Why percentiles.** The previous version followed the minimum and maximum, with a fixed 20 dB minimum span. A single loud bang set the maximum and compressed the music after it for seconds (p90 fell from 0.91 to 0.58 on a recording). Steady, compressed music that varies less than 20 dB was stuck at 0.1–0.4. A bang is only a few entries out of 125 and barely moves the 95th percentile (p90 now 1.00 → 0.86), and the range follows how much the music actually varies: every recording now has a median of 0.44–0.60 and p90 of 0.93–1.00. A 2 s window let the bang back in; a 10 dB minimum span squeezed steady music again.

Each band also keeps a separate slow **noise floor** (`NOISE_FLOOR_*`: drops quickly, rises 0.5 dB/s), used only by beat detection to ignore bands that are still in noise.

---

## 4. Silence gate (deadband)

Decides whether there is anything to react to. While the room is silent, effects idle and no beats fire.

| Constant | Value | Meaning |
|----------|-------|---------|
| `PRESENCE_LO_BAND`..`PRESENCE_HI_BAND` | bands 3–6 (376 Hz–4.3 kHz) | Only the midrange is measured |
| `PRESENCE_DB` | −72 dBFS | Level a step must exceed to count as sound |
| `PRESENCE_ON_HOPS` | 48 of 64 | Active once ≥75% of the last second counted as sound (up to ~0.75 s to react) |
| `PRESENCE_OFF_HOPS` | 16 of 64 | Silent again once that falls to ≤25% |

The level is measured on the unsmoothed power, so a click counts only for the steps it actually lasts.

**Why the midrange.** Recordings made on 2026-09-29, with the keyboard on the same desk as the controller, showed that typing reaches the mic mostly as 60–200 Hz desk thumps that fill most of every second, at a similar overall level to quiet music. No full-band threshold or duration rule could separate them. In the midrange, typing stayed at the room's noise floor (median −86, p90 −80 dBFS), while music at normal volume measured −50 to −62. Spectral flatness was tried first and failed: room hum and desk thumps make every spectrum look "tonal".

What it rejects: typing, room hum, and brief clicks, coughs or doors. The trade-off: music must be reasonably audible at the mic; music as quiet as typing reads as silence.

---

## 5. Beat detection

| Stage | Constant | Behaviour |
|-------|----------|-----------|
| Onset signal | `AUDIO_ANALYSIS_ONSET_LAG` (2) | Each band's rise in dB over the *loudest* of its previous 2 steps, summed over all 8 bands. Each band is first held at its noise floor + `NOISE_FLOOR_MARGIN_DB` (3 dB), so bands with nothing in them contribute nothing. |
| Adaptive threshold | `ONSET_K` (3), `ONSET_MIN_DB` (12 dB) | Median + 3 × MAD of the last ~1 s of onset values, never below 12 dB |
| Peak picking | — | A beat is a local peak above the threshold, reported one step late (+16 ms) so its strength is the true peak |
| Spacing | `BEAT_REFRACTORY_S` (200 ms), `BEAT_OVERRIDE_RATIO` (2×) | At most one beat per 200 ms, unless the new one is more than twice as strong |
| Gating | `ONSET_MIN_HISTORY_S` (0.25 s) | Only while the room is active, the midrange is above `PRESENCE_DB`, and there is 0.25 s of onset history |

Design notes:

- **All bands, not just bass:** phone and laptop speakers reproduce almost nothing below ~200 Hz, so a kick-only detector finds nothing.
- **Median/MAD, not mean/std:** one loud hit (a clap scores about 10× a typical music onset) would otherwise raise the threshold for a full second and hide the beats after it.
- **Rise over the max of 2 steps:** random up-and-down fluctuation in a noisy band rarely counts, while a real attack still clears both.
- **Noise level:** measured onset peaks on noise alone reach 10–14 dB (p99); real attacks measured 23–50 dB for music and 45–185 dB for claps. `ONSET_MIN_DB` sits between the two.

Beat strength is onset / threshold at the peak: always above 1, and 10 or more for hard hits. Effects can use it to ignore weak beats.

---

## 6. Tempo tracking

Raw beats (stage 5) fire on every strong onset: off-beat hi-hats, syncopation and fills included, so rhythmic music gives roughly double-time beats. Tempo tracking fits a steady beat grid to the onsets instead. Tracked beats land on the beat, skip the off-beats, and keep coming through a quiet beat or a missing kick.

| Stage | Constant | Behaviour |
|-------|----------|-----------|
| Novelty | `TEMPO_NOVELTY_FLOOR_DB` (2 dB) | Each step's onset above the median of the last ~1 s, less 2 dB; zero while silent |
| Tempo | `TEMPO_ACF_SHIFT` (~4 s), `TEMPO_MIN_BPM`..`TEMPO_MAX_BPM` (75–190) | Peak of a running autocorrelation of the novelty. Each candidate period also scores half of twice its length, and is weighted by a log-normal preference around `TEMPO_PRIOR_BPM` (120, ±1 octave). Refined to a fraction of a step by interpolation. |
| Confidence | `TEMPO_LOCK_ON` (0.3), `TEMPO_LOCK_OFF` (0.15) | How far the peak stands above the average autocorrelation, relative to its energy (1 = perfectly regular). Tracked beats only fire while locked. |
| Tempo changes | `TEMPO_SAME_TOL` (5%), `TEMPO_KEEP_RATIO` (0.8), `TEMPO_SWITCH_VOTES` (4) | Within 5% the tempo is refined smoothly. A different tempo replaces it only after winning 4 estimates in a row (~0.5 s), and only while the current one scores below 80% of it. |
| Phase | `TEMPO_PHASE_HOLD` (+25%), `TEMPO_PHASE_GAIN` (0.1), `TEMPO_PHASE_OUTLIER` (0.2 beat), `TEMPO_PHASE_JUMP_VOTES` (8) | A comb over every whole beat in the last ~4 s finds where the beats fall, with a bonus for the current phase. Small errors are corrected 10% at a time; large ones are ignored unless they persist for ~1 s, then corrected in one jump. |
| Reset | `TEMPO_RESET_SILENT_S` (3 s) | After 3 s of silence the tempo is forgotten, so the next song starts fresh |

Everything is re-estimated every 8 steps (128 ms); between estimates a counter advances the phase and fires a tracked beat each time it wraps.

Results on the recordings: every "Levels" clip (126 BPM) locks at 125.2–125.8 within 3–7 s, the other tracks match an offline full-clip estimate (107 and 129 BPM), and typing, a quiet room and a beatless music bed never lock. Once locked, beat intervals vary by ±13–26 ms (about one step), and tracked beats land within ~20 ms of the onsets.

Design notes:

- **Range 75–190 BPM:** a slow song is tracked at double time, which still looks right on lights, while half-time on dance music looks sluggish. With 60 as the minimum, a live track at 133 BPM with a strong two-beat pattern flipped to 66.
- **Novelty floor:** the confidence is a ratio, so a near-constant signal (a music bed alone, onset p99 1.8 dB) looked 83% periodic until rises under 2 dB were ignored.
- **Phase hysteresis and jumps:** in "Levels" the kick and the off-beat bass are almost equally strong. The comb flipped between them, and small corrections toward each flip dragged the grid into the gap between them, 56–115 ms late. Holding the current phase unless the other is clearly stronger, and then jumping rather than drifting, fixed it.
- **Integer autocorrelation:** 32-bit accumulators (novelty capped at 128 dB) and only the lags the tempo search reads; soft-float work is limited to the estimate every 128 ms.

---

## 7. Hand-off to effects

- The audio task publishes an `audio_snapshot_t` every step under a short critical section.
- The scene engine copies it into `scene_runtime_ctx_t.audio` each frame (30 FPS) for engines marked `uses_audio`.
- `ctx.audio_beat` is set when the beat count changed since the previous frame, and `ctx.audio_tempo_beat` likewise for tracked beats. Beats are counted rather than flagged because analysis runs every 16 ms and frames every 33 ms, so a flag could be missed.
- Audio effects react to tracked beats while tempo tracking is locked, and to raw beats above their `beat_threshold` otherwise. The `tempo_sync` parameter (default on) turns this off.
- Visual response belongs in the effect, not the analysis. `audio_pulse`, for example:
  - smooths the level (`attack` 50 ms, `release` 0.3 s) and lets it reach only 70% of the range (`level_weight`);
  - flashes to full on each tracked beat (or, while unlocked, raw beats with strength ≥ 1.5, `beat_threshold`), fading over 0.15 s;
  - applies gamma 2.2 before mapping brightness from `min_bright` to `max_bright`;
  - picks colour along the palette from quiet to loud;
  - fades to the quiet end in silence.
- Effects should smooth the level rather than follow its peaks, and keep full brightness for beats. The level swings between 0 and 1 several times a second, and LED PWM is linear. The first version of `audio_pulse` peak-held the level and flashed on every beat; it sat at 73–79% perceived brightness even in the quietest 10% of each song.

---

## Tuning and verification

The constants were tuned against recordings made through the device's own mic (a quiet room, typing at the desk, and several music clips), using a host build of `main/audio_analysis`. Because the module is pure C with no ESP-IDF dependencies, it compiles for a desktop machine unchanged, and offline results there matched the device to within 0.01 dB, with the same beats. The capture app and regression tests aren't part of this repository. The behaviour they checked:

- silence and typing: no reaction, no beats;
- tones land in the right band;
- kicks are detected (loud, quiet, under a music bed, against hi-hats);
- the response doesn't depend on volume;
- sustained sound without beats, and bass-only sound, stay quiet;
- auto-gain recovers after a loud section, a loud bang doesn't mute the music, and quiet music reaches full range;
- tempo: 90/120/150 BPM without octave errors, staying on kicks with off-beat hats, keeping time through missing kicks, following a tempo change, and not locking on a beatless bed.

When changing the constants, re-check those cases with recordings of your own before flashing.

---

## Known limitations

| Limitation | Effect |
|------------|--------|
| Tempo takes 3–7 s to lock | Effects use raw beats until then, and again for a few seconds after a song changes |
| The beat grid can sit on the off-beat | When the off-beat pulse is as strong as the kick (seen on one recording), tracked beats can fall between kicks. Bass-weighted phase was looked at but the evidence with a phone speaker was mixed |
| Tempos outside 75–190 BPM | Tracked at double or half speed |
| Silence gate threshold is absolute | Tuned for this mic and enclosure; a much noisier room, or very quiet music, needs `PRESENCE_DB` retuned |
