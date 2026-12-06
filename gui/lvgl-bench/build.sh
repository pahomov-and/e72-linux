#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Build lvgl-bench for the E72 inside the e72-linux-build container:
# static armel binary (VFP on, soft-float ABI), runs on any rootfs.
#
# usage: build.sh <lvgl dir> <out dir> [color depth 16|32]
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
LVGL="$(cd "${1:?lvgl dir}" && pwd)"
OUT="${2:?out dir}"
DEPTH="${3:-16}"
B="$OUT/obj-$DEPTH"
case "$DEPTH" in 16) FMT=LV_COLOR_FORMAT_RGB565 ;; 32) FMT=LV_COLOR_FORMAT_XRGB8888 ;; *) echo "depth 16|32"; exit 1 ;; esac
mkdir -p "$B" "$OUT"

# lv_conf.h from the LVGL template + E72 settings
sed -e 's/^#if 0 \/\* Set this to "1" to enable content \*\//#if 1/' \
    -e "s/^#define LV_COLOR_FORMAT_DEFAULT .*/#define LV_COLOR_FORMAT_DEFAULT $FMT/" \
    -e 's/^#define LV_USE_STDLIB_MALLOC .*/#define LV_USE_STDLIB_MALLOC LV_STDLIB_CLIB/' \
    -e 's/^#define LV_USE_STDLIB_STRING .*/#define LV_USE_STDLIB_STRING LV_STDLIB_CLIB/' \
    -e 's/^#define LV_USE_STDLIB_SPRINTF .*/#define LV_USE_STDLIB_SPRINTF LV_STDLIB_CLIB/' \
    -e 's/^#define LV_USE_LOG .*/#define LV_USE_LOG 1/' \
    -e 's/^#define LV_LOG_LEVEL .*/#define LV_LOG_LEVEL LV_LOG_LEVEL_WARN/' \
    -e 's/^#define LV_LOG_PRINTF .*/#define LV_LOG_PRINTF 1/' \
    -e 's/^#define LV_USE_SYSMON .*/#define LV_USE_SYSMON 1/' \
    -e 's/^#define LV_USE_PERF_MONITOR .*/#define LV_USE_PERF_MONITOR 1/' \
    -e 's/^#define LV_USE_MEM_MONITOR .*/#define LV_USE_MEM_MONITOR 0/' \
    -e 's/^#define LV_USE_LINUX_FBDEV .*/#define LV_USE_LINUX_FBDEV 1/' \
    -e 's/^#define LV_USE_EVDEV .*/#define LV_USE_EVDEV 1/' \
    -e 's/^#define LV_BUILD_EXAMPLES .*/#define LV_BUILD_EXAMPLES 0/' \
    -e 's/^#define LV_USE_DEMO_BENCHMARK .*/#define LV_USE_DEMO_BENCHMARK 1/' \
    -e 's/^#define LV_USE_DEMO_WIDGETS .*/#define LV_USE_DEMO_WIDGETS 1/' \
    -e 's/^#define LV_USE_DEMO_KEYPAD_AND_ENCODER .*/#define LV_USE_DEMO_KEYPAD_AND_ENCODER 1/' \
    -e 's/^#define LV_FONT_MONTSERRAT_\(12\|16\|18\|20\|24\|26\) .*/#define LV_FONT_MONTSERRAT_\1 1/' \
    "$LVGL/lv_conf_template.h" > "$B/lv_conf.h"
for k in LV_COLOR_FORMAT_DEFAULT LV_USE_LINUX_FBDEV LV_USE_EVDEV LV_USE_DEMO_BENCHMARK LV_USE_PERF_MONITOR; do
	grep -q "^#define $k " "$B/lv_conf.h" || { echo "lv_conf: $k not set"; exit 1; }
done

CC=arm-linux-gnueabi-gcc
CFLAGS=(-O2 -march=armv6 -mtune=arm1176jzf-s -mfpu=vfp -mfloat-abi=softfp
        -DLV_CONF_INCLUDE_SIMPLE -I"$B" -I"$(dirname "$LVGL")" -I"$LVGL" -w)
mapfile -t SRCS < <(find "$LVGL/src" "$LVGL/demos/benchmark" "$LVGL/demos/widgets" \
	"$LVGL/demos/keypad_encoder" -name '*.c'; echo "$LVGL/demos/lv_demos.c"; echo "$HERE/main.c")
echo ">> ${#SRCS[@]} files, depth $DEPTH"
obj() { echo "$B/$(echo "${1#"$(dirname "$LVGL")/"}" | tr / _).o"; }
objs=()
for s in "${SRCS[@]}"; do objs+=("$(obj "$s")"); done
# compile in parallel (the loop feeding xargs runs in a subshell: objs is built above)
for s in "${SRCS[@]}"; do
	o="$(obj "$s")"
	[ "$o" -nt "$s" ] && [ "$o" -nt "$B/lv_conf.h" ] && continue
	echo "$CC ${CFLAGS[*]} -c $s -o $o"
done | xargs -P"$(nproc)" -I{} sh -c '{}'
$CC -static -o "$OUT/lvgl-bench-$DEPTH" "${objs[@]}" -lm -lpthread
arm-linux-gnueabi-strip "$OUT/lvgl-bench-$DEPTH"
ls -la "$OUT/lvgl-bench-$DEPTH"
