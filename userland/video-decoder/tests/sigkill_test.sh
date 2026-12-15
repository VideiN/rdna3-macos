#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 rdna3-macos contributors
# sigkill_test.sh <dir with rdna3_vtdec_test and the dylibs> <movie>...: kills a decoder with SIGKILL in the middle of each
# movie, then checks that a new decode works at once and that the kernel driver is as healthy as before. KILLS=n kills
# each movie n times (default 1). With TWICE=1 a second decoder of the same movie runs through each kill and must go on.
set -u
D=$(cd "${1:?directory of the test tools}" && pwd); shift
export PHXDEC_LIB="$D/libphxdec_hevc.dylib"
T=$(mktemp -d /tmp/sigkill.XXXXXX); bad=0
reg() { ioreg -lw0 -r -c RDNA3Graphics | grep "\"$1\" = " | grep -oE "\"$2\"=[^,}]*" | head -1 | cut -d= -f2; }
state() { echo "ws=$(pgrep -x WindowServer) mmhub_fault=$(reg RDNA3Vcn4 mmhub_fault_status) gcvm_fault=$(reg RDNA3UserVm GCVM_L2_PROTECTION_FAULT_STATUS) leaks=$(reg RDNA3UserVm client_leaks) hi=$(reg RDNA3UserVm vram_hi_used) submits=$(reg RDNA3Vcn4 vcn_submits)"; }
val() { echo "$1" | tr ' ' '\n' | grep "^$2=" | cut -d= -f2; }
"$D/rdna3_vtdec_test" "$1" -n 5 -m perf > /dev/null 2>&1; sleep 1   # a closing connection publishes the counters
S0=$(state); echo "before: $S0"
for m in "$@"; do k=0; while [ $k -lt "${KILLS:-1}" ]; do
	k=$((k + 1)); : > "$T/log"; other=
	if [ "${TWICE:-0}" = 1 ]; then "$D/rdna3_vtdec_test" "$m" -m perf -r 60 > "$T/other" 2>&1 & other=$!; fi
	"$D/rdna3_vtdec_test" "$m" -m loop > "$T/log" 2>&1 & p=$!
	i=0; while ! grep -q '^decoding' "$T/log" && [ $i -lt 100 ]; do sleep 0.1; i=$((i + 1)); done
	sleep "0.$((3 + k * 2 % 7))"
	kill -0 $p 2>/dev/null || { echo "FAIL: the decoder was gone before the kill"; bad=1; }
	kill -9 $p; wait $p 2>/dev/null
	r=$("$D/rdna3_vtdec_test" "$m" -m perf 2>&1 | grep -E '^(PASS|FAIL)$')
	o=; if [ -n "$other" ]; then wait $other; o=", the other decoder $(grep -E '^(PASS|FAIL)$' "$T/other")"; [ "$o" = ", the other decoder PASS" ] || bad=1; fi
	sleep 1; S=$(state); echo "killed $(basename "$m") #$k: next decode ${r:-NONE}$o; $S"
	[ "$r" = PASS ] || bad=1
	for f in ws mmhub_fault gcvm_fault leaks; do [ "$(val "$S" $f)" = "$(val "$S0" $f)" ] || { echo "FAIL: $f changed"; bad=1; }; done
	d=$(($(val "$S" hi) - $(val "$S0" hi))); [ "$d" -le 67108864 ] || { echo "FAIL: $d bytes of Hi-VRAM not returned"; bad=1; }
done; done
echo "logs: $T"
[ $bad = 0 ] && echo PASS || echo FAIL
exit $bad
