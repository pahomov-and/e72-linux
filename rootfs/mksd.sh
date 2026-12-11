#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Write a Linux SD card for the Nokia E72. Runs on the HOST with sudo. WIPES THE CARD.
#
#   p1  FAT32 "E72CARD"  (Symbian E:, /card)  Image, e72.dtb, *.sis, linux/ + your Symbian files
#   p2  ext4  "e72root"  (/)                  Alpine rootfs + /swapfile
#   p3  exFAT "E72DATA"  (/data)              maps/ (Navit), Images/ and Videos/ (the camera): the rest of the
#                                             card, readable by any computer (no 4 GB file limit)
#
# Symbian must be able to mount p1, otherwise it cuts the card's power and Linux
# never sees it: p1 stays FAT32, first, MBR (dos) table. Symbian does not read exFAT.
#
# usage: rootfs/mksd.sh /dev/sdX [FAT size, default 4GiB]
# env:   E72_VAR (default ../var)  SWAP_SIZE (default 1GiB, 0 = none)
#        ROOT_SIZE  p2's size (default 8GiB); "all": p2 takes the rest, no p3 (the layout before 2026-12-11)
#        KERNEL     cell (default) or std: which kernel boots. cell: the phone (the modem: calls, SMS, mobile
#                   data, GPS; sound, the camera, CPU speed, exfat.ko for p3), the std one goes along as
#                   Image.std / e72.dtb.std; std: Wi-Fi only, none of these
#        MAPS       1 (default): $E72_VAR/out/navit-maps/*.bin to p3's maps/; 0: none
#        STATE      a folder of tools/e72-state.sh save: the old card's settings and data onto this one
set -euo pipefail
HERE="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"
VAR="$(readlink -m "${E72_VAR:-$HERE/../../var}")"
PRIVATE="$(readlink -m "${E72_PRIVATE:-$HERE/../../private}")"
OUT="$VAR/out"
TAR="$OUT/rootfs/e72-rootfs.tar.gz"
T="${1:?usage: mksd.sh /dev/sdX [FAT size]}"
FAT_SIZE="${2:-4GiB}"
SWAP_SIZE="${SWAP_SIZE:-1GiB}"
ROOT_SIZE="${ROOT_SIZE:-8GiB}"
KERNEL="${KERNEL:-cell}"
MAPS="${MAPS:-1}"
STATE="${STATE:-}"

for f in "$TAR" "$OUT/Image" "$OUT/e72.dtb" "$OUT/linuxe72.sis"; do
	[ -f "$f" ] || { echo "no $f: run ./build.sh all && ./build.sh rootfs-sd first"; exit 1; }
done
grep -aq 'e6.root=/dev/mmcblk0p2' "$OUT/e72.dtb" ||
	{ echo "$OUT/e72.dtb has no e6.root=/dev/mmcblk0p2: rebuild it with ./build.sh kernel"; exit 1; }
case "$KERNEL" in
	std) ;;
	cell) [ -s "$OUT/cell/Image" ] || { echo "no $OUT/cell/Image: run ./build.sh cell"; exit 1; } ;;
	*) echo "KERNEL=$KERNEL: expected std or cell"; exit 1 ;;
esac
DATA=1
[ "$ROOT_SIZE" = all ] && DATA=0
if [ "$DATA" = 1 ]; then
	command -v mkfs.exfat > /dev/null || { echo "no mkfs.exfat on this computer (exfatprogs), or ROOT_SIZE=all"; exit 1; }
	[ -f "$OUT/cell/exfat.ko" ] || echo "note: no $OUT/cell/exfat.ko (./build.sh cell): the phone will not mount p3"
fi
if [ -n "$STATE" ]; then
	[ -f "$STATE/rootfs.tar" ] && [ -f "$STATE/card.tar" ] || { echo "STATE=$STATE: no rootfs.tar / card.tar"; exit 1; }
fi

