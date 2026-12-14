#!/bin/bash
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 rdna3-macos contributors
# The login-window guard (b21_on / b21_off: SHOWFULLNAME saved, set true, put back) is adapted from Vermilion's
# tools/phxctl/phxboot-navi31.sh (MIT, Copyright (c) 2026 Vermilion contributors); see THIRD_PARTY_NOTICES.md.
#
# rdna3boot (LaunchDaemon local.rdna3boot, task 028): unattended desktop bring-up on RDNA3Graphics + VermilionAccel
# (NMX_FB). RDNA3Graphics (OpenCore-injected) has brought the GPU and its DCN scanout up in the kernel and NMXAccel /
# PhxAMDFB have attached; this daemon does what was done by hand over SSH in task 025:
#   kill switches -> pending marker -> wait for the drivers -> sleep off -> login-window guard -> Metal allow list ->
#   wait for WindowServer -> arm (debug.phxagdc=1, debug.nvaccel_iop=1, debug.nvaccelfb=1, debug.nvaccelfb=3) ->
#   EXACTLY ONE killall -9 WindowServer -> verify (WindowServer stable, debug.nvaccel_iop_ok > 0, no new .ips) -> stay
#   resident for the shutdown TERM (the login-window guard back ON for the next boot's first, non-Metal WindowServer).
#   After a successful verify (task 038): frame pacing ON (debug.nvaccel_iop_vsync=1) once head 0's VBL is locked to
#   OTG0 (debug.phxfb_vbl_locked=1); never a failure, skipped with RDNA3BOOT_VSYNC=0 or the boot-arg -rdna3-novsync.
# It never reboots and never restarts WindowServer a second time. Any failure leaves SSH up and the failure marker.
#
# Fail-safes:
#   $OFF present, or a boot-arg -rdna3-noautoboot / -phxfboff / -rdna3-nofb / -rdna3-noaccel: nothing is done.
#   $FAILED present (a failed or unfinished earlier attempt): nothing is done until it is removed by hand.
#   $PENDING present at start (the previous attempt never finished: a panic or a hang mid-arm): $FAILED is created,
#   $PENDING removed, nothing else (no reboot).
#
# Testable: every path, wait and external command is overridable (RDNA3BOOT_*, PATH); the defaults are production.
# tools/autoboot/test_rdna3boot.sh runs it against shims. macOS /bin/bash is 3.2: no bash 4 features here.
set -u

LOG=${RDNA3BOOT_LOG:-/var/log/rdna3boot.log}
OFF=${RDNA3BOOT_OFF:-/var/db/rdna3boot-off}
PENDING=${RDNA3BOOT_PENDING:-/var/db/rdna3boot.pending}
FAILED=${RDNA3BOOT_FAILED:-/var/db/rdna3boot-failed}
ORIG=${RDNA3BOOT_ORIG:-/var/db/rdna3boot.showfullname.orig}
MARKER=${RDNA3BOOT_MARKER:-/var/db/rdna3boot.restart}
ALLOW=${RDNA3BOOT_ALLOW:-/Library/GPUBundles/nvmtl-allow.txt}
DR=${RDNA3BOOT_DR:-/Library/Logs/DiagnosticReports}
LWDOM=${RDNA3BOOT_LWDOM:-/Library/Preferences/com.apple.loginwindow}
PB=${RDNA3BOOT_PB:-/usr/libexec/PlistBuddy}
IOREG_WAIT=${RDNA3BOOT_IOREG_WAIT:-30}     # s for RDNA3Graphics, NMXAccel, PhxAMDFB
WS_WAIT=${RDNA3BOOT_WS_WAIT:-20}           # s for the first WindowServer
OID_WAIT=${RDNA3BOOT_OID_WAIT:-15}         # s for debug.phxagdc (registered at the end of PhxAMDFB::start)
AGDC_WAIT=${RDNA3BOOT_AGDC_WAIT:-15}       # s for debug.phxagdc to read 1 (the AGDC arms asynchronously)
VERIFY_WAIT=${RDNA3BOOT_VERIFY_WAIT:-30}   # s to verify the restarted WindowServer
STABLE=${RDNA3BOOT_STABLE:-5}              # s the restarted WindowServer must keep its pid
HANDOFF_WAIT=${RDNA3BOOT_HANDOFF_WAIT:-15} # s for launchd to respawn a WindowServer that exited cleanly (task 032)
MAX_HANDOFFS=2                             # clean exits + respawns tolerated in one verify window
RESIDENT=${RDNA3BOOT_RESIDENT:-1}          # 0: exit after the verdict (tests)
VSYNC=${RDNA3BOOT_VSYNC:-1}                # task 038: 0 leaves debug.nvaccel_iop_vsync alone
VBL_WAIT=${RDNA3BOOT_VBL_WAIT:-10}         # s for debug.phxfb_vbl_locked to read 1
KILLSW="-rdna3-noautoboot -phxfboff -rdna3-nofb -rdna3-noaccel"

