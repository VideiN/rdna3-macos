#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 rdna3-macos contributors
# install_nvmtl_043.sh (task 043): install the staged NVMTLDriver-043 (userland/metal-plugin patches 0001..0008; 0008:
# small passes wait at the fragment stages) together with libvulkan_radeon-043.dylib (Mesa patches 0001..0026; 0025, 0026:
# what the later waits need), as root, on the macOS guest:
#   sudo sh install_nvmtl_043.sh
# The plugin is PolyForm-Noncommercial-1.0.0 (NullMoth Systems / Vermilion), RADV is MIT; this script is MIT and only
# copies them.
# Replaced: PhxGPU/NVMTLDriver.bundle/Contents/MacOS/{NVMTLDriver,libvulkan_radeon.dylib}, PhxGPU/nvmtl/ and the console
# user's ~/vk/ libvulkan_radeon.dylib. Each is backed up once: the bundle's two next to the bundle
# (PhxGPU/NVMTLDriver.bundle-<file>.pre-043: codesign --deep would re-sign a Mach-O left inside it), the others to
# <copy>.pre-043. Both staged files (or, rolling back, all backups) are checked before anything is replaced; each copy is
# written to <copy>.installing and moved into place, and the bundle is re-signed and verified. Idempotent.
# Both files go together, over task 041's: RADV since 041 needs a plugin since 041 (it reuses memory that an older plugin
# frees too early). So RADV goes in last, and out first on a roll back.
# No kext change and no reboot: processes started afterwards load it (quit and reopen Safari).
# Roll back: sudo ROLLBACK=1 sh install_nvmtl_043.sh
# Test on copies: PHXGPU=<dir> R043_VKHOME=<dir> (both required together) instead of the system paths.
set -eu
STAGE=${STAGE:-$(cd "$(dirname "$0")" && pwd)}
NEWP="$STAGE/NVMTLDriver-043"
NEWR="$STAGE/libvulkan_radeon-043.dylib"
WANTP=b225423fcf99cc75ced5aecac21900c8f7ecec856169a7c261e9026878e7a6ce
WANTR=0081846f7bc16a1e3569464aefb2702668c871000fcf6ef56a6d2839b1fda633
ROLL=${ROLLBACK:-0}
die() { echo "install_nvmtl_043: ERROR: $*" >&2; exit 1; }
sha() { shasum -a 256 "$1" | cut -d' ' -f1; }
[ "$(id -u)" = 0 ] || die "run as root: sudo sh $0"
[ -n "${PHXGPU:-}" ] && [ -z "${R043_VKHOME:-}" ] && die "PHXGPU needs R043_VKHOME too"
[ -z "${PHXGPU:-}" ] && [ -n "${R043_VKHOME:-}" ] && die "R043_VKHOME needs PHXGPU too"
PHX=${PHXGPU:-/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU}
BUNDLE="$PHX/NVMTLDriver.bundle"
CU=$(stat -f %Su /dev/console 2>/dev/null || echo root)
VKHOME=${R043_VKHOME:-$(dscl . -read "/Users/$CU" NFSHomeDirectory 2>/dev/null | awk '{print $2}')}
set -- "$BUNDLE/Contents/MacOS/libvulkan_radeon.dylib" "$PHX/nvmtl/libvulkan_radeon.dylib"
if [ -n "$VKHOME" ] && [ -f "$VKHOME/vk/libvulkan_radeon.dylib" ]; then set -- "$@" "$VKHOME/vk/libvulkan_radeon.dylib"; fi
if [ "$ROLL" = 1 ]; then set -- "$@" "$BUNDLE/Contents/MacOS/NVMTLDriver"; else set -- "$BUNDLE/Contents/MacOS/NVMTLDriver" "$@"; fi
bkp() { case "$1" in "$BUNDLE"/*) echo "$PHX/NVMTLDriver.bundle-$(basename "$1").pre-043" ;; *) echo "$1.pre-043" ;; esac; }
src() { if [ "$ROLL" = 1 ]; then bkp "$1"; else case "$1" in */NVMTLDriver) echo "$NEWP" ;; *) echo "$NEWR" ;; esac; fi; }

if [ "$ROLL" != 1 ]; then
	[ -f "$NEWP" ] && [ "$(sha "$NEWP")" = "$WANTP" ] || die "$NEWP is missing or not the task 043 build (want $WANTP)"
	[ -f "$NEWR" ] && [ "$(sha "$NEWR")" = "$WANTR" ] || die "$NEWR is missing or not the task 043 build (want $WANTR)"
fi
for c in "$@"; do
	[ -f "$c" ] || die "$c is missing"
	[ -L "$c" ] && die "$c is a symbolic link: not replacing it"
	[ "$ROLL" != 1 ] || [ -f "$(bkp "$c")" ] || die "no backup $(bkp "$c") to roll back to"
done
# signing changes the bytes, so files are compared without signatures; the copies stay for the user to delete
TMP=$(mktemp -d /tmp/nvmtl043.XXXXXX)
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
  Roll back: sudo ROLLBACK=1 sh install_nvmtl_043.sh, then reopen Safari.
MSG
