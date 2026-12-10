#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Build e72shell inside the e72-linux-build container: static armel binary
# (VFP on, soft-float ABI), XRGB8888 (the E72 framebuffer is 32 bpp).
#
# usage: build.sh <lvgl dir> <libvterm dir> <out dir>
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
LVGL="$(cd "${1:?lvgl dir}" && pwd)"
VT="$(cd "${2:?libvterm dir}" && pwd)"
OUT="${3:?out dir}"
B="$OUT/obj"
mkdir -p "$B" "$OUT"

sed -e 's/^#if 0 \/\* Set this to "1" to enable content \*\//#if 1/' \
    -e 's/^#define LV_COLOR_FORMAT_DEFAULT .*/#define LV_COLOR_FORMAT_DEFAULT LV_COLOR_FORMAT_XRGB8888/' \
    -e 's/^#define LV_USE_STDLIB_MALLOC .*/#define LV_USE_STDLIB_MALLOC LV_STDLIB_CLIB/' \
    -e 's/^#define LV_USE_STDLIB_STRING .*/#define LV_USE_STDLIB_STRING LV_STDLIB_CLIB/' \
    -e 's/^#define LV_USE_STDLIB_SPRINTF .*/#define LV_USE_STDLIB_SPRINTF LV_STDLIB_CLIB/' \
    -e 's/^#define LV_USE_LOG .*/#define LV_USE_LOG 1/' \
    -e 's/^#define LV_LOG_LEVEL .*/#define LV_LOG_LEVEL LV_LOG_LEVEL_WARN/' \
    -e 's/^#define LV_LOG_PRINTF .*/#define LV_LOG_PRINTF 1/' \
    -e 's/^#define LV_USE_LINUX_FBDEV .*/#define LV_USE_LINUX_FBDEV 1/' \
    -e 's/^#define LV_BUILD_EXAMPLES .*/#define LV_BUILD_EXAMPLES 0/' \
    -e 's/^#define LV_FONT_MONTSERRAT_\(12\|14\|20\|24\) .*/#define LV_FONT_MONTSERRAT_\1 1/' \
    -e 's/^#define LV_USE_TINY_TTF .*/#define LV_USE_TINY_TTF 1/' \
    "$LVGL/lv_conf_template.h" > "$B/lv_conf.h"
for k in LV_COLOR_FORMAT_DEFAULT LV_USE_LINUX_FBDEV LV_FONT_MONTSERRAT_24 LV_USE_TINY_TTF; do
	grep -q "^#define $k " "$B/lv_conf.h" || { echo "lv_conf: $k not set"; exit 1; }
done

# TJpgDec, LVGL's copy of ChaN's JPEG decoder (src/libs/tjpgd), for the gallery (src/gallery/jdec.c): built
# beside LVGL with a configuration of its own, Huffman lookup tables (JD_FASTDECODE 2, about 1.5 times faster,
# 6 KB more work memory) and the scaled output (JD_USE_SCALE: at 1/8 the IDCT is skipped). The sources are
# copied as they are; the lvgl_public.h beside them only switches the decoder on. LVGL's own JPEG image decoder
# (LV_USE_TJPGD) stays off: its 4 KB work buffer is too small for the tables.
TJ="$B/tjpgd"
mkdir -p "$TJ/libs/tjpgd"
cp "$LVGL/src/libs/tjpgd/tjpgd.c" "$LVGL/src/libs/tjpgd/tjpgd.h" "$TJ/libs/tjpgd/"
printf '#define LV_USE_TJPGD 1\n#define LV_STDINT_INCLUDE <stdint.h>\n' > "$TJ/lvgl_public.h"
sed -e 's/^#define JD_FASTDECODE .*/#define JD_FASTDECODE 2/' -e 's/^#define JD_USE_SCALE .*/#define JD_USE_SCALE 1/' \
    "$LVGL/src/libs/tjpgd/tjpgdcnf.h" > "$TJ/libs/tjpgd/tjpgdcnf.h"
for k in 'JD_FASTDECODE 2' 'JD_USE_SCALE 1' 'JD_FORMAT +0'; do   # RGB output: grey (2) would skip the colour
	grep -Eq "^#define $k\b" "$TJ/libs/tjpgd/tjpgdcnf.h" || { echo "tjpgdcnf: $k not set"; exit 1; }
done

CC=arm-linux-gnueabi-gcc
CFLAGS=(-O2 -g -funwind-tables -march=armv6 -mtune=arm1176jzf-s -mfpu=vfp -mfloat-abi=softfp -D_GNU_SOURCE
        -DLV_CONF_INCLUDE_SIMPLE -I"$B" -I"$(dirname "$LVGL")" -I"$LVGL" -I"$VT/include")
mapfile -t LSRC < <(find "$LVGL/src" "$VT/src" "$TJ" -maxdepth 99 -name '*.c')   # lvgl + libvterm + tjpgd: -w
mapfile -t SSRC < <(find "$HERE/src" -name '*.c')
HDR="$(find "$HERE/src" -name '*.h' -printf '%T@ %p\n' | sort -n | tail -1 | cut -d' ' -f2-)"   # the newest header
obj() { echo "$B/$(echo "$1" | tr / _).o"; }
objs=()
for s in "${LSRC[@]}" "${SSRC[@]}"; do objs+=("$(obj "$s")"); done
echo ">> ${#LSRC[@]} lvgl + ${#SSRC[@]} e72shell files"
{
	for s in "${LSRC[@]}"; do
		o="$(obj "$s")"
		[ "$o" -nt "$s" ] && [ "$o" -nt "$B/lv_conf.h" ] && continue
		echo "$CC ${CFLAGS[*]} -w -c $s -o $o"
	done
	for s in "${SSRC[@]}"; do   # our code: warnings on, rebuilt when a header changes
		o="$(obj "$s")"
		[ "$o" -nt "$s" ] && [ "$o" -nt "$HDR" ] && continue
		echo "$CC ${CFLAGS[*]} -Wall -Wextra -Wno-unused-parameter -c $s -o $o"
	done
} | xargs -P"$(nproc)" -I{} sh -c '{}'
# the TTF for fonts.c (Montserrat Medium with Cyrillic, SIL OFL 1.1, from the LVGL tree)
TTF="$LVGL/scripts/generators/built_in_font/Montserrat-Medium.ttf"
[ -s "$TTF" ] || { echo "no $TTF"; exit 1; }
printf '\t.section .rodata\n\t.global e72_ttf, e72_ttf_end\n\t.balign 4\ne72_ttf:\n\t.incbin "%s"\ne72_ttf_end:\n' "$TTF" > "$B/e72_ttf.S"
$CC -c "$B/e72_ttf.S" -o "$B/e72_ttf.o"
objs+=("$B/e72_ttf.o")
$CC -static -o "$OUT/e72shell" "${objs[@]}" -lutil -lm -lpthread
cp "$OUT/e72shell" "$OUT/e72shell.debug"   # symbols for addr2line, stays on the host
arm-linux-gnueabi-strip "$OUT/e72shell"
ls -la "$OUT/e72shell"