exec >>"$LOG" 2>&1
log() { echo "$(date '+%F %T') rdna3boot: $*"; }
# a sleep the TERM trap interrupts at once (bash runs a trap only after its foreground child exits)
nap() { sleep "$1" & wait $!; }
wspid() { pgrep -x WindowServer 2>/dev/null | head -1; }
sysn() { sysctl -n "$1" 2>/dev/null; }
num() { case "$1" in '' | *[!0-9-]*) echo 0 ;; *) echo "$1" ;; esac; }
ips_new() { find "$DR" -maxdepth 1 -name 'WindowServer*.ips' -newer "$MARKER" 2>/dev/null | wc -l | tr -d ' '; }

# ---- login-window guard (task 025 hazard W2): a WindowServer without Metal (every boot's first one, until the restart
# below) aborts in QuartzCore CA::OGL push_surface when loginwindow draws the Memoji avatar; SHOWFULLNAME true (name +
# password fields) has no avatar. ON at the start and at the shutdown TERM; OFF (the user's value back) right before the
# one restart, for the accelerated loginwindow. The user's value is kept in $ORIG between ON and OFF.
b21_cfp() { defaults read "$LWDOM" SHOWFULLNAME 2>/dev/null || echo absent; }
b21_file() { "$PB" -c "Print :SHOWFULLNAME" "$LWDOM.plist" 2>/dev/null || echo absent; }
b21_on() {
	local was o rec=earlier rc f how=""
	was=$(b21_cfp)
	if [ -e "$ORIG" ]; then
		o=$(cat "$ORIG")
	else
		o=$was
		if [ "$o" = absent ]; then
			o=$(b21_file)
			case "$o" in true) o=1 ;; false) o=0 ;; esac
		fi
		echo "$o" >"$ORIG"
		rec=now
	fi
	defaults write "$LWDOM" SHOWFULLNAME -bool true >/dev/null 2>&1
	rc=$?
	f=$(b21_file)
	if [ "$f" != true ]; then   # cfprefsd unreachable (shutdown): the plist on disk
		"$PB" -c "Set :SHOWFULLNAME true" "$LWDOM.plist" >/dev/null 2>&1 ||
			"$PB" -c "Add :SHOWFULLNAME bool true" "$LWDOM.plist" >/dev/null 2>&1
		how=", file was $f: written directly, now $(b21_file)"
	fi
	sync
	log "login-window guard ON ($1): SHOWFULLNAME was '$was', set true (defaults rc $rc$how); the user's value '$o' recorded $rec"
}
b21_off() {
	if [ ! -e "$ORIG" ]; then
		log "login-window guard OFF skipped: no recorded user value ($ORIG): SHOWFULLNAME stays '$(b21_cfp)'"
		return 0
	fi
	local o rc=0 want now
	o=$(cat "$ORIG")
	case "$o" in
	absent) defaults delete "$LWDOM" SHOWFULLNAME >/dev/null 2>&1; rc=$?; want=absent ;;
	1 | true | YES | yes) want=1 ;;   # the user's own true is never removed
	*) defaults write "$LWDOM" SHOWFULLNAME -bool false >/dev/null 2>&1; rc=$?; want=0 ;;
	esac
	now=$(b21_cfp)
	if [ "$now" = "$want" ]; then
		rm -f "$ORIG"
		sync
		log "login-window guard OFF before the WindowServer restart: SHOWFULLNAME back to the user's '$o' (rc $rc, reads '$now')"
	else
		log "login-window guard OFF FAILED: SHOWFULLNAME reads '$now', not the user's '$o' (rc $rc): name + password this login; the value stays in $ORIG"
	fi
}

