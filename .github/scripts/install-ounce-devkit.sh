#!/bin/sh
# Installs ounce-devkit (libounce, OunceVK, libkaihen) into devkitPro's image.
# pkg.devkitpro.org often answers 403 to CI runners. When it does, the ounce
# packages are installed straight from pkg.ouncebrew.org with the image's own
# devkitA64, which is enough for C programs.
set -eu
apt-get update >/dev/null && apt-get install -y --no-install-recommends curl ca-certificates git >/dev/null
git clone -q --depth 1 https://github.com/ouncebrew/ounce-devkit /tmp/ounce-devkit

for i in 1 2; do
    if dkp-pacman -Sy --noconfirm devkitA64 && sh /tmp/ounce-devkit/install.sh; then
        exit 0
    fi
    echo "devkitPro's package server refused (try $i)"; sleep 30
done

echo "Installing the ounce packages without devkitPro's server"
REPO=https://pkg.ouncebrew.org
KEY=DFEAE7FA965D1E6C0D41D4D75DB9FDBFA4A4DE29
work=$(mktemp -d)
curl -fsSL "$REPO/ounce.gpg" -o "$work/ounce.gpg"
dkp-pacman-key --add "$work/ounce.gpg"
dkp-pacman-key --lsign-key "$KEY"
curl -fsSL "$REPO/ounce.db" -o "$work/ounce.db"
mkdir "$work/db"
tar -xf "$work/ounce.db" -C "$work/db"
files=
for pkg in libounce ouncevk libkaihen; do
    desc=$(ls -d "$work"/db/"$pkg"-[0-9]*/desc | head -n 1)
    name=$(awk '/^%FILENAME%$/ { getline; print; exit }' "$desc")
    echo "  $name"
    curl -fsSL "$REPO/$name" -o "$work/$name"
    curl -fsSL "$REPO/$name.sig" -o "$work/$name.sig" || true
    files="$files $work/$name"
done
dkp-pacman -U --noconfirm --nodeps --nodeps \
    --overwrite '/opt/devkitpro/libounce/*' --overwrite '/opt/devkitpro/portlibs/switch2/*' \
    --overwrite /opt/devkitpro/switch2vars.sh $files
dkp-pacman -Q libounce ouncevk libkaihen
