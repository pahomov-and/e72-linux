#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# ./build.sh browser: NetSurf for the E72 (browser/build.sh in an x86_64 Alpine 3.24 container,
# cross-compiled with clang for armhf). Runs on the host: it needs docker itself.
#   $E72_VAR/dl/src/netsurf-all-3.11.tar.gz   source (sha512 = Alpine's APKBUILD)
#   $E72_VAR/work/netsurf/{src,sysroot}        build tree, Alpine armhf sysroot (kept between runs)
#   $E72_VAR/out/gui/browser/root/            result, installed by rootfs/mkrootfs.sh
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
VAR="${E72_VAR:?}"
V=3.11
TAR="netsurf-all-$V.tar.gz"
SHA=f931687e08976ca336762587cc1ac75e45518be62b19d1d31aac3063b92b9666f8a022ff3a183e80c89404ba8ff33458b26521130e96943043085a42291ee283
W="$VAR/work/netsurf"
OUT="$VAR/out/gui/browser"
IMG=alpine:3.24

mkdir -p "$VAR/dl/src" "$W/sysroot" "$OUT"
if [ ! -f "$VAR/dl/src/$TAR" ]; then
	curl -fL -o "$VAR/dl/src/$TAR.part" "https://download.netsurf-browser.org/netsurf/releases/source-full/$TAR"
	mv "$VAR/dl/src/$TAR.part" "$VAR/dl/src/$TAR"
fi
echo "$SHA  $VAR/dl/src/$TAR" | sha512sum -c --quiet
if [ ! -f "$W/src/.unpacked-$V" ]; then
	rm -rf "$W/src"
	mkdir -p "$W/src"
	tar -C "$W/src" --strip-components=1 -xzf "$VAR/dl/src/$TAR"
	touch "$W/src/.unpacked-$V"
fi
# --network host: the default bridge network had no DNS on the build host
docker run --rm --network host --platform linux/amd64 \
	-v "$W/src:/src" -v "$W/sysroot:/sysroot" -v "$OUT:/out" -v "$HERE:/b:ro" -v "$VAR/dl/src:/dl:ro" \
	-e TARBALL="$TAR" -e HOST_UID="$(id -u)" -e HOST_GID="$(id -g)" "$IMG" sh /b/build.sh
cp "$HERE/res/SearchEngines" "$HERE/res/Choices" "$OUT/root/usr/share/netsurf/"
echo ">> browser: $(du -sh "$OUT/root" | cut -f1) in $OUT/root"
