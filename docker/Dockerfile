# One image for the whole Linux build for the Nokia E72:
#   - the Symbian part (.sis): GCCE 4.6.3 (i686 binaries -> libc6-i386), python2 for ensymble
#   - the Linux 6.12 kernel + dtb + initramfs: gcc-arm-linux-gnueabi, dtc
#   - the arm-none-eabi toolchain for the stage0 blobs
# Based on bullseye: bookworm has no python2 any more, and ensymble needs it.
# The GCCE toolchain, BusyBox, Alpine packages and git sources are NOT put into the image:
# scripts/build-all.sh downloads them into the mounted /dl (once).
FROM --platform=linux/amd64 debian:bullseye-slim

ARG DEBIAN_FRONTEND=noninteractive
RUN set -eux; \
    sed -i 's|deb.debian.org/debian-security|archive.debian.org/debian-security|g' /etc/apt/sources.list; \
    if ! apt-get -o Acquire::Check-Valid-Until=false update; then \
        sed -i 's|deb.debian.org|archive.debian.org|g' /etc/apt/sources.list; \
        sed -i '/bullseye-updates/d' /etc/apt/sources.list; \
        apt-get -o Acquire::Check-Valid-Until=false update; \
    fi; \
    apt-get install -y --no-install-recommends \
        build-essential bzip2 xz-utils gzip cpio ca-certificates curl git rsync perl \
        python2 python3 openssl libc6-i386 \
        gcc-arm-none-eabi gcc-arm-linux-gnueabi libc6-dev-armel-cross \
        bc bison flex libssl-dev libelf-dev kmod device-tree-compiler patchelf; \
    rm -rf /var/lib/apt/lists/*; \
    git config --system safe.directory '*'; \
    git config --system url.https://github.com/.insteadOf git@github.com:

# the container runs with the host UID/GID -> HOME must be writable
# (git 2.30 in bullseye has no GIT_CONFIG_COUNT, hence the /etc/gitconfig settings above:
#  upstream submodules are listed as git@github.com: -> fetched over https)
ENV HOME=/tmp \
    PYTHONDONTWRITEBYTECODE=1

WORKDIR /work
ENTRYPOINT ["/scripts/build-all.sh"]
CMD ["all"]