# --- safety: whole, removable, unmounted disk, not the system disk ---
[ -b "$T" ] || { echo "$T is not a block device"; exit 1; }
name=$(basename "$(readlink -f "$T")")
[ -e "/sys/class/block/$name/partition" ] && { echo "$T is a partition; give the whole disk (e.g. /dev/sdb)"; exit 1; }
if [ "$(cat "/sys/class/block/$name/removable")" != 1 ] && [[ "$name" != mmcblk* ]]; then
	echo "$T is not removable: refusing"; exit 1
fi
root_src=$(findmnt -no SOURCE / || true)
case "$root_src" in /dev/$name*) echo "$T holds the root filesystem: refusing"; exit 1 ;; esac
T="/dev/$name"
p=; [[ "$name" =~ [0-9]$ ]] && p=p
P1="/dev/$name${p}1" P2="/dev/$name${p}2" P3="/dev/$name${p}3"

lsblk -o NAME,SIZE,MODEL,LABEL,FSTYPE,MOUNTPOINT "$T"
echo
if [ "$DATA" = 1 ]; then
	echo "EVERYTHING on $T will be erased. p1 FAT32 $FAT_SIZE (Symbian E:), p2 ext4 $ROOT_SIZE (rootfs),"
	echo "p3 exFAT: the rest (/data). Kernel: $KERNEL.${STATE:+ State from $STATE.}"
else
	echo "EVERYTHING on $T will be erased. p1 FAT32 $FAT_SIZE (Symbian E:), p2 ext4: the rest. Kernel: $KERNEL."
fi
read -rp "Type $name to continue: " ok
[ "$ok" = "$name" ] || { echo "cancelled"; exit 1; }

for m in $(lsblk -nro MOUNTPOINT "$T" | grep -v '^$'); do sudo umount "$m"; done

# --- partition + format ---
if [ "$DATA" = 1 ]; then
	printf 'label: dos\nsize=%s, type=c\nsize=%s, type=83\ntype=7\n' "$FAT_SIZE" "$ROOT_SIZE" | sudo sfdisk -q --wipe always "$T"
else
	printf 'label: dos\nsize=%s, type=c\ntype=83\n' "$FAT_SIZE" | sudo sfdisk -q --wipe always "$T"
fi
sudo partprobe "$T" 2>/dev/null || true
sudo udevadm settle 2>/dev/null || sleep 2
for m in $(lsblk -nro MOUNTPOINT "$T" | grep -v '^$'); do sudo umount "$m"; done	# the desktop may mount them
sudo mkfs.vfat -F 32 -n E72CARD "$P1"
sudo mkfs.ext4 -q -F -L e72root "$P2"
[ "$DATA" = 1 ] && sudo mkfs.exfat -L E72DATA "$P3" > /dev/null

M=$(mktemp -d)
# rmdir, not rm -rf: if an unmount failed, nothing is deleted through the mount point
trap 'sudo umount "$M/fat" "$M/root" "$M/data" 2>/dev/null; rmdir "$M/fat" "$M/root" "$M/data" "$M" 2>/dev/null' EXIT
mkdir -p "$M/fat" "$M/root" "$M/data"

# --- p2: rootfs ---
sudo mount -o noatime "$P2" "$M/root"
echo ">> rootfs → p2"
sudo tar -C "$M/root" --numeric-owner -xpzf "$TAR"
if [ "$SWAP_SIZE" != 0 ]; then
	echo ">> /swapfile $SWAP_SIZE"
	sudo fallocate -l "$SWAP_SIZE" "$M/root/swapfile"
	sudo chmod 600 "$M/root/swapfile"
	sudo mkswap "$M/root/swapfile" > /dev/null
fi
if [ -n "$STATE" ]; then
	echo ">> state: settings, home, /var/lib → p2"
	sudo tar -C "$M/root" --numeric-owner -xpf "$STATE/rootfs.tar"
fi

