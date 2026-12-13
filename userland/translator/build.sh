#!/bin/sh
# SPDX-License-Identifier: MIT
# Build libnvmtl_translate.dylib (LGPL-3.0-or-later, AIR LLVM IR -> SPIR-V) from Vermilion's src/translator,
# unmodified, exactly as Vermilion's scripts/build/translator.sh does: x86_64 release, install name
# libnvmtl_translate.dylib, ad-hoc signed, home paths remapped out of the binary.
#   build.sh <translator source dir> <output dir>
# Needs Rust >= 1.87 (cargo on PATH or $CARGO) and network for the first `cargo build --locked`
# (crates pinned in wrapper/Cargo.lock). The source is verified against SOURCE.sha256 first.
set -eu
SRC=$(cd "${1:?translator source dir (Vermilion src/translator)}" && pwd)
OUT=$(mkdir -p "${2:?output dir}" && cd "$2" && pwd)
HERE=$(cd "$(dirname "$0")" && pwd)
CARGO=${CARGO:-cargo}
TGT=${TRANSLATOR_TARGET:-x86_64-apple-darwin}
CH=${CARGO_HOME:-$HOME/.cargo}
TD=${CARGO_TARGET_DIR:-$OUT/translator-target}
(cd "$(dirname "$SRC")" && shasum -a 256 -c "$HERE/SOURCE.sha256" --quiet) || { echo "source does not match SOURCE.sha256" >&2; exit 1; }
REMAP="--remap-path-prefix=$HOME=/build --remap-path-prefix=$CH=/cargo --remap-path-prefix=$SRC=/translator --remap-path-prefix=$OUT=/out"
cd "$SRC/wrapper"
RUSTFLAGS="$REMAP" CARGO_TARGET_DIR="$TD" "$CARGO" build --release --locked --target "$TGT"
cp "$TD/$TGT/release/libnvmtl_translate.dylib" "$OUT/libnvmtl_translate.dylib"
install_name_tool -id libnvmtl_translate.dylib "$OUT/libnvmtl_translate.dylib"
codesign -fs - "$OUT/libnvmtl_translate.dylib"
if strings "$OUT/libnvmtl_translate.dylib" | grep -q "$HOME"; then echo "warning: \$HOME path left in the binary" >&2; fi
echo "built $OUT/libnvmtl_translate.dylib"