# ---- outcomes. None of them reboots.
OWN_PENDING=0
finish_fail() {
	trap - TERM
	log "FAIL: $1"
	touch "$FAILED"
	[ "$OWN_PENDING" = 1 ] && rm -f "$PENDING"
	b21_on "failure: the next boot's first WindowServer has no Metal"
	sync
	log "FAIL: $FAILED created (remove it to try again at the next boot); no reboot, SSH stays up"
	exit 0
}
abort_clean() {   # nothing armed, nothing to undo: no failure marker
	trap - TERM
	[ "$OWN_PENDING" = 1 ] && rm -f "$PENDING"
	sync
	log "$1: exiting (nothing armed)"
	exit 0
}
# a clean shutdown (launchd's TERM; a hang never sends one) during the attempt is not a failed attempt
on_term_attempt() {
	trap - TERM
	log "TERM during the attempt (clean shutdown or restart): pending marker cleared"
	[ "$OWN_PENDING" = 1 ] && rm -f "$PENDING"
	b21_on "shutdown (TERM) during the attempt"
	exit 0
}
on_term_resident() {
	trap - TERM
	log "TERM (shutdown or restart)"
	b21_on "shutdown (TERM)"
	exit 0
}

log "== start (pid $$, bootargs '$(sysn kern.bootargs)')"

# ---- 1. kill switches
if [ -e "$OFF" ]; then log "kill switch $OFF present: exiting"; exit 0; fi
BA=" $(sysn kern.bootargs) "
for k in $KILLSW; do
	case "$BA" in *" $k "*) log "boot-arg $k: exiting (nothing done)"; exit 0 ;; esac
done
if [ -e "$FAILED" ]; then
	log "failure marker $FAILED present (an earlier attempt failed or never finished): exiting; remove it to try again"
	exit 0
fi
# ---- 2. the previous attempt never finished
if [ -e "$PENDING" ]; then
	touch "$FAILED"
	rm -f "$PENDING"
	sync
	log "pending marker $PENDING found: the previous attempt did not finish (panic or hang mid-arm): $FAILED created, nothing armed, no reboot"
	exit 0
fi
touch "$PENDING"
OWN_PENDING=1
sync
trap on_term_attempt TERM
log "pending marker set"

# ---- 3. the drivers
for c in RDNA3Graphics NMXAccel PhxAMDFB; do
	ok=0
	for ((i = 0; i < IOREG_WAIT; i++)); do
		if ioreg -rc "$c" -d0 2>/dev/null | grep -q "$c"; then ok=1; break; fi
		nap 1
	done
	[ $ok = 1 ] || abort_clean "$c not in the registry after ${IOREG_WAIT}s"
	log "$c present"
done

# ---- 4. pre-arm hardening
out=$(pmset -a sleep 0 hibernatemode 0 disksleep 0 powernap 0 tcpkeepalive 0 womp 0 2>&1)
log "pmset sleep off: rc $? $(echo "$out" | tr '\n' ' ' | cut -c1-160)"
b21_on "daemon start"
if [ -e "$ALLOW" ] && [ ! -e "$ALLOW.pre-rdna3boot" ]; then cp -p "$ALLOW" "$ALLOW.pre-rdna3boot"; fi
printf '%s\n' '# rdna3boot: Metal enabled for desktop; noisy background ML/index daemons denied' \
	'-mediaanalysisd' '-photoanalysisd' '-Spotlight' '*' >"$ALLOW.rdna3boot.tmp" && mv -f "$ALLOW.rdna3boot.tmp" "$ALLOW"
log "allow list $ALLOW: $(grep -v '^#' "$ALLOW" | tr '\n' ' ')"
launchctl setenv CI_USE_MTL_DAG_FOR_CIKL_SRC 0
log "launchctl setenv CI_USE_MTL_DAG_FOR_CIKL_SRC 0: rc $?"

# ---- 5. the first WindowServer
WS0=""
for ((i = 0; i < WS_WAIT; i++)); do
	WS0=$(wspid)
	[ -n "$WS0" ] && break
	nap 1
done
[ -n "$WS0" ] || finish_fail "no WindowServer after ${WS_WAIT}s"
log "WindowServer pid $WS0"
for ((i = 0; i < OID_WAIT; i++)); do
	sysctl -n debug.phxagdc >/dev/null 2>&1 && break
	nap 1
done
IOP0=$(num "$(sysn debug.nvaccel_iop_ok)")
CU=$(stat -f %Su /dev/console 2>/dev/null)
log "before the arm: debug.nvaccel_iop_ok $IOP0, console user '${CU:-?}'"

