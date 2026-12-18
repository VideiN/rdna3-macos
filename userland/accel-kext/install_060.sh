#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 rdna3-macos contributors
# install_060.sh (task 060): install the staged VermilionAccel-v6.kext (NMX_FB, accel patches 0001-0009 + 0011-0017; 0017:
# an owed flip back to A is finished by the head 0 VBL tick: no frozen picture on B after a flip that never latched), as root,
# on the macOS guest:
#   sudo sh ~/rdna3-staging/install_060.sh
# Then: System Settings > Privacy & Security > Allow, and restart. The kext itself is PolyForm-Noncommercial-1.0.0
# (NullMoth Systems / Vermilion); this script is MIT. Nothing else is replaced.
# Steps: check the staged kext (SHA-256 of the binary and Info.plist, codesign) -> back up the installed kext once to
# VermilionAccel-v5-backup.kext next to this script -> copy v6 beside the installed kext, check it there -> move the
# installed kext aside into the staging folder -> move v6 in -> kmutil load -p. Nothing is deleted. Running it again is
# harmless. Roll back: sudo ROLLBACK=1 sh install_060.sh, then Allow + restart.
set -eu
STAGE=${STAGE:-$(cd "$(dirname "$0")" && pwd)}
DST=${ACCEL_DST:-/Library/Extensions/VermilionAccel.kext}   # ACCEL_DST = a copy to test on: no root, no kmutil
BIN=Contents/MacOS/VermilionAccel
PL=Contents/Info.plist
V6=d9d1f0fd52860ab163fd484ca8cfab33a2504b7af6bfad201d732be8de0e33e8
V5=73e0f62d91e23d92c06c9da1620c0aa37d59a0c74fb31f15171518186b6407ff
PLIST=110490e47608d8426b8c3d3fc1270881c9fe051f50af99bbd182c521e27a912b   # the same in v5 and v6
BAK="$STAGE/VermilionAccel-v5-backup.kext"
die() { echo "install_060: ERROR: $*" >&2; exit 1; }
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
	SRC=$BAK want=$V5 name="the v5 backup"
else
	SRC="$STAGE/VermilionAccel-v6.kext" want=$V6 name="the staged v6"
fi
good "$SRC" "$want" "$name"
if [ "$cur" = "$want" ]; then
	echo "same:      already this one, not copied again"
else
	if [ "$want" = "$V6" ]; then
		[ "$cur" = "$V5" ] || die "the installed kext is not v5 ($V5): not replacing it"
		if [ ! -e "$BAK" ]; then
			cp -Rp "$DST" "$BAK.part"
			good "$BAK.part" "$V5" "the new backup"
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
  3. After the restart: /var/log/rdna3boot.log ends in SUCCESS; sysctl debug.phxfb_flip_home_owed is 0 (read-only; with
     debug.phxfb_flip=1, _home_tries / _home_done count the homes to A that a flip which never latched left owed).
  Roll back: sudo ROLLBACK=1 sh install_060.sh, then Allow + restart.
MSG
