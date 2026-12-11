#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Add a data partition to a card written by mksd.sh. Runs on the HOST with sudo, the card in a card reader.
#
#   before:  p1 FAT32 (Symbian E:) | p2 ext4 rootfs: the rest of the card
#   after:   p1 FAT32 (unchanged)  | p2 ext4 rootfs: ROOT_SIZE | p3 exFAT "E72DATA": the rest, /data on the phone
#
# p1 and the start of p2 do not move: p2's file system is shrunk first (resize2fs), then its partition, and p3
# takes the space after it. exFAT: no 4 GB file limit, Windows, macOS and Linux read it as they are; Symbian does
# not (that is why p1 stays FAT32: the loader boots Linux from E:). Steps:
#   1. an image of the whole card: $E72_VAR/backup/e72-sd-<date>.img (BACKUP=0 skips it)
#   2. e2fsck -f and resize2fs on p2, then the partition table: p2 shorter, p3 (type 7) on the rest
#   3. mkfs.exfat -L E72DATA on p3, folders maps/, Images/, Videos/
#   4. the phone's side on p1: linux/boot.sh (mounts p3 on /data) and linux/cell/exfat.ko ($E72_VAR/out/cell)
#   5. the Linux camera's photos and videos (Images/IMG_*.jpg, Videos/VID_*.avi) move from p1 to p3; Symbian's
#      own files stay
#   6. the maps of $E72_VAR/out/navit-maps/*.bin go to p3's maps/ (MAPS=0 skips them)
#
# usage: rootfs/sd-data.sh /dev/sdX [root size, default 8GiB]
set -euo pipefail
HERE="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"
VAR="$(readlink -m "${E72_VAR:-$HERE/../../var}")"
T="${1:?usage: sd-data.sh /dev/sdX [root size, default 8GiB]}"
ROOT_SIZE="${2:-8GiB}"
BACKUP="${BACKUP:-1}"
MAPS="${MAPS:-1}"
KO="$VAR/out/cell/exfat.ko"
BOOTSH="$HERE/card/linux/boot.sh"

for c in sfdisk e2fsck resize2fs mkfs.exfat partprobe; do
	command -v "$c" > /dev/null || { echo "no $c on this computer (e2fsprogs, util-linux, exfatprogs)"; exit 1; }
done
[ -f "$KO" ] || { echo "no $KO: ./build.sh cell (CONFIG_EXFAT_FS=m) first"; exit 1; }
grep -q 'mmcblk0p3' "$BOOTSH" || { echo "$BOOTSH does not mount p3"; exit 1; }

# --- safety: whole, removable disk, not the system disk ---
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

# --- the card must be what mksd.sh writes: MBR, p1 FAT32, p2 ext4 to the end, nothing else ---
disk=$(cat "/sys/class/block/$name/size")	# 512-byte sectors
tbl=$(sudo sfdisk -d "$T")
field() { echo "$tbl" | sed -n "s#^$1 : .*$2= *\([0-9a-fx]*\).*#\1#p"; }
[ "$(echo "$tbl" | sed -n 's/^label: //p')" = dos ] || { echo "$T: not an MBR (dos) partition table"; exit 1; }
[ "$(echo "$tbl" | grep -c '^/dev/')" = 2 ] || { echo "$T: expected exactly two partitions (p1 FAT32, p2 ext4)"; exit 1; }
s1=$(field "$P1" start) t1=$(field "$P1" type) s2=$(field "$P2" start) n2=$(field "$P2" size) t2=$(field "$P2" type)
case "$t1" in b|c) ;; *) echo "$P1 is type $t1, not FAT32 (b/c)"; exit 1 ;; esac
[ "$t2" = 83 ] || { echo "$P2 is type $t2, not Linux (83)"; exit 1; }
[ "$(sudo blkid -o value -s TYPE "$P2")" = ext4 ] || { echo "$P2 is not ext4"; exit 1; }
[ $((s2 + n2)) -le "$disk" ] && [ $((disk - s2 - n2)) -lt 2048 ] ||
	{ echo "$P2 does not run to the end of the card (free space or something after it)"; exit 1; }

root_sectors=$(numfmt --from=auto "${ROOT_SIZE%B}") || { echo "root size $ROOT_SIZE? (e.g. 8GiB)"; exit 1; }
root_sectors=$((root_sectors / 512 / 8 * 8))	# whole 4 KiB blocks
s3=$(( (s2 + root_sectors + 2047) / 2048 * 2048 ))
n3=$((disk - s3))
[ "$n3" -ge $((1024 * 1024 * 2)) ] || { echo "less than 1 GiB would be left for p3: give a smaller root size"; exit 1; }

gib() { awk -v s="$1" 'BEGIN { printf "%.1f GiB", s * 512 / 1073741824 }'; }
lsblk -o NAME,SIZE,MODEL,LABEL,FSTYPE,MOUNTPOINT "$T"
cat <<EOF

        start       sectors     size
now:    p1 $s1  $(field "$P1" size)  $(gib "$(field "$P1" size)")  FAT32 (unchanged)
        p2 $s2  $n2  $(gib "$n2")  ext4
