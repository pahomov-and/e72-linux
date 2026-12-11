#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# The phone's own state, to move it to a new card: what you set up and what the phone collected, without the
# system (the new card gets a freshly built one). Runs on the host, takes it over ssh from the running phone.
#
#   tools/e72-state.sh save <user@phone> [dir]   → dir (default $E72_PRIVATE/state/<date>/):
#       rootfs.tar  from /: root's home (settings: e72shell, mail accounts, Navit, NetSurf, ssh; no caches),
#                   /etc/e72-*.conf and the other E72 settings, time zone, host name, /var/lib/e72-* (learned
#                   Wi-Fi / cells, OpenCellID database, SMS, calls)
#       card.tar    from E: (/card): linux/ (Wi-Fi networks, ssh host keys and authorized_keys, autoboot, the
#                   Wi-Fi firmware, MAC and audio data the loader took from Symbian), Symbian's folders, games,
#                   your files at the top (e.g. a token file); not the kernels, logs, dumps, the recorder
#       media.tar   the Linux camera's photos and videos (Images/IMG_*.jpg, Videos/VID_*.avi), for the data
#                   partition
#   rootfs/mksd.sh writes them onto a new card: STATE=<dir> rootfs/mksd.sh /dev/sdX
#
# The tars hold passwords (Wi-Fi, mail), messages and places: they stay in $E72_PRIVATE (outside git), 0600.
# env: SSH (default "ssh"; e.g. "ssh -B eno1" to use one network interface)
set -euo pipefail
HERE="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"
PRIVATE="$(readlink -m "${E72_PRIVATE:-$HERE/../../private}")"
SSH=${SSH:-ssh}
[ "${1:-}" = save ] && [ -n "${2:-}" ] || { echo "usage: tools/e72-state.sh save <user@phone> [dir]" >&2; exit 2; }
P="$2"
D="${3:-$PRIVATE/state/$(date +%Y%m%d-%H%M)}"
umask 077
mkdir -p "$D"

# on the phone: the lists of what exists (a missing path would stop busybox tar)
remote() { $SSH -o ConnectTimeout=10 "$P" "$@"; }
remote 'cd / && for f in root/.config root/.local root/.navit root/.netsurf root/.ssh root/.ash_history \
	root/.bash_history etc/e72-*.conf etc/e72-volume etc/e72.kmap etc/TZ etc/TZ.e72auto etc/hostname \
	var/lib/e72-location var/lib/e72-phone var/lib/alsa; do [ -e "$f" ] && echo "$f"; done' > "$D/rootfs.list"
remote 'cd /card && for f in linux/wpa linux/dropbear linux/authorized_keys linux/autoboot linux/noask \
	linux/e5-wlan-mac linux/e72-audio linux/wl1251-fw.bin linux/wl1251-nvs.bin Private sys system games \
	*.txt; do [ -e "$f" ] && [ "$f" != SHA256SUMS.txt ] && echo "$f"; done; for f in Images/* Videos/*; do
	case "${f##*/}" in IMG_*.jpg|VID_*.avi) ;; *) [ -e "$f" ] && echo "$f" ;; esac; done' > "$D/card.list"
remote 'cd /card && ls Images/IMG_*.jpg Videos/VID_*.avi 2>/dev/null' > "$D/media.list" || true

echo ">> rootfs: $(wc -l < "$D/rootfs.list") paths"
remote "cd / && tar -cf - --exclude=root/.navit/e72 --exclude=root/.cache $(tr '\n' ' ' < "$D/rootfs.list")" > "$D/rootfs.tar"
echo ">> card: $(wc -l < "$D/card.list") paths"
remote "cd /card && tar -cf - $(sed "s/.*/'&'/" "$D/card.list" | tr '\n' ' ')" > "$D/card.tar"
if [ -s "$D/media.list" ]; then
	echo ">> media: $(wc -l < "$D/media.list") files"
	remote "cd /card && tar -cf - $(tr '\n' ' ' < "$D/media.list")" > "$D/media.tar"
fi
# a card mounted with iocharset=iso8859-1 (the kernels before CONFIG_FAT_DEFAULT_UTF8) gives "?" for each letter
# it cannot show, e.g. the Cyrillic name of Symbian's video folder; "?" is not allowed in a FAT name: such a
# folder or file is renamed "renamed-<n>" (its contents are fine)
python3 -I - "$D/card.tar" <<'PY'
import sys, tarfile, re, os
p = sys.argv[1]
names = {}
with tarfile.open(p) as t:
    ms = t.getmembers()
    if not any('?' in m.name for m in ms):
        sys.exit(0)
    out = tarfile.open(p + '.new', 'w', format=tarfile.GNU_FORMAT)
    for m in ms:
        parts = m.name.split('/')
        for i, c in enumerate(parts):
            if c and set(c) == {'?'}:
                k = '/'.join(parts[:i + 1])
                names.setdefault(k, 'renamed-%d' % (len(names) + 1))
                parts[i] = names[k]
        m.name = '/'.join(parts)
        out.addfile(m, t.extractfile(m) if m.isfile() else None)
    out.close()
os.replace(p + '.new', p)
for k, v in names.items():
    print('note: %s -> %s (a name the old kernel could not read)' % (k, v))
PY
for t in "$D"/*.tar; do tar -tf "$t" > /dev/null || { echo "$t is broken"; exit 1; }; done
ls -la "$D"
echo "saved in $D"
