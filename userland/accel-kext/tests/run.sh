#!/bin/sh
# SPDX-License-Identifier: MIT
# Host tests of the accelerator patches: each header under test is taken out of the patch that adds it.
set -eu
H=$(cd "$(dirname "$0")" && pwd)
T=$(mktemp -d)
take() {   # take <header> <patch number>
	awk -v f="$1" '$0 == "+++ b/accel/" f {on=1; next} on && /^(--- |-- $|diff )/ {exit} on && /^\+/ {print substr($0, 2)}' \
		"$H"/../patches/"$2"-*.patch > "$T/$1"
	[ -s "$T/$1" ] || { echo "$1 not found in patch $2" >&2; exit 1; }
}
take nmx_segment.h 0015
take nmx_gate_order.h 0016
take nmx_flip_home.h 0017
# SAN=1 (task 060): AddressSanitizer + UndefinedBehaviorSanitizer with frame pointers, debug info, and any UB report fatal
SANF=""
[ "${SAN:-0}" = 1 ] && SANF="-g -fno-omit-frame-pointer -fno-sanitize-recover=all"
for t in test_segment test_gate_order test_flip_home; do
	# shellcheck disable=SC2086
	${CXX:-c++} -std=c++17 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined $SANF -pthread -I"$T" "$H/$t.cpp" -o "$T/$t"
	"$T/$t"
done
