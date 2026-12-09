# Setting up a Raspberry Pi

For a Raspberry Pi 3B (or later) with the 5-inch 800x480 HDMI panel whose
XPT2046 touch chip sits on SPI0 chip select 1 with its pen interrupt on GPIO 25,
and optionally a USB NFC reader (an ACR122U).

## 1. Write the card

In Raspberry Pi Imager, choose **Raspberry Pi OS Lite (64-bit)**: no desktop,
the screen is the only program on it. Tested on the Debian 13 (trixie) release
that Imager writes now. In the settings, set a user name and password, your
Wi-Fi and its country, and turn on SSH.

## 2. Tell the Pi about the panel

The panel tells the Pi its 800x480 picture by itself; only its touch chip has to
be turned on. Do it before the card goes in the Pi, in the card's boot partition
on your computer, or later over SSH in `/boot/firmware/` with `sudo nano`.

At the end of `config.txt`, add:

```
[all]
dtparam=spi=on
dtoverlay=ads7846,cs=1,penirq=25,penirq_pull=2,speed=50000,keep_vref_on=0,swapxy=0,pmax=255,xohms=150,xmin=200,xmax=3900,ymin=200,ymax=3900
```

`cmdline.txt` is one line. At its end, after a space, add:

```
consoleblank=0 vt.global_cursor_default=0
```

They keep the text console from blanking the panel or blinking a cursor under
the screen. If the picture is not 800x480 (a panel that does not report its
size), also add `video=HDMI-A-1:800x480M@60` there.

Restart the Pi after the change if it was already running.

## 3. Install Tiger Touch

Put the card in the Pi, plug in the panel and start it. From your computer:

```
ssh <user>@<pi name>.local
```

Download the newest `tiger-touch_..._arm64.deb` from this fork's releases
(tags `pi-v...`), then install it:

```
sudo apt update
sudo apt install ./tiger-touch_*_arm64.deb
```

The package creates a `tiger-touch` user, starts the screen and starts it again
at every boot. It brings pcscd and the CCID driver for the NFC reader with it.

## 4. Check the touch

If the picture is upside down, which depends on how the panel sits in its case,
turn it on the screen itself: **Settings**, **Screen**, **Orientation**, **180°**.
The touch turns with the picture and the choice is kept, so nothing else needs
changing.

Touch the corners of the screen. If the touch lands beside your finger, or one
axis is reversed, set the range in `/etc/tiger-touch/tiger-touch.conf`
(`touch_min_x`, `touch_max_x`, `touch_min_y`, `touch_max_y`; a max below its
min flips that axis; `touch_swap_xy = true` swaps the axes), then:

```
sudo systemctl restart tiger-touch
```

## 5. The NFC reader

Plug the ACR122U into a USB port. The package keeps the kernel's own NFC
driver off it (`/etc/modprobe.d/tiger-touch-nfc.conf`), so pcscd gets it. Tap a
TigerTag or OpenSpool chip on the reader: the spool card opens on the screen,
and wakes it first if it was asleep. To check the reader by itself:

```
journalctl -u tiger-touch -f
```

shows `nfc: PC/SC reader: ACS ACR122U...` when it is found, and one line per
chip read.

## Updates

Settings offers each new `pi-v` release; the `tiger-touch-update` service
downloads it from this fork, checks it against GitHub's SHA-256 and installs
it. By hand: `sudo apt install ./tiger-touch_<new version>_arm64.deb`.

## When something is wrong

- `journalctl -u tiger-touch -b`: everything the screen logged since boot.
- A black panel: check `video=` in `cmdline.txt`, and that no desktop is
  installed (it would hold the display).
- No touch: `ls /dev/input/by-path/` should list an `spi` device; if not, check
  the `dtoverlay=ads7846` line.
- Remove it: `sudo apt purge tiger-touch` (also deletes its settings).
