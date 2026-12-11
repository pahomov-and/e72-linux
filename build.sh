#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Builds all Linux artifacts for the Nokia E72 in a docker container: one run from the host.
#
#   ./build.sh            .sis + initramfs + kernel + SD card rootfs -> $E72_VAR/out/
#   ./build.sh sis        only the Symbian apps (linuxe72/e72logs/e72dump.sis)
#   ./build.sh kernel     only the kernel + dtb (with the initramfs)
#   ./build.sh rootfs-sd  rootfs for the SD card -> out/rootfs/e72-rootfs.tar.gz (writing: rootfs/mksd.sh)
#   ./build.sh cell       the kernel with the modem stack, e72rt, modules -> out/cell/
#   ./build.sh gui        the e72shell desktop -> out/gui/e72shell + apps/
#   ./build.sh sdl        SDL2 on the framebuffer, DOSBox, ScummVM -> out/gui/sdl, out/gui/games
#   ./build.sh gui-bench  LVGL benchmark (gui/lvgl-bench) -> out/gui/
#   ./build.sh browser    NetSurf (browser/: its own Alpine container) -> out/gui/browser/
#   ./build.sh navit      Navit (navit/: its own Alpine container) -> out/gui/navit/, maptool -> out/navit-host/
#   ./build.sh shell      bash inside the container (for debugging)
#   ./build.sh status     what is downloaded / built
#   ./build.sh clean      remove the kernel build tree (dl/ and out/ stay)
#   ./build.sh image      only (re)build the docker image
#
# Paths (by default next to the repository, outside git):
#   E72_VAR=../var  E72_PRIVATE=../private  E72_REPO=../ext/nokia-e72-linux
#   E72_KERNEL=../e72-kernel  (kernel: github.com/pahomov-and/e72-kernel, branch e72; builds what
#                              is in that folder now: HEAD plus uncommitted changes)
#   E72_RAPUYAMA=../rapuyama-linux  (Symbian loader, initramfs, modem runtime:
#                              github.com/pahomov-and/rapuyama-linux, branch e72; the same: HEAD
#                              plus uncommitted changes)
set -euo pipefail
HERE="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"
cd "$HERE"

export HOST_UID="$(id -u)" HOST_GID="$(id -g)"
export E72_VAR="$(readlink -m "${E72_VAR:-$HERE/../var}")"
export E72_PRIVATE="$(readlink -m "${E72_PRIVATE:-$HERE/../private}")"
export E72_REPO="$(readlink -m "${E72_REPO:-$HERE/../ext/nokia-e72-linux}")"
export E72_KERNEL="$(readlink -m "${E72_KERNEL:-$HERE/../e72-kernel}")"
export E72_RAPUYAMA="$(readlink -m "${E72_RAPUYAMA:-$HERE/../rapuyama-linux}")"
mkdir -p "$E72_VAR"/{dl,work,out} "$E72_PRIVATE"/{keys,fw}
chmod 700 "$E72_PRIVATE"

if [ ! -d "$E72_REPO/.git" ]; then
	echo ">> no $E72_REPO: cloning NathansLab/nokia-e72-linux"
	git clone https://github.com/NathansLab/nokia-e72-linux.git "$E72_REPO"
fi
if [ ! -e "$E72_KERNEL/Makefile" ]; then
	echo ">> no $E72_KERNEL: cloning pahomov-and/e72-kernel (branch e72)"
	# a fork of fluffleswaffles/linux: the full Linux history is gigabytes, the build needs only the
	# tree (git fetch --unshallow later for the whole history)
	git clone --depth 50 --single-branch -b e72 https://github.com/pahomov-and/e72-kernel.git "$E72_KERNEL"
fi
if [ ! -d "$E72_RAPUYAMA/.git" ]; then
	echo ">> no $E72_RAPUYAMA: cloning pahomov-and/rapuyama-linux (branch e72)"
	git clone -b e72 https://github.com/pahomov-and/rapuyama-linux.git "$E72_RAPUYAMA"
fi

# the browser and Navit build in Alpine containers of their own (clang cross build), started from here
if [ "${1:-}" = browser ]; then
	exec "$HERE/browser/make.sh"
fi
if [ "${1:-}" = navit ]; then
	exec "$HERE/navit/make.sh"
fi

DC=(docker compose -f "$HERE/docker/compose.yaml")
if [ "${1:-}" = image ]; then
	exec "${DC[@]}" build
fi
docker image inspect e72-linux-build:latest >/dev/null 2>&1 || "${DC[@]}" build

exec "${DC[@]}" run --rm build "$@"
