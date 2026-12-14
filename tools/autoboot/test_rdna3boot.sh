#!/bin/bash
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 rdna3-macos contributors
# Mock test of rdna3boot.sh (task 028): every path runs against shims (sysctl, ioreg, pgrep, killall, pmset, defaults,
# PlistBuddy, launchctl, stat, sync, sleep) in a scratch root; shutdown / reboot / halt / nvram are shims that record a
# FORBIDDEN call. Runs on the Linux host and on macOS (bash 3.2).   bash tools/autoboot/test_rdna3boot.sh [-v]
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
SUT="$HERE/rdna3boot.sh"
VERBOSE=0
[ "${1:-}" = -v ] && VERBOSE=1
ROOT=$(mktemp -d "${TMPDIR:-/tmp}/rdna3boot-test.XXXXXX")
trap 'rm -rf "$ROOT"' EXIT
REALSLEEP=$(command -v sleep)
PASS=0
FAIL=0
ok() {   # ok <description> <command...>
	local d=$1
	shift
	if "$@"; then PASS=$((PASS + 1)); [ $VERBOSE = 1 ] && echo "  ok   $d"
	else FAIL=$((FAIL + 1)); echo "  FAIL [$CASE] $d"; [ -f "$T/log" ] && sed 's/^/        | /' "$T/log" | tail -25; fi
	return 0
}

# ---- shims (state in $MOCK_STATE)
B="$ROOT/bin"
mkdir -p "$B"
cat >"$B/sysctl" <<'EOF'
#!/bin/bash
S=$MOCK_STATE; echo "sysctl $*" >>"$S/calls"
if [ "$1" = -n ]; then
	case "$2" in
	kern.bootargs) cat "$S/bootargs"; exit 0 ;;
	debug.nvaccel_iop_ok)
		v=$(cat "$S/sysctl/debug.nvaccel_iop_ok" 2>/dev/null || echo 0)
		m=$(cat "$S/iop_mode" 2>/dev/null)
		if [ "$m" = always ] || { [ "$m" = advance ] && [ -e "$S/killed" ]; } ||
			{ [ "$m" = freeze_at_handoff ] && [ -e "$S/killed" ] && [ ! -e "$S/handed" ]; }; then
			v=$((v + 10)); echo $v >"$S/sysctl/debug.nvaccel_iop_ok"; fi
		echo "$v"; exit 0 ;;
	esac
	[ -e "$S/sysctl/$2" ] || { echo "sysctl: unknown oid '$2'" >&2; exit 1; }
	cat "$S/sysctl/$2"; exit 0
