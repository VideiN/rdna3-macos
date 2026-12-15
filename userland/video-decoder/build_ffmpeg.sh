#!/bin/sh
# SPDX-License-Identifier: MIT
# build_ffmpeg.sh <FFmpeg n7.1 source dir> <work dir>: libavcodec_phx.61.dylib and libavutil_phx.59.dylib, shared and
# LGPL-2.1-or-later only, with nothing in them but the H.264, HEVC and AV1 decoders and their Vulkan Video hwaccels.
# The source is copied to <work dir>/src and patched there with ../../patches/ffmpeg. Prefix: <work dir>/prefix.
# VULKAN_HEADERS = an include directory with vulkan/vulkan.h (1.3.277 or newer). JOBS defaults to 8.
set -eu
SRC=$(cd "${1:?FFmpeg n7.1 source directory}" && pwd); mkdir -p "${2:?work directory}"; W=$(cd "$2" && pwd)
HERE=$(cd "$(dirname "$0")" && pwd); P=${PATCHES:-$HERE/../../patches/ffmpeg}
VKH=${VULKAN_HEADERS:?include directory with vulkan/vulkan.h}
[ ! -e "$W/src" ] || mv "$W/src" "$W/src.old-$(date +%Y%m%d%H%M%S)"
mkdir "$W/src"; (cd "$SRC" && tar cf - --exclude .git .) | (cd "$W/src" && tar xf -)
for p in "$P"/0*.patch; do patch -s -p1 -d "$W/src" < "$p"; done
cd "$W/src"
MAP="-ffile-prefix-map=$W=/ffmpeg -ffile-prefix-map=$HOME=/build"
./configure --prefix="$W/prefix" --install-name-dir=@loader_path --build-suffix=_phx --arch=x86_64 --cc="xcrun clang" \
  --disable-gpl --disable-version3 --disable-nonfree --disable-autodetect --disable-everything --disable-programs \
  --disable-doc --disable-network --disable-static --enable-shared --disable-avformat --disable-avfilter \
  --disable-avdevice --disable-swscale --disable-swresample --disable-x86asm --disable-debug --enable-vulkan \
  --enable-decoder=h264,hevc,av1 --enable-hwaccel=h264_vulkan,hevc_vulkan,av1_vulkan \
  --extra-cflags="-I$VKH -mmacosx-version-min=13.0 $MAP" --extra-ldflags="-mmacosx-version-min=13.0" > "$W/configure.log"
grep -q '#define FFMPEG_LICENSE "LGPL version 2.1 or later"' config.h || { echo "not an LGPL build" >&2; exit 1; }
# the configure line is compiled into the library: keep the builder's home directory out of it
sed -i '' "s#$W#/ffmpeg#g; s#$HOME#/build#g" config.h
make -j"${JOBS:-8}" > "$W/make.log" 2>&1 || { tail -20 "$W/make.log" >&2; exit 1; }
make install > "$W/install.log" 2>&1
for f in avcodec_phx.61 avutil_phx.59; do
  if strings "$W/prefix/lib/lib$f.dylib" | grep -q "$HOME"; then echo "warning: \$HOME left in lib$f.dylib" >&2; fi
done
grep -E 'License|^Enabled (decoders|hwaccels)' -A1 "$W/configure.log"
echo "built $W/prefix"
