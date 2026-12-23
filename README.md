# CYD Companion Satellite

An ESP32-2432S028 "Cheap Yellow Display" (2.8" 320x240 ILI9341 with XPT2046 touch) used as a
6-key [Bitfocus Companion](https://bitfocus.io/companion) surface, laid out like a Stream Deck Mini
(3 keys per row, 2 rows). The display can be mounted either in landscape (default) or portrait (rotated).

> **About this project:** This is a personal project. It was written with AI assistance and is built for my own use.
> I'll do my best to maintain it and fix issues as they come up, but I don't intend it to become a full-time
> development project or app. It's provided as-is under the MIT license, so use it at your own risk.

- **Network mode:** WiFi, using the [Companion Microsatellite](https://github.com/elliotmatson/companion-microsatellite)
  library. Keys are requested as PNG at 96 px, and each one is drawn as it arrives.
- **USB mode:** the same protocol over serial, through `tools/companion_serial_bridge.py`. Use this when
  there is no WiFi: plug the CYD straight into the computer running Companion.
- Touch calibration with six points, three taps each, stored on the device.
- Hold-to-settings menu: calibrate, WiFi setup, Companion IP, link type, and screen rotation.
- Long press on a key sends the `long_press_key` variable (key number while held, 0 on release).

## Hardware

ESP32-2432S028 ("CYD"), classic ESP32-WROOM-32 with the resistive touch variant. Other CYD revisions
(capacitive touch, USB-C, ESP32-S3) use different pins and are not supported.

## Setup

### 1. Install the tools and libraries

Using `arduino-cli` (the same commands work from the Arduino IDE's Library Manager):

```
arduino-cli core install esp32:esp32
arduino-cli lib install "Companion microSatellite" "ESP Async WebServer" "Async TCP" \
    "ArduinoJson" "PNGdec" "TFT_eSPI" "XPT2046_Touchscreen"
```

### 2. Configure the display

TFT_eSPI reads its display settings from its own library folder. Copy the CYD configuration over it:

```
cp cyd_companion_satellite/User_Setup_CYD.h ~/Arduino/libraries/TFT_eSPI/User_Setup.h
```

The configuration uses the `ILI9341_2` driver. The standard `ILI9341` driver gives a distorted picture on this board.

### 3. Build and flash

```
arduino-cli compile --fqbn esp32:esp32:esp32 \
    --build-property "compiler.cpp.extra_flags=-DCOMPANION_SATELLITE_NO_WEB_CONFIG" \
    cyd_companion_satellite
arduino-cli upload  --fqbn esp32:esp32:esp32 -p /dev/ttyUSB0 cyd_companion_satellite
```

The `COMPANION_SATELLITE_NO_WEB_CONFIG` flag leaves out the library's REST config API, which isn't used
(Companion finds the device over mDNS). It's needed to keep the firmware inside the 1.25 MB app partition
used for updates. The GitHub workflow passes the same flag.

Adjust the port for your system. Close any serial monitor first, since the serial line carries the protocol in USB mode.

### 4. Enable Companion's satellite listener

In Companion's settings, the satellite listener runs on port 16622 by default.

## First boot

1. Touch calibration runs, if no calibration is stored yet. Tap the crosshair in each of the six tiles three times.
2. The CYD starts a WiFi hotspot called **CYD-Companion-Setup** (password `cyd-setup`) and shows the details.
3. Join the hotspot from a phone or laptop. A setup page should open, or browse to `http://192.168.4.1`.
4. Enter the WiFi network name and password, and the Companion IP address. Tap **Save and connect**.
5. The CYD restarts onto your WiFi and connects to Companion. The bottom line shows `IP | Connected`.

**Use USB** on the setup screen skips the hotspot and uses the serial bridge instead.

## Settings

Hold the screen for 1.5 seconds during the boot splash (3-second window):

| Button | Action |
| --- | --- |
| Calibrate | repeat the six-point calibration |
| WiFi setup | start the hotspot to change WiFi network or password |
| Companion IP | change the Companion IP on the touchscreen keypad |
| Link: Network / USB | switch transport (the device restarts to apply it) |
| Rotate | cycle the screen rotation (0-3), after confirming, and recalibrate |
| Check for Update | look for a newer firmware on GitHub and install it (needs WiFi) |
| Start | leave settings and connect |

The settings screen shows the running firmware version (`v1.0.0` and so on) under the IP address.

## Firmware updates

Updates are checked and installed by hand from the settings menu. Nothing updates in the background.

1. Tap **Check for Update**. The device connects to WiFi, then reads `version.txt` from the latest GitHub release.
2. If a newer version is there, tap **Install**. The device downloads the app image into the inactive
   firmware slot, showing progress on screen.
3. The SHA-256 checksum from the release is checked before the new image is activated. If the download is
   incomplete or doesn't match, the current firmware is kept.
4. The device restarts into the new version. Settings and calibration are kept.

Downloads are HTTPS, checked against GitHub's root certificates bundled in `github_roots.h`.

If an update installs but the new firmware doesn't run, flash the previous version over USB as described above.

## USB mode

```
pip install pyserial
python3 tools/companion_serial_bridge.py --port /dev/ttyUSB0
```

The bridge connects to Companion at 127.0.0.1:16622 by default. Use `--host` if Companion runs on another machine.

## Versioning

The firmware follows [semantic versioning](https://semver.org/). The version is `FW_VERSION` in
`cyd_companion_satellite/cyd_companion_satellite.ino`. Each release is tagged `v<FW_VERSION>`
(for example `v1.0.0`).

To publish a release:

1. Bump `FW_VERSION` in the sketch and commit.
2. Tag the commit `v<FW_VERSION>` and push the tag.
3. The GitHub workflow checks the tag against `FW_VERSION`, builds the firmware, and publishes the
   release with `cyd_companion_satellite.bin`, `version.txt`, and `SHA256SUMS`.

The app image must stay under the 1.25 MB (1,310,720 byte) OTA partition size. The workflow build
prints the size.

## Project layout

```
cyd_companion_satellite/   the firmware sketch and display configuration
tools/                     host-side USB bridge for Companion
```

## Storage

- WiFi credentials, Companion IP, link type, and rotation: NVS namespace `cyd`.
- Touch calibration: NVS namespace `cal`.
- Companion library state: its own namespace.

## License

MIT. See [LICENSE](LICENSE).