# ---- 6. arm (task 025's order)
sync
sysctl -w debug.phxagdc=1 >/dev/null 2>&1
agdc=""
for ((i = 0; i < AGDC_WAIT; i++)); do
	agdc=$(sysn debug.phxagdc)
	[ "$agdc" = 1 ] && break
	case "$agdc" in -[0-9]*) finish_fail "the AGDC failed to arm (debug.phxagdc = $agdc)" ;; esac
	[ "$agdc" = 0 ] && sysctl -w debug.phxagdc=1 >/dev/null 2>&1
	nap 1
done
[ "$agdc" = 1 ] || finish_fail "the AGDC never armed (debug.phxagdc = '$agdc' after ${AGDC_WAIT}s)"
log "debug.phxagdc = 1"
sysctl -w debug.nvaccel_iop=1 >/dev/null 2>&1
log "debug.nvaccel_iop=1: rc $?"
sysctl -w debug.nvaccelfb=1 >/dev/null 2>&1
log "debug.nvaccelfb=1: rc $?"
nap 1
sysctl -w debug.nvaccelfb=3 >/dev/null 2>&1
log "debug.nvaccelfb=3: rc $?"
sync

# ---- 7. the one WindowServer restart
case "$CU" in root | _windowserver | loginwindow | "") WHY="console user '${CU:-none}' (no desktop session)" ;; *) WHY="" ;; esac
if [ -z "$WHY" ] && [ "$IOP0" -eq 0 ]; then WHY="debug.nvaccel_iop_ok was 0 at boot (console user '$CU': its session is on no display yet)"; fi
WS1=$(wspid)
if [ "$WS1" != "$WS0" ]; then log "the first WindowServer changed before the restart: pid $WS0 -> ${WS1:-none}"; fi
RESTARTED=0
if [ -n "$WHY" ]; then
	b21_off
	touch "$MARKER"
	log "restarting WindowServer once (pid ${WS1:-none}): allowed by $WHY"
	killall -9 WindowServer >/dev/null 2>&1
	RESTARTED=1
else
	touch "$MARKER"
	log "no WindowServer restart: console user '$CU' and debug.nvaccel_iop_ok $IOP0 > 0 (the desktop already presents)"
fi

# ---- 8. verify
# Task 032 (030 finding #1): after the restart, loginwindow's auth / logout cycle can end the new WindowServer's
# session; it exits cleanly ("Session workspace exited", no .ips) and launchd starts another within seconds. Such a
# clean session handoff is not a crash: a pid change or a gap with NO new WindowServer .ips is waited out (up to
# HANDOFF_WAIT s for the respawn), and the respawned WindowServer must then keep its pid STABLE s with
# debug.nvaccel_iop_ok advancing after the handoff. A pid change with a new .ips stays a crash.
cur=""
since=0
crashes=0
handoffs=0
gap=-1
iopf=0
iopl=0
adv=0
t=0
deadline=$VERIFY_WAIT
handoff_at() {   # $1 = t: one clean handoff; iop_ok must advance again from here, the window grows to fit it
	handoffs=$((handoffs + 1))
	iopf=$iopl
	adv=0
	[ $(($1 + HANDOFF_WAIT + STABLE + 1)) -gt "$deadline" ] && deadline=$(($1 + HANDOFF_WAIT + STABLE + 1))
}
while [ $t -lt "$deadline" ]; do
	nap 1
	t=$((t + 1))
	p=$(wspid)
	if [ -n "$p" ] && { [ "$RESTARTED" = 0 ] || [ "$p" != "$WS1" ]; }; then
		if [ -z "$cur" ]; then
			cur=$p
			since=$t
			log "WindowServer pid $p after ${t}s"
		elif [ "$p" != "$cur" ]; then
			if [ "$(ips_new)" -eq 0 ] && [ $handoffs -lt $MAX_HANDOFFS ]; then
				handoff_at $t
				log "WindowServer pid $cur -> $p at ${t}s with no new .ips: a clean session handoff (launchd respawn), not a crash"
			else
				crashes=$((crashes + 1))
				log "WindowServer pid $cur -> $p at ${t}s: counted as a crash"
			fi
			cur=$p
			since=$t
		fi
		gap=-1
	elif [ -n "$cur" ] && [ -z "$p" ]; then
		if [ $gap -lt 0 ]; then
			gap=$t
			log "WindowServer pid $cur gone at ${t}s: waiting up to ${HANDOFF_WAIT}s for launchd's respawn"
			[ $((t + HANDOFF_WAIT + STABLE + 1)) -gt "$deadline" ] && deadline=$((t + HANDOFF_WAIT + STABLE + 1))
		fi
		[ $((t - gap)) -ge "$HANDOFF_WAIT" ] && break
	fi
	iop=$(num "$(sysn debug.nvaccel_iop_ok)")
	if [ "$iop" -gt 0 ]; then
		[ "$iopf" -eq 0 ] && iopf=$iop
		[ "$iop" -gt "$iopf" ] && adv=1
		iopl=$iop
	fi
	if [ -n "$cur" ] && [ "$p" = "$cur" ] && [ $((t - since)) -ge "$STABLE" ] && [ "$adv" = 1 ] && [ $crashes = 0 ]; then break; fi
