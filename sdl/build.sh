#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# libSDL2-2.0.so.0 for the E72 (Alpine armhf, musl) with the e72fb video driver:
# SDL2 2.32.10 (= Alpine's version, same ABI), src/video/offscreen/ replaced by
# sdl/e72fb/ (framebuffer output + evdev input), cross-built with zig cc
# (arm-linux-musleabihf, ARM1176), then the musl soname fixed for Alpine.
# Apps use it through e72-sdl (LD_LIBRARY_PATH=/usr/lib/e72-sdl), Alpine's own
# libSDL2 stays untouched.
#
# usage: build.sh <SDL2 tarball> <zig tarball> <work dir> <out dir>
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
SDLT="${1:?SDL2 tarball}"; ZIGT="${2:?zig tarball}"; W="${3:?work}"; OUT="${4:?out}"
mkdir -p "$W" "$OUT"
Z="$W/zig"
if [ ! -x "$Z/zig" ]; then
	rm -rf "$Z"; mkdir -p "$Z"
	tar -C "$Z" --strip-components=1 -xJf "$ZIGT"
fi
export ZIG_GLOBAL_CACHE_DIR="$W/zig-cache" ZIG_LOCAL_CACHE_DIR="$W/zig-cache"
T="-target arm-linux-musleabihf -mcpu=arm1176jzf_s"
mkdir -p "$W/bin"
printf '#!/bin/sh\nexec "%s/zig" cc %s "$@"\n' "$Z" "$T" > "$W/bin/zcc"
printf '#!/bin/sh\nexec "%s/zig" ar "$@"\n' "$Z" > "$W/bin/zar"
printf '#!/bin/sh\nexec "%s/zig" ranlib "$@"\n' "$Z" > "$W/bin/zranlib"
chmod +x "$W/bin/"*

S="$W/SDL2"
rm -rf "$S"; mkdir -p "$S"
tar -C "$S" --strip-components=1 -xzf "$SDLT"
cp "$HERE"/e72fb/*.c "$HERE"/e72fb/*.h "$S/src/video/offscreen/"
cd "$S"
# link against Alpine's real musl (zig 0.13's arm libc.so stub lacks the time64 symbols)
AROOT="${ALPINE_ROOT:-$W/../rootfs-sd-e72}"
ML="$AROOT/lib/ld-musl-armhf.so.1"
[ -f "$ML" ] || { echo "no $ML: build the rootfs first (./build.sh rootfs-sd)"; exit 1; }
# libtool drops a bare .so path: hand it over as -lmuslalpine (soname stays libc.musl-armhf.so.1)
mkdir -p "$W/musl"; ln -sfn "$ML" "$W/musl/libmuslalpine.so"
# export only the SDL API: zig's compiler-rt would otherwise export __aeabi_* and
# __aeabi_unwind_cpp_pr0..2, which then replace libgcc_s's for the whole process and
# break C++ exceptions in the apps (DOSBox Staging: terminate on a caught stoi)
printf '{ global: SDL_*; local: *; };\n' > "$W/sdl.ver"
CC="$W/bin/zcc" AR="$W/bin/zar" RANLIB="$W/bin/zranlib" CFLAGS="-O2 -DSDL_VIDEO_OPENGL=1" LDFLAGS="-L$W/musl -Wl,--version-script=$W/sdl.ver" LIBS="-lmuslalpine" \
./configure --host=arm-linux-musleabihf --prefix=/usr --disable-static --enable-shared \
	--enable-video-offscreen --disable-video-dummy --disable-video-x11 --disable-video-wayland \
	--disable-video-kmsdrm --disable-video-opengl --disable-video-opengles --disable-video-opengles1 \
	--disable-video-opengles2 --disable-video-vulkan --disable-video-rpi --disable-video-vivante \
	--disable-video-directfb --disable-video-metal \
	--disable-alsa --disable-pulseaudio --disable-pipewire --disable-jack --disable-sndio --disable-esd \
	--disable-arts --disable-nas --disable-libsamplerate \
	--disable-joystick --disable-haptic --disable-hidapi --disable-sensor --disable-libudev --disable-dbus \
	--disable-ime --disable-ibus --disable-fcitx --disable-video-cocoa --disable-render-d3d \
	> "$W/configure.log" 2>&1 || { tail -30 "$W/configure.log"; exit 1; }
grep -E "Video drivers|Audio drivers|Input drivers" "$W/configure.log" | head -5 || true
sed -i 's|^EXTRA_LDFLAGS = |EXTRA_LDFLAGS = -lmuslalpine |' Makefile   # configure dropped LIBS
make -j"$(nproc)" > "$W/make.log" 2>&1 || { grep -E "error|Error" "$W/make.log" | head -30; exit 1; }
L=$(ls build/.libs/libSDL2-2.0.so.0.* | head -1)
cp "$L" "$OUT/libSDL2-2.0.so.0"
# zig's musl calls itself libc.so; Alpine's is libc.musl-armhf.so.1 (the loader too)
for n in $(patchelf --print-needed "$OUT/libSDL2-2.0.so.0"); do
	case "$n" in libc.so|libc.so.*|libm.so*|libpthread.so*|libdl.so*|librt.so*) patchelf --remove-needed "$n" "$OUT/libSDL2-2.0.so.0" ;; esac
done
patchelf --print-needed "$OUT/libSDL2-2.0.so.0" | grep -qx libc.musl-armhf.so.1 || patchelf --add-needed libc.musl-armhf.so.1 "$OUT/libSDL2-2.0.so.0"
"$Z/zig" objcopy --strip-all "$OUT/libSDL2-2.0.so.0" "$OUT/libSDL2-2.0.so.0.s" 2>/dev/null && mv "$OUT/libSDL2-2.0.so.0.s" "$OUT/libSDL2-2.0.so.0" || true
patchelf --print-needed "$OUT/libSDL2-2.0.so.0"
ls -la "$OUT/libSDL2-2.0.so.0"
