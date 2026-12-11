**English** | [Українська](sdcard.uk.md)

# Linux on the SD card (rootfs on ext4)

One card with three partitions (`mksd.sh`; a card from before 2026-12-11 with two of them gets the third by
`rootfs/sd-data.sh`, below):

| Partition | FS | Label | What | Seen by |
|---|---|---|---|---|
| p1 (first!) | FAT32 | `E72CARD` | `Image`, `e72.dtb`, `*.sis` + regular Symbian files | Symbian (`E:`), Linux (`/card`) |
| p2 | ext4 | `e72root` | Alpine armhf rootfs + `/swapfile` (1 GiB) | Linux only (`/`) |
| p3 | exFAT | `E72DATA` | `maps/` (Navit), `Images/`, `Videos/` (the camera) | Linux (`/data`), Windows, macOS, Linux PCs; not Symbian |

- **p1 must be FAT32 and the first partition, MBR partition table.** If Symbian cannot mount the card, it cuts its power,
  and Linux will not see it. The LinuxE72 loader reads `E:\Image` and `E:\e72.dtb` from p1 specifically.
- The kernel boots with the parameter `e6.root=/dev/mmcblk0p2` (dts in e72-kernel, `arch/arm/boot/dts/nokia/e72.dts`).
  `init.sh` mounts p2 and does `switch_root`. **No p2, or no `/init` on it → the initramfs stays**:
  an old card without p2 keeps working as before.
- Swap: zram first (fast), then `/swapfile` on the card (`init.sh`).

## Building

```sh
./build.sh            # kernel, dtb, .sis
./build.sh rootfs-sd  # → ../var/out/rootfs/e72-rootfs.tar.gz
```

Packages: `rootfs/packages.txt` (Alpine v3.24 armhf). On top: `/init`, `init.sh`, BusyBox and the E72 scripts from the initramfs
(but not its trimmed-down Alpine libraries), as well as `wifi`, `font`, `ssh-server`, `tailnet` and `rootfs/overlay/`.
`/etc/passwd` comes from Alpine, the root line from E72.

## Writing the card (on the host, needs sudo, **erases the card**)

```sh
lsblk -o NAME,SIZE,MODEL,TRAN,RM        # find the card: RM=1, the right size
rootfs/mksd.sh /dev/sdX                 # p1 FAT32 4 GiB + p2 ext4 8 GiB + p3 exFAT the rest
rootfs/mksd.sh /dev/sdX 8GiB            # a different FAT size
ROOT_SIZE=12GiB rootfs/mksd.sh /dev/sdX # a different rootfs size; ROOT_SIZE=all: no p3, p2 the rest
SWAP_SIZE=0 rootfs/mksd.sh /dev/sdX     # without swapfile
KERNEL=std rootfs/mksd.sh /dev/sdX      # boot the std kernel: no modem, GPS, sound, camera, CPU speed, /data
MAPS=0 rootfs/mksd.sh /dev/sdX          # without the Navit maps of $E72_VAR/out/navit-maps/
```

**Moving to a new card** with your settings and data: first, with the old card in the running phone,
`SSH="ssh -B <interface>" tools/e72-state.sh save root@<phone>` takes them over ssh into
`$E72_PRIVATE/state/<date>/` (0600, outside git: Wi-Fi and mail passwords, messages, places):
- `rootfs.tar`: root's home (e72shell, mail accounts, Navit, NetSurf, ssh; no caches), `/etc/e72-*.conf`, time
  zone, host name, `/var/lib/e72-*` (learned Wi-Fi / cells, the OpenCellID database, SMS, calls);
- `card.tar`: from E: `linux/` (Wi-Fi networks, ssh host keys and keys, autoboot, the Wi-Fi firmware, MAC and
  audio data the loader took from Symbian), Symbian's folders, `games/`, your files at the top; not the kernels,
  logs, dumps or the recorder;
- `media.tar`: the Linux camera's photos and videos (they go to p3).

Then `STATE=$E72_PRIVATE/state/<date> rootfs/mksd.sh /dev/sdX` writes the new card and puts them
back: the phone starts with its networks, keys and settings. A name the old kernel could not read (`?` for
Cyrillic letters before `CONFIG_FAT_DEFAULT_UTF8`) is saved as `renamed-<n>`.

The script writes everything the phone needs, no manual copying:

| On the card | From |
|---|---|
| `Image`, `e72.dtb` | the cell build (`KERNEL=cell`, the default since 2026-12-11; the std copies go as `Image.std` / `e72.dtb.std`) or the std build with `KERNEL=std` |
| `linuxe72.sis`, `e72logs.sis`, `e72dump.sis` | `out/` |
| `linux/boot.sh`, `linux/cell/` (e72rt, modules, sound, scripts — everything from `out/cell` but its `Image` and dtbs) | `out/cell`, `rootfs/card/linux/boot.sh` |
| `linux/cell/imei` | `private/cell/imei` (if it exists) |
| `linux/authorized_keys` | `~/.ssh/id_rsa.pub` (if it exists) |

