**English** | [Українська](build.uk.md)

# Building Linux for the Nokia E72 in Docker

Everything is built inside a container, started from the host by `build.sh` with a target:

```sh
./build.sh            # everything: Image, e72.dtb, linuxe72/e72logs/e72dump.sis → ../var/out/
```

Commands:

| Command | What it does |
|---------|-----------|
| `./build.sh` / `./build.sh all` | `.sis` + initramfs + kernel + SD card rootfs → `out/` |
| `./build.sh sis` | Symbian apps only |
| `./build.sh kernel` | kernel + dtb only (together with the initramfs) |
| `./build.sh cell` | the kernel with the modem stack (`e72_cell_defconfig`), e72rt, modules, scripts → `out/cell/` |
| `./build.sh gui` | the e72shell desktop and the C utilities → `out/gui/` |
| `./build.sh sdl` | SDL2 on the framebuffer, DOSBox, ScummVM → `out/gui/sdl`, `out/gui/games` |
| `./build.sh rootfs-sd` | the kernel, the desktop, SDL and the SD card rootfs → `out/rootfs/e72-rootfs.tar.gz` |
| `./build.sh browser` | NetSurf (its own Alpine container) → `out/gui/browser/` |
| `./build.sh status` | what has been downloaded and what has been built |
| `./build.sh shell` | bash inside the container (debugging) |
| `./build.sh gui-bench` | LVGL benchmark → `out/gui/lvgl-bench-{16,32}` |
| `./build.sh clean` | delete the kernel work tree (`dl/` and `out/` are kept) |
| `./build.sh image` | rebuild the docker image |

## Files

| Path (in the repo) | What |
|------|-----|
| `docker/Dockerfile` | image `e72-linux-build` (Debian bullseye): GCCE dependencies, python2, `gcc-arm-linux-gnueabi` + armel libc, `gcc-arm-none-eabi`, dtc |
| `docker/compose.yaml` | the `build` service and mounts |
| `build.sh` | launch from the host (host UID/GID, paths `E72_VAR`/`E72_PRIVATE`/`E72_REPO`, clones the port if missing) |
| `scripts/build-all.sh` | build steps inside the container (mounted, can be edited without rebuilding the image) |

## Mounted folders (all outside the repository)

| Host (default) | Container | What |
|------|-----------|-----|
| `../var/dl/` | `/dl` | **download cache**: GCCE 4.6.3, BusyBox, Alpine packages, git clones of `rapuyama-linux`, `lv_port_linux`. Downloaded once |
| `../var/out/` | `/out` | **result**: `Image`, `e72.dtb`, `e72-level.dtb`, `*.sis`, `SHA256SUMS`, `BUILDINFO.txt`; `cell/` (the kernel with the modem stack), `gui/` (desktop, utilities, SDL, games, browser), `rootfs/` (the SD card rootfs) |
| `../var/work/` | `/work` | work trees (`rapuyama-linux` from the fork + submodules, kernel builds, `lvgl-bench`) |
| `../private/keys/` | `/keys` | `.sis` signing certificate (RSA-1024/SHA-1). Empty → one is generated. **Private** |
| `../private/fw/` | `/fw` (ro) | `ti-connectivity/wl1251-{fw,nvs}.bin` — optional: built into the kernel when present. Without them the loader takes them from the phone's ROM onto the card at the first boot. **Private** (MAC) |
| `../ext/nokia-e72-linux` | `/e72` (ro) | the E72 port (NathansLab): only its ensymble patch is still used |
| `../e72-kernel` | `/kernel` (ro) | the kernel (`E72_KERNEL`) |
| `../rapuyama-linux` | `/rapuyama` (ro) | Symbian loader, initramfs, modem runtime (`E72_RAPUYAMA`) |
| `scripts/`, the whole repo | `/scripts`, `/repo` (ro) | our scripts and sources |

Override: `E72_VAR=… E72_PRIVATE=… E72_REPO=… E72_KERNEL=… E72_RAPUYAMA=… ./build.sh`. The `:z` labels are needed for SELinux on Fedora.
The container runs under the host UID/GID.

## What gets built

1. GCCE 4.6.3 from archive.org (SHA-256 check) → `dl/toolchains/gcce`.
2. `fluffleswaffles/rapuyama-linux` @ `2e30eb9` + 4 submodules → `dl/git/rapuyama-linux`: only the cache of the
   submodules (ensymble, elf2e32_next, two Symbian source trees).
3. `work/rapuyama-linux`: a clone of the fork checkout `../rapuyama-linux` (github.com/pahomov-and/rapuyama-linux,
   branch `e72`: upstream + the NathansLab E72 port + our changes, as commits) with the submodules copied in and the
   port's ensymble patch. Every build checks out its HEAD and applies its uncommitted changes, like the kernel.
4. `elf2e32_next` from source, toolchain bridges, the certificate in `driver/sis/`.
5. `.sis`: `tramp_boot.hdr`, `tramp_scatter.hdr`, `driver/stage-e5`, then `build_app.sh` ×3 (ensymble via python2).
6. BusyBox + Alpine v3.22 armhf userland (`e72-rootfs.sh`).
7. Kernel 6.12 from **e72-kernel** (`../e72-kernel`, `E72_KERNEL`; github.com/pahomov-and/e72-kernel, branch
   `e72`, mounted into the container as `/kernel`, read-only): `make e72_defconfig` (step `kernel`) or
   `e72_cell_defconfig` (step `cell`) in `work/kbuild-e72` / `work/kbuild-e72-cell`, plus the machine-dependent parts:
   initramfs (the list is built by `gen_initramfs` in `build-all.sh`, xz compression) and the wl1251 firmware from `private/fw` if it is there
   → `Image` (≤16 MB, otherwise the build fails), `nokia/e72.dtb`, `e72-level.dtb`; for cell — `e72-cell.dtb`,
   `e72-3g.dtb` (+ `e5.mobile=1`), modules. The kernel commit goes into `out/BUILDINFO.txt` (`describe --dirty`).

8. Separate targets: the desktop and the C utilities (`gui`), SDL2 with DOSBox and ScummVM (`sdl`), the SD card rootfs
   (`rootfs-sd`, `rootfs/mkrootfs.sh`), NetSurf (`browser`, its own Alpine container, `browser/make.sh`).

The Fedora problems of the upstream loader build (SELinux, GCCE/elf2e32 bridges, kbuild platform, `tramp_boot.hdr`,
SHA-1) are handled in the scripts — nothing needs to be done by hand.

⚠️ The `.sis` files contain upstream code without a licence — do not redistribute them. An `Image` with Wi-Fi built in contains
Nokia/TI code and your MAC — do not publish it either.
