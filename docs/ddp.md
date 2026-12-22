# Borealis DDP (realtime streaming)

The controller receives [DDP (Distributed Display Protocol)](http://www.3waylabs.com/ddp/) on **UDP port 4048**, over IPv4 or IPv6, so lighting software such as xLights and LedFx can drive the panels frame by frame. Each panel is one RGB pixel.

## Setting up a sender

You need the controller's IP address (in the Borealis app's device settings) and its number of panels.

**xLights**

1. Controllers → Discover. The controller answers DDP discovery and shows up as Boreal Micro, with its channel count set (panels × 3). Or add an Ethernet controller by hand: protocol DDP, the controller's IP, channels = panels × 3.
2. Untick **Keep Channel Numbers**, unless this controller's start channel is 1. When it's ticked, xLights sends the controller's absolute channel numbers, which point past the panels.
3. Build a custom model with one node per panel, numbered in [pixel order](#pixel-order).

**LedFx**

Add a device of type DDP: the controller's IP, port 4048, pixel count = number of panels.

**Other software**

Anything that sends 8-bit RGB DDP to port 4048 works.

## WLED compatibility (iLightShow)

**Experimental.** Some apps, such as iLightShow, stream DDP only to [WLED](https://kno.wled.ge) controllers. With WLED compatibility on, the controller looks enough like one for them to find it. It's off by default, because other WLED software (the WLED app, Home Assistant's WLED integration) then finds the controller too, and can only control its power, brightness, colour and scenes.

Turn it on, with the controller's IP address in place of `<ip>`:

```bash
curl -X PUT http://<ip>/api/v1/device -d '{"wled_compat": true}'
```

Then, in iLightShow, open Lights → device management and select the controller. If it isn't listed, use **Add WLED by address**. Set `wled_compat` to `false` to turn it off again.

While it's on, the controller:

- advertises `_wled._tcp` over mDNS on port 80 (TXT: `mac=<device id>`), under a hostname of its own (`borealis-<last 6 digits of the device id>.local`) that has only an IPv4 address: the WLED app can't connect to the link-local IPv6 address our main hostname also has
- answers `GET /json`, `/json/info`, `/json/state`, `/json/si`, `/json/cfg`, `/json/eff` and `/json/pal` in the format of WLED 0.15.0: one segment with one pixel per panel and one palette. The effects are "Solid" (a plain colour) and the scenes, by name. `brand` and `product` say it's a Borealis
- answers the other lists Home Assistant asks for: `/json/effects`, `/json/palettes`, `/json/fxdata` and `/presets.json` (no presets)
- takes `on`, `bri` and the first segment's effect (`seg[0].fx`) and first colour (`seg[0].col[0]`) from `POST /json/state`, and ignores the rest. An effect starts its scene; "Solid" or a colour stops the running one
- has a WebSocket at `/ws`: a client gets `{"state", "info"}` when it connects and after each change, and can send what `POST /json/state` takes
- shows a page at `/settings/sync` saying there's nothing to set up: realtime streams are always accepted

WLED apps show a controller's own web page. Borealis has a simple one at `/`, with power, brightness, colour and scenes. It works in any browser, and with WLED compatibility off too.

Everything else in WLED is missing: effect settings, palettes, presets, changing settings, firmware updates, and its other realtime protocols (UDP port 21324, E1.31, Art-Net). WLED requests are logged on the serial console.

## Realtime mode

| | |
|---|---|
| Starts | With the first data packet |
| While streaming | The stream replaces the scene or colour, which is kept. The mic is off |
| Ends | 2.5 s after the last data packet. The scene or colour comes back |
| Power off | The lights stay off, and show the stream again when turned on |
| Brightness | The light's brightness, including auto-brightness, applies to the stream |
| Taking the lights back | Activating a scene or setting a colour ends realtime mode, and the stream is ignored until it pauses for 2.5 s |

`GET /api/v1/lights` reports `"realtime": {"active": true, "source": "ddp"}` while streaming.

### Frame rate

The controller draws the newest frame at up to 30 fps and drops the rest, so a faster sender is fine. On borealis-A1 the panels' serial bus takes about 1 ms per panel, so only panels whose colour changed are written. borealis-S1 sends every panel's colour at once, up to 30 times a second with 100 panels and about 24 with 500. Above 480 panels a frame takes two packets: set the push flag only on the last.

## Pixel order

Pixels go left to right by panel centre, and bottom to top within a column; panels without a known position come last. [`GET /api/v1/layout`](http-api.md#get-apiv1layout) lists each pixel's panel and position. Pixels start black when a stream starts; data beyond the last panel is ignored.

## Protocol details

Header (10 bytes, 14 with a timecode, which is ignored):

| Byte | Field | Accepted |
|---|---|---|
| 0 | Flags | Version 1 (`0x40`), with push (`0x01`), query (`0x02`) or timecode (`0x10`). Reply and storage packets are ignored |
| 1 | Sequence | Ignored |
| 2 | Data type | `0x0B` (8-bit RGB), and `0x00` or `0x01` as xLights and older senders use. `0x1B` (8-bit RGBW): white is added to red, green and blue. A custom type (`0x80` set) only without data, as in xLights' sync packet. Others are ignored |
| 3 | ID | Data: 1 (display) or 255 (all). Queries: 250 (config), 251 (status) |
| 4–7 | Offset | Byte offset into the frame |
| 8–9 | Length | Up to 1440 |

A frame is shown when a packet has the push flag. Senders that never set push have every packet shown. xLights' sync mode, which broadcasts a push-only packet after the data, works too.

Queries are answered to the sender with flags `0x44` (version 1, reply) and a JSON body:

| ID | Reply |
|---|---|
| 251 status | `{"status":{"man":"Boreal Micro","mod":"<model>","ver":"<firmware version>"}}` (`model` as in `GET /api/v1/device`, e.g. `aurora`) |
| 250 config | `{"config":{"ports":[{"port":"1","ts":"0","l":"<panel count>"}]}}` |

There's no authentication: anything on the network can stream to the panels.
