#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Write a Linux SD card for the Nokia E72. Runs on the HOST with sudo. WIPES THE CARD.
#
#   p1  FAT32 "E72CARD"  (Symbian E:)  Image, e72.dtb, *.sis + your Symbian files
#   p2  ext4  "e72root"                Alpine rootfs + /swapfile
#
# Symbian must be able to mount p1, otherwise it cuts the card's power and Linux
# never sees it: p1 stays FAT32, first, MBR (dos) table.
#
# usage: rootfs/mksd.sh /dev/sdX [FAT size, default 4GiB]
# env:   E72_VAR (default ../var)  SWAP_SIZE (default 1GiB, 0 = none)
set -euo pipefail
HERE="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"
VAR="$(readlink -m "${E72_VAR:-$HERE/../../var}")"
PRIVATE="$(readlink -m "${E72_PRIVATE:-$HERE/../../private}")"
OUT="$VAR/out"
TAR="$OUT/rootfs/e72-rootfs.tar.gz"
T="${1:?usage: mksd.sh /dev/sdX [FAT size]}"
FAT_SIZE="${2:-4GiB}"
SWAP_SIZE="${SWAP_SIZE:-1GiB}"

for f in "$TAR" "$OUT/Image" "$OUT/e72.dtb" "$OUT/linuxe72.sis"; do
	[ -f "$f" ] || { echo "no $f: run ./build.sh all && ./build.sh rootfs-sd first"; exit 1; }
done
grep -aq 'e6.root=/dev/mmcblk0p2' "$OUT/e72.dtb" ||
	{ echo "$OUT/e72.dtb has no e6.root=/dev/mmcblk0p2: rebuild it with ./build.sh kernel"; exit 1; }

# --- safety: whole, removable, unmounted disk, not the system disk ---
[ -b "$T" ] || { echo "$T is not a block device"; exit 1; }
name=$(basename "$(readlink -f "$T")")
[ -e "/sys/class/block/$name/partition" ] && { echo "$T is a partition; give the whole disk (e.g. /dev/sdb)"; exit 1; }
if [ "$(cat "/sys/class/block/$name/removable")" != 1 ] && [[ "$name" != mmcblk* ]]; then
	echo "$T is not removable: refusing"; exit 1
fi
root_src=$(findmnt -no SOURCE / || true)
case "$root_src" in /dev/$name*) echo "$T holds the root filesystem: refusing"; exit 1 ;; esac
p=; [[ "$name" =~ [0-9]$ ]] && p=p

lsblk -o NAME,SIZE,MODEL,LABEL,FSTYPE,MOUNTPOINT "$T"
echo
echo "EVERYTHING on $T will be erased. p1 FAT32 $FAT_SIZE (Symbian E:), p2 ext4: the rest."
read -rp "Type $name to continue: " ok
[ "$ok" = "$name" ] || { echo "cancelled"; exit 1; }

for m in $(lsblk -nro MOUNTPOINT "$T" | grep -v '^$'); do sudo umount "$m"; done

# --- partition + format ---
printf 'label: dos\nsize=%s, type=c\ntype=83\n' "$FAT_SIZE" | sudo sfdisk -q --wipe always "$T"
sudo partprobe "$T" 2>/dev/null || true
sudo udevadm settle 2>/dev/null || sleep 2
sudo mkfs.vfat -F 32 -n E72CARD "/dev/$name${p}1"
sudo mkfs.ext4 -q -F -L e72root "/dev/$name${p}2"

M=$(mktemp -d)
trap 'sudo umount "$M/fat" "$M/root" 2>/dev/null; rm -rf "$M"' EXIT
mkdir -p "$M/fat" "$M/root"

# --- p2: rootfs ---
sudo mount -o noatime "/dev/$name${p}2" "$M/root"
echo ">> rootfs → p2"
sudo tar -C "$M/root" --numeric-owner -xpzf "$TAR"
if [ "$SWAP_SIZE" != 0 ]; then
	echo ">> /swapfile $SWAP_SIZE"
	sudo fallocate -l "$SWAP_SIZE" "$M/root/swapfile"
	sudo chmod 600 "$M/root/swapfile"
	sudo mkswap "$M/root/swapfile" > /dev/null
fi

# --- p1: what Symbian / LinuxE72 need ---
sudo mount -o uid="$(id -u)",gid="$(id -g)" "/dev/$name${p}1" "$M/fat"
echo ">> Image, e72.dtb, *.sis → p1"
KERNEL="${KERNEL:-std}"
case "$KERNEL" in
	std) cp "$OUT/Image" "$OUT/e72.dtb" "$M/fat/" ;;
	cell)
		[ -s "$OUT/cell/Image" ] || { echo "no $OUT/cell/Image: run ./build.sh cell"; exit 1; }
		cp "$OUT/cell/Image" "$M/fat/Image"
		cp "$OUT/cell/e72-3g.dtb" "$M/fat/e72.dtb"
		cp "$OUT/Image" "$M/fat/Image.std"
		cp "$OUT/e72.dtb" "$M/fat/e72.dtb.std" ;;
	*) echo "KERNEL=$KERNEL: expected std or cell"; exit 1 ;;
esac
cp "$OUT"/linuxe72.sis "$OUT"/e72logs.sis "$OUT"/e72dump.sis "$M/fat/"
( cd "$M/fat" && sha256sum Image e72.dtb ) > "$M/fat/SHA256SUMS.txt"   # what is on the card (std or cell)

# --- p1: E:\linux --- the mobile runtime and the boot hook (docs/mobile.md, «На телефоне»)
echo ">> linux/boot.sh, linux/cell → p1"
L="$M/fat/linux"
mkdir -p "$L/cell"
install -m 644 "$HERE/card/linux/boot.sh" "$L/boot.sh"
( cd "$OUT/cell" && tar -cf - --exclude=Image --exclude='*.dtb' . ) | sudo tar -C "$L/cell" -xf -
[ -f "$PRIVATE/cell/imei" ] && sudo cp "$PRIVATE/cell/imei" "$L/cell/imei"
[ -f "$HOME/.ssh/id_rsa.pub" ] && sudo cp "$HOME/.ssh/id_rsa.pub" "$L/authorized_keys"

echo ">> sync (may take a minute)"
sync
sudo umount "$M/fat" "$M/root"
trap - EXIT; rm -rf "$M"
lsblk -o NAME,SIZE,LABEL,FSTYPE "$T"
echo "Done. Take the card out and put it into the phone: Symbian -> install E:\\linuxe72.sis -> LinuxE72."