The WLAN firmware, the MAC and the audio buffers are still written by the loader itself on the first boot
(see «What the loader takes from Symbian» below). After a fresh card: install `linuxe72.sis` into C: again
(the startup item names `c:\sys\bin\…`) and write `autoboot` if you want dual boot.

Safeguards in the script: only a whole removable disk, not a partition, not the disk holding the system root. Before erasing you must type the device
name. Card partitions mounted on the host are unmounted by the script itself.

## A data partition on a card already in use (`rootfs/sd-data.sh`, on the host, needs sudo)

Maps, photos and videos do not belong in the rootfs: p3, exFAT, takes them, and any computer reads it (no 4 GB
file limit as FAT32 has). p1 cannot be exFAT: Symbian does not read it, and the loader starts Linux from E:.

```
 sector 0      2048         8 390 656       25 167 872                  62 333 952   (a 32 GB card)
 ┌─MBR─┬────────────────┬────────────────┬─────────────────────────────────────┐
 │     │ p1  FAT32 4 GiB│ p2  ext4 8 GiB │ p3  exFAT 17.7 GiB   "E72DATA"      │
 │     │ E: / /card     │ rootfs  /      │ /data                               │
 └─────┴────────────────┴────────────────┴─────────────────────────────────────┘
```

```sh
lsblk -o NAME,SIZE,MODEL,TRAN,RM        # the card in a card reader: RM=1, the right size
rootfs/sd-data.sh /dev/sdX              # p2 → 8 GiB, p3 exFAT on the rest
rootfs/sd-data.sh /dev/sdX 10GiB        # another size for the rootfs
BACKUP=0 MAPS=0 rootfs/sd-data.sh /dev/sdX
```

The script checks that the card is what `mksd.sh` writes (MBR, p1 FAT32, p2 ext4 to the end, nothing else), shows
the plan and wants the device name typed. Then:
1. an image of the whole card in `$E72_VAR/backup/` (sparse; the way back is printed);
2. `e2fsck -f`, `resize2fs` of p2, then the table: p2 shorter (same start), p3 type 7 on the rest; p1 untouched;
3. `mkfs.exfat -L E72DATA`, folders `maps/`, `Images/`, `Videos/`;
4. on p1: `linux/boot.sh` and `linux/cell/exfat.ko` (`CONFIG_EXFAT_FS=m` in `e72_cell_defconfig`);
5. the Linux camera's `IMG_*.jpg` / `VID_*.avi` move from p1 to p3 (Symbian's own files stay);
6. the maps of `$E72_VAR/out/navit-maps/` go to `maps/`.

On the phone `E:\linux\boot.sh` loads `exfat.ko` and mounts p3 on `/data` (`noatime,iocharset=utf8`); without p3
nothing changes. The camera then saves to `/data/Images` and `/data/Videos`, the gallery shows them, Navit loads
`/data/maps/*.bin`. System state stays in the rootfs (`/var/lib`: Unix permissions, private data).

## First boot from the card

> ⚠️ **RomPatcher+ and LinuxE72 must be installed in phone memory (C:), not on the card.** Apps
> installed on E: disappear from the menu when the card is changed. If RomPatcher+ was on the old card, its patches
> (Install Server RP+, Open4All RP+) stop being applied at startup, and installing `linuxe72.sis` fails
> with "Update failed". Fix: install RomPatcher+ on C:, enable both patches with "Add to Auto",
> remove the old LinuxE72 entry in the application manager and install `linuxe72.sis` again on C:.

1. Put the card in the phone; Symbian sees it as `E:`.
2. Install `E:\linuxe72.sis` (if LinuxE72 is already installed with the same certificate, you can skip reinstalling).
3. Start LinuxE72. `dmesg` should show `switching to the rootfs on /dev/mmcblk0p2`, and `mount` shows `/` on mmcblk0p2.
4. Network: `wifi scan` → `wifi '<SSID>' '<password>'`, then `apk update && apk add <package>`.

ssh: at every boot a dropbear server starts on port 22 for the keys in `E:\linux\authorized_keys` (`mksd.sh` puts
`~/.ssh/id_rsa.pub` there; keys only, `e72-boot.sh`). The root password on the rootfs is not set (Alpine: locked); for
a password login instead: `passwd`, then `ssh-server on` (OpenSSH, `apk add openssh-server nftables` first).

## Booting into Linux automatically (dual boot)

LinuxE72 registers itself in Symbian's startup list (`private\101f875a\import\[e1000072].rsc` in
`linuxe72.sis`), so Symbian's starter runs it at every boot. That first run decides from two files on
the card and writes each decision to `E:\linux\autoboot.log`:

| File on the card | At power-on |
|---|---|
| none | nothing happens: Symbian stays (the default) |
| `E:\linux\autoboot` | after the wait, a "Boot Linux?" query: **Linux** / **Symbian**; Linux after 10 s without an answer |
| `E:\linux\autoboot` with the word `noask` (e.g. `90 noask`) | Linux without a question at every boot with this card in |
| `E:\linux\autoboot-once` | the file is deleted, then Linux boots without a question |
| `E:\linux\symbian-once` | the file is deleted, Symbian stays at this one boot, whatever the other files say |

