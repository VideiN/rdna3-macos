#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 rdna3-macos contributors
# install_nvmtl_037.sh (task 037): replace the NVMTLDriver executable of the installed NVMTLDriver.bundle with the staged
# NVMTLDriver-037 (userland/metal-plugin patches 0001..0005; 0005: in com.apple.WebKit.GPU a framebuffer-fetch draw is
# drawn whole instead of one triangle at a time behind a barrier each - the barrier between draws stays - and every
# submit census also logs a fetch census), as root, on the macOS guest:   sudo sh install_nvmtl_037.sh
# The plugin itself is PolyForm-Noncommercial-1.0.0 (NullMoth Systems / Vermilion); this script is MIT and only copies it.
# Only Contents/MacOS/NVMTLDriver changes; the bundle's libvulkan_radeon.dylib, libnvmtl_translate.dylib and Info.plist
# stay. The installed executable is backed up once to PhxGPU/NVMTLDriver.bundle-NVMTLDriver.pre-037 (next to the bundle:
# codesign --deep would re-sign a Mach-O left inside it), the new one is written to <exe>.installing and moved into place,
# and the bundle is re-signed (codesign --force --deep -s -, then --verify --deep --strict). Idempotent.
# No kext change and no reboot: processes started afterwards load it (quit and reopen Safari; WindowServer keeps the old
# plugin until logout or restart, and does not use the new path anyway).
# Roll back: sudo ROLLBACK=1 sh install_nvmtl_037.sh
# Test on a copy: PHXGPU=<dir holding an NVMTLDriver.bundle>.
set -eu
STAGE=${STAGE:-$(cd "$(dirname "$0")" && pwd)}
NEW="$STAGE/NVMTLDriver-037"
WANT=4ceb6c4064ed28b8f02e62fc3ce9ce95120355bccf5378e8ce75492cfac75ce3
PHX=${PHXGPU:-/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU}
BUNDLE="$PHX/NVMTLDriver.bundle"
EXE="$BUNDLE/Contents/MacOS/NVMTLDriver"
BAK="$PHX/NVMTLDriver.bundle-NVMTLDriver.pre-037"
ROLL=${ROLLBACK:-0}
die() { echo "install_nvmtl_037: ERROR: $*" >&2; exit 1; }
sha() { shasum -a 256 "$1" | cut -d' ' -f1; }
[ "$(id -u)" = 0 ] || die "run as root: sudo sh $0"
[ -f "$EXE" ] || die "$EXE is missing"
[ -L "$EXE" ] && die "$EXE is a symbolic link: not replacing it"
if [ "$ROLL" = 1 ]; then
	[ -f "$BAK" ] || die "no backup $BAK to roll back to"
	from=$BAK
else
	[ -f "$NEW" ] || die "$NEW is missing"
	[ "$(sha "$NEW")" = "$WANT" ] || die "$NEW is not the task 037 build (sha256 $(sha "$NEW"), want $WANT)"
	from=$NEW
	if [ ! -e "$BAK" ]; then cp -p "$EXE" "$BAK"; echo "backup:    $(sha "$BAK")  $BAK"; fi
fi
# the bundle signs its executable in place, so the installed one never equals the staged bytes: compare without signatures
TMP=$(mktemp -d /tmp/nvmtl037.XXXXXX)   # two unsigned copies for the comparison; left for the user to delete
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
echo "scratch:   $TMP (two copies of the executable, for the comparison above: delete it when done)"
codesign --force --deep -s - "$BUNDLE"
codesign --verify --deep --strict "$BUNDLE" || die "codesign --verify --deep --strict failed on $BUNDLE"
echo "re-signed: $BUNDLE (verify --deep --strict OK)"
sync
cat <<'MSG'

NEXT: quit Safari completely (Cmd-Q) and reopen it; its new com.apple.WebKit.GPU loads the new plugin.
  Check (WebKit.GPU's own log): L="$(getconf DARWIN_USER_TEMP_DIR)com.apple.WebKit.GPU+com.apple.Safari/nvmtl.log"
          grep 'split up to 0\|fetch census\|fetch pipeline' "$L" | tail
          ("... 0 in com.apple.WebKit.GPU: drawn whole ...", then per 4096 submissions "fetch census ... 0 split ...")
  Artifacts inside one canvas / CSS draw (text, overlapping shapes): NVMTL_FETCH_SPLIT_MAX cannot be set for Safari's
  GPU process, so roll back:  sudo ROLLBACK=1 sh install_nvmtl_037.sh, then reopen Safari (back to the 036 plugin).
MSG
