# E:\linux\boot.sh, run by e72-boot.sh at the end of every boot (output goes to dmesg as "boot.sh: ...").
# The card's data partition (p3, exFAT "E72DATA", rootfs/sd-data.sh): maps, photos, videos on /data, readable by
# any computer. exfat.ko is a module of the cell kernel (E:\linux\cell); no p3 = no /data, all stays on /card.
if [ -b /dev/mmcblk0p3 ]; then
	mkdir -p /data
	grep -qw exfat /proc/filesystems || insmod /card/linux/cell/exfat.ko 2>/dev/null
	if mount -t exfat -o noatime,iocharset=utf8,errors=remount-ro /dev/mmcblk0p3 /data; then
		echo "data partition on /data"
	else
		echo "p3 not mounted (no exFAT, or not exfat.ko for this kernel)"
	fi
fi
# 3G boot (cell kernel + e72-3g.dtb, bootargs e5.mobile=1): the modem firmware runtime starts in the
# background between 60 and 90 s of uptime, see /card/linux/cell/e72-mobile-boot.sh and /run/e72-mobile/.
if grep -q 'e5\.mobile=1' /proc/cmdline && [ -f /card/linux/cell/e72-mobile-boot.sh ]; then
	setsid sh /card/linux/cell/e72-mobile-boot.sh </dev/null >/dev/null 2>&1 &
	echo "mobile boot started"
fi
