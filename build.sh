#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Builds all Linux artifacts for the Nokia E72 in a docker container: one run from the host.
#
#   ./build.sh            everything: .sis + rootfs + kernel -> $E72_VAR/out/
#   ./build.sh sis        only the Symbian apps (linuxe72/e72logs/e72dump.sis)
#   ./build.sh kernel     only the kernel + dtb (with the initramfs)
#   ./build.sh rootfs-sd  rootfs for the SD card -> out/rootfs/e72-rootfs.tar.gz (writing: rootfs/mksd.sh)
#   ./build.sh gui        the e72shell desktop -> out/gui/e72shell + apps/
#   ./build.sh gui-bench  LVGL benchmark (gui/lvgl-bench) -> out/gui/
#   ./build.sh shell      bash inside the container (for debugging)
#   ./build.sh status     what is downloaded / built
#   ./build.sh clean      remove the kernel build tree (dl/ and out/ stay)
#   ./build.sh image      only (re)build the docker image
#
# Paths (by default next to the repository, outside git):
#   E72_VAR=../var  E72_PRIVATE=../private  E72_REPO=../ext/nokia-e72-linux
#   E72_KERNEL=../e72-kernel  (kernel: github.com/pahomov-and/e72-kernel, branch e72; builds what
#                              is in that folder now: HEAD plus uncommitted changes)
set -euo pipefail
HERE="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"
cd "$HERE"

export HOST_UID="$(id -u)" HOST_GID="$(id -g)"
export E72_VAR="$(readlink -m "${E72_VAR:-$HERE/../var}")"
export E72_PRIVATE="$(readlink -m "${E72_PRIVATE:-$HERE/../private}")"
export E72_REPO="$(readlink -m "${E72_REPO:-$HERE/../ext/nokia-e72-linux}")"
export E72_KERNEL="$(readlink -m "${E72_KERNEL:-$HERE/../e72-kernel}")"
mkdir -p "$E72_VAR"/{dl,work,out} "$E72_PRIVATE"/{keys,fw}
chmod 700 "$E72_PRIVATE"

if [ ! -d "$E72_REPO/.git" ]; then
	echo ">> no $E72_REPO: cloning NathansLab/nokia-e72-linux"
	git clone https://github.com/NathansLab/nokia-e72-linux.git "$E72_REPO"
fi
if [ ! -e "$E72_KERNEL/Makefile" ]; then
	echo ">> no $E72_KERNEL: cloning pahomov-and/e72-kernel (branch e72)"
	git clone -b e72 https://github.com/pahomov-and/e72-kernel.git "$E72_KERNEL"
fi

DC=(docker compose -f "$HERE/docker/compose.yaml")
if [ "${1:-}" = image ]; then
	exec "${DC[@]}" build
fi
docker image inspect e72-linux-build:latest >/dev/null 2>&1 || "${DC[@]}" build

exec "${DC[@]}" run --rm build "$@"
