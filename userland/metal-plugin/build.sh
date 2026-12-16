#!/bin/sh
# SPDX-License-Identifier: MIT
# Build NVMTLDriver (Metal plugin, PolyForm-Noncommercial-1.0.0, NullMoth Systems / Vermilion) from Vermilion's
# src/metal-plugin plus the patches in ./patches, like Vermilion's scripts/build/plugin.sh: x86_64, deployment target
# 26.0, -Werror=unguarded-availability-new, ad-hoc signed. NVMTLDevice.m includes the rest (one translation unit).
#   build.sh <metal-plugin source dir> <Vulkan include dir (Mesa include/)> <output dir>
# Output: <out>/NVMTLDriver.bundle (Contents/Info.plist + Contents/MacOS/NVMTLDriver).
set -eu
SRC=$(cd "${1:?metal-plugin source dir (Vermilion src/metal-plugin)}" && pwd)
VKH=$(cd "${2:?Vulkan include dir}" && pwd)
OUT=$(mkdir -p "${3:?output dir}" && cd "$3" && pwd)
HERE=$(cd "$(dirname "$0")" && pwd)
W="$OUT/metal-plugin-src"
(cd "$(dirname "$SRC")" && shasum -a 256 -c "$HERE/SOURCE.sha256" --quiet) || { echo "source does not match SOURCE.sha256" >&2; exit 1; }
if [ -e "$W" ]; then mv "$W" "$W.old-$(date +%Y%m%d%H%M%S)"; fi   # nothing is deleted
cp -R "$SRC" "$W" && chmod -R u+w "$W"
for p in "$HERE"/patches/*.patch; do patch -s -p1 -d "$W" < "$p"; done
B="$OUT/NVMTLDriver.bundle/Contents"
mkdir -p "$B/MacOS"
(cd "$W" && xcrun clang -arch x86_64 -mmacosx-version-min=26.0 -Werror=unguarded-availability-new -bundle -fobjc-arc -O2 \
  -ffile-prefix-map="$W"=/metal-plugin -Wno-protocol -Wno-incomplete-implementation ${PLUGIN_DEFS:-} -I "$VKH" \
  -o "$B/MacOS/NVMTLDriver" NVMTLDevice.m \
  -framework Foundation -framework Metal -framework IOSurface -framework IOKit -framework CoreFoundation)
cat > "$B/Info.plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>CFBundleExecutable</key><string>NVMTLDriver</string>
  <key>CFBundleIdentifier</key><string>com.rdna3macos.NVMTLDriver</string>
  <key>CFBundleName</key><string>NVMTLDriver</string>
  <key>CFBundlePackageType</key><string>BNDL</string>
  <key>CFBundleInfoDictionaryVersion</key><string>6.0</string>
</dict></plist>
PLIST
codesign -fs - "$OUT/NVMTLDriver.bundle"
echo "built $OUT/NVMTLDriver.bundle"
