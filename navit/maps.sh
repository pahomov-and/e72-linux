#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Maps for Navit on the E72, made on this PC: an OpenStreetMap extract from Geofabrik, converted by Navit's maptool
# (built by ./build.sh navit) in the same Alpine container image.
#   navit/maps.sh <geofabrik path> [name]   e.g. europe/liechtenstein, europe/ukraine, europe/germany/berlin
#   -> $E72_VAR/out/navit-maps/<name>.bin and <name>.bbox (its frame); on the phone they go to /data/maps/ (the
#      card's exFAT partition; rootfs/mksd.sh copies them), /card/maps/ or /var/lib/navit/maps/
# The extract stays in $E72_VAR/dl/maps/ (Geofabrik's .md5 checked; downloaded again when Geofabrik has a newer
# one); maptool works in $E72_VAR/work/navit-maps/<name>/, so several maps can be made at once. A country takes
# about as much space as its extract (Poland: 2 GB). OpenStreetMap data: (c) OpenStreetMap contributors, ODbL.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
VAR="$(readlink -m "${E72_VAR:-$HERE/../../var}")"
[ $# -ge 1 ] || { echo "usage: navit/maps.sh <geofabrik path, e.g. europe/liechtenstein> [name]" >&2; exit 2; }
P="${1%/}"
N="${2:-${P##*/}}"
URL="https://download.geofabrik.de/$P-latest.osm.pbf"
DL="$VAR/dl/maps"
OUT="$VAR/out/navit-maps"
TOOL="$VAR/out/navit-host/maptool"
[ -x "$TOOL" ] || { echo "no $TOOL: ./build.sh navit first" >&2; exit 1; }
W="$VAR/work/navit-maps/$N"	# maptool's own temporary files go to its working directory
mkdir -p "$DL" "$OUT"
F="$DL/${P//\//_}-latest.osm.pbf"
curl -fsSL -o "$F.md5.new" "$URL.md5"
sed -i "s#  .*#  ${F##*/}#" "$F.md5.new"
if ! (cd "$DL" && md5sum -c --quiet "${F##*/}.md5.new" >/dev/null 2>&1); then
	curl -fL -o "$F.part" "$URL"
	mv "$F.part" "$F"
	(cd "$DL" && md5sum -c --quiet "${F##*/}.md5.new")
fi
mv "$F.md5.new" "$F.md5"
echo ">> maptool: ${F##*/} -> $N.bin"
rm -rf "$W"
mkdir -p "$W"
# --network host: the default bridge network had no DNS on the build host (as navit/make.sh)
docker run --rm --network host --platform linux/amd64 -v "$DL:/in:ro" -v "$W:/w" -v "$TOOL:/maptool:ro" \
	-e HOST_UID="$(id -u)" -e HOST_GID="$(id -g)" alpine:3.24 sh -c '
	trap "chown -R \"\$HOST_UID:\$HOST_GID\" /w" EXIT
	apk add --no-cache glib protobuf-c zlib >/dev/null
	cd /w && /maptool --protobuf -i "/in/'"${F##*/}"'" "'"$N"'.bin"'
mv "$W/$N.bin" "$OUT/$N.bin.tmp"
mv "$OUT/$N.bin.tmp" "$OUT/$N.bin"
rm -rf "$W"
# the region's frame "west south east north", from Geofabrik's outline (.poly): e72-navit turns on the maps
# around the phone's position only (each map drawn costs time, wherever it is)
curl -fsL "https://download.geofabrik.de/$P.poly" | awk '
	NF == 2 && $1 ~ /^[-+0-9.eE]+$/ && $2 ~ /^[-+0-9.eE]+$/ {
		x = $1 + 0; y = $2 + 0
		if (!n++ || x < w) w = x; if (n == 1 || x > e) e = x
		if (n == 1 || y < s) s = y; if (n == 1 || y > nn) nn = y
	}
	END { if (n) printf "%.4f %.4f %.4f %.4f\n", w, s, e, nn; else exit 1 }' > "$OUT/$N.bbox" ||
	{ rm -f "$OUT/$N.bbox"; echo "note: no outline for $P: the map is always on"; }
ls -la "$OUT/$N.bin" "$OUT/$N.bbox" 2>/dev/null
