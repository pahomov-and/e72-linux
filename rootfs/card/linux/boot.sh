# E:\linux\boot.sh, run by e72-boot.sh at the end of every boot (output goes to dmesg as "boot.sh: ...").
# 3G boot (cell kernel + e72-3g.dtb, bootargs e5.mobile=1): the modem firmware runtime starts in the
# background between 60 and 90 s of uptime, see /card/linux/cell/e72-mobile-boot.sh and /run/e72-mobile/.
if grep -q 'e5\.mobile=1' /proc/cmdline && [ -f /card/linux/cell/e72-mobile-boot.sh ]; then
	setsid sh /card/linux/cell/e72-mobile-boot.sh </dev/null >/dev/null 2>&1 &
	echo "mobile boot started"
fi
