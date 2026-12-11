#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# ./build.sh navit: Navit (offline maps, car / bicycle / pedestrian routing) for the E72: navit/build.sh in an
# x86_64 Alpine 3.24 container, cross-compiled with clang for armhf, plus maptool for this PC (maps: navit/maps.sh).
# Runs on the host: it needs docker itself.
#   $E72_VAR/dl/src/navit-0.5.6.tar.gz      source (GitHub release v0.5.6; sha256 below, taken at the first
#                                           download: the project publishes none)
#   $E72_VAR/work/navit/{src,sysroot,b-*}   build trees, Alpine armhf sysroot (kept between runs)
#   $E72_VAR/out/gui/navit/root/            result for the phone (installed by rootfs/mkrootfs.sh)
#   $E72_VAR/out/navit-host/                maptool (x86_64 musl: runs in the same Alpine image)
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
VAR="${E72_VAR:?}"
V=0.5.6
TAR="navit-$V.tar.gz"
SHA=043688e0b34504ca4ee80fb6a80895b938eae41e4031d0977dd30c20c20f1714
W="$VAR/work/navit"
OUT="$VAR/out/gui/navit"
HOSTOUT="$VAR/out/navit-host"
IMG=alpine:3.24

mkdir -p "$VAR/dl/src" "$W/sysroot" "$OUT" "$HOSTOUT"
if [ ! -f "$VAR/dl/src/$TAR" ]; then
	curl -fL -o "$VAR/dl/src/$TAR.part" "https://github.com/navit-gps/navit/archive/refs/tags/v$V.tar.gz"
	mv "$VAR/dl/src/$TAR.part" "$VAR/dl/src/$TAR"
fi
echo "$SHA  $VAR/dl/src/$TAR" | sha256sum -c --quiet
# a fresh tree whenever the patch set changes
sum=$( (cat "$HERE"/patches/*.patch 2>/dev/null || true) | md5sum | cut -c1-32)
if [ "$(cat "$W/src/.e72-$V" 2>/dev/null)" != "$sum" ]; then
	rm -rf "$W/src" "$W/b-arm" "$W/b-host"
	mkdir -p "$W/src"
	tar -C "$W/src" --strip-components=1 -xzf "$VAR/dl/src/$TAR"
	for p in "$HERE"/patches/*.patch; do
		[ -f "$p" ] || continue
		echo "patch: ${p##*/}"
		patch -d "$W/src" -p1 -s < "$p"
	done
	echo "$sum" > "$W/src/.e72-$V"
fi
# --network host: the default bridge network had no DNS on the build host
docker run --rm --network host --platform linux/amd64 \
	-v "$W:/w" -v "$OUT:/out" -v "$HOSTOUT:/hostout" -v "$HERE:/b:ro" \
	-e HOST_UID="$(id -u)" -e HOST_GID="$(id -g)" "$IMG" sh /b/build.sh
echo ">> navit: $(du -sh "$OUT/root" | cut -f1) in $OUT/root; maptool in $HOSTOUT"