done
p=$(wspid)
n=$(ips_new)
log "verify after ${t}s: WindowServer ${p:-none} (stable since ${since}s), crashes $crashes, clean handoffs $handoffs, new WindowServer .ips $n, debug.nvaccel_iop_ok $iopf -> $iopl (advanced $adv)"
[ -n "$cur" ] || finish_fail "no WindowServer came back after the restart"
[ -n "$p" ] || finish_fail "WindowServer pid $cur -> none: no respawn within ${HANDOFF_WAIT}s"
[ "$p" = "$cur" ] || finish_fail "WindowServer pid $cur -> ${p:-none} at the end of the verify window"
[ $((t - since)) -ge "$STABLE" ] || finish_fail "WindowServer did not keep its pid for ${STABLE}s"
[ $crashes = 0 ] || finish_fail "WindowServer crashed $crashes time(s) after the restart"
[ "$n" -eq 0 ] || finish_fail "$n new WindowServer .ips after the restart"
[ "$iopl" -gt 0 ] || finish_fail "debug.nvaccel_iop_ok stayed 0: no frame reached the panel"
[ $handoffs = 0 ] || [ "$adv" = 1 ] || finish_fail "debug.nvaccel_iop_ok did not advance after the session handoff"
[ "$adv" = 1 ] || log "note: debug.nvaccel_iop_ok did not advance in ${t}s (a static screen?)"

# ---- 9. frame pacing (task 038). With debug.nvaccel_iop_vsync=0 a copied frame completes at once, so WindowServer
# presented twice within one refresh and then skipped the next (3-4 ms frames, then 12-16 ms gaps: Fish Bowl's stutter).
# 1 completes it on the next VBL tick. Only on a VBL locked to OTG0 (patch 0014): the software timer would pace a
# 120 Hz panel at 60 Hz. Nothing here fails the bring-up.
vsync_on() {
	case "$BA" in *" -rdna3-novsync "*) log "frame pacing: boot-arg -rdna3-novsync: debug.nvaccel_iop_vsync left at '$(sysn debug.nvaccel_iop_vsync)'"; return 0 ;; esac
	if [ "$VSYNC" != 1 ]; then log "frame pacing: RDNA3BOOT_VSYNC=$VSYNC: debug.nvaccel_iop_vsync left at '$(sysn debug.nvaccel_iop_vsync)'"; return 0; fi
	local cur locked="" i
	cur=$(sysn debug.nvaccel_iop_vsync)
	if [ -z "$cur" ]; then log "frame pacing: no debug.nvaccel_iop_vsync (older NMXAccel): skipped"; return 0; fi
	if [ "$cur" = 1 ]; then log "frame pacing: debug.nvaccel_iop_vsync already 1"; return 0; fi
	for ((i = 0; i < VBL_WAIT; i++)); do
		locked=$(sysn debug.phxfb_vbl_locked)
		[ "$locked" = 1 ] && break
		nap 1
	done
	if [ "$locked" != 1 ]; then
		log "frame pacing: debug.phxfb_vbl_locked '${locked}' after ${VBL_WAIT}s (VBL not on OTG0): debug.nvaccel_iop_vsync stays '$cur'"
		return 0
	fi
	sysctl -w debug.nvaccel_iop_vsync=1 >/dev/null 2>&1
	local rc=$?
	log "frame pacing: debug.nvaccel_iop_vsync=1 (VBL locked to OTG0): rc $rc, reads '$(sysn debug.nvaccel_iop_vsync)'"
}
vsync_on

# ---- 10. success: stay resident for the shutdown TERM
trap on_term_resident TERM
rm -f "$PENDING"
OWN_PENDING=0
sync
[ $handoffs = 0 ] || log "verify: $handoffs clean session handoff(s) waited out (no .ips, iop_ok advanced after)"
log "SUCCESS (iop_ok=$iopl, WindowServer $p, restarted $RESTARTED)"
[ "$RESIDENT" = 1 ] || exit 0
while :; do nap 3600; done
