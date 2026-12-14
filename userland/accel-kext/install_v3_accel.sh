#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 rdna3-macos contributors
# install_v3_accel.sh (task 032): install the staged VermilionAccel-v3.kext (NMX_FB, patches 0001-0009 + 0011-0014:
# the 'N48N' proxy of RDNA3Graphics for sandboxed apps, head 0's VBL locked to OTG0, the opt-in A/B flip through
# RDNA3Graphics 0.15.1+) and the staged RADV libvulkan_radeon-v3.dylib (Mesa 0021: falls back to that proxy), as root,
# on the macOS guest:   sudo sh install_v3_accel.sh
# It lives next to the staged files (default: its own directory, /Users/<you>/rdna3-staging):
#   VermilionAccel-v3.kext       the staged bundle (the kext itself is PolyForm-Noncommercial-1.0.0, NullMoth Systems /
#                                Vermilion; this script is MIT)
#   libvulkan_radeon-v3.dylib    the staged RADV (MIT, Mesa)
#   VermilionAccel-v3.sha256     "<sha256>  <file>" for the kext binary, its Info.plist and the dylib
# Steps: check the staged hashes -> back up /Library/Extensions/VermilionAccel.kext once to VermilionAccel-v2-backup.kext
# (the 54744950... build) -> copy the staged bundle in (root:wheel, 0755 / 0644) -> every installed copy of
# libvulkan_radeon.dylib (the NVMTLDriver bundle's, PhxGPU/nvmtl's and ~/vk's of the console user; separate files, not
# links) is backed up once to <copy>.pre-v3 (the bundle's: PhxGPU/NVMTLDriver.bundle-libvulkan_radeon.dylib.pre-v3) and
# replaced, the NVMTLDriver bundle re-signed (codesign --force --deep -s -,
# then --verify --strict) -> kmutil load -p. Idempotent: backups are never overwritten, identical files not copied again.
# Then: System Settings > Privacy & Security > Allow, restart.
# Roll back both: sudo ROLLBACK=1 sh install_v3_accel.sh (the backup kext + every .pre-v3 dylib), then Allow + restart.
set -eu
STAGE=${STAGE:-$(cd "$(dirname "$0")" && pwd)}
DST=${V3_DST:-/Library/Extensions/VermilionAccel.kext}   # V3_DST / PHXGPU / V3_VKHOME / V3_KMUTIL=0: a sandbox test only
SRC="$STAGE/VermilionAccel-v3.kext"
DYL="$STAGE/libvulkan_radeon-v3.dylib"
SUMS="$STAGE/VermilionAccel-v3.sha256"
BAK="$STAGE/VermilionAccel-v2-backup.kext"
BIN=Contents/MacOS/VermilionAccel
PHX=${PHXGPU:-/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU}
BUNDLE="$PHX/NVMTLDriver.bundle"
die() { echo "install_v3_accel: ERROR: $*" >&2; exit 1; }
sha() { shasum -a 256 "$1" | cut -d' ' -f1; }
[ "$(id -u)" = 0 ] || die "run as root: sudo sh $0"
CU=$(stat -f %Su /dev/console 2>/dev/null || echo root)
VKHOME=${V3_VKHOME:-$(dscl . -read "/Users/$CU" NFSHomeDirectory 2>/dev/null | awk '{print $2}')}
COPIES="$BUNDLE/Contents/MacOS/libvulkan_radeon.dylib $PHX/nvmtl/libvulkan_radeon.dylib"
[ -n "$VKHOME" ] && [ -f "$VKHOME/vk/libvulkan_radeon.dylib" ] && COPIES="$COPIES $VKHOME/vk/libvulkan_radeon.dylib"
ROLL=${ROLLBACK:-0}
# <copy>.pre-v3, except the bundle's: a Mach-O left in Contents/MacOS would be re-signed by codesign --deep (its bytes
# change) and sealed into the bundle, so that one is kept next to the bundle
bkp() { case "$1" in "$BUNDLE"/*) echo "$PHX/NVMTLDriver.bundle-libvulkan_radeon.dylib.pre-v3" ;; *) echo "$1.pre-v3" ;; esac; }

if [ "$ROLL" = 1 ]; then
	[ -f "$BAK/$BIN" ] || die "no backup at $BAK"
	for c in $COPIES; do [ -f "$(bkp "$c")" ] || die "no dylib backup $(bkp "$c")"; done
	SRC=$BAK
	echo "ROLLBACK: installing the backup $BAK and every .pre-v3 dylib"
else
	[ -f "$SRC/$BIN" ] || die "no staged kext at $SRC"
	[ -f "$DYL" ] || die "no staged dylib at $DYL"
	[ -f "$SUMS" ] || die "no $SUMS"
	(cd "$STAGE" && shasum -a 256 -c "$SUMS") || die "the staged files do not match $SUMS: not installing"
fi

# ---- the kext
new=$(sha "$SRC/$BIN")
if [ -f "$DST/$BIN" ]; then
	cur=$(sha "$DST/$BIN")
	echo "installed: $cur  $DST/$BIN"
	if [ ! -e "$BAK" ] && [ "$ROLL" != 1 ]; then
		cp -Rp "$DST" "$BAK"
		echo "backup:    $(sha "$BAK/$BIN")  $BAK/$BIN"
	else
		echo "backup:    kept ($BAK)"
	fi
else
	cur=none
	echo "installed: none"
fi
echo "to install: $new  $SRC/$BIN"
if [ "$cur" = "$new" ]; then
	echo "the installed binary is already this one: not copied again"
else
	rm -rf "$DST.installing"
	cp -R "$SRC" "$DST.installing"
	chown -R root:wheel "$DST.installing"
	find "$DST.installing" -type d -exec chmod 0755 {} +
	find "$DST.installing" -type f -exec chmod 0644 {} +
	rm -rf "$DST"
	mv "$DST.installing" "$DST"
	echo "copied:    $(sha "$DST/$BIN")  $DST/$BIN"
fi

# ---- the dylib, every copy
for c in $COPIES; do
	[ -f "$c" ] || die "$c is missing"
	[ -L "$c" ] && die "$c is a symbolic link: not replacing it (expected a separate copy)"
	from=$DYL b=$(bkp "$c")
	if [ "$ROLL" = 1 ]; then from=$b; elif [ ! -e "$b" ]; then cp -p "$c" "$b"; echo "backup:    $(sha "$b")  $b"; fi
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

[ "${V3_KMUTIL:-1}" = 0 ] && { echo "V3_KMUTIL=0: no kmutil load"; exit 0; }
echo "kmutil load -p $DST (macOS stages the auxiliary kernel collection; it may answer that the kext is not approved yet)"
kmutil load -p "$DST" || echo "kmutil load returned $? (expected before the approval)"
cat <<'MSG'

NEXT (about a minute):
  1. System Settings > Privacy & Security: click "Allow" for the VermilionAccel system software, then restart when
     macOS asks (or: sudo shutdown -r now). The dylib is live for new processes already.
  2. After the restart: sysctl debug.phxfb_vbl_locked_ticks advances (head 0 on OTG0's vblank);
     RADV_DARWIN_PROXY=1 ~/vk/rdna3_vk_test prints "via the NMXAccel 'N48N' proxy" and passes.
     The A/B flip stays off until: sudo sysctl debug.phxfb_flip=1
  Roll back both: sudo ROLLBACK=1 sh install_v3_accel.sh, then Allow + restart.
MSG
