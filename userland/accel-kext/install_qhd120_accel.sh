#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 rdna3-macos contributors
# install_qhd120_accel.sh (task 028): install the staged VermilionAccel.kext (NMX_FB, patches 0001-0009 + 0011-0012:
# PhxAMDFB at the mode RDNA3Graphics 0.12.1 scans out, live EDID, no 500 ms auto-arm) over the installed one, as root,
# on the macOS guest:   sudo sh install_qhd120_accel.sh
# It lives next to the staged bundle (default: its own directory, /Users/<you>/rdna3-staging):
#   VermilionAccel-qhd120.kext          the staged bundle (the kext itself is PolyForm-Noncommercial-1.0.0, NullMoth
#                                       Systems / Vermilion; this script is MIT)
#   VermilionAccel-qhd120.sha256        "<sha256>  VermilionAccel-qhd120.kext/Contents/MacOS/VermilionAccel" (+ Info.plist)
# Steps: check the staged hashes -> back up /Library/Extensions/VermilionAccel.kext once to
# VermilionAccel-1080p60-backup.kext -> copy the staged bundle in (root:wheel, directories 0755, files 0644) ->
# kmutil load -p (stages the auxiliary KC; macOS then asks for approval). Idempotent: the backup is never overwritten,
# an identical installed binary is not copied again.
# Then: System Settings > Privacy & Security > Allow, restart; on the host switch the OpenCore boot-args to
# rdna3-mode=native (2560x1440 @ 120 Hz). Roll back: the same steps with the backup bundle (ROLLBACK=1).
set -eu
STAGE=${STAGE:-$(cd "$(dirname "$0")" && pwd)}
DST=/Library/Extensions/VermilionAccel.kext
SRC="$STAGE/VermilionAccel-qhd120.kext"
SUMS="$STAGE/VermilionAccel-qhd120.sha256"
BAK="$STAGE/VermilionAccel-1080p60-backup.kext"
BIN=Contents/MacOS/VermilionAccel
die() { echo "install_qhd120_accel: ERROR: $*" >&2; exit 1; }
[ "$(id -u)" = 0 ] || die "run as root: sudo sh $0"
if [ "${ROLLBACK:-0}" = 1 ]; then
	[ -f "$BAK/$BIN" ] || die "no backup at $BAK"
	SRC=$BAK
	echo "ROLLBACK: installing the backup $BAK"
else
	[ -f "$SRC/$BIN" ] || die "no staged kext at $SRC"
	[ -f "$SUMS" ] || die "no $SUMS"
	(cd "$STAGE" && shasum -a 256 -c "$SUMS") || die "the staged kext does not match $SUMS: not installing"
fi
new=$(shasum -a 256 "$SRC/$BIN" | cut -d' ' -f1)
if [ -f "$DST/$BIN" ]; then
	cur=$(shasum -a 256 "$DST/$BIN" | cut -d' ' -f1)
	echo "installed: $cur  $DST/$BIN"
	if [ ! -e "$BAK" ] && [ "${ROLLBACK:-0}" != 1 ]; then
		cp -Rp "$DST" "$BAK"
		echo "backup:    $(shasum -a 256 "$BAK/$BIN" | cut -d' ' -f1)  $BAK/$BIN"
	else
		echo "backup:    kept ($BAK)"
	fi
else
	cur=none
	echo "installed: none"
fi
echo "to install: $new  $SRC/$BIN"
if [ "$cur" = "$new" ]; then
	echo "the installed binary is already this one: not copied again"
else
	rm -rf "$DST.installing"
	cp -R "$SRC" "$DST.installing"
	chown -R root:wheel "$DST.installing"
	find "$DST.installing" -type d -exec chmod 0755 {} +
	find "$DST.installing" -type f -exec chmod 0644 {} +
	rm -rf "$DST"
	mv "$DST.installing" "$DST"
	echo "copied:    $(shasum -a 256 "$DST/$BIN" | cut -d' ' -f1)  $DST/$BIN"
fi
sync
echo "kmutil load -p $DST (macOS stages the auxiliary kernel collection; it may answer that the kext is not approved yet)"
kmutil load -p "$DST" || echo "kmutil load returned $? (expected before the approval)"
cat <<'MSG'

NEXT (about a minute):
  1. System Settings > Privacy & Security: click "Allow" for the VermilionAccel system software, then restart when
     macOS asks (or: sudo shutdown -r now).
  2. On the host, switch the OpenCore boot-args to rdna3-mode=native (2560x1440 @ 120 Hz), with the 026_cfg.sh
     snapshot/restore procedure. The rdna3boot LaunchDaemon arms the desktop at every boot; -rdna3-noautoboot skips it.
  Roll back: sudo ROLLBACK=1 sh install_qhd120_accel.sh  (the 1080p60 build from the backup), then Allow + restart.
MSG
