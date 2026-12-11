#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Maps for Navit on the E72, made on this PC: an OpenStreetMap extract from Geofabrik, converted by Navit's maptool
# (built by ./build.sh navit) in the same Alpine container image.
#   navit/maps.sh <geofabrik path> [name]   e.g. europe/liechtenstein, europe/ukraine, europe/germany/berlin
#   -> $E72_VAR/out/navit-maps/<name>.bin; on the phone it goes to /card/maps/ (any *.bin there is loaded)
# The extract stays in $E72_VAR/dl/maps/ (Geofabrik's .md5 checked). OpenStreetMap data: (c) OpenStreetMap
# contributors, ODbL.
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
mkdir -p "$DL" "$OUT"
F="$DL/${P//\//_}-latest.osm.pbf"
curl -fL -z "$F" -o "$F" "$URL"
curl -fsL -o "$F.md5" "$URL.md5"
(cd "$DL" && sed "s#  .*#  ${F##*/}#" "${F##*/}.md5" | md5sum -c --quiet)
echo ">> maptool: ${F##*/} -> $N.bin"
docker run --rm --platform linux/amd64 -v "$DL:/in:ro" -v "$OUT:/out" -v "$TOOL:/maptool:ro" \
	-e HOST_UID="$(id -u)" -e HOST_GID="$(id -g)" alpine:3.24 sh -c '
	apk add --no-cache glib protobuf-c zlib >/dev/null
	cd /out && /maptool --protobuf -i "/in/'"${F##*/}"'" "'"$N"'.bin.tmp" && mv "'"$N"'.bin.tmp" "'"$N"'.bin"
	chown "$HOST_UID:$HOST_GID" "'"$N"'.bin"'
ls -la "$OUT/$N.bin"
