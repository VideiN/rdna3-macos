#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 rdna3-macos contributors
# install_050.sh (task 050): install the staged NVMTLDriver-050 (userland/metal-plugin patches 0001..0010; 0009 and 0010:
# app icons are drawn instead of left transparent), as root, on the macOS guest:
#   sudo sh install_050.sh
# The plugin is PolyForm-Noncommercial-1.0.0 (NullMoth Systems / Vermilion); this script is MIT and only copies it.
# Replaced: PhxGPU/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver (/Library/GPUBundles/NVMTLDriver.bundle links to that
# bundle). RADV, the translator and the video decoder stay as they are: RADV 045 or later and translator 047.
# The old file is backed up once, next to the bundle (PhxGPU/NVMTLDriver.bundle-NVMTLDriver.pre-050). Everything is
# checked before anything changes; the copy is written to <file>.installing and moved into place, and the bundle is
# re-signed and verified. Idempotent; nothing is deleted. No kext change.
# Roll back: sudo ROLLBACK=1 sh install_050.sh
# Test on a copy: PHXGPU=<dir> instead of the system path.
set -eu
STAGE=${STAGE:-$(cd "$(dirname "$0")" && pwd)}
NEW="$STAGE/NVMTLDriver-050"
WANT=0dff321b6d1378ea559a370ba8f69022c944ff5b854db491f009138114039994
WANTTR=e2f2000f01b5647c057e1939f507a634d08069874a6fa02429e27c668c5c9033
ROLL=${ROLLBACK:-0}
die() { echo "install_050: ERROR: $*" >&2; exit 1; }
sha() { shasum -a 256 "$1" | cut -d' ' -f1; }
[ "$(id -u)" = 0 ] || [ -n "${PHXGPU:-}" ] || die "run as root: sudo sh $0"
PHX=${PHXGPU:-/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU}
BUNDLE="$PHX/NVMTLDriver.bundle"
C="$BUNDLE/Contents/MacOS/NVMTLDriver"
TR="$BUNDLE/Contents/MacOS/libnvmtl_translate.dylib"
B="$PHX/NVMTLDriver.bundle-NVMTLDriver.pre-050"

for f in "$C" "$TR" "$BUNDLE/Contents/MacOS/libvulkan_radeon.dylib"; do
	[ -f "$f" ] || die "$f is missing"
	[ -L "$f" ] && die "$f is a symbolic link: not replacing it"
done
# signing changes the bytes, so files are compared without signatures; the copies stay for the user to delete
TMP=$(mktemp -d /tmp/nvmtl050.XXXXXX)
bare() { cp "$1" "$TMP/$2"; codesign --remove-signature "$TMP/$2" 2>/dev/null || true; sha "$TMP/$2"; }
if [ "$ROLL" = 1 ]; then
	[ -f "$B" ] || die "no backup $B to roll back to"
	FROM=$B
else
	[ -f "$NEW" ] && [ "$(sha "$NEW")" = "$WANT" ] || die "$NEW is missing or not the task 050 build (want $WANT)"
	FROM=$NEW
	if [ -f "$STAGE/libnvmtl_translate-047.dylib" ] && [ "$(sha "$STAGE/libnvmtl_translate-047.dylib")" = "$WANTTR" ]; then
		[ "$(bare "$TR" tr-live)" = "$(bare "$STAGE/libnvmtl_translate-047.dylib" tr-047)" ] \
			|| die "the installed translator is not task 047's: run install_video_047.sh first"
	fi
fi
if [ "$(bare "$C" live)" = "$(bare "$FROM" new)" ]; then
	echo "same:      $C (already this one)"
else
	if [ "$ROLL" != 1 ] && [ ! -e "$B" ]; then cp -p "$C" "$B"; echo "backup:    $(sha "$B")  $B"; fi
	own=$(stat -f %Su:%Sg "$C"); mode=$(stat -f %Lp "$C")
	cp "$FROM" "$C.installing"
	chown "$own" "$C.installing"; chmod "$mode" "$C.installing"
	mv -f "$C.installing" "$C"
	echo "installed: $(sha "$C")  $C"
fi
codesign --force --deep -s - "$BUNDLE"
codesign --verify --deep --strict "$BUNDLE" || die "codesign --verify --deep --strict failed on $BUNDLE"
echo "re-signed: $BUNDLE (verify --deep --strict OK)"
echo "scratch:   $TMP (comparison copies: delete it when done)"
sync
[ "$ROLL" != 1 ] || { echo "Rolled back: log out and in (or restart)."; exit 0; }
cat <<'MSG'

NEXT: programs that are already running keep the old plugin. Log out and in, or restart.
  The first drawing in each program translates its shaders again (once), so the first login is slower.
  If icons are still empty afterwards, they are blank pictures saved earlier: see task 050's report, "Icon cache".
  Roll back: sudo ROLLBACK=1 sh install_050.sh, then log out and in.
MSG
