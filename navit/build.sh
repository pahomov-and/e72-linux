#!/bin/sh
# SPDX-License-Identifier: MIT
# Navit 0.5.6 for the E72, inside an x86_64 Alpine 3.24 container (navit/make.sh):
#   /w/src       the source (patched)       /w/sysroot  Alpine 3.24 armhf with the -dev packages, made once
#   /w/b-arm     the phone's build tree     /w/b-host   maptool's build tree (this PC)
#   /out/root    result for the phone       /hostout    maptool
#   /b           this directory
# The phone's Navit: SDL graphics (SDL 1.2 through sdl12-compat, as NetSurf: our e72fb SDL2, e72-sdl), the
# internal GUI, FreeType text, binfile maps, NMEA from a file or device (vehicle/file: /dev/gps0 of e72-gps -d),
# speech through a command (speech/cmdline: espeak-ng). Cross compiler: clang --target=armv6-alpine-linux-musleabihf.
# Code of 2021 for today's compilers: implicit declarations and pointer mismatches stay warnings; the CMake
# files ask for policies before 3.5. With the 3.5 policies CMake no longer exports the program's symbols by itself
# (CMP0065), and the plugins need them: CMAKE_ENABLE_EXPORTS.
set -eu
trap 'chown -R "${HOST_UID:-0}:${HOST_GID:-0}" /w /out /hostout' EXIT
T=armv6-alpine-linux-musleabihf
REPO=https://dl-cdn.alpinelinux.org/alpine/v3.24
apk add --no-cache clang lld llvm build-base cmake samurai pkgconf gettext gettext-dev glib-dev protobuf-c-dev zlib-dev \
	libxslt rsvg-convert coreutils >/dev/null

if [ ! -f /w/sysroot/.done ]; then
	apk --arch armhf --root /w/sysroot --initdb --allow-untrusted --no-scripts --no-cache \
		-X "$REPO/main" -X "$REPO/community" add musl-dev gcc libgcc glib-dev sdl12-compat-dev sdl_image-dev \
		freetype-dev fontconfig-dev libpng-dev zlib-dev gettext-dev
	sed -i -E 's#^(prefix|exec_prefix|libdir|includedir)=/usr#\1=/w/sysroot/usr#' \
		/w/sysroot/usr/lib/pkgconfig/*.pc /w/sysroot/usr/share/pkgconfig/*.pc 2>/dev/null || true
	touch /w/sysroot/.done
fi
# C++: the project declares it (CMake tests it), no part we build uses it
[ -e /w/sysroot/usr/lib/libstdc++.so ] || apk --arch armhf --root /w/sysroot --allow-untrusted --no-scripts --no-cache \
	-X "$REPO/main" -X "$REPO/community" add libstdc++-dev >/dev/null

COMPAT="-Wno-error=implicit-function-declaration -Wno-error=incompatible-pointer-types -Wno-error=int-conversion -Wno-error=implicit-int"

# maptool for this PC (64 bit only, as Navit wants)
mkdir -p /w/b-host
cmake -S /w/src -B /w/b-host -G Ninja -DCMAKE_POLICY_VERSION_MINIMUM=3.5 -DCMAKE_BUILD_TYPE=Release \
	-DCMAKE_C_FLAGS="$COMPAT" -DSAMPLE_MAP=n -DBUILD_MAPTOOL=y >/w/b-host.cmake.log 2>&1 || { tail -30 /w/b-host.cmake.log; exit 1; }
cmake --build /w/b-host --target maptool
cp /w/b-host/navit/maptool/maptool /hostout/
ls -la /hostout/maptool

# the phone's Navit
cat > /w/armhf.cmake <<EOF
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR arm)
set(CMAKE_SYSROOT /w/sysroot)
set(CMAKE_C_COMPILER clang)
set(CMAKE_CXX_COMPILER clang++)
set(CMAKE_C_COMPILER_TARGET $T)
set(CMAKE_CXX_COMPILER_TARGET $T)
set(CMAKE_C_FLAGS_INIT "-march=armv6kz -mfpu=vfp -mfloat-abi=hard $COMPAT")
set(CMAKE_EXE_LINKER_FLAGS_INIT "-fuse-ld=lld")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "-fuse-ld=lld")
set(CMAKE_MODULE_LINKER_FLAGS_INIT "-fuse-ld=lld")
set(CMAKE_FIND_ROOT_PATH /w/sysroot)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
set(ENV{PKG_CONFIG_LIBDIR} /w/sysroot/usr/lib/pkgconfig:/w/sysroot/usr/share/pkgconfig)
set(ENV{PKG_CONFIG_SYSROOT_DIR} "")
EOF
mkdir -p /w/b-arm
cmake -S /w/src -B /w/b-arm -G Ninja -DCMAKE_TOOLCHAIN_FILE=/w/armhf.cmake -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
	-DCMAKE_BUILD_TYPE=MinSizeRel -DCMAKE_INSTALL_PREFIX=/usr -DSAMPLE_MAP=n -DBUILD_MAPTOOL=n -DCMAKE_ENABLE_EXPORTS=ON \
	-Dgraphics/sdl=y -Dgui/internal=y -Dfont/freetype=y -Dvehicle/file=y -Dspeech/cmdline=y -Dmap/binfile=y \
	-Dgraphics/gtk_drawing_area=n -Dgui/gtk=n -Dgraphics/qt5=n -Dgui/qt5_qml=n -Dgraphics/opengl=n -Dgraphics/egl=n \
	-Dbinding/dbus=n -Dspeech/dbus=n -Dvehicle/gpsd_dbus=n -Dbinding/python=n -Dvehicle/gpsd=n -Dvehicle/geoclue=n \
	-Dvehicle/demo=y -Dspeech/espeak=n -Dspeech/speech_dispatcher=n >/w/b-arm.cmake.log 2>&1 || { tail -40 /w/b-arm.cmake.log; exit 1; }
grep -E 'Enabled|Disabled|graphics/sdl|font/freetype' /w/b-arm.cmake.log | head -60
cmake --build /w/b-arm
rm -rf /out/root
DESTDIR=/out/root cmake --install /w/b-arm >/dev/null
find /out/root -type f \( -name navit -o -name '*.so' \) -exec llvm-strip {} + 2>/dev/null || true
# the E72's configuration (the original stays as navit.xml.dist); no SVG icons: SDL_image 1.2 cannot read them,
# Navit takes the PNG of the same name
mv /out/root/usr/share/navit/navit.xml /out/root/usr/share/navit/navit.xml.dist
cp /b/navit.xml /out/root/usr/share/navit/navit.xml
find /out/root/usr/share/navit/icons -name '*.svg' -delete
# the SDL graphics draw an image at its own size; an icon the layout gives without a size comes from the plain
# <name>.png, and some of those are 200x200 (a government building covered half the screen): the 32x32 one instead
for f in /out/root/usr/share/navit/icons/*.png; do
	case "$f" in *_[0-9]*_[0-9]*.png) continue ;; esac
	s="${f%.png}_32_32.png"
	[ -f "$s" ] || continue
	set -- $(od -An -tu1 -j16 -N4 "$f")
	[ $(( ($1 << 24) + ($2 << 16) + ($3 << 8) + $4 )) -gt 64 ] && cp "$s" "$f"
done
ls -la /out/root/usr/bin
du -sh /out/root