- The package also installs `e72rec.dll`, a data recognizer that Symbian's AppArc server loads early in the
  boot: it starts LinuxE72 long before the startup list does (77-88 s after power-on). That run waits for
  the card, decides, and leaves `D:\linuxe72-decided`, so the later run from the startup list does nothing.
  Measured (2026-12-09): LinuxE72 runs 7.8 s after power-on, the image is in RAM at 14.9 s, Linux takes over
  at 16.0 s (before: 85-89 s); Wi-Fi is up about 38 s after power-on, the network registration about 89 s.
  It works only from the phone memory (C:): AppArc loads the recognizers before the card is mounted.
- `90 noask`: to get into Symbian, power on without the card (the slot is on the side) or delete the file
  from Linux (`rm /card/linux/autoboot`). A Linux that keeps resetting the phone boots again at every
  start: take the card out then.
- Right after the decision the loader reads `Image` and the dtb into RAM, then waits until Symbian
  has brought the modem up (PN_MTC answers, its state is settled at NORMAL or RF_INACTIVE), polled every
  250 ms. The number in either file (default 90) is the latest moment, in seconds after power-on: the
  boot goes on then even without an answer. With `autoboot` the question comes after this wait; choosing
  **Symbian** gives the loaded image's RAM back. `E:\boot.log` shows the wait (`autoboot:`, `modem:`).
- `autoboot-once` is for unattended tests: from Linux,
  `echo 40 > /card/linux/autoboot-once; reboot` comes back to Linux. A Linux that fails to come up
  resets the phone into Symbian, and it stays there (the file is already gone), so there is no boot loop.
- Starting LinuxE72 from the menu boots Linux at once, as before. The two are told apart by who started
  the process (checked on the phone): at boot Symbian's starter (SID `100059c9`), from the menu the menu
  app (`101f4cd2`).
- The loader also turns the radio off before the handoff (MTC RF_INACTIVE), so Symbian's offline
  profile is no longer needed: from the "General" profile the modem registered and mobile data came up,
  with the DSP idle at the handoff (clean MDI queues). Linux turns the radio on again.
- A test round trip (`autoboot-once`, `reboot`, back in Linux) takes about 1 minute.
- On the desktop: Menu → **Restart into Linux** does the same (and brings back a modem whose DSP has
  stopped); Menu → Reboot (Symbian) writes `symbian-once` first, so it stays in Symbian also with
  `90 noask` (for a RAM dump, for example); the boot after that is Linux again.
- Install LinuxE72 to the phone memory (C:): the startup item names `c:\sys\bin\…`. If the installer
  did not put the startup item into the starter's folder, the first start from the menu copies it
  there from the app's own folder. `autoboot.log` shows for every run who started it and whether the
  startup item is in place.
- In Linux, the desktop e72shell starts by itself (init, `e72_gui` in `init.sh`). "Exit to console" in its
  menu leaves it; a crash restarts it. `e72.nogui` on the kernel command line keeps the console.

## What the loader takes from Symbian by itself

Before it hands over, LinuxE72 writes what Linux needs from this phone into `E:\linux\`, once (only when
the file is missing), so no RAM dump and no PC step is needed:

| File | What | How |
|---|---|---|
| `wl1251-fw.bin`, `wl1251-nvs.bin` | WLAN firmware and calibration (Nokia's, not distributable) | from `wlanhwinit.dll` in the ROM, found by checksum (the E72's dll is another build than the E5's) |
| `e5-wlan-mac` | the phone's WLAN MAC | asked from the modem |
| `e72-audio` | the PCM buffers the DSP gave Symbian at its boot (`buffer0=<DSP address> <size>`) | `aamdaifdriver.ldd`'s table, found in RAM by the driver object; read by the sound tools (`audio/dsppcm.c`) |
| `e72-audio-none-<vtable>` | written instead of `e72-audio` when the search finds nothing, so the 128 MB scan does not run on every start; `dsppcm` then uses its built-in values | the name carries the driver vtable the loader looks for (`802dff50`), so a loader built for another firmware scans again; delete the file to force a new scan |
| `e72-time` | Symbian's clock | written last, right before the handoff |

`E:\boot.log` shows each step (`wlan:`, `audio:`, `radio:`). Checked on the phone (2026-12-07, a new card):
Wi-Fi came up on the firmware the loader took from the ROM, and the audio buffers were found.

## After writing a new card (checked 2026-12-07)

- Without `STATE=` (above): the card has a new dropbear host key, so the host warns "REMOTE HOST IDENTIFICATION
  HAS CHANGED" (remove the old line for the phone's address from `~/.ssh/known_hosts`), and Wi-Fi networks are
  not on it: `wifi '<SSID>' '<password>'` once. With `STATE=` both come from the old card.
- The first boot on a new card brought mobile data up without any reply (RX 0); after a reboot it worked.
