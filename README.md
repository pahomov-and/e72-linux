**English** | [Українська](README.uk.md)

# e72-linux

Linux 6.12 on the **Nokia E72** (RM-530, RapuYama SoC, ARM1176), booted from a running
Symbian as an app — nothing is written to the phone's flash. Built on
[NathansLab/nokia-e72-linux](https://github.com/NathansLab/nokia-e72-linux) and
[fluffleswaffles/rapuyama-linux](https://github.com/fluffleswaffles/rapuyama-linux).

This repository adds:
- **one-command Docker build** of everything (kernel + initramfs, the Symbian loader `.sis`);
- **Wi-Fi firmware extraction that works on fw 091.003** (`tools/e72-wlan-extract.py`);
- (in progress) an **Alpine armhf rootfs on the SD card** and an **LVGL-based GUI**.

## Layout

| Path | What |
|---|---|
| `build.sh` | entry point on the host |
| `docker/` | build image (Debian bullseye: GCCE, python2, ARM cross compilers) + compose |
| `scripts/` | build steps run inside the container |
| `patches/` | our changes on top of upstream |
| `rootfs/` | SD card rootfs (Alpine armhf) |
| `gui/` | LVGL bench and launcher |
| `tools/` | host tools (USB serial shell, Wi-Fi extraction) |
| `device/` | small static tools that run on the phone |
| `docs/` | documentation |

Nothing vendor-owned is in this repository. Downloads, build trees and results go to
`../var/`; your signing key, Wi-Fi firmware (contains your MAC) and RAM dumps go to
`../private/` (override with `E72_VAR`, `E72_PRIVATE`).

## Quick start

```sh
./build.sh            # → ../var/out/: Image, e72.dtb, linuxe72.sis, e72logs.sis, e72dump.sis
```

Then see `docs/build.md`. Do not redistribute the built `.sis` (upstream code without a licence)
or an `Image` with Wi-Fi firmware built in.

## Status (fw 091.003)

Boots; display, keyboard, USB serial shell, battery/charging, light sensor, SD card and the secure
watchdog work. Wi-Fi firmware extracted and built in, not yet tested. No modem, audio, Bluetooth, camera.

License: MIT (our scripts), see `LICENSE`.
