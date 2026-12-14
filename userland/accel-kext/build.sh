#!/bin/sh
# SPDX-License-Identifier: MIT
# Build VermilionAccel.kext (NMXAccel, PolyForm-Noncommercial-1.0.0, NullMoth Systems / Vermilion) from Vermilion's
# src/vermilion-accel plus the patches in ./patches, in the headless configuration of task 021: the same compiler and
# linker commands as Vermilion's src/vermilion-accel/build.sh, plus -DNMX_HEADLESS for nvrm-accel.cpp. Ad-hoc signed.
#   build.sh <Vermilion src dir> <MacKernelSDK dir> <output dir>
# NMX_FB=1 in the environment (task 022) adds -DNMX_FB to every compile: PhxAMDFB drives the virtual panel on
# RDNA3Graphics' framebuffer slice and WindowServer composites on the accelerator. Unset, the 021 headless build.
# Task 028: patch 0010 (the 500 ms auto-arm) is withdrawn; 0011 / 0012 take the mode (rdna3-fb-active-*) and the EDID
# (rdna3-fb-edid) from RDNA3Graphics. tools/autoboot (local.rdna3boot) arms the display pipe after WindowServer starts.
# The source is Vermilion's src/vermilion-accel plus four MIT headers of src/vermilion-boot it includes (SOURCE.sha256).
# Output: <out>/VermilionAccel.kext. Nothing is installed.
set -eu
SRC=$(cd "${1:?Vermilion src dir}" && pwd)
MKSDK=$(cd "${2:?MacKernelSDK dir}" && pwd)
OUT=$(mkdir -p "${3:?output dir}" && cd "$3" && pwd)
HERE=$(cd "$(dirname "$0")" && pwd)
FB=""
case "${NMX_FB:-0}" in 0|"") ;; 1) FB="-DNMX_FB" ;; *) echo "NMX_FB must be 0 or 1" >&2; exit 1 ;; esac
T="$OUT/accel-kext-src"
W="$T/vermilion-accel"
(cd "$SRC" && shasum -a 256 -c "$HERE/SOURCE.sha256" --quiet) || { echo "source does not match SOURCE.sha256" >&2; exit 1; }
rm -rf "$T" "$OUT/obj" "$OUT/VermilionAccel.kext" && mkdir -p "$T/vermilion-boot"
(cd "$SRC" && cut -d" " -f3- "$HERE/SOURCE.sha256" | while read -r f; do mkdir -p "$T/$(dirname "$f")" && cp "$f" "$T/$f"; done)
chmod -R u+w "$T"
for p in "$HERE"/patches/*.patch; do patch -s -p1 -d "$W" < "$p"; done
PFX="-ffile-prefix-map=$W=/vermilion-accel -fdebug-prefix-map=$W=/vermilion-accel -ffile-prefix-map=$HOME=/build -fdebug-prefix-map=$HOME=/build"
COMMON="-arch x86_64 -mmacosx-version-min=11.0 -fapple-kext -mkernel -nostdinc -I$MKSDK/Headers -I$W \
  -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT -std=c++17 -fno-rtti -fno-exceptions -fno-builtin -fno-common -O2 \
  -Wall -Wno-unused-parameter -Wno-inconsistent-missing-override"
mkdir -p "$OUT/obj" "$OUT/VermilionAccel.kext/Contents/MacOS"
# shellcheck disable=SC2086
xcrun clang++ $COMMON $PFX -I"$W/accel" -I"$W/accel/iofam" -I"$W/accel/re" -DNMX_ACCEL -DNM_TAHOE -DPHX_FB -DNMX_HEADLESS $FB \
  -Wno-unused-function -Wno-unused-variable -c "$W/accel/nvrm-accel.cpp" -o "$OUT/obj/accel.o"
for f in phxfb phxagdc phxsurfmap_k phxrotate_k; do
  # shellcheck disable=SC2086
  xcrun clang++ $COMMON $PFX $FB -c "$W/accel/$f.cpp" -o "$OUT/obj/$f.o"
done
xcrun clang++ -arch x86_64 -mmacosx-version-min=11.0 -nostdlib -Xlinker -kext -L"$MKSDK/Library/x86_64" \
  -lkmodc++ -lkmod -lcc_kext "$OUT/obj/accel.o" "$OUT/obj/phxfb.o" "$OUT/obj/phxagdc.o" "$OUT/obj/phxsurfmap_k.o" \
  "$OUT/obj/phxrotate_k.o" -o "$OUT/VermilionAccel.kext/Contents/MacOS/VermilionAccel"
cp "$W/Info.plist" "$OUT/VermilionAccel.kext/Contents/Info.plist"
if [ -n "$FB" ]; then   # NMX_FB: PhxAMDFB's personality on the private PhxDisplay nub (patch 0006 publishes it)
  PB=/usr/libexec/PlistBuddy P="$OUT/VermilionAccel.kext/Contents/Info.plist" K=":IOKitPersonalities:PhxFB"
  $PB -c "Add $K dict" -c "Add $K:CFBundleIdentifier string org.vermilion.accel" -c "Add $K:IOClass string PhxAMDFB" \
      -c "Add $K:IOMatchCategory string IOFramebuffer" -c "Add $K:IOProbeScore integer 1000" \
      -c "Add $K:IOProviderClass string PhxDisplay" "$P"
fi
plutil -lint "$OUT/VermilionAccel.kext/Contents/Info.plist" >/dev/null
codesign --force --sign - "$OUT/VermilionAccel.kext"
echo "built $OUT/VermilionAccel.kext${FB:+ (NMX_FB)}"
