# Borealis Firmware

**Borealis** is a replacement controller for Nanoleaf light panels: a small ESP32-C3 board that plugs into a panel, powered over USB-C, and runs the panels as a Matter light (Apple Home, Google Home, Alexa) with scenes, music-reactive effects and automatic brightness from an ambient light sensor. It also has a local HTTP API, used by the Borealis app and the Home Assistant integration, and takes realtime DDP streams from lighting software such as xLights and LedFx. The first board, borealis-A1, drives Nanoleaf Aurora (Light Panels). borealis-S1, for Nanoleaf Shapes, is in development: its firmware finds the panels and their layout, but doesn't light them yet.

**This repository** is the firmware that runs on the controller.

Open source Matter-enabled light firmware for the Borealis controller, built on ESP32-C3 (and ESP32-S3 for borealis-S1) using ESP-IDF and the ESP-Matter framework. Controls Nanoleaf Aurora Light Panel tiles and exposes them as a Matter Extended Color Light to Apple Home and other Matter controllers.

## Prerequisites

- [Visual Studio Code](https://code.visualstudio.com/)
- [Espressif IDF Extension for VS Code](https://marketplace.visualstudio.com/items?itemName=espressif.esp-idf-extension)

## Development Environment Setup

1. **Install the Espressif IDF Extension** from the VS Code marketplace.

2. **Install ESP-IDF v5.4.3 with CMake** via the extension setup wizard:
   - Open the command palette (`Ctrl+Shift+P` / `Cmd+Shift+P`) and run **ESP-IDF: Configure ESP-IDF Extension**
   - Select **Express** install
   - Choose version **v5.4.3**
   - Let the wizard install ESP-IDF, the toolchain, and CMake automatically

3. **Clone this repository:**
   ```bash
   git clone https://github.com/borealmicro/borealis-fw.git
   cd borealis-fw
   ```

## Building

### Signing key

Builds are signed (`CONFIG_SECURE_BOOT_BUILD_SIGNED_BINARIES`), and a controller only accepts firmware updates signed with the same key as the firmware it runs. The key lives in `keys/firmware_signing_key.pem`, which is gitignored. Create your own before the first build:

```bash
mkdir -p keys
espsecure.py generate_signing_key --version 2 --scheme rsa3072 keys/firmware_signing_key.pem
```

Keep a backup: a controller flashed with firmware signed by a key you've lost only takes updates over USB again. Controllers running official Borealis releases won't accept your builds over Wi-Fi; flash them over USB instead.

### First build

```bash
idf.py set-target esp32c3
idf.py build
```

The first build downloads managed components and compiles the full toolchain — this takes a few minutes. Subsequent builds are incremental.

### Building for borealis-S1

The default build is for borealis-A1. For borealis-S1 (ESP32-S3), put its argument file before any `idf.py` command:

```bash
idf.py @boards/S1.args build
idf.py @boards/S1.args -p <port> flash monitor
```

It has its own build folder (`build-S1/`) and configuration (`build-S1/sdkconfig`), so the two boards' builds don't disturb each other. Don't run `set-target`; the argument file sets the chip. Settings every board shares are in `sdkconfig.defaults`, and each board's own are in `boards/<board>.defaults`. After changing either, delete the board's `sdkconfig` to apply it.

### Build output

| File | Description |
|---|---|
| `build/borealis-aurora.bin` | Signed application firmware (`borealis-<model>.bin`; `build-S1/borealis-shapes.bin` for borealis-S1) |
| `build/bootloader/bootloader.bin` | Bootloader |
| `build/partition_table/partition-table.bin` | Partition table |

## Flashing and Monitoring

The Espressif extension provides one-click flash and monitor buttons in the VS Code status bar. Alternatively, use the CLI:

```bash
idf.py -p <port> flash monitor
```

Press `Ctrl+]` to exit the monitor. On macOS the port is typically `/dev/cu.usbmodem*`; on Linux `/dev/ttyACM*` or `/dev/ttyUSB*`.

## Commissioning

On first boot the device enters commissioning mode. Scan the QR code below with your Home app to pair it. The device advertises as a Matter Extended Color Light and is compatible with Apple Home, Google Home, and Amazon Alexa.

![Matter commissioning QR code](docs/matter-qrcode.png)

**Manual pairing code:** `3497-011-2332`

The QR code (`MT:Y.K90GSY00KA0648G00`) lists both Bluetooth and on-network discovery. A controller that isn't on Wi-Fi yet pairs over Bluetooth. One already on Wi-Fi (set up from the Borealis app) pairs over Wi-Fi: it turns Bluetooth off as soon as it connects, to free the memory audio scenes need, and keeps advertising its commissioning window on the network.

To set it up from the Borealis app instead (Wi-Fi over Bluetooth, no Matter controller needed), double-click the user button while it's waiting to be commissioned.

To factory reset and re-commission, hold the user button for 10 seconds until the status LED blinks rapidly, then release it.

> **Notice:** The Borealis controller is not Matter certified. This firmware uses the default development Vendor ID (`0xFFF1`), test discriminator, and test passcode provided by the ESP-Matter SDK and is intended for personal and development use only. It has not undergone the CSA certification process required for commercial Matter products.

## Local network API

Besides Matter, the controller has an HTTP API ([docs/http-api.md](docs/http-api.md)), used by the Borealis app and the [Home Assistant integration](https://github.com/borealmicro/borealis-ha), and receives [DDP](docs/ddp.md) streams on UDP port 4048.

**There's no authentication.** Anything on your network can control the light, rename it, change its scenes, stream to it, or install firmware. Firmware must still be signed with the right key (see [Signing key](#signing-key)). Keep the controller on a network you trust.

## Project Structure

```
borealis-fw/
├── main/
│   ├── app_main.cpp          # Entry point: init order, Matter start
│   ├── app_driver.cpp        # Matter attribute callbacks, Matter <-> scene engine sync, button
│   ├── borealis_ctrl/        # HTTP API, DDP receiver, mDNS, device name, firmware updates
│   ├── scene_engine/         # Scene registry, render task, effects/ (one file per engine)
│   ├── nanoleaf/             # Tile discovery, layout and serial protocol (nanoleaf_shapes.c and shapes_*.c on borealis-S1)
│   ├── audio_analysis/       # Microphone analysis: levels, bands, beats, tempo
│   ├── audio_engine/         # Microphone task (I2S or PDM), on only while an audio scene runs
│   ├── auto_brightness/      # Lux-to-brightness curve
│   ├── lux_sensor/           # VEML7700 ambient light sensor
│   ├── wifi_setup/           # Wi-Fi setup over Bluetooth for the app
│   └── status_display/       # Status LED and setup progress on the tiles
├── boards/                   # Per-board settings (<board>.defaults, .args)
│   └── borealis/             # Pin assignments (Kconfig)
├── docs/                     # HTTP API and DDP references, audio analysis notes
├── sdkconfig.defaults        # Build configuration shared by every board
├── partitions.csv            # Flash layout for borealis-A1 (4 MB, two OTA slots)
└── partitions-8mb.csv        # Flash layout for borealis-S1 (8 MB, two OTA slots)
```

## Troubleshooting

**Components not found** — Run `idf.py reconfigure` to fetch managed components.

**CMake errors after config change** — Run `idf.py fullclean` then rebuild.

**Tiles not detected** — Check that your USB-C power adapter is capable of the 20V PD profile and that the controller is properly inserted into a tile. The controller doesn't need a restart: it checks for the root tile (the one it plugs into) every second, so it finds tiles within about a second of them being plugged in and notices within about 2 s when they're unplugged. The discovery log will show which root tile edge faces the controller.

## Resources

- [ESP-IDF Documentation](https://docs.espressif.com/projects/esp-idf/en/v5.4.3/esp32c3/)
- [ESP-Matter Documentation](https://docs.espressif.com/projects/esp-matter/en/latest/)
- [Matter Specification](https://csa-iot.org/all-solutions/matter/)
- [Nanoleaf Light Panels Protocol](https://kronoshacker.blogspot.com/2018/01/playing-with-aurora-led-panels.html)
- [Borealis hardware](https://github.com/borealmicro/borealis-hw) (schematics and PCB)

## Borealis repositories

| Repository | What it holds |
|---|---|
| **borealis-fw** (this one) | Controller firmware (ESP-IDF, esp-matter) and the API reference |
| [borealis-hw](https://github.com/borealmicro/borealis-hw) | Hardware: KiCad schematics, PCBs and production files |
| [borealis-ha](https://github.com/borealmicro/borealis-ha) | Home Assistant integration (HACS) |
| borealis-mobile | The Borealis app for iOS and Android (private) |

## License

MIT License — see [LICENSE](LICENSE) for details.