after:  p2 $s2  $root_sectors  $(gib "$root_sectors")  ext4 (shrunk, same start)
        p3 $s3  $n3  $(gib "$n3")  exFAT "E72DATA" (new)
EOF
[ "$BACKUP" = 0 ] || echo "First the whole card goes to an image in $VAR/backup/ ($(gib "$disk"); sparse where it is empty)."
read -rp "Type $name to continue: " ok
[ "$ok" = "$name" ] || { echo "cancelled"; exit 1; }

for m in $(lsblk -nro MOUNTPOINT "$T" | grep -v '^$'); do sudo umount "$m"; done

# --- 1. the backup ---
if [ "$BACKUP" != 0 ]; then
	mkdir -p "$VAR/backup"
	IMG="$VAR/backup/e72-sd-$(date +%Y%m%d-%H%M).img"
	avail=$(df -B512 --output=avail "$VAR/backup" | tail -1)
	[ "$avail" -gt "$disk" ] || { echo "not room for the image in $VAR/backup"; exit 1; }
	echo ">> backup → $IMG"
	sudo dd if="$T" bs=4M status=progress | dd of="$IMG" bs=4M iflag=fullblock conv=sparse status=none
	echo "$tbl" > "$IMG.sfdisk"
	echo "   (back: sudo dd if=$IMG of=$T bs=4M conv=fsync status=progress)"
fi

# --- 2. p2 smaller, p3 after it ---
echo ">> e2fsck $P2"
rc=0; sudo e2fsck -f -p "$P2" || rc=$?
[ "$rc" -lt 4 ] || { echo "e2fsck: errors it did not fix (exit $rc): nothing changed, see e2fsck -f $P2"; exit 1; }
echo ">> resize2fs $P2 → $(gib "$root_sectors")"
sudo resize2fs "$P2" "${root_sectors}s"
echo ">> partition table"
echo ",$root_sectors" | sudo sfdisk -q --no-reread --wipe-partitions never -N 2 "$T"
echo "$s3,,7" | sudo sfdisk -q --no-reread --wipe-partitions never -a "$T"
sudo partprobe "$T" 2>/dev/null || true
sudo udevadm settle 2>/dev/null || sleep 2
[ -b "$P3" ] || { sleep 2; [ -b "$P3" ] || { echo "no $P3 after the change: take the card out and in, then run mkfs.exfat -L E72DATA $P3"; exit 1; }; }
for m in $(lsblk -nro MOUNTPOINT "$T" | grep -v '^$'); do sudo umount "$m"; done	# the desktop may mount them again
sudo e2fsck -f -n "$P2" > /dev/null || { echo "e2fsck -n $P2 found problems after the change: check before using the card"; exit 1; }

# --- 3. p3 ---
echo ">> mkfs.exfat $P3"
sudo mkfs.exfat -L E72DATA "$P3" > /dev/null

M=$(mktemp -d)
# rmdir, not rm -rf: if an unmount failed, nothing is deleted through the mount point
trap 'sudo umount "$M/fat" "$M/data" 2>/dev/null; rmdir "$M/fat" "$M/data" "$M" 2>/dev/null' EXIT
mkdir -p "$M/fat" "$M/data"
sudo mount -o uid="$(id -u)",gid="$(id -g)" "$P1" "$M/fat"
sudo mount -t exfat -o uid="$(id -u)",gid="$(id -g)" "$P3" "$M/data"
mkdir -p "$M/data/maps" "$M/data/Images" "$M/data/Videos"

# --- 4. the phone's side ---
echo ">> linux/boot.sh, linux/cell/exfat.ko → p1"
mkdir -p "$M/fat/linux/cell"
cp "$BOOTSH" "$M/fat/linux/boot.sh"
cp "$KO" "$M/fat/linux/cell/exfat.ko"

# --- 5. the Linux camera's files ---
n=0
for f in "$M/fat/Images"/IMG_*.jpg "$M/fat/Videos"/VID_*.avi; do
	[ -f "$f" ] || continue
	d="$M/data/$(basename "$(dirname "$f")")"
	cp -p "$f" "$d/" && cmp -s "$f" "$d/$(basename "$f")" && rm "$f" && n=$((n + 1))
done
echo ">> $n photos / videos moved to p3"

# --- 6. maps ---
if [ "$MAPS" != 0 ]; then
	for f in "$VAR/out/navit-maps"/*.bin; do
		[ -f "$f" ] || continue
		echo ">> map $(basename "$f") ($(du -h "$f" | cut -f1))"
		cp "$f" "$M/data/maps/"
		[ -f "${f%.bin}.bbox" ] && cp "${f%.bin}.bbox" "$M/data/maps/"	# its frame (e72-navit)
	done
fi
echo ">> sync"
sync
df -h "$M/fat" "$M/data"
sudo umount "$M/fat" "$M/data"
lsblk -o NAME,SIZE,LABEL,FSTYPE "$T"
echo "done: put the card back; Linux mounts p3 on /data at boot (dmesg: \"boot.sh: data partition on /data\")"
