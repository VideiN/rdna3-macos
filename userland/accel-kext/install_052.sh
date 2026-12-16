#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 rdna3-macos contributors
# install_052.sh (task 052): install the staged VermilionAccel-v4.kext (NMX_FB, accel patches 0001-0009 + 0011-0015; 0015:
# the screen no longer freezes when memory is too fragmented for a surface), as root, on the macOS guest:
#   sudo sh ~/rdna3-staging/install_052.sh
# Then: System Settings > Privacy & Security > Allow, and restart. The kext itself is PolyForm-Noncommercial-1.0.0
# (NullMoth Systems / Vermilion); this script is MIT. Nothing else is replaced.
# Steps: check the staged kext (SHA-256 of the binary and Info.plist, codesign) -> back up the installed kext once to
# VermilionAccel-v3-backup.kext next to this script -> copy v4 beside the installed kext, check it there -> move the
# installed kext aside into the staging folder -> move v4 in -> kmutil load -p. Nothing is deleted. Running it again is
# harmless. Roll back: sudo ROLLBACK=1 sh install_052.sh, then Allow + restart.
set -eu
STAGE=${STAGE:-$(cd "$(dirname "$0")" && pwd)}
DST=${ACCEL_DST:-/Library/Extensions/VermilionAccel.kext}   # ACCEL_DST = a copy to test on: no root, no kmutil
BIN=Contents/MacOS/VermilionAccel
PL=Contents/Info.plist
V4=ecfb20ae1e8e8d3369ac64b399c1a817e507c12b0689ab8136e6c1f8ca773d1a
V3=e2958ab7a2dc4d0d20470255a2016bef68a21eb2c0deba2e0319ab0c9c28525c
PLIST=110490e47608d8426b8c3d3fc1270881c9fe051f50af99bbd182c521e27a912b   # the same in v3 and v4
BAK="$STAGE/VermilionAccel-v3-backup.kext"
die() { echo "install_052: ERROR: $*" >&2; exit 1; }
sha() { shasum -a 256 "$1" | cut -d' ' -f1; }
good() {   # good <kext> <binary sha256> <name>
	[ -f "$1/$BIN" ] && [ -f "$1/$PL" ] || die "$3 is missing at $1"
	[ "$(sha "$1/$BIN")" = "$2" ] || die "$3 at $1 is not the expected build (want $2)"
	[ "$(sha "$1/$PL")" = "$PLIST" ] || die "$3 at $1 has another Info.plist"
	codesign --verify --deep --strict "$1" || die "$3 at $1 does not pass codesign --verify --deep --strict"
}
TEST=0; [ -n "${ACCEL_DST:-}" ] && TEST=1
[ "$TEST" = 1 ] || [ "$(id -u)" = 0 ] || die "run as root: sudo sh $0"
[ -f "$DST/$BIN" ] || die "no installed kext at $DST"
cur=$(sha "$DST/$BIN")
echo "now:       $cur  $DST"

if [ "${ROLLBACK:-0}" = 1 ]; then
	SRC=$BAK want=$V3 name="the v3 backup"
else
	SRC="$STAGE/VermilionAccel-v4.kext" want=$V4 name="the staged v4"
fi
good "$SRC" "$want" "$name"
if [ "$cur" = "$want" ]; then
	echo "same:      already this one, not copied again"
else
	if [ "$want" = "$V4" ]; then
		[ "$cur" = "$V3" ] || die "the installed kext is not v3 ($V3): not replacing it"
		if [ ! -e "$BAK" ]; then
			cp -Rp "$DST" "$BAK.part"
			good "$BAK.part" "$V3" "the new backup"
			mv "$BAK.part" "$BAK"
		fi
		echo "backup:    $(sha "$BAK/$BIN")  $BAK"
	fi
	T=$(date +%Y%m%d%H%M%S)
	NEW="$DST.installing-$T"
	cp -R "$SRC" "$NEW"
	if [ "$TEST" = 0 ]; then chown -R root:wheel "$NEW"; fi
	find "$NEW" -type d -exec chmod 0755 {} +
	find "$NEW" -type f -exec chmod 0644 {} +
	good "$NEW" "$want" "the copy"
	OLD="$STAGE/VermilionAccel.kext.old-$T"
	mv "$DST" "$OLD"
	mv "$NEW" "$DST" || { mv "$OLD" "$DST"; die "could not move the new kext in: the old one is back"; }
	echo "installed: $(sha "$DST/$BIN")  $DST"
	echo "moved out: $OLD (you may delete it later)"
fi
good "$DST" "$want" "the installed kext"
echo "verified:  $DST (SHA-256, codesign --verify --deep --strict)"
sync
[ "$TEST" = 1 ] && { echo "ACCEL_DST set: no kmutil"; exit 0; }
echo "kmutil load -p $DST (it may answer that the kext is not approved yet)"
kmutil load -p "$DST" || echo "kmutil load returned $? (expected before the approval)"
cat <<'MSG'

NEXT:
  1. System Settings > Privacy & Security: click "Allow" for the VermilionAccel system software.
  2. Restart when macOS asks (or: sudo shutdown -r now). Until then the old kext keeps running.
  3. After the restart, debug.nvaccel_vm_refused stays 0:   sysctl debug.nvaccel_vm_refused
  Roll back: sudo ROLLBACK=1 sh install_052.sh, then Allow + restart.
MSG
