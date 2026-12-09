# Tiger Touch on a Raspberry Pi

The Tiger Touch firmware, built for Linux. It runs on a Raspberry Pi with a
5-inch 800x480 HDMI touch panel (the Waveshare-style panel with an XPT2046
resistive touch chip), and in a window on a desktop PC for trying it out.

The screens, the printer drivers and the Tiger Studio account are the
firmware's own (`firmware/main`), built unchanged. What differs on the Pi lives
in this folder:

| Folder | What it holds |
| --- | --- |
| `compat/` | The ESP-IDF and FreeRTOS calls the firmware makes, on Linux: threads, timers, the settings store (files under `/var/lib/tiger-touch`), HTTP over libcurl, WebSocket, MQTT over libmosquitto, the live view server |
| `board/` | The PandaTouch board library, replaced: LVGL's DRM, framebuffer and SDL drivers, evdev touch, rotation, screen sleep |
| `src/` | Start-up, the machine's config file, Wi-Fi through NetworkManager, updates from this fork's releases |
| `nfc/` | USB NFC readers, and the TigerTag and OpenSpool chip decoder |
| `ui/` | The spool card a chip opens, and the few Chinese glyphs the firmware's fonts lack |
| `packaging/` | The `.deb`: systemd units, the updater, the polkit rule, the default config |
| `tests/` | The chip decoder's tests and test chips, stand-in Klipper, OctoPrint and PrusaLink servers and a driver checker |
| `tools/` | Generators: the TigerTag tables, the extra Chinese glyphs, the test chips |

## What works

- Every printer brand the firmware drives: Bambu Lab, Klipper, OctoPrint,
  PrusaLink, Creality, Anycubic, Elegoo, FlashForge, Snapmaker.
- Onboarding, the dashboard, the job pages, Settings, the 11 languages, demo
  mode, the live view and remote taps from Tiger Studio Manager.
- Wi-Fi from the screen (NetworkManager), or Wi-Fi set in Raspberry Pi Imager.
- Screen sleep, wake on touch, rotation by 180 degrees.
- Updates from the screen: it offers this fork's newest `pi-v` release and a
  root service installs it.
- **New on the Pi:** a USB NFC reader. Tap a TigerTag, TigerTag+ or OpenSpool
  filament chip and the screen shows the spool: brand, material, colours,
  temperatures, drying, quantity left, and whether a TigerTag+ signature is
  genuine. Built and tested for the **ACR122U** through pcscd; libnfc is the
  fallback for other readers.

## What differs from the Panda Touch

- **Brightness:** an HDMI panel has no backlight the Pi can drive, so the screen
  dims its own picture instead.
- **Battery:** a Pi has none, so the battery setting starts off. It can still be
  switched on in Settings, for a UPS hat.
- **Touch calibration** is in `/etc/tiger-touch/tiger-touch.conf`, not on a page:
  the ads7846 overlay's range is usually right as it is.

## Set it up

[docs/setup.md](docs/setup.md): the Pi, the panel, the package, the NFC reader,
one step at a time.

## Build it

[docs/building.md](docs/building.md): the desktop window, the tests, the `.deb`,
why arm64, and how releases are made.
