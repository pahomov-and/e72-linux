#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Runs INSIDE the e72-linux-build container (see ../docker/compose.yaml).
# The steps are idempotent: downloads stay in /dl and are not fetched again,
# the prepared tree in /work is not patched again.
#
# usage: build-all.sh [all|sis|kernel|rootfs-sd|cell|gui-bench|shell|status|clean]
set -euo pipefail

DL=/dl OUT=/out WORK=/work KEYS=/keys FW=/fw E72=/e72
KSRC=/kernel                            # kernel: e72-kernel (read only), out-of-tree build
RSRC=/rapuyama                          # rapuyama-linux fork checkout, branch e72 (read only)
KB_STD="$WORK/kbuild-e72"               # the desktop kernel (e72_defconfig)
KB_CELL="$WORK/kbuild-e72-cell"         # the kernel with the modem (e72_cell_defconfig)
R="$WORK/rapuyama-linux"               # work tree: the fork checkout + submodules, builds in place
PRISTINE="$DL/git/rapuyama-linux"       # upstream clone at UP_REV: the cache of the submodules

UP_URL=https://github.com/fluffleswaffles/rapuyama-linux.git
UP_REV=2e30eb97081d9f0b42864fd720043f527add1343   # the fork's base (the E72 port was tested with it)
# the kernel submodule (linux/kernel/linux, 1.6 GB) is not needed: the kernel comes from e72-kernel
SUBS=(tools/src/ensymble tools/src/elf2e32_next
      symbian/oss.FCL.sf.os.kernelhwsrv symbian/FCL.sf.incubator.modemadaptation)

GCCE_URL='https://archive.org/download/symbian_dev/Compilers.zip/Compilers%2FGCCE%204.6.3%2Farm-2012.03-42-arm-none-symbianelf-i686-pc-linux-gnu.tar.bz2'
GCCE_SHA=b341215df8732fc0d39054b6946efb30ba1eea806adfe8fe299290d6d7c0ac74
GCCE_TAR="$DL/arm-2012.03-42-arm-none-symbianelf-i686-pc-linux-gnu.tar.bz2"
GCCE_DIR="$DL/toolchains/gcce"          # holds arm-2012.03/

BB_URL=https://busybox.net/downloads/binaries/1.31.0-defconfig-multiarch-musl/busybox-armv5l
BB="$DL/busybox-armv5l"

# LVGL (through lv_port_linux, LVGL is its submodule), pinned
LVP_URL=https://github.com/lvgl/lv_port_linux.git
LVP_REV=4f23335   # 2026-11-15, lvgl 44d46382
LVP="$DL/git/lv_port_linux"

log()  { printf '\n\033[1;36m== %s\033[0m\n' "$*"; }
die()  { printf '\033[1;31mERROR: %s\033[0m\n' "$*" >&2; exit 1; }
fetch() { # url dst: downloads only if the file is missing
	[ -s "$2" ] && { echo "   present: $2"; return 0; }
	echo "   downloading: $1"
	curl -fL --retry 3 -o "$2.part" "$1" && mv "$2.part" "$2"
}

# ---------------------------------------------------------------- kernel (e72-kernel)
# initramfs of both kernels: busybox, the upstream init + the /bin/e72-boot hook, the Alpine userland
# (e72-rootfs.sh) and the E72 scripts from linux/initramfs: the same list build-e72.sh (rapuyama-linux) wrote
gen_initramfs() { # kout
	local K="$1" I="$R/linux/initramfs" W="$R/work/rootfs-e72"
	[ -s "$BB" ] && [ -d "$W" ] || die "no busybox or rootfs-e72 (the rootfs step)"
	mkdir -p "$K"
	awk '{print} /^if grep -q e6.usbsh \/proc\/cmdline; then/ {print "\t[ -x /bin/e72-boot ] && /bin/e72-boot"}' \
		"$I/init.sh" > "$K/init.e72main"
	grep -q e72-boot "$K/init.e72main" || die "the /bin/e72-boot hook is not in init.sh"
	cat > "$K/initramfs.list" <<LIST
dir /dev 755 0 0
nod /dev/console 600 0 0 c 5 1
dir /bin 755 0 0
dir /sbin 755 0 0
dir /proc 755 0 0
dir /sys 755 0 0
dir /tmp 1777 0 0
dir /etc 755 0 0
dir /root 700 0 0
file /bin/busybox $BB 755 0 0
slink /bin/sh busybox 777 0 0
file /init $I/e72-init.sh 755 0 0
file /init.e5 $K/init.e72main 755 0 0
file /sbin/init $I/init 755 0 0
file /bin/e6sh $I/e6sh.sh 755 0 0
LIST
	(cd "$W" && find lib usr sbin etc/apk etc/ssl -path usr/share/udhcpc -prune -o -print | sort) |
	while read -r f; do
		if [ "$f" = sbin ] || [ "$f" = etc ]; then continue
		elif [ -L "$W/$f" ]; then echo "slink /$f $(readlink "$W/$f") 777 0 0"
		elif [ -d "$W/$f" ]; then echo "dir /$f $(stat -c %a "$W/$f") 0 0"
		else echo "file /$f $W/$f $(stat -c %a "$W/$f") 0 0"; fi
	done >> "$K/initramfs.list"
	cat >> "$K/initramfs.list" <<LIST
dir /usr/share/udhcpc 755 0 0
file /usr/bin/wifi $I/e5-wifi.sh 755 0 0
file /usr/share/udhcpc/default.script $I/e5-dhcp.sh 755 0 0
slink /usr/bin/ssh dbclient 777 0 0
file /etc/passwd $I/e72-passwd 644 0 0
file /bin/e72-boot $I/e72-boot.sh 755 0 0
file /bin/e72-lights $I/e72-lights.sh 755 0 0
file /bin/bat $I/e72-bat.sh 755 0 0
file /bin/kpress $I/e72-kpress.sh 755 0 0
file /bin/vib $I/e72-vib.sh 755 0 0
file /etc/e72.kmap $I/e72.kmap 644 0 0
file /etc/shells $I/e72-shells 644 0 0
LIST
}