# --- p1: what Symbian / LinuxE72 need ---
sudo mount -o uid="$(id -u)",gid="$(id -g)",utf8 "$P1" "$M/fat"
echo ">> Image, e72.dtb, *.sis → p1"
case "$KERNEL" in
	std) cp "$OUT/Image" "$OUT/e72.dtb" "$M/fat/" ;;
	cell)
		cp "$OUT/cell/Image" "$M/fat/Image"
		cp "$OUT/cell/e72-3g.dtb" "$M/fat/e72.dtb"
		cp "$OUT/Image" "$M/fat/Image.std"
		cp "$OUT/e72.dtb" "$M/fat/e72.dtb.std" ;;
esac
cp "$OUT"/linuxe72.sis "$OUT"/e72logs.sis "$OUT"/e72dump.sis "$M/fat/"
( cd "$M/fat" && sha256sum Image e72.dtb ) > "$M/fat/SHA256SUMS.txt"   # what is on the card (std or cell)

# --- p1: E:\linux --- the mobile runtime and the boot hook (docs/mobile.md, «На телефоне»)
echo ">> linux/boot.sh, linux/cell → p1"
L="$M/fat/linux"
mkdir -p "$L/cell"
install -m 644 "$HERE/card/linux/boot.sh" "$L/boot.sh"
( cd "$OUT/cell" && tar -cf - --exclude=Image --exclude='*.dtb' . ) | tar -C "$L/cell" -xf -
[ -f "$PRIVATE/cell/imei" ] && cp "$PRIVATE/cell/imei" "$L/cell/imei"
[ -f "$HOME/.ssh/id_rsa.pub" ] && cp "$HOME/.ssh/id_rsa.pub" "$L/authorized_keys"
if [ -n "$STATE" ]; then
	# Wi-Fi networks, ssh host keys and keys, autoboot, what the loader took from Symbian, Symbian's folders
	echo ">> state: linux/ settings, Symbian's folders → p1"
	tar -C "$M/fat" --no-same-owner --no-same-permissions -xf "$STATE/card.tar"
fi

# --- p3: data ---
if [ "$DATA" = 1 ]; then
	sudo mount -t exfat -o uid="$(id -u)",gid="$(id -g)" "$P3" "$M/data"
	mkdir -p "$M/data/maps" "$M/data/Images" "$M/data/Videos"
	need=$( (du -cb "$OUT/navit-maps"/*.bin 2>/dev/null || echo 0) | tail -1 | cut -f1)
	free=$(df -B1 --output=avail "$M/data" | tail -1)
	if [ "$MAPS" != 0 ] && [ "$need" -gt "$((free - 64 * 1024 * 1024))" ]; then
		echo "note: the maps ($((need >> 20)) MiB) do not fit p3 ($((free >> 20)) MiB free): not copied (a smaller ROOT_SIZE?)"
		MAPS=0
	fi
	if [ "$MAPS" != 0 ]; then
		for f in "$OUT/navit-maps"/*.bin; do
			[ -f "$f" ] || continue
			echo ">> map $(basename "$f") ($(du -h "$f" | cut -f1)) → p3"
			cp "$f" "$M/data/maps/"
			[ -f "${f%.bin}.bbox" ] && cp "${f%.bin}.bbox" "$M/data/maps/"	# its frame (e72-navit)
		done
	fi
	if [ -n "$STATE" ] && [ -f "$STATE/media.tar" ]; then
		echo ">> state: the camera's photos and videos → p3"
		tar -C "$M/data" --no-same-owner --no-same-permissions -xf "$STATE/media.tar"
	fi
fi

echo ">> sync (may take a minute)"
sync
df -h "$M/fat" "$M/root" $([ "$DATA" = 1 ] && echo "$M/data")
sudo umount "$M/fat" "$M/root"
[ "$DATA" = 1 ] && sudo umount "$M/data"
trap - EXIT; rmdir "$M/fat" "$M/root" "$M/data" "$M"
lsblk -o NAME,SIZE,LABEL,FSTYPE "$T"
echo "Done. Take the card out and put it into the phone: Symbian -> install E:\\linuxe72.sis -> LinuxE72."
