#!/bin/sh
# SPDX-License-Identifier: MIT
# build.sh <build_ffmpeg.sh prefix> <output dir>: libphxdec_hevc.dylib with its two FFmpeg libraries, PhxVideoDecoder.bundle
# and the test tools, x86_64, ad-hoc signed. CFLAGS is added (tests/plugin_test.sh names a test directory with it). VULKAN_HEADERS as for build_ffmpeg.sh.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$HERE/../.." && pwd)
FF=$(cd "${1:?FFmpeg prefix}" && pwd); mkdir -p "${2:?output directory}"; OUT=$(cd "$2" && pwd)
VKH=${VULKAN_HEADERS:?include directory with vulkan/vulkan.h}
CC="xcrun clang -arch x86_64 -mmacosx-version-min=13.0 -O2 -Wall -Wextra -Wno-missing-field-initializers -ffile-prefix-map=$ROOT=/rdna3-macos -ffile-prefix-map=$HOME=/build ${CFLAGS:-}"
VT="-framework CoreFoundation -framework CoreMedia -framework CoreVideo -framework IOSurface -framework VideoToolbox"
$CC -dynamiclib -fvisibility=hidden -install_name @loader_path/libphxdec_hevc.dylib -I"$FF/include" -I"$VKH" \
  "$HERE/phxdec.c" "$HERE/phxdec_copy.c" -o "$OUT/libphxdec_hevc.dylib" -L"$FF/lib" -lavcodec_phx -lavutil_phx $VT
cp "$FF/lib/libavcodec_phx.61.dylib" "$FF/lib/libavutil_phx.59.dylib" "$OUT/"
B="$OUT/PhxVideoDecoder.bundle"; mkdir -p "$B/Contents/MacOS"
cp "$HERE/vtbundle/Info.plist" "$B/Contents/"; plutil -lint "$B/Contents/Info.plist" > /dev/null
$CC -bundle -fvisibility=hidden "$HERE/vtbundle/phxvt_stub.c" -o "$B/Contents/MacOS/PhxVideoDecoder" -framework CoreFoundation
$CC -fobjc-arc "$HERE/tests/rdna3_vtdec_test.m" -o "$OUT/rdna3_vtdec_test" -framework Foundation -framework AVFoundation \
  -framework Metal -framework IOKit $VT
$CC -fobjc-arc "$HERE/tests/rdna3_iosurface_yuv_test.m" -o "$OUT/rdna3_iosurface_yuv_test" -framework Foundation -framework Metal $VT
$CC -dynamiclib -fvisibility=hidden "$HERE/tests/stubreg.c" -o "$OUT/stubreg.dylib" $VT
$CC -fobjc-arc "$HERE/tests/mkmovie.m" -o "$OUT/mkmovie" -framework Foundation -framework AVFoundation $VT
for f in "$OUT"/*.dylib "$OUT/rdna3_vtdec_test" "$OUT/rdna3_iosurface_yuv_test" "$OUT/mkmovie" "$B"; do codesign -fs - "$f" 2>/dev/null; done
for f in "$OUT"/*.dylib; do if strings "$f" | grep -q "$HOME"; then echo "warning: \$HOME left in $f" >&2; fi; done
echo "built $OUT"
