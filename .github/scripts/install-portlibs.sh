#!/bin/sh
# devkitPro's Switch portlibs that Chromium NX links (gx/build-nx.sh), and the
# tools its kernel build needs. pkg.devkitpro.org often refuses CI runners,
# so it is tried a few times.
set -eu
apt-get update >/dev/null
apt-get install -y --no-install-recommends flex bison bc libelf-dev cpio rsync build-essential \
    python3 e2fsprogs libegl-dev libgles-dev git curl ca-certificates >/dev/null
PKGS="switch-ffmpeg switch-dav1d switch-curl switch-freetype switch-harfbuzz switch-bzip2 \
switch-libpng switch-libjpeg-turbo switch-zlib"
# devkitPro's image usually has them already.
if dkp-pacman -Q $PKGS; then
    exit 0
fi
for i in 1 2 3 4 5; do
    dkp-pacman -Sy --needed --noconfirm $PKGS && exit 0
    echo "devkitPro's package server refused (try $i of 5)"; sleep 60
done
exit 1