# kernel_build <defconfig> <kout> <make targets...>: the config each time from the e72-kernel defconfig plus
# what depends on this machine: the initramfs (gen_initramfs) and the wl1251 firmware from fw/ (if present)
kernel_build() {
	local def="$1" K="$2"; shift 2
	local M=(make -C "$KSRC" O="$K" ARCH=arm CROSS_COMPILE=arm-linux-gnueabi-)
	[ -e "$KSRC/arch/arm/configs/$def" ] || die "no $def in $KSRC (is E72_KERNEL not e72-kernel?)"
	gen_initramfs "$K"
	"${M[@]}" -s "$def"
	local S=("$KSRC/scripts/config" --file "$K/.config")
	# xz: without it the Image (with the Alpine initramfs) outgrows the loader's 16 MB. Kconfig shows the
	# compression choice only with INITRAMFS_SOURCE set, so it is not in the defconfig: it is set here
	"${S[@]}" --set-str INITRAMFS_SOURCE "$K/initramfs.list" -d INITRAMFS_COMPRESSION_GZIP -e INITRAMFS_COMPRESSION_XZ
	if [ -f "$FW/ti-connectivity/wl1251-nvs.bin" ] && [ -f "$FW/ti-connectivity/wl1251-fw.bin" ]; then
		"${S[@]}" --set-str EXTRA_FIRMWARE "ti-connectivity/wl1251-fw.bin ti-connectivity/wl1251-nvs.bin" \
			--set-str EXTRA_FIRMWARE_DIR "$FW"
	fi
	"${M[@]}" -s olddefconfig
	"${M[@]}" -j"$(nproc)" "$@"
	# the E72 loader (rapuyama-linux symbian-loader boot_app.cpp, KDtbOff - KZOff) takes an Image of at most
	# 15695872 bytes, and the dtb sits 15 MB above the kernel blob: the kernel's _end (BSS included) must stay
	# below it, or clearing the BSS wipes the dtb (an early hang with no message)
	local sz; sz=$(stat -c %s "$K/arch/arm/boot/Image")
	[ "$sz" -le 15695872 ] || die "Image $sz bytes > 15695872: the E72 loader will not take it"
	# (the kernel runs at blob + 0x8000, the dtb is at blob + 0xF00000: _end - _text < 0xEF8000)
	local text end
	text=$(awk '$3 == "_text" { print $1 }' "$K/System.map")
	end=$(awk '$3 == "_end" { print $1 }' "$K/System.map")
	[ -z "$text" ] || [ -z "$end" ] || [ $((16#$end - 16#$text)) -lt $((16#ef8000)) ] ||
		die "_end - _text = $((16#$end - 16#$text)) bytes: the BSS would run over the dtb 15 MB above the kernel"
}

kernel_rev() { # the e72-kernel commit, marked when there are uncommitted changes
	git -c safe.directory="$KSRC" -C "$KSRC" describe --always --dirty --abbrev=12 2>/dev/null || echo '?'
}

# ---------------------------------------------------------------- steps
step_toolchain() {
	log "GCCE 4.6.3 (arm-none-symbianelf)"
	mkdir -p "$DL/toolchains"
	fetch "$GCCE_URL" "$GCCE_TAR"
	if [ ! -x "$GCCE_DIR/arm-2012.03/bin/arm-none-symbianelf-g++" ]; then
		echo "$GCCE_SHA  $GCCE_TAR" | sha256sum -c -
		rm -rf "$GCCE_DIR.tmp"; mkdir -p "$GCCE_DIR.tmp"
		tar -xjf "$GCCE_TAR" -C "$GCCE_DIR.tmp"
		rm -rf "$GCCE_DIR"; mv "$GCCE_DIR.tmp" "$GCCE_DIR"
	fi
	"$GCCE_DIR/arm-2012.03/bin/arm-none-symbianelf-gcc" --version | head -1
}

rapuyama_rev() { # the fork commit, marked when there are uncommitted changes
	local r; r=$(git -C "$RSRC" rev-parse --short=12 HEAD 2>/dev/null || echo '?')
	git -C "$RSRC" diff --quiet HEAD 2>/dev/null || r="$r-dirty"
	echo "$r"
}

step_sources() {
	# rapuyama-linux comes from our fork (github.com/pahomov-and/rapuyama-linux, branch e72): upstream
	# 2e30eb9 + the NathansLab E72 port + our changes, as commits. The submodules are upstream's, unchanged
	# in the fork: they come from a clone of upstream at UP_REV (cache).
	[ -d "$RSRC/.git" ] || die "no rapuyama-linux checkout at E72_RAPUYAMA ($RSRC)"
	log "submodules: rapuyama-linux upstream @ ${UP_REV:0:7}"
	if [ ! -e "$PRISTINE/.complete" ]; then
		rm -rf "$PRISTINE"; mkdir -p "$DL/git"
		git clone "$UP_URL" "$PRISTINE"
		git -C "$PRISTINE" checkout -q "$UP_REV"
		git -C "$PRISTINE" submodule update --init --depth 1 "${SUBS[@]}" ||
			git -C "$PRISTINE" submodule update --init "${SUBS[@]}"
		touch "$PRISTINE/.complete"
	else
		echo "   present: $PRISTINE"
	fi

	log "rapuyama-linux $(rapuyama_rev) -> $R"
	if [ ! -e "$R/.e72-fork" ]; then
		rm -rf "$R"; git clone -q --no-checkout "$RSRC" "$R"
		local s
		for s in "${SUBS[@]}"; do
			mkdir -p "$R/$s"
			(cd "$PRISTINE/$s" && tar --exclude=.git -cf - .) | tar -xf - -C "$R/$s"
		done
		# ensymble (a submodule, so not in the fork): run diagnostic apps on install, from the
		# NathansLab port
		patch -s -p1 -d "$R/tools/src/ensymble" < "$E72/tools/ensymble-run-on-install.patch"
		touch "$R/.e72-fork"
	fi
	# every build: the checkout's HEAD plus its uncommitted changes (like the kernel); build products
	# (untracked) stay for incremental builds
	git -C "$R" fetch -q "$RSRC" HEAD
	git -C "$R" checkout -q -f --detach FETCH_HEAD
	git -C "$RSRC" diff --binary HEAD > "$R/.e72-uncommitted.diff"
	# new files (git add -N) from the previous build are untracked here and survive the checkout:
	# git apply would refuse to create them again
	git -C "$RSRC" diff --name-only --diff-filter=A HEAD | (cd "$R" && xargs -r rm -f --)
	if [ -s "$R/.e72-uncommitted.diff" ]; then
		echo "   + uncommitted changes of the checkout"
		git -C "$R" apply "$R/.e72-uncommitted.diff"
	fi
}

step_prepare() {
	log "toolchain bridges, elf2e32_next, certificate"
	# build_app.sh looks for GCCE and elf2e32 in the tree
	mkdir -p "$R/tools/gcce" "$R/tools/bin" "$R/work"
	ln -sfn "$GCCE_DIR/arm-2012.03" "$R/tools/gcce/arm-2012.03"
	# e72-rootfs.sh / build-e72.sh take the downloads from work/dl
	[ -L "$R/work/dl" ] || { rm -rf "$R/work/dl"; ln -s "$DL" "$R/work/dl"; }

	if [ ! -x "$R/tools/bin/elf2e32_next" ]; then
		local t; t="$(mktemp -d)"
		( cd "$R/tools/src/elf2e32_next"
		  gcc -O2 -c lib/elf/elf_hash.c -o "$t/elf_hash.o"
		  g++ -O2 -fpermissive -w -include cstdint -Iinclude -Ilib/e32 -Ilib/elf -Ilib/getopt -Isrc \
		      src/*.cpp lib/*/*.cpp "$t/elf_hash.o" -o "$R/tools/bin/elf2e32_next" )
		rm -rf "$t"
	fi

	# Symbian 9.3 accepts only RSA-1024 / SHA-1 (otherwise "file corrupted")
	if [ ! -s "$KEYS/cert.pem" ] || [ ! -s "$KEYS/key_trad.pem" ]; then
		echo "   no certificate in keys/: generating a new one (RSA-1024/SHA-1)"
		openssl req -x509 -newkey rsa:1024 -sha1 -keyout "$KEYS/key_pk8.pem" -out "$KEYS/cert.pem" \
			-days 7300 -nodes -subj "/CN=rapuyama-dev"
		openssl rsa -in "$KEYS/key_pk8.pem" -out "$KEYS/key_trad.pem"   # 1.1.1 → BEGIN RSA PRIVATE KEY
		rm -f "$KEYS/key_pk8.pem"; chmod 600 "$KEYS/key_trad.pem"
	fi
	grep -q 'BEGIN RSA PRIVATE KEY' "$KEYS/key_trad.pem" || die "keys/key_trad.pem is not PKCS#1"
	install -m 644 "$KEYS/cert.pem" "$R/driver/sis/cert.pem"
	install -m 600 "$KEYS/key_trad.pem" "$R/driver/sis/key_trad.pem"
}

step_sis() {
	log "Symbian apps: linuxe72 / e72logs / e72dump"
	cd "$R/linux/stage0"
	# build_app.sh with NO_BLOBS=1 does not run make all, and e5boot_ldd.cpp includes tramp_boot.hdr
	[ -s tramp_boot.hdr ] || make tramp_boot.hdr
	# the scatter trampoline (ARM, runs with the MMU off)
	local C=arm-linux-gnueabi-
	${C}gcc -march=armv6 -marm -mfloat-abi=soft -ffreestanding -nostdlib -c ../boot/tramp_scatter.S -o tramp_scatter.o
	${C}ld -nostdlib -Ttext 0 --entry tramp_scatter tramp_scatter.o -o tramp_scatter.elf
	${C}objcopy -O binary tramp_scatter.elf tramp_scatter.bin
	{ printf "// auto-generated from tramp_scatter.bin -- do not edit\nstatic const unsigned char KTrampScatter[] = {\n"
	  od -An -v -tu1 tramp_scatter.bin | sed "s/[0-9][0-9]*/&,/g; s/^/    /"
	  printf "};\nstatic const unsigned KTrampScatterLen = sizeof(KTrampScatter);\n"; } > tramp_scatter.hdr

	# Symbian 9.3 headers for the kernel driver
	[ -d "$R/driver/stage-e5" ] || ( cd "$R" && driver/mkstage-e5.sh )

	# build_app.sh calls "podman run ... python:2.7 ensymble" -> the podman shim = the local python2
	cd "$R/linux/stage0/symbian-loader"
	(
		export PATH="$R/tools/podman-shim:$PATH"
		export STAGE="$R/driver/stage-e5" LDD_SRC=e5boot_ldd.cpp NO_BLOBS=1
		# AUTOSTART: Symbian's startup list runs LinuxE72 at every boot; it boots Linux only when
		# E:\linux\autoboot (asks, Linux after 10 s) or E:\linux\autoboot-once (no question) is there
		# REC=1: e72rec.dll, a data recognizer, starts it early in the boot (AppArc), the startup list stays as the fallback
		ENSYMBLE_NORUN=1 AUTOSTART=1 REC=1 \
		RB_DEFS="-DRB_IMAGE_BOOT -DRB_E5 -DRB_E5_ISAH -DRB_E72 -DRB_AUTOSTART -DRB_LOGPHYS=0x17000000u" \
			CAPTION=LinuxE72 ICON=../../../driver/sis/linuxe5.svg ./build_app.sh linuxe72 boot_app.cpp 0xe1000072
		RB_DEFS="-DRB_E5 -DRB_LOGPHYS=0x17000000u" CAPTION=e72logs ./build_app.sh e72logs ramread_app.cpp 0xe1000074
		RB_DEFS="-DRB_E5 -DRB_LOGPHYS=0x17000000u" CAPTION=e72dump ./build_app.sh e72dump e72dump_app.cpp 0xe1000076
	)
	for f in linuxe72 e72logs e72dump; do
		head -c4 "$R/out/$f.sis" | od -An -tx1 | grep -q '7a 1a 20 10' || die "$f.sis: not SISX"
		install -m 644 "$R/out/$f.sis" "$OUT/$f.sis"
	done
}

step_rootfs() {
	log "BusyBox + Alpine armhf userland"
	fetch "$BB_URL" "$BB"; chmod +x "$BB"
	( cd "$R/linux/initramfs" && ./e72-rootfs.sh )
}

step_kernel() {
	log "kernel e72-kernel $(kernel_rev) (e72_defconfig) + dtb"
	if [ -f "$FW/ti-connectivity/wl1251-nvs.bin" ] && [ -f "$FW/ti-connectivity/wl1251-fw.bin" ]; then
		echo "   WLAN: fw+nvs found in fw/: building them into the kernel"
	else
		echo "   WLAN: no fw/ti-connectivity/wl1251-{fw,nvs}.bin: kernel without Wi-Fi"
	fi
	kernel_build e72_defconfig "$KB_STD" Image nokia/e72.dtb nokia/e72-level.dtb
	local D="$KB_STD/arch/arm/boot/dts/nokia"
	install -m 644 "$KB_STD/arch/arm/boot/Image" "$OUT/Image"
	install -m 644 "$D/e72.dtb" "$OUT/e72.dtb"
	install -m 644 "$D/e72-level.dtb" "$OUT/e72-level.dtb"
	if grep -q '^CONFIG_EXTRA_FIRMWARE=".*wl1251' "$KB_STD/.config"; then
		touch "$OUT/.image-has-wlan-fw"
	else
		rm -f "$OUT/.image-has-wlan-fw"
	fi
}

step_collect() {
	log "artifacts -> out/"
	cd "$OUT"
	{
		echo "built:        $(date -u +%FT%TZ)"
		echo "rapuyama:     $(git -C "$R" rev-parse --short HEAD)"
		echo "kernel:       e72-kernel $(kernel_rev)"
		echo "nokia-e72:    $(git -C "$E72" rev-parse --short HEAD 2>/dev/null || echo '?')"
		echo "wlan fw:      $([ -e .image-has-wlan-fw ] && echo 'built in (the Image is private!)' || echo no)"
	} > BUILDINFO.txt
	ls -1 Image *.dtb *.sis rootfs/*.tar.gz 2>/dev/null | xargs -r sha256sum > SHA256SUMS
	cat BUILDINFO.txt; echo; ls -la "$OUT"
}

step_rootfs_sd() {
	log "rootfs for the SD card (Alpine armhf, e72-linux/rootfs)"
	[ -f "$KB_STD/initramfs.list" ] || step_kernel
	E72_GUI="$OUT/gui" /repo/rootfs/mkrootfs.sh "$R" "$KB_STD" "$WORK" "$OUT/rootfs/e72-rootfs.tar.gz"
}

step_gui_bench() {
	log "LVGL bench (gui/lvgl-bench)"
	if [ ! -e "$LVP/.complete" ]; then
		rm -rf "$LVP"; mkdir -p "$DL/git"
		git clone "$LVP_URL" "$LVP"
		git -C "$LVP" checkout -q "$LVP_REV"
		git -C "$LVP" submodule update --init --depth 1 lvgl || git -C "$LVP" submodule update --init lvgl
		touch "$LVP/.complete"
	else
		echo "   present: $LVP @ $(git -C "$LVP" rev-parse --short HEAD), lvgl $(git -C "$LVP/lvgl" rev-parse --short HEAD)"
	fi
	mkdir -p "$OUT/gui"
	for d in 16 32; do
		/repo/gui/lvgl-bench/build.sh "$LVP/lvgl" "$WORK/lvgl-bench" "$d"
		install -m 755 "$WORK/lvgl-bench/lvgl-bench-$d" "$OUT/gui/"
	done
	ls -la "$OUT/gui"
}

fetch_lvgl() {
	if [ ! -e "$LVP/.complete" ]; then
		rm -rf "$LVP"; mkdir -p "$DL/git"
		git clone "$LVP_URL" "$LVP"
		git -C "$LVP" checkout -q "$LVP_REV"
		git -C "$LVP" submodule update --init --depth 1 lvgl || git -C "$LVP" submodule update --init lvgl
		touch "$LVP/.complete"
	fi
}

step_gui() {
	log "e72shell (gui/e72shell)"
	fetch_lvgl
	# libvterm (MIT): the terminal's escape-sequence engine
	local vt=libvterm-0.3.3 vtsha=09156f43dd2128bd347cbeebe50d9a571d32c64e0cf18d211197946aff7226e0
	mkdir -p "$DL/src"
	if [ ! -f "$DL/src/$vt.tar.gz" ]; then
		curl -fL -o "$DL/src/$vt.tar.gz.part" "https://launchpad.net/libvterm/trunk/v0.3/+download/$vt.tar.gz"
		mv "$DL/src/$vt.tar.gz.part" "$DL/src/$vt.tar.gz"
	fi
	echo "$vtsha  $DL/src/$vt.tar.gz" | sha256sum -c --quiet
	[ -d "$WORK/$vt" ] || tar -C "$WORK" -xzf "$DL/src/$vt.tar.gz"
	/repo/gui/e72shell/build.sh "$LVP/lvgl" "$WORK/$vt" "$WORK/e72shell"
	# small terminal fonts: X11 misc-fixed 5x8 / 6x10 (public domain, ISO10646 BDF) -> PSF2
	local ff=font-misc-misc-1.1.3 ffsha=79abe361f58bb21ade9f565898e486300ce1cc621d5285bec26e14b6a8618fed
	if [ ! -f "$DL/src/$ff.tar.xz" ]; then
		curl -fL -o "$DL/src/$ff.tar.xz.part" "https://www.x.org/releases/individual/font/$ff.tar.xz"
		mv "$DL/src/$ff.tar.xz.part" "$DL/src/$ff.tar.xz"
	fi
	echo "$ffsha  $DL/src/$ff.tar.xz" | sha256sum -c --quiet
	[ -d "$WORK/$ff" ] || tar -C "$WORK" -xJf "$DL/src/$ff.tar.xz"
	# the larger terminal fonts: Terminus (SIL OFL 1.1) from its BDF source, 1356 glyphs; Alpine's
	# font-terminus has only the 256/512-glyph console cut (no « » „ “ … № €)
	local tf=terminus-font-4.49.1 tfsha=d961c1b781627bf417f9b340693d64fc219e0113ad3a3af1a3424c7aa373ef79
	if [ ! -f "$DL/src/$tf.tar.gz" ]; then
		curl -fL -o "$DL/src/$tf.tar.gz.part" "https://downloads.sourceforge.net/project/terminus-font/terminus-font-4.49/$tf.tar.gz"
		mv "$DL/src/$tf.tar.gz.part" "$DL/src/$tf.tar.gz"
	fi
	echo "$tfsha  $DL/src/$tf.tar.gz" | sha256sum -c --quiet
	[ -d "$WORK/$tf" ] || tar -C "$WORK" -xzf "$DL/src/$tf.tar.gz"
	# Zork I-III story files: MIT (Microsoft, 2025), github.com/historicalsource/zorkN COMPILED/
	mkdir -p "$DL/src/zork" "$OUT/gui/if"
	local z zsha
	for z in zork1:37084966477dff679282de42974b2077156b1bd68fad92a65d4ea94d8eb64d79 \
	         zork2:3ae7d5558943e9721f3e4b273c8a7faec1a03a604e1ae4ee1cde472c21cb24ac \
	         zork3:b637a242865d059890184164ce8dec28554cc80901dcbf26c740b2d1ed0d4eb8; do
		zsha=${z#*:}; z=${z%%:*}
		[ -f "$DL/src/zork/$z.z3" ] || curl -fL -o "$DL/src/zork/$z.z3" "https://raw.githubusercontent.com/historicalsource/$z/master/COMPILED/$z.z3"
		[ -f "$DL/src/zork/$z-LICENSE" ] || curl -fL -o "$DL/src/zork/$z-LICENSE" "https://raw.githubusercontent.com/historicalsource/$z/master/LICENSE"
		echo "$zsha  $DL/src/zork/$z.z3" | sha256sum -c --quiet
		cp "$DL/src/zork/$z.z3" "$DL/src/zork/$z-LICENSE" "$OUT/gui/if/"
	done
	# system utilities in C (rule: nothing on the phone in python, no forking shell loops)
	mkdir -p "$OUT/gui/bin"
	for c in /repo/utils/*.c; do
		arm-linux-gnueabi-gcc -Os -static -march=armv6 -mtune=arm1176jzf-s -mfpu=vfp -mfloat-abi=softfp \
			-Wall -Wextra -o "$OUT/gui/bin/$(basename "$c" .c)" "$c" -lm
		arm-linux-gnueabi-strip "$OUT/gui/bin/$(basename "$c" .c)"
	done
	ls -la "$OUT/gui/bin"
	mkdir -p "$OUT/gui/fonts"
	for s in 4x6 5x8 6x10; do python3 /repo/gui/e72shell/fonts/bdf2psf.py "$WORK/$ff/$s.bdf" "$OUT/gui/fonts/fixed-$s.psf"; done
	for s in 6x12:12 8x14:14 8x16:16; do
		python3 /repo/gui/e72shell/fonts/bdf2psf.py "$WORK/$tf/ter-u${s#*:}n.bdf" "$OUT/gui/fonts/terminus-${s%:*}.psf"
	done
	install -m 644 "$WORK/$tf/OFL.TXT" "$OUT/gui/fonts/terminus-OFL.txt"
	mkdir -p "$OUT/gui/apps"
	install -m 755 "$WORK/e72shell/e72shell" "$OUT/gui/"
	install -m 644 /repo/gui/e72shell/apps/*.desktop "$OUT/gui/apps/"
	install -m 644 /repo/gui/e72shell/home.conf "$OUT/gui/"
	mkdir -p "$OUT/gui/lang" && install -m 644 /repo/gui/e72shell/lang/*.lang "$OUT/gui/lang/"   # interface languages
}

# SDL2 with the e72fb framebuffer driver (sdl/), for ScummVM / DOSBox from Alpine
step_sdl() {
	log "SDL2 e72fb (sdl/)"
	local sdl=SDL2-2.32.10.tar.gz sdlsha=5f5993c530f084535c65a6879e9b26ad441169b3e25d789d83287040a9ca5165
	local zig=zig-linux-x86_64-0.13.0.tar.xz zigsha=d45312e61ebcc48032b77bc4cf7fd6915c11fa16e4aad116b66c9468211230ea
	mkdir -p "$DL/src"
	[ -f "$DL/src/$sdl" ] || curl -fL -o "$DL/src/$sdl" "https://github.com/libsdl-org/SDL/releases/download/release-2.32.10/$sdl"
	[ -f "$DL/src/$zig" ] || curl -fL -o "$DL/src/$zig" "https://ziglang.org/download/0.13.0/$zig"
	echo "$sdlsha  $DL/src/$sdl" | sha256sum -c --quiet
	echo "$zigsha  $DL/src/$zig" | sha256sum -c --quiet
	/repo/sdl/build.sh "$DL/src/$sdl" "$DL/src/$zig" "$WORK/sdl" "$OUT/gui/sdl"
	# freeware ScummVM games from Debian main (CD / talkie versions, data only; licences
	# allow distribution in a Linux distribution with their readme): sky = Beneath a Steel
	# Sky 1.2, queen = Flight of the Amazon Queen 1.1 talkie. sha256 = Debian trixie's index
	local g deb dsha src
	rm -rf "$OUT/gui/games"; mkdir -p "$OUT/gui/games" "$DL/src/scummvm"
	for g in "sky:b/beneath-a-steel-sky/beneath-a-steel-sky_0.0372-9_all.deb:492550d0358469583050cfcc3c9bb8f319f3cfc43d79db5ca4a2cf07fbe17020:beneath-a-steel-sky" \
	         "queen:f/flight-of-the-amazon-queen/flight-of-the-amazon-queen_1.0.0-11_all.deb:234beaf4e576006068b5bd3e85e153a3cc97cd78d7927e33284d675fda392c8a:flight-of-the-amazon-queen"; do
		IFS=: read -r gid deb dsha src <<<"$g"
		[ -f "$DL/src/scummvm/${deb##*/}" ] || curl -fL -o "$DL/src/scummvm/${deb##*/}" "https://deb.debian.org/debian/pool/main/$deb"
		echo "$dsha  $DL/src/scummvm/${deb##*/}" | sha256sum -c --quiet
		rm -rf "$WORK/deb-$gid"; mkdir -p "$WORK/deb-$gid" "$OUT/gui/games/$gid"
		(cd "$WORK/deb-$gid" && ar x "$DL/src/scummvm/${deb##*/}" && tar xJf data.tar.xz)
		cp "$WORK/deb-$gid/usr/share/scummvm/$src/"* "$OUT/gui/games/$gid/"
		zcat "$WORK/deb-$gid/usr/share/doc/$src/readme.txt.gz" > "$OUT/gui/games/$gid/readme.txt"
		cp "$WORK/deb-$gid/usr/share/doc/$src/copyright" "$OUT/gui/games/$gid/copyright"
		cp "/repo/sdl/games/$gid.desktop" "$OUT/gui/games/"
		rm -rf "$WORK/deb-$gid"
		echo "   $gid: $(du -sh "$OUT/gui/games/$gid" | cut -f1)"
	done
}

step_cell() {
	# mobile network (and sound): the ISASW modem firmware runs under Linux in a userspace runtime
	# (upstream E5 e5rt + the NathansLab E72 port, cell/). Our ISASW 091.003 passes all 88 byte
	# checks of their fw 091.004 (docs/isasw-e72-map.md). A separate kernel (VMSPLIT_3G25, Phonet,
	# ISI, MDI, the SIM bridge; e72_cell_defconfig from e72-kernel): the normal kernel is untouched.
	log "mobile network: cell kernel (e72-kernel $(kernel_rev)), e72rt, modules"
	local S="$R/linux/e5-cell" C="$OUT/cell"
	local KB="$KB_CELL"
	mkdir -p "$C"
	kernel_build e72_cell_defconfig "$KB" Image modules nokia/e72-cell.dtb
	install -m 644 "$KB/arch/arm/boot/Image" "$C/Image"
	install -m 644 "$KB/arch/arm/boot/dts/nokia/e72-cell.dtb" "$C/e72-cell.dtb"
	# e72-3g.dtb: the same dtb with e5.mobile=1 added to bootargs
	cp "$C/e72-cell.dtb" "$C/e72-3g.dtb"
	fdtput -t s "$C/e72-3g.dtb" /chosen bootargs "$(fdtget -t s "$C/e72-cell.dtb" /chosen bootargs) e5.mobile=1"
	install -m 644 "$KB/drivers/misc/rapuyama_sim.ko" "$C/"
	# the ACodec clock for sound (e72-kernel drivers/soc/rapuyama/acodec-clock.c, CONFIG_RAPUYAMA_ACODEC_CLOCK=m)
	install -m 644 "$KB/drivers/soc/rapuyama/rapuyama-acodec-clock.ko" "$C/"
	mkdir -p "$C/snd" && install -m 644 "$KB/drivers/soc/rapuyama/rapuyama-acodec-clock.ko" "$C/snd/"
	# runtime and utilities: static, gcc armel (like the upstream build for qemu; no clang in the container)
	local CC=(arm-linux-gnueabi-gcc -static -fno-pie -no-pie -O2 -march=armv6kz -marm -Wall)
	"${CC[@]}" -I "$S/sim" -DE72_FW091004 -pthread -o "$C/e72rt" "$S/sim/e5rt-sim.c" "$S/sim/sim_runtime.c" \
		"$S/sim/os_timer_runtime.c" "$S/sim/identity_runtime.c" "$S/sim/kasumi_runtime.c" "$S/sim/meas_tap.c" \
		"$S/sim/e72rr.c" "$S/sim/gps_runtime.c"   # e72rr.c: flight recorder (cell/0016); gps_runtime.c: the GPS
	for p in pnping e5gprs; do "${CC[@]}" -o "$C/$p" "$S/$p.c"; done
	# sound (audio/: ours, GPL-2.0, the E6 audio.c protocol): e72pcm, the PCM test through the DSP ring that
	# e72shell's Sound test runs; e72-audiod, ALSA (snd-aloop) -> the DSP ring, started by
	# utils/e72-audio-start.sh with the sound modules below
	local A=/repo/audio
	"${CC[@]}" -Wno-address-of-packed-member -o "$C/e72pcm" "$A/e72pcm.c" "$A/dsppcm.c" -lm
	"${CC[@]}" -Wno-address-of-packed-member -o "$C/e72-audiod" "$A/e72-audiod.c" "$A/dsppcm.c"
	mkdir -p "$C/snd"
	install -m 644 "$KB/sound/soundcore.ko" "$KB/sound/core/snd.ko" "$KB/sound/core/snd-timer.ko" \
		"$KB/sound/core/snd-pcm.ko" "$KB/sound/drivers/snd-aloop.ko" "$C/snd/"
	install -m 755 /repo/utils/e72-audio-start.sh "$C/"
	# the camera (omap3isp + ccs and the media core, CONFIG_VIDEO_OMAP3/CCS=m): the modules of this very
	# build only (CMA changes struct device and nothing checks module ABI here) -> /card/linux/cam
	rm -rf "$C/cam"; mkdir -p "$C/cam"
	local o
	for o in $(grep '^drivers/media/' "$KB/modules.order"); do
		arm-linux-gnueabi-strip --strip-debug -o "$C/cam/$(basename "${o%.o}.ko")" "$KB/${o%.o}.ko"
	done
	# for replaying flight recordings: every e72rt build is kept by the md5 of its stripped version
	# ($OUT/cell-debug/<md5>/e72rt and e72rt.unstripped). Only the stripped one runs: the .text CRC in a
	# recording covers the ELF header page. gdb symbols come from the unstripped one (`symbol-file`). This
	# is not copied to the card; the md5 of the recorded e72rt is in rec/NNN/meta.txt
	local dbg="$OUT/cell-debug" m
	mkdir -p "$dbg"
	cp "$C/e72rt" "$dbg/e72rt.unstripped.tmp"
	arm-linux-gnueabi-strip "$C/e72rt" "$C/pnping" "$C/e5gprs" "$C/e72pcm" "$C/e72-audiod"
	m=$(md5sum < "$C/e72rt" | cut -c1-32)
	mkdir -p "$dbg/$m"
	mv "$dbg/e72rt.unstripped.tmp" "$dbg/$m/e72rt.unstripped"
	cp "$C/e72rt" "$dbg/$m/e72rt"
	# e72mem.ko: modem memory windows (debugfs), from the same kernel build
	local M="$WORK/e72mem"
	rm -rf "$M"; mkdir -p "$M"; cp "$S"/e72mem/* "$M/"
	make -C "$KSRC" O="$KB" ARCH=arm CROSS_COMPILE=arm-linux-gnueabi- M="$M" KBUILD_MODPOST_WARN=1 modules
	install -m 644 "$M/e72mem.ko" "$C/"
	# exFAT (CONFIG_EXFAT_FS=m): the card's data partition p3, mounted on /data by E:\linux\boot.sh
	arm-linux-gnueabi-strip --strip-debug -o "$C/exfat.ko" "$KB/fs/exfat/exfat.ko"
	install -m 755 "$S/e72-mobile-boot.sh" "$C/"   # the modem boot script
	install -m 644 "$S/e72-rec-stop.sh" "$C/"      # flight recorder stop (sourced)
	ls -la "$C"
}

step_status() {
	echo "GCCE:       $([ -x "$GCCE_DIR/arm-2012.03/bin/arm-none-symbianelf-g++" ] && echo yes || echo no)"
	echo "sources:    $([ -e "$PRISTINE/.complete" ] && echo yes || echo no)  ($PRISTINE)"
	echo "tree:       $([ -e "$R/.e72-fork" ] && echo prepared || echo no)  ($R, from rapuyama-linux $(rapuyama_rev))"
	echo "kernel:     e72-kernel $(kernel_rev)  ($KSRC)"
	echo "busybox:    $([ -s "$BB" ] && echo yes || echo no)"
	echo "rootfs:     $([ -e "$R/work/rootfs-e72.pruned" ] && echo built || echo no)"
	echo "keys:       $([ -s "$KEYS/cert.pem" ] && echo yes || echo no)"
	echo "wlan fw:    $([ -f "$FW/ti-connectivity/wl1251-nvs.bin" ] && echo yes || echo no)"
	echo "out/:"; ls -la "$OUT"
}

# ---------------------------------------------------------------- main
case "${1:-all}" in
	all)    step_toolchain; step_sources; step_prepare; step_sis; step_rootfs; step_kernel; step_rootfs_sd; step_collect ;;
	sis)    step_toolchain; step_sources; step_prepare; step_sis; step_collect ;;
	kernel) step_sources; step_prepare; step_rootfs; step_kernel; step_collect ;;
	gui-bench) step_gui_bench ;;
	gui)    step_gui ;;
	sdl)    step_sdl ;;
	cell)   step_sources; step_prepare; step_rootfs; step_cell ;;
	rootfs-sd) step_sources; step_prepare; step_rootfs; step_kernel; step_gui; step_rootfs_sd; step_sdl; step_rootfs_sd; step_collect ;;   # sdl links against the rootfs' musl
	shell)  shift || true; cd "$WORK"; exec bash "$@" ;;
	status) step_status ;;
	clean)  log "removing $R (dl/ and out/ stay)"; rm -rf "$R" ;;
	*)      sed -n 2,8p "$0"; exit 1 ;;
esac
