#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 rdna3-macos contributors
# Install the rdna3boot LaunchDaemon (task 028) on the macOS guest, as root: sudo sh install.sh
#   /usr/local/libexec/rdna3boot.sh             root:wheel 0755
#   /Library/LaunchDaemons/local.rdna3boot.plist root:wheel 0644
# It is NOT loaded now (that would arm and restart WindowServer in this session): launchd runs it at the next boot.
# Idempotent. Kill switches: sudo touch /var/db/rdna3boot-off, or boot-arg -rdna3-noautoboot. Undo: uninstall.sh.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
[ "$(id -u)" = 0 ] || { echo "install.sh: run as root (sudo)" >&2; exit 1; }
plutil -lint "$HERE/local.rdna3boot.plist" >/dev/null
/bin/bash -n "$HERE/rdna3boot.sh"
mkdir -p /usr/local/libexec
install -o root -g wheel -m 0755 "$HERE/rdna3boot.sh" /usr/local/libexec/rdna3boot.sh
install -o root -g wheel -m 0644 "$HERE/local.rdna3boot.plist" /Library/LaunchDaemons/local.rdna3boot.plist
touch /var/log/rdna3boot.log && chown root:wheel /var/log/rdna3boot.log && chmod 0644 /var/log/rdna3boot.log
echo "installed:"
shasum -a 256 /usr/local/libexec/rdna3boot.sh /Library/LaunchDaemons/local.rdna3boot.plist
for f in /var/db/rdna3boot-off /var/db/rdna3boot-failed /var/db/rdna3boot.pending; do
	[ -e "$f" ] && echo "note: $f exists (the daemon will not arm while it does)"
done
echo "local.rdna3boot runs at the next boot (not loaded now). Log: /var/log/rdna3boot.log"
