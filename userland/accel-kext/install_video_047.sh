#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 rdna3-macos contributors
# install_video_047.sh (task 047): as root, on the macOS guest:   sudo sh install_video_047.sh
#   A. replaces every installed libnvmtl_translate.dylib (VideoToolbox's pixel transfer wrote nothing: black pictures)
#   B. adds the VCN 4.0 video decoder to NVMTLDriver.bundle/Contents/MacOS: libphxdec_hevc.dylib, libavcodec_phx.61.dylib
#      and libavutil_phx.59.dylib. NVMTLDriver already looks for it and registers it in every process with a Metal
#      device, WindowServer excepted. /Library/Video and the sealed system volume are not touched.
# Needs NVMTLDriver 043 and RADV 045 or later (not checked here). No kext change and no reboot.
# The translator is backed up once, to PhxGPU/NVMTLDriver.bundle-libnvmtl_translate.dylib.pre-047 for the bundle's copy
# and <copy>.pre-047 for the others. Everything is checked before anything changes; files are written to <file>.installing
# and moved into place; the bundle is re-signed and verified. Idempotent; nothing is deleted.
# Roll back: sudo ROLLBACK=1 sh install_video_047.sh (the decoder's files move to PhxGPU/NVMTLDriver.bundle-<file>.off-047)
# Decoder off without a rollback: sudo touch <PhxGPU>/nvmtl/phxdec-off (one codec: phxdec-off-h264, -hevc, -av1)
# Test on copies: PHXGPU=<dir> R047_VKHOME=<dir> (both required together) instead of the system paths.
set -eu
STAGE=${STAGE:-$(cd "$(dirname "$0")" && pwd)}
ROLL=${ROLLBACK:-0}
TR=libnvmtl_translate.dylib
# the decoder last: a process that starts meanwhile must not find it without its libraries
ADDED="libavutil_phx.59.dylib libavcodec_phx.61.dylib libphxdec_hevc.dylib"
staged() { echo "$STAGE/${1%.dylib}-047.dylib"; }
want() {
	case "$1" in
	libnvmtl_translate.dylib) echo e2f2000f01b5647c057e1939f507a634d08069874a6fa02429e27c668c5c9033 ;;
	libphxdec_hevc.dylib)     echo 46d5951477ff0820142015a5bd023e507624b279eaf3081fc45040e4d0ded5e5 ;;
	libavcodec_phx.61.dylib)  echo cb6b7a71440576608a112ed0dfba8135a0d917b4961ff55d594abdec7dfad036 ;;
	libavutil_phx.59.dylib)   echo c1714add639fbb4113cee88e014c17f82912ebc8c677edf94435603989da4101 ;;
	esac
}
die() { echo "install_video_047: ERROR: $*" >&2; exit 1; }
sha() { shasum -a 256 "$1" | cut -d' ' -f1; }
[ "$(id -u)" = 0 ] || die "run as root: sudo sh $0"
[ -n "${PHXGPU:-}" ] && [ -z "${R047_VKHOME:-}" ] && die "PHXGPU needs R047_VKHOME too"
[ -z "${PHXGPU:-}" ] && [ -n "${R047_VKHOME:-}" ] && die "R047_VKHOME needs PHXGPU too"
PHX=${PHXGPU:-/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU}
BUNDLE="$PHX/NVMTLDriver.bundle"; BIN="$BUNDLE/Contents/MacOS"
CU=$(stat -f %Su /dev/console 2>/dev/null || echo root)
VKHOME=${R047_VKHOME:-$(dscl . -read "/Users/$CU" NFSHomeDirectory 2>/dev/null | awk '{print $2}')}
set -- "$BIN/$TR" "$PHX/nvmtl/$TR"
if [ -n "$VKHOME" ] && [ -f "$VKHOME/vk/$TR" ]; then set -- "$@" "$VKHOME/vk/$TR"; fi
bkp() { case "$1" in "$BUNDLE"/*) echo "$PHX/NVMTLDriver.bundle-$(basename "$1").pre-047" ;; *) echo "$1.pre-047" ;; esac; }
off() { echo "$PHX/NVMTLDriver.bundle-$1.off-047"; }

[ -f "$BIN/NVMTLDriver" ] || die "$BIN/NVMTLDriver is missing"
if [ "$ROLL" != 1 ]; then
	for f in $TR $ADDED; do
		s=$(staged "$f")
		[ -f "$s" ] && [ "$(sha "$s")" = "$(want "$f")" ] || die "$s is missing or not the task 047 build (want $(want "$f"))"
	done
fi
for c in "$@"; do
	[ -f "$c" ] || die "$c is missing"
	[ -L "$c" ] && die "$c is a symbolic link: not replacing it"
	[ "$ROLL" != 1 ] || [ -f "$(bkp "$c")" ] || die "no backup $(bkp "$c") to roll back to"
done
for f in $ADDED; do [ -L "$BIN/$f" ] && die "$BIN/$f is a symbolic link: not replacing it"; done

# signing changes the bytes, so files are compared without signatures; the copies stay for the user to delete
TMP=$(mktemp -d /tmp/video047.XXXXXX)
same() {
	cp "$1" "$TMP/a"; cp "$2" "$TMP/b"
	codesign --remove-signature "$TMP/a" 2>/dev/null || true; codesign --remove-signature "$TMP/b" 2>/dev/null || true
	[ "$(sha "$TMP/a")" = "$(sha "$TMP/b")" ]
}
put() { # <from> <to> <owner:group> <mode>
	cp "$1" "$2.installing"; chown "$3" "$2.installing"; chmod "$4" "$2.installing"; mv -f "$2.installing" "$2"
	echo "installed: $(sha "$2")  $2"
}
if [ "$ROLL" = 1 ]; then
	for f in libphxdec_hevc.dylib libavcodec_phx.61.dylib libavutil_phx.59.dylib; do
		if [ -e "$BIN/$f" ]; then mv -f "$BIN/$f" "$(off "$f")"; echo "moved out: $(off "$f")"; else echo "same:      no $BIN/$f"; fi
	done
fi
for c in "$@"; do
	b=$(bkp "$c")
	if [ "$ROLL" = 1 ]; then from=$b; else
		from=$(staged "$TR")
		if [ ! -e "$b" ]; then cp -p "$c" "$b"; echo "backup:    $(sha "$b")  $b"; fi
	fi
	if same "$c" "$from"; then echo "same:      $c (already this one)"; continue; fi
	put "$from" "$c" "$(stat -f %Su:%Sg "$c")" "$(stat -f %Lp "$c")"
done
if [ "$ROLL" != 1 ]; then
	for f in $ADDED; do
		if [ -e "$BIN/$f" ]; then
			if same "$BIN/$f" "$(staged "$f")"; then echo "same:      $BIN/$f (already this one)"; continue; fi
			mv -f "$BIN/$f" "$(off "$f")"; echo "moved out: $(off "$f") (another build)"
		fi
		put "$(staged "$f")" "$BIN/$f" "$(stat -f %Su:%Sg "$BIN/NVMTLDriver")" "$(stat -f %Lp "$BIN/NVMTLDriver")"
	done
fi
echo "scratch:   $TMP (comparison copies: delete it when done)"
codesign --force --deep -s - "$BUNDLE"
codesign --verify --deep --strict "$BUNDLE" || die "codesign --verify --deep --strict failed on $BUNDLE"
echo "re-signed: $BUNDLE (verify --deep --strict OK)"
sync
cat <<'MSG'

NEXT: quit Safari completely (Cmd-Q) and reopen it; its new com.apple.WebKit.GPU loads the new files. Programs already
  running, and VTEncoderXPCService / VTDecoderXPCService until they exit, keep the old ones; WindowServer until logout.
  The first start of each program translates its shaders again (the cache belongs to one translator build).
  Check: L="$(getconf DARWIN_USER_TEMP_DIR)com.apple.WebKit.GPU+com.apple.Safari/nvmtl.log"; grep phxdec "$L"
         ("HEVC decoder on VCN REGISTERED": the plug-in's fixed text, it stands for H.264, HEVC and AV1)
  Roll back: sudo ROLLBACK=1 sh install_video_047.sh, then reopen Safari.
MSG
