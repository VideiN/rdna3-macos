#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 rdna3-macos contributors
# install_nvmtl_041.sh (task 041): install the staged NVMTLDriver-041 (userland/metal-plugin patches 0001..0007; 0007: a draw
# pays only for what changed) together with libvulkan_radeon-041.dylib (Mesa patches 0001..0024; 0024 reuses the command
# stream buffers of finished command buffers), as root, on the macOS guest:
#   sudo sh install_nvmtl_041.sh
# The plugin is PolyForm-Noncommercial-1.0.0 (NullMoth Systems / Vermilion), RADV is MIT; this script is MIT and only
# copies them.
# Replaced: PhxGPU/NVMTLDriver.bundle/Contents/MacOS/{NVMTLDriver,libvulkan_radeon.dylib}, PhxGPU/nvmtl/ and the console
# user's ~/vk/ libvulkan_radeon.dylib. Each is backed up once: the bundle's two next to the bundle
# (PhxGPU/NVMTLDriver.bundle-<file>.pre-041: codesign --deep would re-sign a Mach-O left inside it), the others to
# <copy>.pre-041. Both staged files (or, rolling back, all backups) are checked before anything is replaced; each copy is
# written to <copy>.installing and moved into place, and the bundle is re-signed and verified. Idempotent.
# Both files go together: RADV 041 under an older plugin would reuse memory that plugin frees without knowing the GPU is
# done with it (a command buffer whose completion was never seen). So RADV goes in last, and out first on a roll back.
# No kext change and no reboot: processes started afterwards load it (quit and reopen Safari).
# Roll back: sudo ROLLBACK=1 sh install_nvmtl_041.sh
# Test on copies: PHXGPU=<dir> R041_VKHOME=<dir> (both required together) instead of the system paths.
set -eu
STAGE=${STAGE:-$(cd "$(dirname "$0")" && pwd)}
NEWP="$STAGE/NVMTLDriver-041"
NEWR="$STAGE/libvulkan_radeon-041.dylib"
WANTP=843d5e4b5a8be295d0820498765e91d4ee9db3794f3fd4dc3bd8dcb3b73c8290
WANTR=837e64a8059c6c482c7e47ee42040a76d10e07bf73b7ec4f54f48445b04563cc
ROLL=${ROLLBACK:-0}
die() { echo "install_nvmtl_041: ERROR: $*" >&2; exit 1; }
sha() { shasum -a 256 "$1" | cut -d' ' -f1; }
[ "$(id -u)" = 0 ] || die "run as root: sudo sh $0"
[ -n "${PHXGPU:-}" ] && [ -z "${R041_VKHOME:-}" ] && die "PHXGPU needs R041_VKHOME too"
[ -z "${PHXGPU:-}" ] && [ -n "${R041_VKHOME:-}" ] && die "R041_VKHOME needs PHXGPU too"
PHX=${PHXGPU:-/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU}
BUNDLE="$PHX/NVMTLDriver.bundle"
CU=$(stat -f %Su /dev/console 2>/dev/null || echo root)
VKHOME=${R041_VKHOME:-$(dscl . -read "/Users/$CU" NFSHomeDirectory 2>/dev/null | awk '{print $2}')}
set -- "$BUNDLE/Contents/MacOS/libvulkan_radeon.dylib" "$PHX/nvmtl/libvulkan_radeon.dylib"
if [ -n "$VKHOME" ] && [ -f "$VKHOME/vk/libvulkan_radeon.dylib" ]; then set -- "$@" "$VKHOME/vk/libvulkan_radeon.dylib"; fi
if [ "$ROLL" = 1 ]; then set -- "$@" "$BUNDLE/Contents/MacOS/NVMTLDriver"; else set -- "$BUNDLE/Contents/MacOS/NVMTLDriver" "$@"; fi
bkp() { case "$1" in "$BUNDLE"/*) echo "$PHX/NVMTLDriver.bundle-$(basename "$1").pre-041" ;; *) echo "$1.pre-041" ;; esac; }
src() { if [ "$ROLL" = 1 ]; then bkp "$1"; else case "$1" in */NVMTLDriver) echo "$NEWP" ;; *) echo "$NEWR" ;; esac; fi; }

if [ "$ROLL" != 1 ]; then
	[ -f "$NEWP" ] && [ "$(sha "$NEWP")" = "$WANTP" ] || die "$NEWP is missing or not the task 041 build (want $WANTP)"
	[ -f "$NEWR" ] && [ "$(sha "$NEWR")" = "$WANTR" ] || die "$NEWR is missing or not the task 041 build (want $WANTR)"
fi
for c in "$@"; do
	[ -f "$c" ] || die "$c is missing"
	[ -L "$c" ] && die "$c is a symbolic link: not replacing it"
	[ "$ROLL" != 1 ] || [ -f "$(bkp "$c")" ] || die "no backup $(bkp "$c") to roll back to"
done
# signing changes the bytes, so files are compared without signatures; the copies stay for the user to delete
TMP=$(mktemp -d /tmp/nvmtl041.XXXXXX)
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

NEXT: quit Safari completely (Cmd-Q) and reopen it; its new com.apple.WebKit.GPU loads both files.
  Check (WebKit.GPU's own log): L="$(getconf DARWIN_USER_TEMP_DIR)com.apple.WebKit.GPU+com.apple.Safari/nvmtl.log"
          tail "$L"   (no "keep witness ... NOT seen")
  WindowServer keeps the old files until logout or restart.
  Roll back: sudo ROLLBACK=1 sh install_nvmtl_041.sh, then reopen Safari.
MSG
