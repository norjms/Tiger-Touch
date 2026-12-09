# Building Tiger Touch for Linux

## Packages

On Debian, Ubuntu or Raspberry Pi OS:

```
sudo apt install build-essential cmake ninja-build git pkg-config \
    libcurl4-openssl-dev libmosquitto-dev libssl-dev libdrm-dev \
    libpcsclite-dev libnfc-dev libsdl2-dev
```

`libsdl2-dev` is only for the desktop window. LVGL 9.6.0, mbed TLS 3.6.4 and
cJSON 1.7.18 are fetched by CMake at pinned versions.

## A window on a PC

```
cmake -S pi -B build-desktop -G Ninja
cmake --build build-desktop
TT_STATE_DIR=/tmp/tt TT_FAKE_WIFI=1 build-desktop/tiger-touch
```

`TT_STATE_DIR` keeps its settings out of your home folder; `TT_FAKE_WIFI=1`
skips the Wi-Fi pages. Demo mode, in Settings, fills the screen with printers.

In the desktop build, to see the spool card without a reader, point
`TT_NFC_FAKE` at a test chip (the Pi package leaves this out); the
card opens again each time the file changes:

```
TT_NFC_FAKE=pi/tests/chips/tigertag-rosa3d.hex build-desktop/tiger-touch
```

The test chips are written by `pi/tools/make_test_chips.py`.

## Tests

```
ctest --test-dir build-desktop
```

runs the chip decoder's tests (the TigerTag guide's own examples, signatures,
OpenSpool, blank and unknown chips). The HTTP drivers can be run against stand-in
printers:

```
python3 pi/tests/printer_stubs.py &
cmake --build build-desktop --target drivercheck
build-desktop/drivercheck klipper 127.0.0.1:17125 --controls
build-desktop/drivercheck octoprint 127.0.0.1:17126 --key test-key --controls
build-desktop/drivercheck prusa 127.0.0.1:17127 --user maker --pass test-pass --controls
```

## The package

```
cmake -S pi -B build-pi -G Ninja -DTT_SDL=OFF -DCMAKE_INSTALL_PREFIX=/usr
cmake --build build-pi
pi/packaging/build-deb.sh build-pi
```

writes `tiger-touch_<version>_<arch>.deb`. The version is the firmware's
(`PROJECT_VER` in `firmware/CMakeLists.txt`) with `-pi.N` after it, N from
`pi/PI_RELEASE`.

## Why arm64

The Pi 3B's Cortex-A53 is a 64-bit ARMv8 core, and Raspberry Pi OS (64-bit) is
the image Raspberry Pi recommends for it and every Pi since, so one arm64
package covers the Pi 3B, 3B+, 4, 5 and Zero 2 W. A 64-bit build also gets the
ARMv8 instructions (NEON, the crypto extensions OpenSSL uses for TLS) without
special flags. The 1 GB of RAM is plenty: the program uses a small part of it.
A 32-bit (armhf) build would mean a second package and a second OS image to
test for no gain, so there is none.

The package is built on arm64 itself rather than cross-compiled: CI runs on
GitHub's arm64 runner inside a Debian bookworm container, the base of Raspberry
Pi OS 12. Built against those older libraries, the same package installs and
runs on Raspberry Pi OS 13 (trixie), the one Imager writes now: checked on a
Pi 3B.

## Releases

`.github/workflows/pi.yml` builds the desktop program and runs the tests on
every push, and builds the arm64 package. A tag `pi-vX.Y.Z-pi.N` publishes a
prerelease with the package; the screen's updater only takes releases tagged
that way. (Tags starting with `v` are the ESP32 firmware's and run its own
release workflow.)

To release: raise `pi/PI_RELEASE` (or the firmware version), push, then tag the
commit `pi-v<version>` with the version the build prints.
