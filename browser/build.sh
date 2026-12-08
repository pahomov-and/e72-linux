#!/bin/sh
# SPDX-License-Identifier: MIT
# NetSurf (framebuffer frontend) for the E72: the same netsurf-all release as Alpine's
# netsurf-framebuffer package, rebuilt with FreeType fonts (Alpine's uses the built-in
# bitmap font: Latin only, no Cyrillic), without JavaScript (Duktape: memory and CPU) and with
# our patches (patches/: the E72 keyboard with the Ukrainian layout, search from the URL bar, the
# input method of e72shell's text fields, tabs).
# Output in SDL mode, which goes through sdl12-compat to our e72fb SDL2 (e72-sdl).
#
# Runs inside an x86_64 Alpine 3.24 container (browser/make.sh):
#   /src      netsurf-all unpacked
#   /sysroot  Alpine 3.24 armhf with the -dev packages and gcc (libgcc/crt only), made here once
#   /out      result: /out/root (usr/bin/netsurf-fb, usr/share/netsurf)
#   /b        this directory
#   /dl       the release tarball ($TARBALL)
# Cross compiler: clang --target=armv6-alpine-linux-musleabihf --sysroot=/sysroot.
set -eu
# the files stay the caller's, also after a failed build
trap 'chown -R "${HOST_UID:-0}:${HOST_GID:-0}" /src /out /sysroot' EXIT
T=armv6-alpine-linux-musleabihf
REPO=https://dl-cdn.alpinelinux.org/alpine/v3.24
apk add --no-cache clang lld llvm build-base coreutils patch tar pkgconf perl flex bison gperf \
	zlib-dev libpng-dev >/dev/null
[ -e /bin/which ] || ln -s "$(command -v which)" /bin/which	# the buildsystem calls /bin/which

# the armhf sysroot: headers and libraries of the phone's Alpine; scripts never run (other arch)
if [ ! -f /sysroot/.done ]; then
	apk --arch armhf --root /sysroot --initdb --allow-untrusted --no-scripts --no-cache \
		-X "$REPO/main" -X "$REPO/community" add musl-dev gcc libgcc curl-dev openssl-dev \
		libpng-dev libjpeg-turbo-dev libwebp-dev expat-dev freetype-dev sdl12-compat-dev zlib-dev
	# pkg-config without a sysroot prefix (it would also prefix the build's own libraries)
	sed -i -E 's#^(prefix|exec_prefix|libdir|includedir)=/usr#\1=/sysroot/usr#' \
		/sysroot/usr/lib/pkgconfig/*.pc
	touch /sysroot/.done
fi

mkdir -p /tc
cat > /tc/$T-gcc <<EOF
#!/bin/sh
exec clang --target=$T --sysroot=/sysroot -march=armv6kz -mfpu=vfp -mfloat-abi=hard -fuse-ld=lld "\$@"
EOF
printf '#!/bin/sh\nexec llvm-ar "$@"\n' > /tc/$T-ar
printf '#!/bin/sh\nexec llvm-ranlib "$@"\n' > /tc/$T-ranlib
chmod +x /tc/*
export PATH=/tc:$PATH
export PKG_CONFIG_LIBDIR=/sysroot/usr/lib/pkgconfig:/sysroot/usr/share/pkgconfig
unset PKG_CONFIG_SYSROOT_DIR

cd /src
sed -i 's:-Werror::' libsvgtiny/Makefile
# our patches on a clean netsurf/ (fresh from the release tarball whenever the patch set changes;
# the libraries stay built)
sum=$(cat /b/patches/*.patch | md5sum | cut -c1-32)
if [ "$(cat netsurf/.e72-patches 2>/dev/null)" != "$sum" ]; then
	rm -rf netsurf
	tar -xzf "/dl/$TARBALL" --strip-components=1 "${TARBALL%.tar.gz}/netsurf"
	for p in /b/patches/*.patch; do
		echo "patch: ${p##*/}"
		patch -d netsurf -p1 -s < "$p"
	done
	echo "$sum" > netsurf/.e72-patches
fi
# the browser's own Makefile is not cross-aware (plain cc): CC goes in explicitly
CONFIG="CC=$T-gcc NETSURF_FB_FONTLIB=freetype NETSURF_FB_FRONTEND=sdl NETSURF_USE_DUKTAPE=NO \
	NETSURF_USE_ROSPRITE=NO NETSURF_USE_HARU_PDF=NO NETSURF_USE_VIDEO=NO NETSURF_USE_JPEGXL=NO"
ARGS="TARGET=framebuffer HOST=$T BUILD=x86_64-alpine-linux-musl BUILD_CC=cc PREFIX=/usr LIBDIR=lib INCLUDEDIR=include"
make -j"$(nproc)" $ARGS NETSURF_CONFIG="$CONFIG"
rm -rf /out/root
make install $ARGS NETSURF_CONFIG="$CONFIG" DESTDIR=/out/root
llvm-strip /out/root/usr/bin/netsurf-fb
ls -la /out/root/usr/bin/netsurf-fb
