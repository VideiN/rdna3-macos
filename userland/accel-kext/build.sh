#!/bin/sh
# SPDX-License-Identifier: MIT
# Build VermilionAccel.kext (NMXAccel, PolyForm-Noncommercial-1.0.0, NullMoth Systems / Vermilion) from Vermilion's
# src/vermilion-accel plus the patches in ./patches, in the headless configuration of task 021: the same compiler and
# linker commands as Vermilion's src/vermilion-accel/build.sh, plus -DNMX_HEADLESS for nvrm-accel.cpp. Ad-hoc signed.
#   build.sh <Vermilion src dir> <MacKernelSDK dir> <output dir>
# The source is Vermilion's src/vermilion-accel plus four MIT headers of src/vermilion-boot it includes (SOURCE.sha256).
# Output: <out>/VermilionAccel.kext. Nothing is installed.
set -eu
SRC=$(cd "${1:?Vermilion src dir}" && pwd)
MKSDK=$(cd "${2:?MacKernelSDK dir}" && pwd)
OUT=$(mkdir -p "${3:?output dir}" && cd "$3" && pwd)
HERE=$(cd "$(dirname "$0")" && pwd)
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
xcrun clang++ $COMMON $PFX -I"$W/accel" -I"$W/accel/iofam" -I"$W/accel/re" -DNMX_ACCEL -DNM_TAHOE -DPHX_FB -DNMX_HEADLESS \
  -Wno-unused-function -Wno-unused-variable -c "$W/accel/nvrm-accel.cpp" -o "$OUT/obj/accel.o"
for f in phxfb phxagdc phxsurfmap_k phxrotate_k; do
  # shellcheck disable=SC2086
  xcrun clang++ $COMMON $PFX -c "$W/accel/$f.cpp" -o "$OUT/obj/$f.o"
done
xcrun clang++ -arch x86_64 -mmacosx-version-min=11.0 -nostdlib -Xlinker -kext -L"$MKSDK/Library/x86_64" \
  -lkmodc++ -lkmod -lcc_kext "$OUT/obj/accel.o" "$OUT/obj/phxfb.o" "$OUT/obj/phxagdc.o" "$OUT/obj/phxsurfmap_k.o" \
  "$OUT/obj/phxrotate_k.o" -o "$OUT/VermilionAccel.kext/Contents/MacOS/VermilionAccel"
cp "$W/Info.plist" "$OUT/VermilionAccel.kext/Contents/Info.plist"
plutil -lint "$OUT/VermilionAccel.kext/Contents/Info.plist" >/dev/null
codesign --force --sign - "$OUT/VermilionAccel.kext"
echo "built $OUT/VermilionAccel.kext"
