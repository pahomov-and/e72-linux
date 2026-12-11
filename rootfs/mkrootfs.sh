#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Build the E72 SD-card rootfs as a tarball. Runs INSIDE the build container
# (scripts/build-all.sh rootfs-sd), no root needed: apk --usermode, then tar
# rewrites all owners to root.
#
#   full Alpine armhf (upstream linux/initramfs/alpine.sh ... full, packages from packages.txt)
#   + the E72 boot userland from the kernel's initramfs.list: /init, busybox, init.sh,
#     e72-* scripts, wifi, keymap, passwd ... (NOT its pruned Alpine libs: other release)
#   + the upstream E5 helpers (font, ssh-server, tailnet)
#   + overlay/ of this directory
#
# usage: mkrootfs.sh <rapuyama-linux tree> <kernel build dir> <work dir> <out tarball>
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
R="${1:?tree}"; KOUT="${2:?kernel build dir}"; W="${3:?work dir}"; OUT="${4:?out tarball}"
LIST="$KOUT/initramfs.list"
ROOT="$W/rootfs-sd-e72"
[ -f "$LIST" ] || { echo "no $LIST: build the kernel first (./build.sh kernel)"; exit 1; }

PKGS="$(sed 's/#.*//' "$HERE/packages.txt" | tr -s ' \n' ' ')"
stamp="$W/rootfs-sd-e72.pkgs"
if [ ! -e "$ROOT.done" ] || [ "$(cat "$stamp" 2>/dev/null)" != "$PKGS" ]; then
	rm -f "$ROOT.done"
	echo ">> alpine armhf: $PKGS"
	ALPINE_PKGS="$PKGS" "$R/linux/initramfs/alpine.sh" "$ROOT" full
	echo "$PKGS" > "$stamp"
else
	echo ">> alpine armhf: present ($ROOT)"
fi

# stage = alpine + our files; the alpine dir stays clean for the next run
S="$W/rootfs-sd-e72.stage"
rm -rf "$S"; cp -a "$ROOT" "$S"

# the boot userland from the initramfs list, without the pruned alpine (rootfs-e72/)
n=0
while read -r kind dst a b _ || [ -n "$kind" ]; do
	case "$kind" in
	dir)   install -d -m "$a" "$S$dst" ;;
	file)  case "$a" in */rootfs-e72/*) continue ;; esac
	       install -D -m "$b" "$a" "$S$dst"; n=$((n + 1)) ;;
	slink) # never shadow a real Alpine file (e.g. /usr/bin/ssh -> dbclient over OpenSSH)
	       { [ -e "$S$dst" ] || [ -L "$S$dst" ]; } && continue
	       ln -sfn "$a" "$S$dst" ;;
	esac
done < "$LIST"
echo ">> from initramfs.list: $n files"
# /etc/passwd: keep Alpine's (system users for daemons), take only the root line from e72-passwd
if [ -f "$ROOT/etc/passwd" ] && grep -q '^root:' "$S/etc/passwd"; then
	rootline="$(grep '^root:' "$S/etc/passwd")"
	{ echo "$rootline"; grep -v '^root:' "$ROOT/etc/passwd"; } > "$S/etc/passwd.new"
	mv "$S/etc/passwd.new" "$S/etc/passwd"; chmod 644 "$S/etc/passwd"
fi

I="$R/linux/initramfs"
install -D -m 755 "$I/e5-font.sh"    "$S/usr/bin/font"
install -D -m 755 "$I/e5-ssh.sh"     "$S/usr/bin/ssh-server"
install -D -m 755 "$I/e5-tailnet.sh" "$S/usr/bin/tailnet"
[ -d "$HERE/overlay" ] && cp -a "$HERE/overlay/." "$S/"
# the desktop (./build.sh gui), if built: e72shell + its shortcuts; `gui` starts it
G="${E72_GUI:-}"
if [ -n "$G" ] && [ -x "$G/e72shell" ]; then
	install -D -m 755 "$G/e72shell" "$S/usr/bin/e72shell"
	ln -sfn e72shell "$S/usr/bin/gui"
	install -d "$S/usr/share/e72/apps"
	install -m 644 "$G"/apps/*.desktop "$S/usr/share/e72/apps/"
	[ -f "$G/home.conf" ] && install -m 644 "$G/home.conf" "$S/usr/share/e72/home.conf"
	[ -d "$G/lang" ] && install -d "$S/usr/share/e72/lang" && install -m 644 "$G"/lang/*.lang "$S/usr/share/e72/lang/"
	[ -d "$G/fonts" ] && install -d "$S/usr/share/e72/fonts" && install -m 644 "$G"/fonts/*.psf "$G"/fonts/*.txt "$S/usr/share/e72/fonts/"
	[ -d "$G/if" ] && install -d "$S/usr/share/games/if" && install -m 644 "$G"/if/* "$S/usr/share/games/if/"
	# SDL2 with the e72fb driver (sdl/, used through e72-sdl) and freeware ScummVM games
	[ -f "$G/sdl/libSDL2-2.0.so.0" ] && install -D -m 755 "$G/sdl/libSDL2-2.0.so.0" "$S/usr/lib/e72-sdl/libSDL2-2.0.so.0"
	for d in "$G"/games/*/; do
		[ -d "$d" ] || continue
		g=$(basename "$d")
		install -d "$S/usr/share/games/scummvm/$g" && install -m 644 "$d"* "$S/usr/share/games/scummvm/$g/"
		[ -f "$G/games/$g.desktop" ] && install -m 644 "$G/games/$g.desktop" "$S/usr/share/e72/apps/"
	done
	# the browser (./build.sh browser): NetSurf with its resources, started by e72-browser
	[ -x "$G/browser/root/usr/bin/netsurf-fb" ] && cp -a "$G/browser/root/." "$S/"
	# navigation (./build.sh navit): Navit with the E72's navit.xml, started by e72-navit
	[ -x "$G/navit/root/usr/bin/navit" ] && cp -a "$G/navit/root/." "$S/"
	# C utilities (utils/); e72-lights replaces the upstream shell loop at /bin
	for b in "$G"/bin/*; do
		[ -f "$b" ] || continue
		case "${b##*/}" in e72-lights) install -m 755 "$b" "$S/bin/e72-lights" ;; *) install -m 755 "$b" "$S/usr/bin/" ;; esac
	done
	echo ">> e72shell: $(ls "$G"/apps/*.desktop | wc -l) shortcuts"
else
	echo ">> e72shell is not built (./build.sh gui): rootfs without the desktop"
fi

mkdir -p "$S/dev" "$S/proc" "$S/sys" "$S/run" "$S/root" "$S/card"
install -d -m 1777 "$S/tmp"
chmod 700 "$S/root"
# the loader and init expect busybox at /bin/busybox, /init executable
[ -x "$S/init" ] && [ -x "$S/bin/busybox" ] || { echo "rootfs: no /init or /bin/busybox"; exit 1; }

mkdir -p "$(dirname "$OUT")"
tar -C "$S" --owner=0 --group=0 --numeric-owner -czf "$OUT.part" .
mv "$OUT.part" "$OUT"
rm -rf "$S"
echo ">> $(du -h "$OUT" | cut -f1) $OUT ($(du -sh "$ROOT" | cut -f1) unpacked)"
