# Borealis UDP API

Binary control protocol for low-latency tile management and realtime streaming.

- **Port:** 9000 (UDP)
- **Discovery:** `_borealis._udp` mDNS (TXT: `ver=1`, `proto=udp`, `cbor=1`)
- **Encoding:** [CBOR](https://cbor.io) (RFC 7049) — tinycbor on device

---

## Framing

Every packet is a self-contained CBOR map. There is no length prefix or session state.

### Request

```
{
  "id":     <uint>    -- caller-chosen request ID, echoed in response
  "method": <text>    -- method name
  "params": <map>     -- method parameters (may be empty map {})
}
```

### Success response

```
{
  "id":      <uint>
  "success": true
  "result":  <any>    -- method-specific value, or null
  "error":   null
}
```

### Error response

```
{
  "id":      <uint>
  "success": false
  "result":  null
  "error":   <text>   -- see below
}
```

| `error` value | When sent |
|---------------|-----------|
| `"method_failed"` | Unknown method name, scene not found, or hardware write failure |
| `"unknown_method"` | Malformed params — wrong field type or missing required field |

Packets over 512 bytes may be silently dropped. All integer fields are unsigned unless noted.

---

## Methods

### get_diagnostics

Returns device status.

**Params** — none (send empty map `{}`)

**Result**

```
{
  "firmware_version": <text>
  "hardware_version": <text>
  "uptime_sec":       <uint>
  "free_heap":        <uint>   -- bytes
  "wifi_rssi":        <int>    -- dBm, 0 if not connected
}
```

---

### get_tiles

Returns the current colour state of all discovered tiles.

**Params** — none

**Result**

```
{
  "tiles": [
    {
      "short_id":   <uint>   -- 1-based tile address
      "r":          <uint>   -- 0–255
      "g":          <uint>   -- 0–255
      "b":          <uint>   -- 0–255
      "brightness": <uint>   -- 0–255
    },
    ...
  ]
}
```

---

### set_tile

Sets the colour and brightness of a single tile. Bypasses the scene engine — the scene will overwrite this on the next frame unless streaming mode is active.

**Params**

| Field | Type | Required | Notes |
|-------|------|----------|-------|
| `short_id` | uint | yes | Tile address from `get_tiles` |
| `r` | uint | no | Red 0–255, default 0 |
| `g` | uint | no | Green 0–255, default 0 |
| `b` | uint | no | Blue 0–255, default 0 |
| `brightness` | uint | no | 0–255, default 255 |

**Result** — `null`

---

### set_tiles

Sets all tiles to the same colour (single broadcast command — more efficient than repeated `set_tile`). Same scene engine bypass caveat as `set_tile`.

**Params**

| Field | Type | Required | Notes |
|-------|------|----------|-------|
| `r` | uint | no | Red 0–255, default 0 |
| `g` | uint | no | Green 0–255, default 0 |
| `b` | uint | no | Blue 0–255, default 0 |
| `brightness` | uint | no | 0–255, default 255 |

**Result** — `null`

---

### set_power

Turns the lights on or off. The scene engine keeps running — brightness drops to zero when off and is restored when turned on. No scene state is lost.

**Params**

| Field | Type | Required |
|-------|------|----------|
| `on` | bool | yes |

**Result** — `null`

---

### set_brightness

Sets the global brightness scale. Applied as a multiplier on top of whatever the active scene or direct tile commands produce. Works over any running scene without interrupting it.

**Params**

| Field | Type | Required | Notes |
|-------|------|----------|-------|
| `brightness` | uint | yes | 0–255 |

**Result** — `null`

---

### activate_scene

Activates a scene by ID. The scene engine takes over tile rendering on the next frame.

**Params**

| Field | Type | Required |
|-------|------|----------|
| `scene_id` | uint | yes |

**Result** — `null`

**Error** — `"method_failed"` if the scene ID is not found.

---

### streaming_frame

Notifies the scene engine that a realtime streaming frame has been sent. The engine pauses its own tile writes for 5 seconds from the last call, yielding the tile bus entirely to the caller.

Call this once per frame alongside `set_tile` / `set_tiles` to maintain the pause. The engine resumes automatically after 5 seconds with no `streaming_frame`.

**Params** — none

**Result** — `null`

---

### streaming_end

Immediately ends streaming mode and resumes the scene engine. With no scene running, the tiles go back to the direct colour (the same happens when streaming times out).

**Params** — none

**Result** — `null`

---

## Realtime Streaming Pattern

For frame-by-frame external rendering:

```
for each frame:
    send streaming_frame   -- pause scene engine
    send set_tile(id=1, r, g, b)
    send set_tile(id=2, r, g, b)
    ...

when done:
    send streaming_end     -- resume scene engine
```

`streaming_end` is optional — the engine resumes automatically after 5 seconds — but recommended for an immediate handoff.

Priority order: UDP streaming > scene engine.

---

## Example Packets (CBOR diagnostic notation)

```
-- Activate scene 4
{"id": 1, "method": "activate_scene",  "params": {"scene_id": 4}}

-- Turn lights off (scene keeps running)
{"id": 2, "method": "set_power",       "params": {"on": false}}

-- Set global brightness to 50%
{"id": 3, "method": "set_brightness",  "params": {"brightness": 128}}

-- Set tile 3 to red at full brightness
{"id": 4, "method": "set_tile",        "params": {"short_id": 3, "r": 255, "g": 0, "b": 0, "brightness": 255}}

-- Success response
{"id": 4, "success": true, "result": null, "error": null}

-- Error response
{"id": 4, "success": false, "result": null, "error": "method_failed"}
```
