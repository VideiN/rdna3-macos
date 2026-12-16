#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 rdna3-macos contributors
# install_054.sh (task 054), as root, on the macOS guest:
#   sudo sh install_054.sh
# 1. NVMTLDriver-054 (userland/metal-plugin patches 0001..0013; 0013: the shader cache works in Safari's sandbox).
# 2. libnvmtl_translate-054.dylib (userland/translator patches 0001..0002; 0002: the iOS Simulator's ASTC decoder).
# 3. SMCMonitorCadence = 0 in /Library/Preferences/com.apple.powerlogd: PerfPowerServices does not start its SMC monitor,
#    which never ends on QEMU's SMC and keeps one virtual CPU at 100 %. KEEP_SMC_MONITOR=1 leaves this out.
# The plugin is PolyForm-Noncommercial-1.0.0 (NullMoth Systems / Vermilion), the translator LGPL-3.0-or-later; this script
# is MIT and only copies them. Both go into PhxGPU/NVMTLDriver.bundle/Contents/MacOS. RADV (045 or later) and the video
# decoder stay as they are. No kext, OpenCore or QEMU change.
# Each old file is backed up once, next to the bundle (PhxGPU/NVMTLDriver.bundle-<file>.pre-054), and so is the old
# setting (PhxGPU/SMCMonitorCadence.pre-054). Everything is checked before anything changes; a copy is written to
# <file>.installing and moved into place, and the bundle is re-signed and verified. Idempotent; nothing is deleted.
# Roll back: sudo ROLLBACK=1 sh install_054.sh
# Test on a copy: PHXGPU=<dir> PREFS=<path without .plist> instead of the system paths.
set -eu
STAGE=${STAGE:-$(cd "$(dirname "$0")" && pwd)}
WANT_NVMTLDriver=850dd99cd408e6623230581433e72baa31a344b2b63c5c736412da12ea4297bf
WANT_libnvmtl_translate=9160e65bc789e9ec85dd27c1926134d72b6c607cf4950108c99b38be3f73f4b1
ROLL=${ROLLBACK:-0}
die() { echo "install_054: ERROR: $*" >&2; exit 1; }
sha() { shasum -a 256 "$1" | cut -d' ' -f1; }
if [ -n "${PHXGPU:-}" ]; then
	[ -n "${PREFS:-}" ] || die "PHXGPU is a test copy: give PREFS too, or the system setting would change"
else
	[ "$(id -u)" = 0 ] || die "run as root: sudo sh $0"
fi
PHX=${PHXGPU:-/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU}
PREFS=${PREFS:-/Library/Preferences/com.apple.powerlogd}
KEY=SMCMonitorCadence
BUNDLE="$PHX/NVMTLDriver.bundle"
BIN="$BUNDLE/Contents/MacOS"
SMCB="$PHX/$KEY.pre-054"
staged() { case $1 in NVMTLDriver) echo "$STAGE/NVMTLDriver-054" ;; *) echo "$STAGE/libnvmtl_translate-054.dylib" ;; esac; }
want() { case $1 in NVMTLDriver) echo "$WANT_NVMTLDriver" ;; *) echo "$WANT_libnvmtl_translate" ;; esac; }
FILES="NVMTLDriver libnvmtl_translate.dylib"

for n in $FILES libvulkan_radeon.dylib; do
	[ -f "$BIN/$n" ] || die "$BIN/$n is missing"
	[ ! -L "$BIN/$n" ] || die "$BIN/$n is a symbolic link: not replacing it"
done
for n in $FILES; do
	if [ "$ROLL" = 1 ]; then
		[ -f "$BUNDLE-$n.pre-054" ] || die "no backup $BUNDLE-$n.pre-054 to roll back to"
	else
		f=$(staged "$n")
		[ -f "$f" ] && [ "$(sha "$f")" = "$(want "$n")" ] || die "$f is missing or not the task 054 build (want $(want "$n"))"
	fi
done
# signing changes the bytes, so files are compared without signatures; the copies stay for the user to delete
TMP=$(mktemp -d /tmp/nvmtl054.XXXXXX)
bare() { cp "$1" "$TMP/$2"; codesign --remove-signature "$TMP/$2" 2>/dev/null || true; sha "$TMP/$2"; }
for n in $FILES; do
	C="$BIN/$n"; B="$BUNDLE-$n.pre-054"
	if [ "$ROLL" = 1 ]; then FROM=$B; else FROM=$(staged "$n"); fi
	if [ "$(bare "$C" "live-$n")" = "$(bare "$FROM" "new-$n")" ]; then
		echo "same:      $C (already this one)"
		continue
	fi
	if [ "$ROLL" != 1 ] && [ ! -e "$B" ]; then cp -p "$C" "$B"; echo "backup:    $(sha "$B")  $B"; fi
	own=$(stat -f %Su:%Sg "$C"); mode=$(stat -f %Lp "$C")
	cp "$FROM" "$C.installing"
	chown "$own" "$C.installing"; chmod "$mode" "$C.installing"
	mv -f "$C.installing" "$C"
	echo "installed: $(sha "$C")  $C"
done
codesign --force --deep -s - "$BUNDLE"
codesign --verify --deep --strict "$BUNDLE" || die "codesign --verify --deep --strict failed on $BUNDLE"
echo "re-signed: $BUNDLE (verify --deep --strict OK)"

now=$(defaults read "$PREFS" "$KEY" 2>/dev/null || echo absent)
if [ "$ROLL" = 1 ]; then
	if [ -f "$SMCB" ]; then
		old=$(cat "$SMCB")
		if [ "$old" = "$now" ]; then echo "same:      $KEY ($now)"
		elif [ "$old" = absent ]; then defaults delete "$PREFS" "$KEY"; echo "setting:   $KEY removed (the system's default, 20 s)"
		else defaults write "$PREFS" "$KEY" -int "$old"; echo "setting:   $KEY = $old"; fi
	fi
elif [ "${KEEP_SMC_MONITOR:-0}" = 1 ]; then
	echo "setting:   $KEY left as it is ($now)"
elif [ "$now" = 0 ]; then
	echo "same:      $KEY (already 0)"
else
	[ -e "$SMCB" ] || echo "$now" > "$SMCB"
	defaults write "$PREFS" "$KEY" -int 0
	[ "$(defaults read "$PREFS" "$KEY")" = 0 ] || die "$KEY was not stored in $PREFS"
	echo "setting:   $KEY = 0 in $PREFS (was $now)"
fi
echo "scratch:   $TMP (comparison copies: delete it when done)"
sync
[ "$ROLL" != 1 ] || { echo "Rolled back: restart the virtual machine when convenient."; exit 0; }
cat <<'MSG'

NEXT: restart the virtual machine when convenient. Programs that are already running keep the old plugin, and
  PerfPowerServices reads its setting when it starts.
  The first login and the first start of each program are slower once: the new translator makes all cached shaders again.
  Check afterwards:
    ps -Ao pcpu,time,comm | grep PerfPowerServices      (no longer near 100 %)
  Roll back: sudo ROLLBACK=1 sh install_054.sh, then restart.
MSG