elif [ "$1" = -w ]; then
	n=${2%%=*}; v=${2#*=}
	[ "$n" = debug.phxagdc ] && v=$(cat "$S/agdc_result" 2>/dev/null || echo 1)
	echo "$v" >"$S/sysctl/$n"; echo "$n: $v"; exit 0
fi
exit 1
EOF
cat >"$B/ioreg" <<'EOF'
#!/bin/bash
S=$MOCK_STATE; echo "ioreg $*" >>"$S/calls"
[ "$1" = -rc ] && grep -qx "$2" "$S/classes" && echo "+-o $2  <class $2, id 0x100000abc, registered, matched, active>"
exit 0
EOF
cat >"$B/pgrep" <<'EOF'
#!/bin/bash
S=$MOCK_STATE
[ "$1" = -x ] && [ "$2" = WindowServer ] || exit 1
if [ -e "$S/killed" ] && [ -e "$S/crash_after_kill" ] && [ ! -e "$S/crashed" ]; then
	r=$(( $(cat "$S/pg_reads" 2>/dev/null || echo 0) + 1 )); echo $r >"$S/pg_reads"
	if [ $r -ge 3 ]; then touch "$S/crashed"; echo $(( $(cat "$S/ws_pid") + 1 )) >"$S/ws_pid"
		: >"$MOCK_DR/WindowServer-2026-12-14-120000.ips"; fi
fi
if [ -e "$S/killed" ] && [ -e "$S/handoff" ] && [ ! -e "$S/handed" ]; then   # task 032: clean exit + launchd respawn
	read -r from at ips <"$S/handoff"
	r=$(( $(cat "$S/ho_reads" 2>/dev/null || echo 0) + 1 )); echo $r >"$S/ho_reads"
	if [ $r -ge "$at" ]; then
		touch "$S/handed"; echo $(( $(cat "$S/ws_pid") + 7 )) >"$S/ws_pid"
		[ "$ips" = 1 ] && : >"$MOCK_DR/WindowServer-2026-12-15-120000.ips"
	elif [ $r -ge "$from" ]; then exit 1; fi
fi
[ -e "$S/ws_pid" ] || exit 1
cat "$S/ws_pid"
EOF
cat >"$B/killall" <<'EOF'
#!/bin/bash
S=$MOCK_STATE; echo "killall $*" >>"$S/calls"
if [ "$*" = "-9 WindowServer" ]; then
	touch "$S/killed"
	cat "$S/sfn" 2>/dev/null >"$S/sfn_at_kill" || echo absent >"$S/sfn_at_kill"
	[ -s "$S/sfn_at_kill" ] || echo absent >"$S/sfn_at_kill"
	if [ -e "$S/no_respawn" ]; then rm -f "$S/ws_pid"; else echo $(( $(cat "$S/ws_pid") + 100 )) >"$S/ws_pid"; fi
fi
exit 0
EOF
cat >"$B/defaults" <<'EOF'
#!/bin/bash
S=$MOCK_STATE; echo "defaults $*" >>"$S/calls"
case "$1" in
read) [ -e "$S/sfn" ] && cat "$S/sfn" && exit 0; exit 1 ;;
write) [ -e "$S/cfprefs_dead" ] && exit 1; case "$5" in true) echo 1 >"$S/sfn" ;; *) echo 0 >"$S/sfn" ;; esac; exit 0 ;;
delete) [ -e "$S/cfprefs_dead" ] && exit 1; rm -f "$S/sfn"; exit 0 ;;
esac
exit 1
EOF
cat >"$B/PlistBuddy" <<'EOF'
#!/bin/bash
S=$MOCK_STATE; echo "PlistBuddy $*" >>"$S/calls"
case "$2" in
"Print :SHOWFULLNAME") [ -e "$S/sfn" ] || exit 1; [ "$(cat "$S/sfn")" = 1 ] && echo true || echo false ;;
"Set :SHOWFULLNAME true") [ -e "$S/sfn" ] || exit 1; echo 1 >"$S/sfn" ;;
"Add :SHOWFULLNAME bool true") echo 1 >"$S/sfn" ;;
*) exit 1 ;;
esac
EOF
cat >"$B/stat" <<'EOF'
#!/bin/bash
[ "$*" = "-f %Su /dev/console" ] && cat "$MOCK_STATE/console" && exit 0
exit 1
EOF
for c in pmset launchctl sync; do printf '#!/bin/bash\necho "%s $*" >>"$MOCK_STATE/calls"\nexit 0\n' "$c" >"$B/$c"; done
for c in shutdown reboot halt nvram; do printf '#!/bin/bash\necho "FORBIDDEN %s $*" >>"$MOCK_STATE/calls"\nexit 0\n' "$c" >"$B/$c"; done
printf '#!/bin/bash\nexec %s 0.01\n' "$REALSLEEP" >"$B/sleep"
chmod +x "$B"/*

# ---- one scenario
setup() {   # setup <case name>: a fresh root with the defaults of a normal boot
	CASE=$1
	T="$ROOT/$CASE"
	S="$T/state"
	mkdir -p "$S/sysctl" "$T/db" "$T/gpub" "$T/dr"
	echo '-v keepsyms=1 serial=3 debug=0x14e -nmxfbnoarm amfi=0x80' >"$S/bootargs"
	printf 'RDNA3Graphics\nNMXAccel\nPhxAMDFB\n' >"$S/classes"
	echo 500 >"$S/ws_pid"
	echo root >"$S/console"
	echo advance >"$S/iop_mode"
	echo 0 >"$S/sysctl/debug.phxagdc"
	echo 0 >"$S/sysctl/debug.nvaccel_iop"
	echo 0 >"$S/sysctl/debug.nvaccelfb"
	echo 0 >"$S/sysctl/debug.nvaccel_iop_vsync"
	echo 1 >"$S/sysctl/debug.phxfb_vbl_locked"
	printf '# rdna3-macos 025: Metal for desktop apps + WindowServer\n*\n' >"$T/gpub/nvmtl-allow.txt"
	echo 'backup 021' >"$T/gpub/nvmtl-allow.txt.021"
	echo 'backup 022' >"$T/gpub/nvmtl-allow.txt.022"
	: >"$S/calls"
}
run() {   # run [extra env...]: the daemon in the foreground (RESIDENT=0)
	daemon "$@"
	RC=$?
}
runbg() {   # runbg [extra env...]: the daemon in the background, resident; P = its pid (the bash that runs it)
	DX=exec daemon RDNA3BOOT_RESIDENT=1 "$@" &   # exec: $! is the daemon's own bash, not a subshell around it
	P=$!
}
daemon() {
	${DX:-} env MOCK_STATE="$S" MOCK_DR="$T/dr" PATH="$B:$PATH" RDNA3BOOT_LOG="$T/log" RDNA3BOOT_OFF="$T/db/rdna3boot-off" \
		RDNA3BOOT_PENDING="$T/db/rdna3boot.pending" RDNA3BOOT_FAILED="$T/db/rdna3boot-failed" \
		RDNA3BOOT_ORIG="$T/db/rdna3boot.showfullname.orig" RDNA3BOOT_MARKER="$T/db/rdna3boot.restart" \
		RDNA3BOOT_ALLOW="$T/gpub/nvmtl-allow.txt" RDNA3BOOT_DR="$T/dr" RDNA3BOOT_LWDOM="$T/com.apple.loginwindow" \
		RDNA3BOOT_PB="$B/PlistBuddy" RDNA3BOOT_IOREG_WAIT=3 RDNA3BOOT_WS_WAIT=3 RDNA3BOOT_OID_WAIT=2 \
		RDNA3BOOT_AGDC_WAIT=3 RDNA3BOOT_VBL_WAIT=3 RDNA3BOOT_VERIFY_WAIT=12 RDNA3BOOT_STABLE=2 RDNA3BOOT_HANDOFF_WAIT=5 RDNA3BOOT_RESIDENT=0 "$@" \
		/bin/bash "$SUT"
}
calls() { grep -c -- "$1" "$S/calls" 2>/dev/null; }
has() { grep -q -- "$1" "$T/log"; }
line() { grep -n -- "$1" "$S/calls" | head -1 | cut -d: -f1; }
noforbid() { ! grep -q FORBIDDEN "$S/calls"; }
noarm() { [ "$(calls 'sysctl -w')" = 0 ] && [ "$(calls 'killall')" = 0 ]; }
gone() { [ ! -e "$1" ]; }
there() { [ -e "$1" ]; }
eq() { [ "$1" = "$2" ]; }
sfn() { cat "$S/sfn" 2>/dev/null || echo absent; }
backups_kept() { [ "$(cat "$T/gpub/nvmtl-allow.txt.021")" = 'backup 021' ] && [ "$(cat "$T/gpub/nvmtl-allow.txt.022")" = 'backup 022' ]; }
ALLOWED=$(printf '%s\n' '# rdna3boot: Metal enabled for desktop; noisy background ML/index daemons denied' '-mediaanalysisd' \
	'-photoanalysisd' '-Spotlight' '*')

echo "test_rdna3boot: $SUT"

# 1. a normal boot at the login window (SHOWFULLNAME absent for the user)
setup normal
run
ok "exit 0" eq "$RC" 0
ok "SUCCESS logged with iop_ok" has 'SUCCESS (iop_ok=[1-9]'
ok "timestamped log lines" grep -qE '^20[0-9]{2}-[0-9]{2}-[0-9]{2} [0-9:]{8} rdna3boot: ' "$T/log"
ok "arm order: phxagdc=1 < nvaccel_iop=1 < nvaccelfb=1 < nvaccelfb=3 < killall" test "$(line 'sysctl -w debug.phxagdc=1')" -lt "$(line 'sysctl -w debug.nvaccel_iop=1')" -a \
	"$(line 'sysctl -w debug.nvaccel_iop=1')" -lt "$(line 'sysctl -w debug.nvaccelfb=1')" -a \
	"$(line 'sysctl -w debug.nvaccelfb=1')" -lt "$(line 'sysctl -w debug.nvaccelfb=3')" -a \
	"$(line 'sysctl -w debug.nvaccelfb=3')" -lt "$(line 'killall -9 WindowServer')"
ok "exactly one killall -9 WindowServer" eq "$(calls 'killall -9 WindowServer')" 1
ok "four arm writes + iop_vsync, nothing else written" eq "$(calls 'sysctl -w')" 5
ok "frame pacing: iop_vsync=1 after the killall" test "$(line 'killall -9 WindowServer')" -lt "$(line 'sysctl -w debug.nvaccel_iop_vsync=1')"
ok "frame pacing: iop_vsync reads 1" eq "$(cat "$S/sysctl/debug.nvaccel_iop_vsync")" 1
ok "frame pacing: logged before SUCCESS" test "$(grep -n 'frame pacing: debug.nvaccel_iop_vsync=1 (VBL locked' "$T/log" | head -1 | cut -d: -f1)" -lt "$(grep -n SUCCESS "$T/log" | head -1 | cut -d: -f1)"
ok "restart allowed by the console user" has "allowed by console user 'root'"
ok "pending removed" gone "$T/db/rdna3boot.pending"
ok "no failure marker" gone "$T/db/rdna3boot-failed"
ok "pmset sleep off (exact)" grep -qx 'pmset -a sleep 0 hibernatemode 0 disksleep 0 powernap 0 tcpkeepalive 0 womp 0' "$S/calls"
ok "launchctl setenv CI_USE_MTL_DAG_FOR_CIKL_SRC 0" grep -qx 'launchctl setenv CI_USE_MTL_DAG_FOR_CIKL_SRC 0' "$S/calls"
ok "nvmtl-allow.txt = the DENY list + *" eq "$(cat "$T/gpub/nvmtl-allow.txt")" "$ALLOWED"
ok "nvmtl-allow.txt .021 / .022 untouched" backups_kept
ok "the 025 allow list kept once as .pre-rdna3boot" grep -q '025' "$T/gpub/nvmtl-allow.txt.pre-rdna3boot"
ok "SHOWFULLNAME was true while the first WindowServer ran (guard ON logged)" has "guard ON (daemon start)"
ok "SHOWFULLNAME back to the user's (absent) at the killall" eq "$(cat "$S/sfn_at_kill")" absent
ok "SHOWFULLNAME absent after" eq "$(sfn)" absent
ok "recorded user value removed after OFF" gone "$T/db/rdna3boot.showfullname.orig"
ok "no shutdown / reboot / nvram" noforbid
# a second boot on the same root: no stale marker blocks it, the allow-list backup is not overwritten
: >"$S/calls"; rm -f "$S/killed"; echo 0 >"$S/sysctl/debug.nvaccel_iop_ok"; echo 'x' >>"$T/gpub/nvmtl-allow.txt"
run
ok "second boot: SUCCESS again" eq "$(grep -c 'SUCCESS' "$T/log")" 2
ok "second boot: .pre-rdna3boot not overwritten" grep -q '025' "$T/gpub/nvmtl-allow.txt.pre-rdna3boot"

# 2. auto-login already put imchaewan on the console; iop_ok 0 at boot -> the iop clause allows the one restart
setup autologin
echo imchaewan >"$S/console"
run
ok "SUCCESS" has 'SUCCESS'
ok "restart allowed by the iop_ok == 0 clause" has "allowed by debug.nvaccel_iop_ok was 0 at boot (console user 'imchaewan'"
ok "exactly one killall" eq "$(calls 'killall -9 WindowServer')" 1

# 3. a desktop user AND iop_ok already > 0 (e.g. a daemon run by hand on a live desktop): no restart
setup live_desktop
echo imchaewan >"$S/console"; echo 50 >"$S/sysctl/debug.nvaccel_iop_ok"; echo always >"$S/iop_mode"
run
ok "no killall" eq "$(calls 'killall')" 0
ok "logged why" has "no WindowServer restart: console user 'imchaewan'"
ok "SUCCESS (restarted 0)" has 'restarted 0)'

# 4. kill switch file
setup off
touch "$T/db/rdna3boot-off"
run
ok "kill switch: exit 0" eq "$RC" 0
ok "kill switch: logged" has 'kill switch'
ok "kill switch: nothing armed" noarm
ok "kill switch: no pending marker" gone "$T/db/rdna3boot.pending"
ok "kill switch: SHOWFULLNAME untouched" eq "$(calls defaults)" 0

# 5-8. boot-arg kill switches
for k in -rdna3-noautoboot -phxfboff -rdna3-nofb -rdna3-noaccel; do
	setup "bootarg$k"
	echo "-v keepsyms=1 serial=3 $k debug=0x14e -nmxfbnoarm amfi=0x80" >"$S/bootargs"
	run
	ok "boot-arg $k: exit 0" eq "$RC" 0
	ok "boot-arg $k: logged" has "boot-arg $k"
	ok "boot-arg $k: nothing armed" noarm
	ok "boot-arg $k: no pending marker" gone "$T/db/rdna3boot.pending"
done
setup bootarg_prefix   # a boot-arg that only starts like a kill switch is not one
echo "-v -rdna3-noautobootX rdna3-mode=native" >"$S/bootargs"
run
ok "-rdna3-noautobootX is no kill switch" has 'SUCCESS'

# 9. the previous attempt never finished
setup pending
touch "$T/db/rdna3boot.pending"
run
ok "pending: exit 0" eq "$RC" 0
ok "pending: failure marker created" there "$T/db/rdna3boot-failed"
ok "pending: marker removed" gone "$T/db/rdna3boot.pending"
ok "pending: nothing armed" noarm
ok "pending: no reboot" noforbid
# ... and the next boot stays off until the failure marker is removed by hand
: >"$S/calls"
run
ok "failed marker: nothing armed on the next boot" noarm
ok "failed marker: logged" has 'failure marker'
rm -f "$T/db/rdna3boot-failed"
run
ok "marker removed by hand: SUCCESS" has 'SUCCESS'

# 10. PhxAMDFB never shows up
setup no_phxamdfb
printf 'RDNA3Graphics\nNMXAccel\n' >"$S/classes"
run
ok "no PhxAMDFB: exit 0" eq "$RC" 0
ok "no PhxAMDFB: logged" has 'PhxAMDFB not in the registry'
ok "no PhxAMDFB: nothing armed" noarm
ok "no PhxAMDFB: pending removed" gone "$T/db/rdna3boot.pending"
ok "no PhxAMDFB: no failure marker (nothing was tried)" gone "$T/db/rdna3boot-failed"
ok "no PhxAMDFB: no reboot" noforbid

# 11. the user's SHOWFULLNAME false / true
setup sfn_false
echo 0 >"$S/sfn"
run
ok "user false: guard ON before the restart, back to false at the killall" eq "$(cat "$S/sfn_at_kill")" 0
ok "user false: false after" eq "$(sfn)" 0
setup sfn_true
echo 1 >"$S/sfn"
run
ok "user true: stays true" eq "$(sfn)" 1
ok "user true: OFF logged" has "back to the user's '1'"

# 12. resident: the shutdown TERM puts the guard back ON and records the user's value; the next boot restores it
setup term
runbg
for i in $(seq 1 300); do grep -q SUCCESS "$T/log" 2>/dev/null && break; "$REALSLEEP" 0.05; done
ok "resident: SUCCESS before TERM" has SUCCESS
ok "resident: still running" kill -0 $P
kill -TERM $P
wait $P
ok "TERM: logged" has 'TERM (shutdown or restart)'
ok "TERM: SHOWFULLNAME true" eq "$(sfn)" 1
ok "TERM: user's value (absent) recorded" eq "$(cat "$T/db/rdna3boot.showfullname.orig" 2>/dev/null)" absent
: >"$S/calls"; rm -f "$S/killed" "$S/sfn_at_kill"; echo 0 >"$S/sysctl/debug.nvaccel_iop_ok"
run
ok "next boot: the recorded value is kept at the start" has "user's value 'absent' recorded earlier"
ok "next boot: back to absent at the killall" eq "$(cat "$S/sfn_at_kill")" absent
# TERM with cfprefsd gone: the plist written directly
setup term_nocfprefs
echo 0 >"$S/sfn"
runbg
for i in $(seq 1 300); do grep -q SUCCESS "$T/log" 2>/dev/null && break; "$REALSLEEP" 0.05; done
touch "$S/cfprefs_dead"
kill -TERM $P
wait $P
ok "TERM, cfprefsd gone: SHOWFULLNAME true via PlistBuddy" eq "$(sfn)" 1
ok "TERM, cfprefsd gone: logged" has 'written directly'
# TERM during the attempt (waiting for WindowServer): pending cleared, no failure marker
setup term_attempt
rm -f "$S/ws_pid"
runbg RDNA3BOOT_WS_WAIT=600
for i in $(seq 1 300); do grep -q 'guard ON (daemon start)' "$T/log" 2>/dev/null && break; "$REALSLEEP" 0.05; done
"$REALSLEEP" 0.2
kill -TERM $P
wait $P
ok "TERM mid-attempt: logged" has 'TERM during the attempt'
ok "TERM mid-attempt: pending cleared" gone "$T/db/rdna3boot.pending"
ok "TERM mid-attempt: no failure marker" gone "$T/db/rdna3boot-failed"
ok "TERM mid-attempt: SHOWFULLNAME true" eq "$(sfn)" 1
ok "TERM mid-attempt: nothing armed" noarm

# 13. failures after the arm: no reboot, failure marker, guard ON, exactly one killall at most
setup ws_crash
touch "$S/crash_after_kill"
run
ok "crash: FAIL logged" has 'FAIL: WindowServer'
ok "crash: failure marker" there "$T/db/rdna3boot-failed"
ok "crash: pending removed" gone "$T/db/rdna3boot.pending"
ok "crash: exactly one killall" eq "$(calls 'killall -9 WindowServer')" 1
ok "crash: guard ON again" eq "$(sfn)" 1
ok "crash: no reboot" noforbid
setup iop_zero
echo zero >"$S/iop_mode"
run
ok "iop_ok 0: FAIL" has 'FAIL: debug.nvaccel_iop_ok stayed 0'
ok "iop_ok 0: failure marker" there "$T/db/rdna3boot-failed"
ok "iop_ok 0: no reboot" noforbid
setup agdc_fail
echo -6 >"$S/agdc_result"
run
ok "AGDC -6: FAIL" has 'FAIL: the AGDC failed to arm (debug.phxagdc = -6)'
ok "AGDC -6: no killall" eq "$(calls 'killall')" 0
ok "AGDC -6: nothing after phxagdc written" eq "$(calls 'sysctl -w')" 1
setup no_respawn
touch "$S/no_respawn"
run
ok "no respawn: FAIL" has 'FAIL: no WindowServer came back'
ok "no respawn: exactly one killall" eq "$(calls 'killall -9 WindowServer')" 1
# 14. task 032 (030 finding #1): the restarted WindowServer's session ends in loginwindow's auth / logout cycle; it
# exits cleanly (no .ips) and launchd respawns it. pgrep reads after the kill: gone from read F, new pid at read R.
setup handoff_clean
echo '2 6 0' >"$S/handoff"
run
ok "handoff: SUCCESS" has 'SUCCESS (iop_ok=[1-9]'
ok "handoff: logged as a clean session handoff" has 'a clean session handoff (launchd respawn), not a crash'
ok "handoff: the gap was waited out" has 'gone at [0-9]*s: waiting up to 5s'
ok "handoff: 1 handoff counted" has 'clean handoffs 1'
ok "handoff: no failure marker" gone "$T/db/rdna3boot-failed"
ok "handoff: exactly one killall" eq "$(calls 'killall -9 WindowServer')" 1
ok "handoff: no reboot" noforbid
setup handoff_pidswap   # the new pid appears with no gap at all
echo '9 3 0' >"$S/handoff"
run
ok "pid swap without .ips: SUCCESS" has 'SUCCESS'
ok "pid swap without .ips: handoff, not a crash" has 'a clean session handoff'
setup handoff_late   # the respawn comes after VERIFY_WAIT (12): the window grows to fit it
echo '10 14 0' >"$S/handoff"
run
ok "late handoff: SUCCESS" has 'SUCCESS'
ok "late handoff: no failure marker" gone "$T/db/rdna3boot-failed"
setup handoff_ips   # the same exit, but with a crash report: a crash
echo '2 6 1' >"$S/handoff"
run
ok "handoff with .ips: FAIL" has 'FAIL: WindowServer crashed 1 time'
ok "handoff with .ips: counted as a crash" has 'counted as a crash'
ok "handoff with .ips: failure marker" there "$T/db/rdna3boot-failed"
ok "handoff with .ips: no reboot" noforbid
setup handoff_frozen   # respawned, but no frame after it
echo '2 6 0' >"$S/handoff"
echo freeze_at_handoff >"$S/iop_mode"
run
ok "handoff without iop_ok advance: FAIL" has 'FAIL: debug.nvaccel_iop_ok did not advance after the session handoff'
ok "handoff without iop_ok advance: failure marker" there "$T/db/rdna3boot-failed"
setup handoff_never   # gone and never respawned within HANDOFF_WAIT
echo '2 999 0' >"$S/handoff"
run
ok "gone for good: FAIL" has 'FAIL: WindowServer pid [0-9]* -> none: no respawn within 5s'
ok "gone for good: failure marker" there "$T/db/rdna3boot-failed"
ok "gone for good: exactly one killall" eq "$(calls 'killall -9 WindowServer')" 1
setup no_ws
rm -f "$S/ws_pid"
run
ok "no WindowServer: FAIL" has 'FAIL: no WindowServer after'
ok "no WindowServer: nothing armed" noarm

# 15. task 038: frame pacing. Never a failure; only on a VBL locked to OTG0; switches.
setup vsync_unlocked
echo 0 >"$S/sysctl/debug.phxfb_vbl_locked"
run
ok "VBL unlocked: SUCCESS" has 'SUCCESS'
ok "VBL unlocked: iop_vsync not written" eq "$(calls 'sysctl -w debug.nvaccel_iop_vsync')" 0
ok "VBL unlocked: logged" has "frame pacing: debug.phxfb_vbl_locked '0' after 3s"
setup vsync_nooid   # an NMXAccel without the oid
rm -f "$S/sysctl/debug.nvaccel_iop_vsync"
run
ok "no iop_vsync oid: SUCCESS" has 'SUCCESS'
ok "no iop_vsync oid: not written" eq "$(calls 'sysctl -w debug.nvaccel_iop_vsync')" 0
ok "no iop_vsync oid: logged" has 'no debug.nvaccel_iop_vsync (older NMXAccel): skipped'
setup vsync_nolockoid   # a PhxAMDFB without patch 0014
rm -f "$S/sysctl/debug.phxfb_vbl_locked"
run
ok "no vbl_locked oid: SUCCESS" has 'SUCCESS'
ok "no vbl_locked oid: not written" eq "$(calls 'sysctl -w debug.nvaccel_iop_vsync')" 0
setup vsync_already
echo 1 >"$S/sysctl/debug.nvaccel_iop_vsync"
run
ok "already 1: not written again" eq "$(calls 'sysctl -w debug.nvaccel_iop_vsync')" 0
ok "already 1: logged" has 'debug.nvaccel_iop_vsync already 1'
setup vsync_env_off
run RDNA3BOOT_VSYNC=0
ok "RDNA3BOOT_VSYNC=0: SUCCESS" has 'SUCCESS'
ok "RDNA3BOOT_VSYNC=0: not written" eq "$(calls 'sysctl -w debug.nvaccel_iop_vsync')" 0
setup vsync_bootarg
echo '-v keepsyms=1 serial=3 -rdna3-novsync debug=0x14e' >"$S/bootargs"
run
ok "-rdna3-novsync: SUCCESS (not a kill switch)" has 'SUCCESS'
ok "-rdna3-novsync: not written" eq "$(calls 'sysctl -w debug.nvaccel_iop_vsync')" 0
ok "-rdna3-novsync: logged" has 'boot-arg -rdna3-novsync'
setup vsync_on_fail   # a failed bring-up never turns pacing on
echo zero >"$S/iop_mode"
run
ok "failed bring-up: iop_vsync not written" eq "$(calls 'sysctl -w debug.nvaccel_iop_vsync')" 0
setup vsync_live_desktop   # no restart: pacing still on
echo imchaewan >"$S/console"; echo 50 >"$S/sysctl/debug.nvaccel_iop_ok"; echo always >"$S/iop_mode"
run
ok "no restart: iop_vsync=1" eq "$(cat "$S/sysctl/debug.nvaccel_iop_vsync")" 1

echo "test_rdna3boot: $PASS passed, $FAIL failed"
[ $FAIL = 0 ]
