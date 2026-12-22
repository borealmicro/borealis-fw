# Borealis HTTP API

REST API for scene management, light control, and device diagnostics. Opening the controller's address in a browser (`GET /`) shows a page with power, brightness, colour and scenes, which uses this API.

- **Port:** 80
- **Base path:** `/api/v1`
- **Discovery:** `_borealis._tcp` mDNS (TXT: `ver=1`, `path=/api/v1`, `id=<device id>`, `model=<model>`); the service instance name is the device name (see [Device](#device))
- **Content-Type:** `application/json`
- **CORS:** `Access-Control-Allow-Origin: *`

---

## Device

### GET /api/v1/device

The light's name and versions.

**Response**

```json
{
  "id": "a0b1c2d3e4f5",
  "name": "Living room",
  "default_name": false,
  "model": "aurora",
  "model_name": "Borealis for Nanoleaf Aurora",
  "firmware_version": "1.0.0",
  "hardware_version": "A1",
  "api_version": 1,
  "wled_compat": false
}
```

`model` identifies the controller variant (which tiles it drives); it's also the mDNS TXT record `model`, and picks the controller's firmware from a release's `manifest.json`. `model_name` is its name for people. `hardware_version` is the board, named as in [borealis-hw](https://github.com/borealmicro/borealis-hw): the panel family letter and revision number (`A1` = first Aurora board, `S1` = first Shapes board). borealis-S1 reports `model` `shapes`; its firmware drives up to 32 panels for now. `api_version` goes up when this API changes in a way existing clients can't handle.

`id` is the device's stable identity — its Wi-Fi MAC as 12 lower-case hex digits — also advertised as the mDNS TXT record `id`. Unlike the IP address or name it never changes, so clients should recognise a light by it.

The name is stored on the device so every client shows the same one. It is also the mDNS service instance name and the Matter Basic Information `NodeLabel`. Until it is set, it is `"Borealis "` plus the last four hex digits of the Wi-Fi MAC, and `default_name` is `true`.

`wled_compat` is whether [WLED compatibility](ddp.md#wled-compatibility-ilightshow) is on. Older firmware, which doesn't support it, leaves the field out.

---

### PUT /api/v1/device

Renames the light, or turns WLED compatibility on or off. Send either field or both. Persisted to NVS; mDNS re-advertises under the new name and `NodeLabel` follows. A Matter controller writing `NodeLabel` renames the light the same way.

**Request**

```json
{ "name": "Living room" }
```

| Field | Type | Description |
|-------|------|-------------|
| `name` | string | At most 32 bytes (UTF-8), no control characters; surrounding spaces are trimmed. An empty string restores the default name |
| `wled_compat` | bool | Turns [WLED compatibility](ddp.md#wled-compatibility-ilightshow) on or off. Off by default |

**Response** — same as `GET /api/v1/device`.

**Errors**

| Status | Body | Reason |
|--------|------|--------|
| 400 | `{"error": "'name' must be a string", "code": 400}` | Not a string, or neither field sent |
| 400 | `{"error": "'wled_compat' must be a boolean", "code": 400}` | Not a boolean |
| 400 | `{"error": "'name' must be at most 32 bytes, without control characters", "code": 400}` | Too long or invalid characters |

---

### POST /api/v1/firmware

Installs new firmware. The body is the signed image (`build/borealis-<model>.bin`, published as `borealis-fw-<model>-<version>.bin` on GitHub releases, see below), sent as `application/octet-stream` with a `Content-Length`. It's written to the OTA slot that isn't running as it arrives; at the end the light checks the image's hash and that it's signed with the same key as the running firmware, makes it the boot slot, replies, and restarts a second later.

After the restart the new firmware confirms itself once this API is up. If it restarts before then (a crash, a hang caught by the watchdog), the bootloader goes back to the previous firmware, so `firmware_version` in `GET /api/v1/device` tells whether the update took.

Other requests wait while an upload is in progress (about 15 s on a good connection).

**Response**

```json
{ "success": true, "version": "1.2.0" }
```

**Errors**

| Status | Example message | Reason |
|--------|-----------------|--------|
| 400 | `Not a firmware image` | Doesn't start with an ESP-IDF app image header |
| 400 | `Firmware is for a different device ('…')` | Built for another model (project name `borealis-<model>`), or `Firmware is for a different chip` |
| 400 | `Firmware is damaged or not signed by Borealis` | Hash or signature check failed |
| 409 | `An update is already in progress` | |
| 409 | `An update has been installed; the controller is restarting` | Sent in the second before the restart |
| 413 | `Image must be 288-1966080 bytes` | Empty, or larger than an OTA slot (1,966,080 bytes on borealis-A1, 3,670,016 on borealis-S1) |

**Releases.** Firmware is published as GitHub releases tagged `v<version>`, with notes written as in [release-notes.md](release-notes.md): the Borealis app shows them as the changelog. All models share a version and a release; each release has one image per model and a `manifest.json` that clients pick from by `model`:

```json
{
  "version": "1.3.0",
  "models": {
    "aurora": {
      "file": "borealis-fw-aurora-1.3.0.bin",
      "size": 1904640,
      "sha256": "8670a6be…",
      "min_hardware_version": "A1"
    }
  }
}
```

`min_hardware_version` is optional; boards of the same family are compared by revision number (`A2` is newer than `A1`).

---

## Lights

These endpoints control power, brightness, and direct colour. Power and brightness apply on top of whatever scene is running. Setting a colour stops the active scene and writes the colour directly to all tiles.

### GET /api/v1/lights

Returns full light state including the current direct colour.

**Response**

```json
{
  "name": "Living room",
  "on": true,
  "brightness": 200,
  "r": 255, "g": 240, "b": 200,
  "active_scene_id": 2,
  "display_color": "#8000FF",
  "active_scene": {
    "scene_id": 2,
    "name": "Aurora",
    "engine_type": "gradient_wave",
    "palette": ["#00FF80", "#0040FF", "#8000FF"]
  },
  "auto_brightness_enabled": false,
  "auto_brightness_curve": [
    { "lux": 1.0, "brightness": 26 },
    { "lux": 50.0, "brightness": 140 },
    { "lux": 1000.0, "brightness": 255 }
  ],
  "lux": 87.5,
  "realtime": { "active": false },
  "mic_active": false,
  "mic_low_memory": false
}
```

`r`, `g`, `b` reflect the last colour set via `POST /api/v1/lights/color` or via Matter. When a scene is active the tiles show the scene's output, but `r/g/b` still holds the last direct colour.

`name` is the device name (see [`GET /api/v1/device`](#get-apiv1device)), included so that clients polling this endpoint pick up renames.

`display_color` is the one colour that best represents the tiles: the running scene's most vivid palette colour, or the direct colour when no scene runs. It is also what Matter's ColorControl reports while a scene runs; `r/g/b` stay the direct colour that setting a colour replaces.

`active_scene_id` is the running scene, or `0` when the tiles show the direct colour. While a scene runs, `active_scene` carries its name, engine and palette; it is omitted otherwise. There is no endpoint to stop a scene: setting a colour (here or via Matter) replaces it.

`lux` is the current ambient light reading and is omitted entirely if the device has no lux sensor (or it failed to initialize).

`realtime.active` is `true` while a [DDP](ddp.md) stream is showing instead of the scene or colour; `realtime.source` is then `"ddp"`. The other fields still describe the scene or colour, which comes back when the stream ends.

`mic_active` is `true` while the microphone is capturing. It only runs while an audio-reactive scene is active, the lights are on and no stream is showing.

`mic_low_memory` is `true` when an audio-reactive scene should be running the mic but the controller doesn't have enough free memory to run it and still leave the network what it needs. The scene shows its quiet state until there is room again; the controller retries every 5 s.

---

### POST /api/v1/lights/power

Turns the lights on or off. The scene engine keeps running — brightness drops to zero when off.

**Request**

```json
{ "on": true }
```

| Field | Type | Notes |
|-------|------|-------|
| `on` | bool | `true` = on, `false` = tiles go dark; scene keeps running |

**Response** — full light state after the update.

**Errors**

| Status | Body | Reason |
|--------|------|--------|
| 400 | `{"error": "'on' must be a boolean", "code": 400}` | Wrong type or missing |

---

### POST /api/v1/lights/brightness

Sets the global brightness scale.

**Request**

```json
{ "brightness": 200 }
```

| Field | Type | Notes |
|-------|------|-------|
| `brightness` | int | Global scale 0–255 applied on top of scene output |

**Response** — full light state after the update.

**Errors**

| Status | Body | Reason |
|--------|------|--------|
| 400 | `{"error": "'brightness' must be an integer 0-255", "code": 400}` | Out of range or missing |

---

### POST /api/v1/lights/color

Sets a direct RGB colour on all tiles. Deactivates any running scene; `active_scene_id` becomes `0`.

**Request**

```json
{ "r": 255, "g": 128, "b": 0 }
```

| Field | Type | Notes |
|-------|------|-------|
| `r` | int | Red 0–255 |
| `g` | int | Green 0–255 |
| `b` | int | Blue 0–255 |

**Response** — full light state after the update.

**Errors**

| Status | Body | Reason |
|--------|------|--------|
| 400 | `{"error": "'r', 'g', 'b' must be integers 0-255", "code": 400}` | Out of range or missing |

---

### POST /api/v1/lights/auto_brightness

Enables/disables auto-brightness. Persisted to NVS.

While enabled, brightness is driven by the ambient light sensor via the current curve (see below) instead of manual control; any manual brightness change (`POST /api/v1/lights/brightness` or Matter) automatically disables it again, the same way turning a physical dimmer takes a fixture out of "auto" mode.

The brightness follows the light about a second after it changes. Changes shorter than that, such as someone walking past, are ignored.

**Request**

```json
{ "enabled": true }
```

| Field | Type | Notes |
|-------|------|-------|
| `enabled` | bool | required |

**Response** — full light state after the update.

**Errors**

| Status | Body | Reason |
|--------|------|--------|
| 400 | `{"error": "'enabled' must be a boolean", "code": 400}` | Wrong type or missing |

---

### POST /api/v1/lights/auto_brightness/curve

Replaces the lux-to-brightness curve used while auto-brightness is enabled. Persisted to NVS.

Points are interpolated in ascending `lux` order — linearly in **log10(lux)**, not raw lux, to match the app's log-scaled curve editor chart; brightness holds flat below the first point and above the last. **Two consecutive points at the same `lux`** create a hard step (brightness jumps instantly at that light level) — e.g. lights off above 5 lux, on below it:

```json
{ "points": [
  { "lux": 0,    "brightness": 60 },
  { "lux": 5,    "brightness": 60 },
  { "lux": 5,    "brightness": 0 },
  { "lux": 1000, "brightness": 0 }
] }
```

**Request**

```json
{ "points": [
  { "lux": 1.0, "brightness": 26 },
  { "lux": 50.0, "brightness": 140 },
  { "lux": 1000.0, "brightness": 255 }
] }
```

| Field | Type | Notes |
|-------|------|-------|
| `points` | array of `{lux, brightness}` | 2–16 entries. `lux` is a non-negative float; ascending order (equal values allowed for a step). `brightness` is an int 0–255. |

**Response** — full light state after the update.

**Errors**

| Status | Body | Reason |
|--------|------|--------|
| 400 | `{"error": "'points' must be an array", "code": 400}` | Missing or wrong type |
| 400 | `{"error": "'points' must have 2-16 entries", "code": 400}` | Out of range |
| 400 | `{"error": "each point needs numeric 'lux' and 'brightness' (0-255)", "code": 400}` | Malformed point |
| 400 | `{"error": "'points' must have ascending lux values", "code": 400}` | Points not sorted by lux |

---

## Scenes

### GET /api/v1/scenes

Returns all registered scenes and the currently active scene ID.

`active_scene_id` is `0` when no scene is active (direct colour mode or idle).

**Response**

```json
{
  "count": 8,
  "active_scene_id": 2,
  "scenes": [
    {
      "scene_id": 2,
      "name": "Rainbow Wave",
      "engine_type": "gradient_wave",
      "builtin": true,
      "active": true,
      "palette": ["#FF0000", "#FF8000", "#FFFF00", "#00FF00", "#0080FF", "#8000FF"],
      "parameters": {
        "speed": 0.08,
        "scale": 1.0,
        "direction_deg": 0.0
      }
    },
    {
      "scene_id": 4,
      "name": "Fireplace",
      "engine_type": "fireplace",
      "builtin": true,
      "palette": ["#000000", "#B40A00", "#FF5000", "#FFC800", "#FFFFC8"],
      "parameters": { "speed": 1.0 }
    }
  ]
}
```

---

### GET /api/v1/scenes/{id}

Returns the full definition of a single scene.

**Response** — same shape as a single entry in the `scenes` array above, plus `pixels` for a [painting](#paintings). The `active` field is only present (and always `true`) when this scene is the currently active one; it is omitted for inactive scenes.

**Errors**

| Status | Body | Reason |
|--------|------|--------|
| 400 | `{"error": "Missing scene ID in URI", "code": 400}` | Malformed URI |
| 404 | `{"error": "Scene not found", "code": 404}` | Unknown ID |

---

### POST /api/v1/scenes/activate

Activates a scene. Stops the current scene, resets runtime state, and begins rendering on the next frame.

**Request**

```json
{ "scene_id": 2 }
```

**Response**

```json
{ "success": true, "active_scene_id": 2 }
```

**Errors**

| Status | Body | Reason |
|--------|------|--------|
| 400 | `{"error": "Missing or invalid 'scene_id'", "code": 400}` | Bad request body |
| 404 | `{"error": "Scene not found", "code": 404}` | Unknown ID |

---

### POST /api/v1/scenes

Creates a new user scene. The assigned `scene_id` (≥ 1000) is returned in the response and persisted to NVS so it survives reboot.

**Request**

```json
{
  "name": "Ocean",
  "engine_type": "gradient_wave",
  "palette": ["#001F5B", "#0055AA", "#00AAFF"],
  "parameters": {
    "speed": 0.2,
    "scale": 0.8,
    "direction_deg": 90.0
  }
}
```

| Field | Type | Required | Notes |
|-------|------|----------|-------|
| `name` | string | yes | 1–31 chars |
| `engine_type` | string | yes | One of the engines from [`GET /api/v1/engines`](#get-apiv1engines) |
| `palette` | array of `"#RRGGBB"` strings | no | Size must be within the engine's `palette.min`–`palette.max`. Defaults to the engine's `palette.default` |
| `pixels` | string | for paintings | The colour of each panel, see [Paintings](#paintings). Only for engines with `per_panel` |
| `parameters` | object | no | Name → value, validated against the engine's `parameters`: known names only, `bool` values as `true`/`false`, `int` values whole, numbers within `min`–`max`. Values equal to the default are not stored, and at most 8 may differ from their defaults |

**Response** — `201 Created`, full scene object with assigned `scene_id`. `parameters` lists only the values that differ from the engine's defaults.

**Errors** — `{"error": "<message>", "code": <status>}`, for example:

| Status | Example message | Reason |
|--------|-----------------|--------|
| 400 | `Missing 'name'` | Required field absent |
| 400 | `Unknown engine_type (see GET /api/v1/engines)` | Not a supported engine |
| 400 | `'palette' must have 2-8 colours for engine 'gradient_wave'` | Palette size outside the engine's range, or a malformed colour |
| 400 | `Unknown parameter 'bogus' for engine 'audio_pulse'` | Parameter the engine doesn't have |
| 400 | `Parameter 'level_weight' must be between 0 and 1` | Out of range, wrong type, or a fraction for an `int` |
| 400 | `Engine 'painted' needs 'pixels'` | A painting without its colours |
| 409 | `'pixels' has 9 panels, but the layout has 10; read it again` | Panels were added or removed since the client read the layout |
| 507 | `Scene registry full` | 10 user scene limit reached |
| 507 | `Not enough storage to save the scene` | Flash storage is full; the scene was not created |
| 500 | `Saving the scene failed` | Writing to flash failed; the scene was not created |

---

#### Paintings

A scene with the `painted` engine gives each panel a colour of its own:

```json
{
  "name": "Stripes",
  "engine_type": "painted",
  "palette": ["#FF0000", "#0000FF"],
  "pixels": "FF00000000FFFF0000"
}
```

`pixels` is `RRGGBB` for each panel, without separators, in the order of [`GET /api/v1/layout`](#get-apiv1layout), which is also the order of a [DDP](ddp.md) stream. So a client can stream a painting while it's being made, then save the same colours. `000000` is off.

The controller remembers colours by the panels' positions. When the layout changes, a panel gets the colour of the nearest painted one, and `pixels` reads back matched to the panels there are now. Positions are relative to the panel the controller is on, so moving the controller to another panel moves the painting. A panel without a known position stays off.

`palette` isn't drawn: it stands for the painting wherever only a palette is shown, such as scene lists. Left out, it's the first 8 different colours in `pixels`.

`pixels` is returned by `POST`, `PUT` and `GET /api/v1/scenes/{id}`, but not in the scene list. A `PUT` without `pixels` keeps the painting.

---

### PUT /api/v1/scenes/{id}

Edits a user scene. The body takes any subset of the fields of [`POST /api/v1/scenes`](#post-apiv1scenes), with the same validation; fields left out keep their current values. `parameters`, when present, replaces the whole parameter set, so send every value you want to keep (sending all of them, defaults included, is fine). Changing `engine_type` without sending `parameters` resets them to the new engine's defaults.

If the scene is active, the change takes effect immediately.

**Request**

```json
{
  "palette": ["#200040", "#FF3080"],
  "parameters": { "min_bright": 30, "release": 0.5, "tempo_sync": true }
}
```

**Response** — `200 OK`, the full updated scene object.

**Errors** — as for `POST /api/v1/scenes` (a scene that can't be saved keeps its previous definition), plus:

| Status | Message | Reason |
|--------|---------|--------|
| 403 | `Built-in scenes are read-only; create a copy to customise` | ID ≤ 99. To customise a built-in, `POST` a new scene with its `engine_type`, `palette` and `parameters` |
| 404 | `Scene not found` | No scene with that ID |

---

### DELETE /api/v1/scenes/{id}

Deletes a user scene and removes it from NVS. If the deleted scene is currently active, the engine is deactivated.

Built-in scenes (IDs 1–99) cannot be deleted.

**Response**

```json
{ "success": true }
```

**Errors**

| Status | Body | Reason |
|--------|------|--------|
| 403 | `{"error": "Cannot delete built-in scene", "code": 403}` | ID ≤ 99 |
| 404 | `{"error": "Scene not found", "code": 404}` | Unknown ID |

---

## Audio

### GET /api/v1/audio

Live output of the audio analysis that drives audio-reactive scenes. Values update every 16 ms while the mic runs; with the mic off, levels read zero.

**Response**

```json
{
  "mic_active": true,
  "mic_low_memory": false,
  "ready": true,
  "silent": false,
  "level": 0.62,
  "level_db": -54.3,
  "bands": [0.1, 0.35, 0.8, 0.62, 0.55, 0.71, 0.4, 0.2],
  "band_edges_hz": [60, 111, 204, 376, 693, 1277, 2354, 4340, 8000],
  "beat_count": 412,
  "last_beat_age_ms": 180,
  "last_beat_strength": 3.4,
  "tempo_bpm": 125.6,
  "tempo_confidence": 0.44,
  "beat_phase": 0.62,
  "tempo_beat_count": 230,
  "last_tempo_beat_age_ms": 295,
  "analysis_us": 900
}
```

| Field | Description |
|-------|-------------|
| `mic_active` | Mic is capturing (an audio-reactive scene is active and the lights are on) |
| `mic_low_memory` | An audio scene wants the mic, but there isn't enough free memory to run it without starving the network; retried every 5 s |
| `ready` | Past the ~1 s settling time after the mic starts; values are zero before that |
| `silent` | Room is below the silence threshold; audio effects idle |
| `level` | Overall loudness, auto-gain normalized to 0–1 against recent quiet and loud levels |
| `level_db` | Overall level in dBFS, 60 Hz–8 kHz (0 dB = full-scale sine; a quiet room is about -82) |
| `bands` | Per-band loudness 0–1, auto-gain normalized per band, low to high |
| `band_edges_hz` | Band boundaries: band *i* spans `band_edges_hz[i]` to `band_edges_hz[i+1]` |
| `beat_count` | Beats detected since boot (never resets) |
| `last_beat_age_ms` | Time since the latest beat; omitted until the first beat |
| `last_beat_strength` | Onset strength of that beat relative to the adaptive threshold (>1; hard hits are 10+) |
| `tempo_bpm` | Tracked tempo; 0 until locked on to a steady beat (typically 3–7 s after music starts) |
| `tempo_confidence` | How periodic the onsets are, 0–1. Locks at 0.3, unlocks below 0.15 |
| `beat_phase` | Position within the current beat: 0 at a tracked beat, rising to 1 just before the next; 0 while unlocked |
| `tempo_beat_count` | Tracked (on-tempo) beats since boot (never resets). Unlike `beat_count`, skips off-beat onsets and keeps counting through a quiet beat |
| `last_tempo_beat_age_ms` | Time since the latest tracked beat; omitted until the first one |
| `analysis_us` | Average analysis time per 16 ms of audio, in µs |

---

## Diagnostics

### GET /api/v1/diagnostics

**Response**

```json
{
  "id": "a0b1c2d3e4f5",
  "name": "Living room",
  "model": "aurora",
  "model_name": "Borealis for Nanoleaf Aurora",
  "firmware_version": "1.0.0",
  "hardware_version": "A1",
  "api_version": 1,
  "hostname": "A0B1C2D3E4F5.local",
  "ip": "192.168.0.125",
  "uptime_sec": 3612,
  "free_heap": 142320,
  "min_free_heap": 98544,
  "largest_free_block": 65536,
  "wifi_rssi": -58,
  "tile_count": 3,
  "active_scene_id": 4,
  "scene_fps": 29.7,
  "tiles": [
    { "short_id": 1, "shape": "triangle", "n_edges": 3, "side_m": 0.25, "x": 0,     "y": 0,    "rotation": 0,   "positioned": true },
    { "short_id": 2, "shape": "triangle", "n_edges": 3, "side_m": 0.25, "x": 0.144, "y": 0.25, "rotation": 180, "positioned": true },
    { "short_id": 3, "shape": "triangle", "n_edges": 3, "side_m": 0.25, "x": 0,     "y": 0.5,  "rotation": 0,   "positioned": true }
  ]
}
```

`free_heap` is the free heap in bytes, `min_free_heap` the lowest it has been since boot, and `largest_free_block` the largest single allocation that would succeed now. On borealis-S1 all three include its 2 MB of external RAM. Audio scenes need about 24 KB, about 14 KB of it in one block, and 20 KB left over for the network.

| Tile field | Description |
|------------|-------------|
| `short_id` | The panel's number, 1–500. Don't store it: it changes when panels are discovered again. On borealis-S1 it's the panel's place in the layout, from 1. On borealis-A1 it's a bus address that doesn't start at 1: each discovery uses a different range (1–32, 33–64 … 193–224) so that panels still holding an old address can't clash with new ones |
| `shape` | `triangle`, `mini_triangle`, `hexagon`, `elements_hexagon`, `square`, `small_square` or `unknown`. Tell shapes apart by this: a Triangle and a Mini Triangle both have 3 edges. Firmware before 1.4.0 leaves it out |
| `x`, `y` | World-space centroid in metres |
| `n_edges` | Number of edges (3 = triangle, 4 = square, etc.; 0 = unknown) |
| `side_m` | Physical side length in metres |
| `rotation` | Tile rotation in degrees. For triangles, `0°` = apex up (▲), `180°` = apex down (▽) |
| `positioned` | `false` if the tile could not be placed in the layout graph (disconnected topology) |

borealis-A1 drives up to 32 panels and borealis-S1 up to 500, for which the response is about 60 KB. Read it when `tile_count` or the layout may have changed, not to follow the lights: use [`GET /api/v1/lights`](#get-apiv1lights) for that.

borealis-S1 adds `panel_bus`, on how its connection to the panels is doing:

```json
"panel_bus": {
  "power_supplies": 1, "frame_rate": 29.8, "poll_us": 850, "polls_failed": 0, "discoveries": 1, "discovery_ms": 45
}
```

| Field | Description |
|-------|-------------|
| `power_supplies` | Power supplies connected to the panels |
| `frame_rate` | Colour updates sent to the panels per second. About 1 while the colours don't change |
| `poll_us` | How long the panels took to answer the last poll |
| `polls_failed` | Polls without a complete answer, since boot |
| `discoveries`, `discovery_ms` | Times the layout was read since boot, and how long the last one took |

---

## Layout

### GET /api/v1/layout

The panels in the order a [DDP](ddp.md) stream addresses them, one pixel each.

**Response**

```json
{
  "pixels": [
    { "index": 0, "short_id": 1, "shape": "triangle", "n_edges": 3, "side_m": 0.25, "x": 0,     "y": 0,    "rotation": 0 },
    { "index": 1, "short_id": 3, "shape": "triangle", "n_edges": 3, "side_m": 0.25, "x": 0,     "y": 0.5,  "rotation": 0 },
    { "index": 2, "short_id": 2, "shape": "triangle", "n_edges": 3, "side_m": 0.25, "x": 0.144, "y": 0.25, "rotation": 180 }
  ]
}
```

The fields are as in [`GET /api/v1/diagnostics`](#get-apiv1diagnostics). `x`, `y` and `rotation` are omitted for a panel without a known position.

---

## Engines

An engine is an effect a scene runs. Clients should build their scene editors from [`GET /api/v1/engines`](#get-apiv1engines) rather than hardcoding this list: new engines and parameters then need no client update.

### GET /api/v1/engines

Every engine, with how it uses the palette and every parameter it takes.

**Response**

```json
{
  "engines": [
    {
      "engine_type": "audio_pulse",
      "name": "Music pulse",
      "description": "All tiles follow the music's loudness and flash on the beat. Uses the microphone.",
      "uses_audio": true,
      "palette": {
        "min": 1,
        "max": 8,
        "hint": "First colour when quiet, last when loud",
        "default": ["#200040", "#FF2080", "#FFAA3C"]
      },
      "parameters": [
        {
          "name": "min_bright",
          "label": "Minimum brightness",
          "description": "Brightness when quiet or silent",
          "type": "int",
          "default": 15, "min": 0, "max": 255, "step": 1, "unit": "", "percent": true
        },
        {
          "name": "tempo_sync",
          "label": "Sync to tempo",
          "description": "Once a steady tempo is found, react to the beat itself rather than every onset",
          "type": "bool",
          "default": true
        }
      ]
    }
  ]
}
```

| Field | Description |
|-------|-------------|
| `engine_type` | Stable ID, stored in scenes |
| `name`, `description` | For display |
| `uses_audio` | The microphone runs while a scene with this engine is active |
| `per_panel` | Present (`true`) if scenes with this engine are [paintings](#paintings), which need `pixels`. Make them in a painter rather than a scene editor |
| `palette.min`, `palette.max` | Allowed palette sizes |
| `palette.hint` | How the engine uses the palette, for display |
| `palette.default` | Palette used when a scene is created without one |
| `parameters[].type` | `int`, `float` or `bool` |
| `parameters[].default` | Value used when the scene doesn't set one |
| `parameters[].min`, `max`, `step`, `unit` | Numbers only: allowed range, a suggested UI step, and a display unit (`"s"`, `"Hz"`, `"°"`, `"/s"`, or `""`) |
| `parameters[].percent` | Present (`true`) on brightness parameters. The value is still stored and sent as `min`–`max` (0–255); clients show it as a percentage of `max` |

Current engines: `gradient_wave`, `fireplace`, `sparkle`, `pulse`, `painted`, `audio_pulse`, `audio_ripple`, `audio_spectrum`. Parameters, defaults and ranges are declared once per engine in `main/scene_engine/effects/effect_<engine>.c` and served from there.

Per-scene brightness parameters set the effect's own output level; the global brightness from `POST /api/v1/lights/brightness` is multiplied on top.

---

## Scene IDs

| Range | Owner |
|-------|-------|
| 0 | No scene active (direct colour mode) |
| 1–99 | Built-in (read-only) |
| 1000+ | User-created (persistent, deletable) |

### Built-in scenes

| ID | Name | Engine |
|----|------|--------|
| 2 | Rainbow Wave | `gradient_wave` |
| 3 | Aurora | `gradient_wave` |
| 4 | Fireplace | `fireplace` |
| 5 | Sparkle | `sparkle` |
| 6 | Pulse | `pulse` |
| 7 | Music Pulse | `audio_pulse` |
| 8 | Beat Ripple | `audio_ripple` |
| 9 | Spectrum | `audio_spectrum` |

---

## Matter integration

The device bridges Matter and the scene engine so both can be used fluidly:

| Matter action | Scene engine effect |
|---------------|---------------------|
| On/Off | `power` flag — scene keeps running at zero brightness when off |
| Brightness slider | Global scale — works over any running scene |
| Color / Color temperature | Calls `POST /api/v1/lights/color` equivalent internally; deactivates any running scene and writes the colour directly to tiles |
| Basic Information `NodeLabel` | Mirrors the device name ([`PUT /api/v1/device`](#put-apiv1device)); writing it renames the light. Apple Home keeps its own names and doesn't write it |

Activating any scene via `POST /api/v1/scenes/activate` displaces direct colour. The Matter brightness slider and on/off continue to work over any active scene. Changing colour in Apple Home deactivates the scene and restores direct colour control.
