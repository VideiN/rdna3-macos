#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 rdna3-macos contributors
# install_nvmtl_036.sh (task 036): replace the NVMTLDriver executable of the installed NVMTLDriver.bundle with the staged
# NVMTLDriver-036 (userland/metal-plugin patches 0001..0004; 0004: IOSurfaces whose row is off RADV's 256-byte pitch
# alignment are copied to their pages by the GPU at each command buffer's end instead of read back on the CPU), as root,
# on the macOS guest:   sudo sh install_nvmtl_036.sh
# The plugin itself is PolyForm-Noncommercial-1.0.0 (NullMoth Systems / Vermilion); this script is MIT and only copies it.
# Only Contents/MacOS/NVMTLDriver changes; the bundle's libvulkan_radeon.dylib, libnvmtl_translate.dylib and Info.plist
# stay. The installed executable is backed up once to PhxGPU/NVMTLDriver.bundle-NVMTLDriver.pre-036 (next to the bundle:
# codesign --deep would re-sign a Mach-O left inside it), the new one is written to <exe>.installing and moved into place,
# and the bundle is re-signed (codesign --force --deep -s -, then --verify --deep --strict). Idempotent.
# No kext change and no reboot: processes started afterwards load it (quit and reopen Safari; WindowServer keeps the old
# plugin until logout or restart, and does not use the new path anyway).
# Roll back: sudo ROLLBACK=1 sh install_nvmtl_036.sh
# Test on a copy: PHXGPU=<dir holding an NVMTLDriver.bundle>.
set -eu
STAGE=${STAGE:-$(cd "$(dirname "$0")" && pwd)}
NEW="$STAGE/NVMTLDriver-036"
WANT=e99c9e49f2ac560f7638ebe929baa3503e87be9a8b6f3d0bb5cb284d0c6eb65e
PHX=${PHXGPU:-/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU}
BUNDLE="$PHX/NVMTLDriver.bundle"
EXE="$BUNDLE/Contents/MacOS/NVMTLDriver"
BAK="$PHX/NVMTLDriver.bundle-NVMTLDriver.pre-036"
ROLL=${ROLLBACK:-0}
die() { echo "install_nvmtl_036: ERROR: $*" >&2; exit 1; }
sha() { shasum -a 256 "$1" | cut -d' ' -f1; }
[ "$(id -u)" = 0 ] || die "run as root: sudo sh $0"
[ -f "$EXE" ] || die "$EXE is missing"
[ -L "$EXE" ] && die "$EXE is a symbolic link: not replacing it"
if [ "$ROLL" = 1 ]; then
	[ -f "$BAK" ] || die "no backup $BAK to roll back to"
	from=$BAK
else
	[ -f "$NEW" ] || die "$NEW is missing"
	[ "$(sha "$NEW")" = "$WANT" ] || die "$NEW is not the task 036 build (sha256 $(sha "$NEW"), want $WANT)"
	from=$NEW
	if [ ! -e "$BAK" ]; then cp -p "$EXE" "$BAK"; echo "backup:    $(sha "$BAK")  $BAK"; fi
fi
# the bundle signs its executable in place, so the installed one never equals the staged bytes: compare without signatures
TMP=$(mktemp -d /tmp/nvmtl036.XXXXXX)
cp "$EXE" "$TMP/a"; cp "$from" "$TMP/b"
codesign --remove-signature "$TMP/a" 2>/dev/null || true; codesign --remove-signature "$TMP/b" 2>/dev/null || true
if [ "$(sha "$TMP/a")" = "$(sha "$TMP/b")" ]; then
	echo "plugin:    $EXE (already this one)"
else
	own=$(stat -f %Su:%Sg "$EXE"); mode=$(stat -f %Lp "$EXE")
	cp "$from" "$EXE.installing"
	chown "$own" "$EXE.installing"; chmod "$mode" "$EXE.installing"
	mv -f "$EXE.installing" "$EXE"
	echo "plugin:    $(sha "$from")  -> $EXE"
fi
rm -rf "$TMP"
codesign --force --deep -s - "$BUNDLE"
codesign --verify --deep --strict "$BUNDLE" || die "codesign --verify --deep --strict failed on $BUNDLE"
echo "re-signed: $BUNDLE (verify --deep --strict OK)"
sync
cat <<'MSG'

NEXT: quit Safari completely (Cmd-Q) and reopen it; its new com.apple.WebKit.GPU loads the new plugin.
  Check (WebKit.GPU's own log): grep 'task 036' "$(getconf DARWIN_USER_TEMP_DIR)com.apple.WebKit.GPU+com.apple.Safari/nvmtl.log"
          ("... its pages imported ..." per canvas surface, "surface-out #N by the GPU copy ... no readback")
          sample $(pgrep -f com.apple.WebKit.GPU | head -1) 1   (MetalContext::finish / waitUntilCompleted far below ~163)
  Roll back: sudo ROLLBACK=1 sh install_nvmtl_036.sh, then reopen Safari.
MSG
