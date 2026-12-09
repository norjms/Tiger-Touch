# Worklog

Everything done since the last release, noted the moment it is done. Describe
the end state, not the journey; fold fixes into the entry they fix; let reverts
disappear. `CHANGELOG.md`'s `[Unreleased]` section is written from it, and it is
reset to this header at each release.

### Added

- A Linux build in `pi/`: the firmware sources unchanged, ESP-IDF and FreeRTOS calls on POSIX stand-ins (`pi/compat`: pthreads, timers, settings files, libcurl HTTP with Digest, WebSocket, libmosquitto MQTT, the live view server), the board library on LVGL's DRM, fbdev and SDL drivers with evdev touch (`pi/board`), Wi-Fi through NetworkManager and updates from the fork's `pi-v` releases (`pi/src`). The battery setting defaults to off. Klipper, OctoPrint and PrusaLink checked against stand-in servers (`pi/tests/printer_stubs.py`, `pi/tests/drivercheck.c`).
- The Pi's clock follows the machine's own time zone (`pi/src/tz_linux.c`, which builds `net/tz.c` unchanged): `/etc/localtime` or `TZ` wins when it is not UTC, and the account's or access point's country, one rule per country (Eastern time for the US), is the fallback; `time_zone = country` in `tiger-touch.conf` keeps the firmware's choice. Tested in `pi/tests/test_tz.c`.
- USB NFC on the Pi (`pi/nfc`): PC/SC first (ACR122U; the wait sleeps until pcscd's own reader count changes, which pcscd 2.3 gives as 2 for one reader, and a session that ends at once is followed by a pause), libnfc as the fallback, and a test chip file (`TT_NFC_FAKE`). The TigerTag (offsets, reference tables generated from the guide's CC0 database by `pi/tools/gen_tigertag_ids.py`, ECDSA-P256 signature) and OpenSpool decoder, with tests on the guide's examples (`pi/tests`). The spool card (`pi/ui/spool_card.c`) wakes a sleeping screen through `pt_board_wake()`; the Han glyphs its texts need beyond the firmware's fonts come from `pi/tools/make_cjk_extra.py`. 14 `S_SPOOL_*` keys in `firmware/main/i18n_table.h`; `scripts/check-i18n.py` also reads `pi/`.
- The Pi package (`pi/packaging`): systemd units, a root updater fed by a request file (version checked, SHA-256 from GitHub, never older), a polkit rule for NetworkManager and pcscd, the default config, the NFC kernel driver blacklist; `build-deb.sh`. `.github/workflows/pi.yml` builds the desktop program and runs the tests, builds the arm64 package in Debian bookworm (it installs and runs on Raspberry Pi OS 13 too, checked on a Pi 3B; `pi/docs/setup.md` turns on only the touch chip, since the panel reports its own 800x480, and points an upside-down picture to the screen's own Orientation setting), and publishes a prerelease on `pi-v*` tags. Docs in `pi/README.md` and `pi/docs/`.

### Changed

- The share pictures show the photo-real Panda Touch (`assets/mockups/angle/`) instead of the line drawing: the home card with the printer cards, each brand's card with one of its printers (`scripts/make-og-images.py`, `assets/og/*.jpg`).
- The French speaks like Tiger Studio Manager: tutoiement and its lighter, offbeat voice on the screen (19 strings, none longer than before; `firmware/main/i18n_table.h`), the installer site (40 keys; `installer/i18n.js`) and the nine brand pages (`installer/brand-i18n/fr.json`). Every fact, model, port and limitation is unchanged.
