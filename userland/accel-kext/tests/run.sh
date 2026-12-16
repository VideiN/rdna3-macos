#!/bin/sh
# SPDX-License-Identifier: MIT
# Host tests of the accelerator patches: the header under test is taken out of the patch that adds it.
set -eu
H=$(cd "$(dirname "$0")" && pwd)
T=$(mktemp -d)
awk '/^\+\+\+ b\/accel\/nmx_segment.h/ {on=1; next} on && /^(--- |-- $)/ {exit} on && /^\+/ {print substr($0, 2)}' \
	"$H"/../patches/0015-*.patch > "$T/nmx_segment.h"
[ -s "$T/nmx_segment.h" ] || { echo "nmx_segment.h not found in patch 0015" >&2; exit 1; }
${CXX:-c++} -std=c++17 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -I"$T" "$H/test_segment.cpp" -o "$T/test_segment"
"$T/test_segment"
