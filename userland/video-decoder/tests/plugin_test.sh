#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 rdna3-macos contributors
# plugin_test.sh <FFmpeg prefix> <NVMTLDriver.bundle> <work dir> <movie...>: nothing is installed. Builds the decoder for
# a test directory (<work dir>/gpu stands for PhxGPU; its NVMTLDriver.bundle is a copy of the given one), then checks
#   1. PhxVideoDecoder.bundle's stub -> libphxdec_hevc.dylib, every movie compared in full
#   2. each off switch: with the file there the decoder declines, with the file gone it decodes again
#   3. damaged movies: errors are fine; a crash, a hang or a decoder that no longer works afterwards is not
# REFS=dir has <movie>.yuv (NV12 or P010, in order of time) for the AV1 movies: no software AV1 decoder is there to ask.
set -u
HERE=$(cd "$(dirname "$0")" && pwd); FF=$1; BUNDLE=$2; mkdir -p "$3"; W=$(cd "$3" && pwd); shift 3
G=$W/gpu; fails=0
say() { printf '%s  %s\n' "$1" "$2"; [ "$1" = PASS ] || fails=$((fails + 1)); }
mkdir -p "$G/nvmtl"; [ -d "$G/NVMTLDriver.bundle" ] || cp -R "$BUNDLE" "$G/"
CFLAGS="-DPHX_GPU=\"$G\"" sh "$HERE/../build.sh" "$FF" "$W/out" 2>&1 | grep -v '^ld: warning\|HOME left' || exit 1
cp "$W"/out/lib*.dylib "$G/NVMTLDriver.bundle/Contents/MacOS/"
export PHXDEC_LIB="$W/out/stubreg.dylib" PHXVT_STUB="$W/out/PhxVideoDecoder.bundle/Contents/MacOS/PhxVideoDecoder"
T=$W/out/rdna3_vtdec_test
run() { "$T" "$@" > "$W/log" 2>&1; }
ref() { r=${REFS:-.}/$(basename "${1%.mp4}").yuv; case ${1##*/} in av1*) [ -f "$r" ] && echo "-ref $r";; esac; }
for m in "$@"; do run "$m" $(ref "$m"); st=$?; [ $st = 0 ] && say PASS "stub ${m##*/}" || { say FAIL "stub ${m##*/} ($st)"; tail -3 "$W/log"; }; done
for m in "$@"; do
  case ${m##*/} in h264*) c=h264;; hevc*) c=hevc;; av1*) c=av1;; *) continue;; esac
  for f in phxdec-off "phxdec-off-$c"; do
    : > "$G/nvmtl/$f"; run "$m" $(ref "$m") && say FAIL "$f did not stop ${m##*/}" || say PASS "$f stops ${m##*/}"
    mv "$G/nvmtl/$f" "$G/nvmtl/$f.removed"
  done
  run "$m" $(ref "$m") && say PASS "on again ${m##*/}" || say FAIL "on again ${m##*/}"
  for seed in 1 2 3; do
    python3 -I - "$m" "$W/damaged.mp4" $seed <<'P'
import random, struct, sys
data, rng = bytearray(open(sys.argv[1], 'rb').read()), random.Random(int(sys.argv[3]))
at = 0
while at + 8 <= len(data):      # only the media data: the index stays right, so every sample reaches the decoder
    size, kind = struct.unpack('>I4s', data[at:at + 8]); head = 8
    if size == 1: size, head = struct.unpack('>Q', data[at + 8:at + 16])[0], 16
    if kind == b'mdat':
        for _ in range(200): data[rng.randrange(at + head + 64, at + size)] = rng.randrange(256)
    at += size or len(data)
open(sys.argv[2], 'wb').write(data)
P
    run "$W/damaged.mp4" -m perf & pid=$!
    n=0; while kill -0 $pid 2>/dev/null && [ $n -lt 60 ]; do sleep 1; n=$((n + 1)); done
    if kill -0 $pid 2>/dev/null; then say FAIL "damaged ${m##*/} $seed hangs"; pkill -P $pid; kill $pid; continue; fi
    wait $pid; st=$?
    [ $st -lt 128 ] && say PASS "damaged ${m##*/} $seed: exit $st, $(grep -E 'pictures|fps' "$W/log" | tail -1 | cut -c1-110)" || say FAIL "damaged ${m##*/} $seed: signal $((st - 128))"
  done
  run "$m" $(ref "$m") && say PASS "after damage ${m##*/}" || say FAIL "after damage ${m##*/}"
done
[ $fails = 0 ] && echo "plugin_test: PASS" || { echo "plugin_test: $fails failed"; exit 1; }
