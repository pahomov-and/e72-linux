**English** | [Українська](README.uk.md)

# e72-linux

Linux 6.12 on the **Nokia E72** (RM-530, RapuYama SoC, ARM1176), booted from a running
Symbian as an app — nothing is written to the phone's flash. Built on
[NathansLab/nokia-e72-linux](https://github.com/NathansLab/nokia-e72-linux) and
[fluffleswaffles/rapuyama-linux](https://github.com/fluffleswaffles/rapuyama-linux).

This repository adds:
- a **Docker build** of everything: `./build.sh` makes the Symbian loader `.sis`, the kernel with its
  initramfs and the SD card rootfs; separate targets build the kernel with the modem stack (`cell`),
  the desktop (`gui`), SDL (`sdl`) and the browser (`browser`);
- an **Alpine armhf rootfs on the SD card**;
- **e72shell**, an LVGL desktop made for the 320×240 screen and the QWERTY keyboard;
- the **mobile network under Linux**: the phone's own modem firmware runs in a userspace runtime
  (e72rt), with GPRS data, a flight recorder and replay on the PC;
- **calls and SMS** through the same firmware (`e72-phoned`), with the Phone and Messages apps;
- **GPS** through the same firmware: `e72-gps` opens a positioning session and writes NMEA (to stdout or
  to a pseudo-terminal for gpsd);
- **sound** through the modem DSP, with an ALSA bridge;
- **Wi-Fi without a PC step**: the loader takes the wl1251 firmware and calibration out of the phone's
  own ROM and the MAC from the modem, onto the card (`tools/e72-wlan-extract.py` does the same from a
  RAM dump on fw 091.003).

The kernel is [pahomov-and/e72-kernel](https://github.com/pahomov-and/e72-kernel) (a fork of
fluffleswaffles/linux), the Symbian loader, the initramfs and the modem runtime are
[pahomov-and/rapuyama-linux](https://github.com/pahomov-and/rapuyama-linux) (a fork of
fluffleswaffles/rapuyama-linux); both on branch `e72`, checked out next to this repository
(`../e72-kernel`, `../rapuyama-linux`; `build.sh` clones them if missing).

## Layout

| Path | What |
|---|---|
| `build.sh` | entry point on the host |
| `docker/` | build image (Debian bullseye: GCCE, python2, ARM cross compilers) + compose |
| `scripts/` | build steps run inside the container |
| `rootfs/` | SD card rootfs (Alpine armhf) |
| `gui/e72shell/` | the desktop (LVGL, C); `lang/` interface languages |
| `gui/lvgl-bench/` | LVGL speed test on the phone |
| `utils/` | C helpers on the phone (lights, CPU speed, mobile data daemon, calls and SMS daemon, GPS client and service, network position (`e72-cellpos`), mail (`e72-mail`, `e72-open`), a snapshot of the peripheral set-up) |
| `audio/` | sound through the modem DSP: `dsppcm` (the DSP's PCM ring), `e72pcm` (test tone), `e72-audiod` (ALSA bridge); GPL-2.0 |
| `sdl/` | SDL2 on the framebuffer (e72fb) for DOSBox, ScummVM and games |
| `browser/` | NetSurf for the framebuffer (its own Alpine build container) |
| `navit/` | Navit navigation for the phone (its own Alpine build container), its `navit.xml`, maps from OpenStreetMap (`navit/maps.sh`) |
| `tools/` | host tools (USB serial shell, file push, screenshots, ssh through one network interface, Wi-Fi extraction from a RAM dump, the phone's settings and data for a new card (`e72-state.sh`), recorder analysis in `tools/rec/`) |
| `device/` | small static tools that run on the phone |
| `docs/` | documentation (English and Ukrainian) |

Nothing vendor-owned is in this repository. Downloads, build trees and results go to
`../var/`; your signing key, Wi-Fi firmware (contains your MAC) and RAM dumps go to
`../private/` (override with `E72_VAR`, `E72_PRIVATE`).

## Quick start

```sh
./build.sh            # → ../var/out/: Image, e72.dtb, linuxe72.sis, e72logs.sis, e72dump.sis
./build.sh cell       # the kernel with the modem stack, e72rt, modules → ../var/out/cell/
./build.sh browser    # NetSurf → ../var/out/gui/browser/
./build.sh navit      # Navit → ../var/out/gui/navit/; maptool for this PC
./build.sh rootfs-sd  # the desktop, SDL and the SD card rootfs (with NetSurf and Navit) → ../var/out/rootfs/
navit/maps.sh europe/liechtenstein   # a map from Geofabrik → ../var/out/navit-maps/liechtenstein.bin, for /data/maps/ (the card's data partition)
```

Then see `docs/build.md`. Do not redistribute the built `.sis` (upstream code without a licence)
or an `Image` with Wi-Fi firmware built in.

## Status (fw 091.003, December 2026)

✅ works · 🔶 partly · 🔴 known problem · ❌ not started

| Area | State |
|---|---|
| Boot from Symbian (an app, flash untouched), kernel 6.12, rootfs on the SD card | ✅ Linux takes over ~16 s after power-on (early start), or from the menu |
| Display, keyboard (Fn/Sym layout), screen and keyboard backlight, auto dimming | ✅ |
| Desktop e72shell: shortcuts and folders, terminal tabs, Wi-Fi manager, Settings | ✅ |
| Multitasking: full-screen programs to the background, a switcher for programs and terminal tabs, games paused during a call | ✅ (the call screen over a full-screen program is new, not checked with a real call yet) |
| Browser: NetSurf, elinks in the terminal | ✅ |
| Interface languages: English, Ukrainian | ✅ |
| Optical trackpad (Navi): arrows or mouse pointer | ✅ |
| Wi-Fi, SSH, time zones; the clock: Symbian's at boot, then NTP, GPS or the cell network's time (Settings: time source auto / NTP / GPS / network / Symbian) | ✅ |
| Mobile network: GSM registration, GPRS data that connects by itself, signal in the status bar | ✅ (the SIM receive FIFO is drained in the kernel: no SIM loss on long replies) |
| Calls: incoming and outgoing, voice both ways, loudspeaker, volume, mute; Phone app with contacts and call log | ✅ no ringtone yet (vibration), no DTMF, no USSD |
| SMS: sending and receiving, Messages app, unread count in the status bar | ✅ |
| E-mail: neomutt in a terminal tab (Mail shortcut, set up on the first start); links open in the browser (Ctrl-B) | ✅ set up and links tested; no account tried yet |
| Modem DSP fault | 🔶 the frequent one (0x12) is fixed; a rare one in idle (0x23, twice, at 597 MHz) is under investigation |
| Sound: loudspeaker through the modem DSP, ALSA | 🔶 plays; no headphones yet |
| Battery: level, USB charging, charge limit | ✅ |
| CPU frequency 192 / 450 / 597 MHz at run time, per shortcut | ✅ |
| Sensors: accelerometer, compass, ambient light | ✅ values readable (IIO); not used by apps yet |
| Camera: photos up to 5 Mpix, video up to VGA (Motion JPEG; 320x240 at 21 fps in good light), autofocus, LED flash, image settings (`e72shell --camera`) | 🔶 works; the camera's kernel modules and the app go to the SD card by hand for now; no front camera yet |
| Gallery: photos and videos by day, four views, zoom, playback, delete (`e72shell --gallery`) | ✅ |
| Games: ScummVM, DOSBox, text adventures, BSD games | ✅ without sound |
| GPS: the modem firmware drives the receiver through e72rt (loads its ROM patch, starts it); a location service that falls back to Wi-Fi and the cell network (learned by the phone, OpenCellID, BeaconDB online) when the GPS has no fix or is off, and works offline with what it learned; GPS app, Settings section, status bar icon; NMEA for other programs on `/dev/gps0` (`gpsd -n /dev/gps0`) | 🔶 Wi-Fi / cell positions work (±80 m offline from learned access points); the GPS receiver runs, no satellite fix seen yet (only indoors) |
| Navigation: Navit with offline OpenStreetMap maps, routes by car, bicycle or on foot, spoken turns (espeak-ng), the position of the location service (GPS, else Wi-Fi / cell) | 🔶 works with a test map (search, routes, guidance with a demo vehicle); not tried on the road yet |
| Bluetooth, FM radio | ❌ |
| GSM / 3G mode switch | ❌ only from Symbian |

Planned next: long idle runs of the modem at 450 and 597 MHz (does the 0x23 DSP fault follow the CPU
clock?), all peripheral set-up done by Linux itself (so that the moment Linux takes over from Symbian
does not matter), USSD and other GSM services, a ringtone, sound without dropouts and with headphones,
screen rotation from the accelerometer.

The desktop is described in [docs/desktop.md](docs/desktop.md), the SD card in
[docs/sdcard.md](docs/sdcard.md), the modem recorder in [docs/recorder.md](docs/recorder.md).

License: MIT for our scripts and tools (see `LICENSE`); a file with an SPDX header carries that
licence (`audio/` is GPL-2.0, like the E6 port's `audio.c` it follows).
