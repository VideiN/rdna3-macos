#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 rdna3-macos contributors
# install_radv_035.sh (task 035): replace every installed libvulkan_radeon.dylib with the staged
# libvulkan_radeon-035.dylib (Mesa 0001..0022; 0022 puts RADV's command and upload buffers in cached GTT instead of
# write-combined BAR VRAM), as root, on the macOS guest:   sudo sh install_radv_035.sh
# Copies replaced (separate files, not links): PhxGPU/NVMTLDriver.bundle/Contents/MacOS/, PhxGPU/nvmtl/ and the console
# user's ~/vk/. Each is backed up once to <copy>.pre-035; the bundle's goes next to the bundle
# (PhxGPU/NVMTLDriver.bundle-libvulkan_radeon.dylib.pre-035), because codesign --deep would re-sign a Mach-O left inside
# it. Each copy is written to <copy>.installing and moved into place, then the bundle is re-signed (codesign --force
# --deep -s -, then --verify --strict). Idempotent. No kext change and no reboot: processes started afterwards load the
# new dylib (quit and reopen Safari; WindowServer keeps the old one until logout or restart).
# Roll back: sudo ROLLBACK=1 sh install_radv_035.sh
# Test on copies: PHXGPU=<dir> R035_VKHOME=<dir> (both required together) instead of the system paths.
set -eu
STAGE=${STAGE:-$(cd "$(dirname "$0")" && pwd)}
DYL="$STAGE/libvulkan_radeon-035.dylib"
WANT=c613405e9b19ca022cd8684f75d14d015cdede308086ea45faa766face843c12
PHX=${PHXGPU:-/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU}
BUNDLE="$PHX/NVMTLDriver.bundle"
ROLL=${ROLLBACK:-0}
die() { echo "install_radv_035: ERROR: $*" >&2; exit 1; }
sha() { shasum -a 256 "$1" | cut -d' ' -f1; }
[ "$(id -u)" = 0 ] || die "run as root: sudo sh $0"
if [ "$ROLL" != 1 ]; then
	[ -f "$DYL" ] || die "$DYL is missing"
	[ "$(sha "$DYL")" = "$WANT" ] || die "$DYL is not the task 035 build (sha256 $(sha "$DYL"), want $WANT)"
fi
CU=$(stat -f %Su /dev/console 2>/dev/null || echo root)
VKHOME=${R035_VKHOME:-$(dscl . -read "/Users/$CU" NFSHomeDirectory 2>/dev/null | awk '{print $2}')}
COPIES="$BUNDLE/Contents/MacOS/libvulkan_radeon.dylib $PHX/nvmtl/libvulkan_radeon.dylib"
[ -n "$VKHOME" ] && [ -f "$VKHOME/vk/libvulkan_radeon.dylib" ] && COPIES="$COPIES $VKHOME/vk/libvulkan_radeon.dylib"
bkp() { case "$1" in "$BUNDLE"/*) echo "$PHX/NVMTLDriver.bundle-libvulkan_radeon.dylib.pre-035" ;; *) echo "$1.pre-035" ;; esac; }

for c in $COPIES; do
	[ -f "$c" ] || die "$c is missing"
	[ -L "$c" ] && die "$c is a symbolic link: not replacing it (expected a separate copy)"
	from=$DYL b=$(bkp "$c")
	if [ "$ROLL" = 1 ]; then
		[ -f "$b" ] || die "no backup $b to roll back to"
		from=$b
	elif [ ! -e "$b" ]; then
		cp -p "$c" "$b"
		echo "backup:    $(sha "$b")  $b"
	fi
	if [ "$(sha "$c")" = "$(sha "$from")" ]; then
		echo "dylib:     $(sha "$c")  $c (already this one)"
		continue
	fi
	own=$(stat -f %Su:%Sg "$c"); mode=$(stat -f %Lp "$c")
	cp "$from" "$c.installing"
	chown "$own" "$c.installing"; chmod "$mode" "$c.installing"
	mv -f "$c.installing" "$c"
	echo "dylib:     $(sha "$c")  $c"
done
codesign --force --deep -s - "$BUNDLE"
codesign --verify --strict "$BUNDLE" || die "codesign --verify --strict failed on $BUNDLE"
echo "re-signed: $BUNDLE (verify --strict OK)"
sync
cat <<'MSG'

NEXT: quit Safari completely (Cmd-Q) and reopen it; its new com.apple.WebKit.GPU loads the new dylib.
  Check:  lsof -p $(pgrep -f com.apple.WebKit.GPU | head -1) | grep libvulkan_radeon   (the bundle's copy, new inode)
          sample $(pgrep -f com.apple.WebKit.GPU | head -1) 1   (radv_CmdDrawIndexed self time far below ~232)
  WindowServer and other running apps keep the old dylib until they restart (logout / restart for WindowServer).
  Roll back: sudo ROLLBACK=1 sh install_radv_035.sh, then reopen Safari.
MSG
