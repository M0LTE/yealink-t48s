#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Buildroot post-build: our own /etc/init.d/rcS starts everything, so drop the
# S?? scripts that packages install for Buildroot's stock rcS (never run here).
set -e
TARGET_DIR=$1
rm -f "$TARGET_DIR"/etc/init.d/S[0-9][0-9]*
# t48-shell's folders (docs/shell.md, docs/phone.md): installed apps, their
# data, settings, call history. In RAM for now, like the rest of the image.
mkdir -p "$TARGET_DIR"/data/apps "$TARGET_DIR"/data/appdata "$TARGET_DIR"/data/config \
    "$TARGET_DIR"/data/phone
# root's SSH keys live with the rest of what the owner has set (docs/access.md)
rm -rf "$TARGET_DIR"/root/.ssh
ln -s /data/access/ssh "$TARGET_DIR"/root/.ssh
# dropbear's own start script and key folder are not used: t48-access runs it
rm -f "$TARGET_DIR"/etc/dropbear
# The system image is read-only (docs/boot.md). Our test builds' keys are mounted
# on /etc/t48-dev by the first stage.
mkdir -p "$TARGET_DIR"/etc/t48-dev
chmod 700 "$TARGET_DIR"/etc/t48-dev
# What this image is, for About and the updater (docs/install.md): the first line
# is the version. T48_VERSION names it (CI: the tag, or the date and commit of a
# build of main); otherwise git says. time= is when it was built, in seconds:
# T48_TIME, which CI also writes into the channel's VERSION, so that a phone
# refuses a signed release older than the one it runs (issue #108).
V=${T48_VERSION:-$(git -C "$(dirname "$0")" describe --always --dirty 2>/dev/null)}
T=${T48_TIME:-$(date -u +%s)}
printf '%s\nbuilt=%s\ntime=%s\n' "${V:-development build}" "$(date -u -d "@$T" +%Y-%m-%d)" "$T" > "$TARGET_DIR"/etc/t48-release
# the on-phone installer (t48-install, docs/installer.md) runs the same script a
# PC copies over for tools/t48install.sh
install -D -m 0755 "$(dirname "$0")/../../../tools/phone/t48-flash.sh" "$TARGET_DIR"/usr/lib/t48/t48-flash.sh
