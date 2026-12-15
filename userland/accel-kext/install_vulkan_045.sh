#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 rdna3-macos contributors
# install_vulkan_045.sh (task 045): replace every installed libvulkan_radeon.dylib with the staged libvulkan_radeon-045.dylib
# (Mesa patches 0001..0027; 0027: Vulkan Video decode on VCN), as root, on the macOS guest:
#   sudo sh install_vulkan_045.sh
# RADV only, over task 043's: NVMTLDriver stays as it is (not checked here: RADV since 041 needs a plugin since 041).
# Replaced: PhxGPU/NVMTLDriver.bundle/Contents/MacOS/libvulkan_radeon.dylib, PhxGPU/nvmtl/ and the console user's ~/vk/.
# Each is backed up once: the bundle's next to the bundle (PhxGPU/NVMTLDriver.bundle-libvulkan_radeon.dylib.pre-045:
# codesign --deep would re-sign a Mach-O left inside it), the others to <copy>.pre-045. Everything is checked before
# anything is replaced; each copy is written to <copy>.installing and moved into place, and the bundle is re-signed and
# verified. Idempotent. No kext change and no reboot: processes started afterwards load it.
# Roll back: sudo ROLLBACK=1 sh install_vulkan_045.sh
# Test on copies: PHXGPU=<dir> R045_VKHOME=<dir> (both required together) instead of the system paths.
set -eu
STAGE=${STAGE:-$(cd "$(dirname "$0")" && pwd)}
NEWR="$STAGE/libvulkan_radeon-045.dylib"
WANTR=824ca377c55ddfb760506a68bb065758cc20e8c02fb08ed4f08a358e6c510435
ROLL=${ROLLBACK:-0}
die() { echo "install_vulkan_045: ERROR: $*" >&2; exit 1; }
sha() { shasum -a 256 "$1" | cut -d' ' -f1; }
[ "$(id -u)" = 0 ] || die "run as root: sudo sh $0"
[ -n "${PHXGPU:-}" ] && [ -z "${R045_VKHOME:-}" ] && die "PHXGPU needs R045_VKHOME too"
[ -z "${PHXGPU:-}" ] && [ -n "${R045_VKHOME:-}" ] && die "R045_VKHOME needs PHXGPU too"
PHX=${PHXGPU:-/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU}
BUNDLE="$PHX/NVMTLDriver.bundle"
CU=$(stat -f %Su /dev/console 2>/dev/null || echo root)
VKHOME=${R045_VKHOME:-$(dscl . -read "/Users/$CU" NFSHomeDirectory 2>/dev/null | awk '{print $2}')}
set -- "$BUNDLE/Contents/MacOS/libvulkan_radeon.dylib" "$PHX/nvmtl/libvulkan_radeon.dylib"
if [ -n "$VKHOME" ] && [ -f "$VKHOME/vk/libvulkan_radeon.dylib" ]; then set -- "$@" "$VKHOME/vk/libvulkan_radeon.dylib"; fi
bkp() { case "$1" in "$BUNDLE"/*) echo "$PHX/NVMTLDriver.bundle-$(basename "$1").pre-045" ;; *) echo "$1.pre-045" ;; esac; }
src() { if [ "$ROLL" = 1 ]; then bkp "$1"; else echo "$NEWR"; fi; }

if [ "$ROLL" != 1 ]; then
	[ -f "$NEWR" ] && [ "$(sha "$NEWR")" = "$WANTR" ] || die "$NEWR is missing or not the task 045 build (want $WANTR)"
fi
for c in "$@"; do
	[ -f "$c" ] || die "$c is missing"
	[ -L "$c" ] && die "$c is a symbolic link: not replacing it"
	[ "$ROLL" != 1 ] || [ -f "$(bkp "$c")" ] || die "no backup $(bkp "$c") to roll back to"
done
# signing changes the bytes, so files are compared without signatures; the copies stay for the user to delete
TMP=$(mktemp -d /tmp/vulkan045.XXXXXX)
for c in "$@"; do
	b=$(bkp "$c"); from=$(src "$c")
	if [ "$ROLL" != 1 ] && [ ! -e "$b" ]; then cp -p "$c" "$b"; echo "backup:    $(sha "$b")  $b"; fi
	cp "$c" "$TMP/a"; cp "$from" "$TMP/b"
	codesign --remove-signature "$TMP/a" 2>/dev/null || true; codesign --remove-signature "$TMP/b" 2>/dev/null || true
	if [ "$(sha "$TMP/a")" = "$(sha "$TMP/b")" ]; then echo "same:      $c (already this one)"; continue; fi
	own=$(stat -f %Su:%Sg "$c"); mode=$(stat -f %Lp "$c")
	cp "$from" "$c.installing"
	chown "$own" "$c.installing"; chmod "$mode" "$c.installing"
	mv -f "$c.installing" "$c"
	echo "installed: $(sha "$c")  $c"
done
echo "scratch:   $TMP (comparison copies: delete it when done)"
codesign --force --deep -s - "$BUNDLE"
codesign --verify --deep --strict "$BUNDLE" || die "codesign --verify --deep --strict failed on $BUNDLE"
echo "re-signed: $BUNDLE (verify --deep --strict OK)"
sync
cat <<'MSG'

NEXT: quit Safari completely (Cmd-Q) and reopen it; its new com.apple.WebKit.GPU loads the new RADV.
  Check (WebKit.GPU's own log): L="$(getconf DARWIN_USER_TEMP_DIR)com.apple.WebKit.GPU+com.apple.Safari/nvmtl.log"
          tail "$L"   (no "keep witness ... NOT seen")
  WindowServer keeps the old RADV until logout or restart.
  Roll back: sudo ROLLBACK=1 sh install_vulkan_045.sh, then reopen Safari.
MSG
