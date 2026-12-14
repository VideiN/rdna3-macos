#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 rdna3-macos contributors
# Remove the rdna3boot LaunchDaemon (task 028), as root: sudo sh uninstall.sh
# Unloads the job if it is loaded (a resident instance gets its TERM: SHOWFULLNAME guard ON, as at a shutdown), removes
# the plist and the script. Kept: /var/log/rdna3boot.log, the markers in /var/db, nvmtl-allow.txt (and its
# .pre-rdna3boot copy), the loginwindow SHOWFULLNAME value (the user's own is in /var/db/rdna3boot.showfullname.orig
# while the guard is ON).
set -eu
[ "$(id -u)" = 0 ] || { echo "uninstall.sh: run as root (sudo)" >&2; exit 1; }
if launchctl print system/local.rdna3boot >/dev/null 2>&1; then
	launchctl bootout system/local.rdna3boot 2>/dev/null || launchctl unload /Library/LaunchDaemons/local.rdna3boot.plist 2>/dev/null || true
	echo "unloaded local.rdna3boot"
fi
rm -f /Library/LaunchDaemons/local.rdna3boot.plist /usr/local/libexec/rdna3boot.sh
echo "removed local.rdna3boot.plist and rdna3boot.sh"
[ -e /var/db/rdna3boot.showfullname.orig ] && echo "note: the user's SHOWFULLNAME value is in /var/db/rdna3boot.showfullname.orig ($(cat /var/db/rdna3boot.showfullname.orig))"
exit 0
