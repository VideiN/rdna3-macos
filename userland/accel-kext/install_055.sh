#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 rdna3-macos contributors
# install_055.sh (task 055), as root, on the macOS guest:
#   sudo sh install_055.sh
# 1. NVMTLDriver-055 (userland/metal-plugin patches 0001..0015; 0014, 0015: empty HDR exports, specks in targets that read
#    themselves).
# 2. libnvmtl_translate-055.dylib (userland/translator patches 0001..0004; 0003, 0004: Icon Composer 2's shaders).
# The plugin is PolyForm-Noncommercial-1.0.0 (NullMoth Systems / Vermilion), the translator LGPL-3.0-or-later; this script
# is MIT and only copies them. Both go into PhxGPU/NVMTLDriver.bundle/Contents/MacOS. RADV (045 or later) and the video
# decoder stay as they are. No kext, OpenCore or QEMU change.
# Each old file is backed up once, next to the bundle (PhxGPU/NVMTLDriver.bundle-<file>.pre-055).
# Everything is checked before anything changes; a copy is written to <file>.installing and moved into place, and the
# bundle is re-signed and verified. Idempotent; nothing is deleted.
# Roll back: sudo ROLLBACK=1 sh install_055.sh
# Test on a copy: PHXGPU=<dir> instead of the system path.
set -eu
STAGE=${STAGE:-$(cd "$(dirname "$0")" && pwd)}
WANT_NVMTLDriver=af7abe500178f2d47d4b71c3c8b0bc569a21df4ce1eb9c64cae03eda2346f1e9
WANT_libnvmtl_translate=21890972cd685b475c724669af791112816201f9bbd06d8bc91ade632378126f
ROLL=${ROLLBACK:-0}
die() { echo "install_055: ERROR: $*" >&2; exit 1; }
sha() { shasum -a 256 "$1" | cut -d' ' -f1; }
[ -n "${PHXGPU:-}" ] || [ "$(id -u)" = 0 ] || die "run as root: sudo sh $0"
PHX=${PHXGPU:-/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU}
BUNDLE="$PHX/NVMTLDriver.bundle"
BIN="$BUNDLE/Contents/MacOS"
staged() { case $1 in NVMTLDriver) echo "$STAGE/NVMTLDriver-055" ;; *) echo "$STAGE/libnvmtl_translate-055.dylib" ;; esac; }
want() { case $1 in NVMTLDriver) echo "$WANT_NVMTLDriver" ;; *) echo "$WANT_libnvmtl_translate" ;; esac; }
FILES="NVMTLDriver libnvmtl_translate.dylib"

for n in $FILES libvulkan_radeon.dylib; do
	[ -f "$BIN/$n" ] || die "$BIN/$n is missing"
	[ ! -L "$BIN/$n" ] || die "$BIN/$n is a symbolic link: not replacing it"
done
for n in $FILES; do
	if [ "$ROLL" = 1 ]; then
		[ -f "$BUNDLE-$n.pre-055" ] || die "no backup $BUNDLE-$n.pre-055 to roll back to"
	else
		f=$(staged "$n")
		[ -f "$f" ] && [ "$(sha "$f")" = "$(want "$n")" ] || die "$f is missing or not the task 055 build (want $(want "$n"))"
	fi
done
# signing changes the bytes, so files are compared without signatures; the copies stay for the user to delete
TMP=$(mktemp -d /tmp/nvmtl055.XXXXXX)
bare() { cp "$1" "$TMP/$2"; codesign --remove-signature "$TMP/$2" 2>/dev/null || true; sha "$TMP/$2"; }
for n in $FILES; do
	C="$BIN/$n"; B="$BUNDLE-$n.pre-055"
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
echo "scratch:   $TMP (comparison copies: delete it when done)"
sync
[ "$ROLL" != 1 ] || { echo "Rolled back: restart the virtual machine when convenient."; exit 0; }
cat <<'MSG'

NEXT: quit Icon Composer and open it again. Other programs use the new plugin when they start next; restart the virtual
  machine when convenient for all of them. The first start of each program is slower once: the new translator makes all
  cached shaders again. If the machine was not restarted since install_054.sh, the restart also ends PerfPowerServices'
  loop (one virtual CPU at 100 %).
  Roll back: sudo ROLLBACK=1 sh install_055.sh, then restart.
MSG
