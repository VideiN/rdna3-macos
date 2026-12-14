<!-- SPDX-License-Identifier: MIT -->
# `local.rdna3boot`: unattended desktop bring-up (task 028, MIT)

At every boot this LaunchDaemon does what was done by hand over SSH in task 025. RDNA3Graphics (OpenCore) has already
brought up the GPU and its DCN scanout, and `NMXAccel` / `PhxAMDFB` (VermilionAccel, NMX_FB) have attached. Then
[`rdna3boot.sh`](rdna3boot.sh) does the following, in order:
1. Checks the kill switches. Any of these means nothing is done:
   - the file `/var/db/rdna3boot-off`;
   - a boot-arg `-rdna3-noautoboot`, `-phxfboff`, `-rdna3-nofb` or `-rdna3-noaccel`;
   - the failure marker `/var/db/rdna3boot-failed`.
2. Sets the pending marker `/var/db/rdna3boot.pending`. If one is already there, the previous attempt never finished:
   it creates the failure marker and stops, with no reboot.
3. Waits up to 30 s for `RDNA3Graphics`, `NMXAccel` and `PhxAMDFB`.
4. Turns sleep off with `pmset`.
5. Applies the login-window guard: SHOWFULLNAME is set to true, and the user's own value is kept in
   `/var/db/rdna3boot.showfullname.orig`.
6. Writes `nvmtl-allow.txt` as the DENY list followed by `*`. The previous file is kept once as `.pre-rdna3boot`, and
   `.021` / `.022` are not touched.
7. Sets `CI_USE_MTL_DAG_FOR_CIKL_SRC 0`.
8. Arms the display pipe once WindowServer runs: `debug.phxagdc=1` (read back), then `debug.nvaccel_iop=1`, then
   `debug.nvaccelfb=1`, then `debug.nvaccelfb=3`.
9. Puts the user's SHOWFULLNAME back and runs exactly one `killall -9 WindowServer`. This happens when the console user is
   `root`, `_windowserver` or `loginwindow`, or when `debug.nvaccel_iop_ok` was 0 at boot.
10. Verifies for up to 30 s that:
    - WindowServer is back and keeps its pid for 5 s;
    - `debug.nvaccel_iop_ok` is above 0 and advancing;
    - there is no new `WindowServer*.ips`.

    Task 032: loginwindow's auth / logout cycle can end the restarted WindowServer's session; it exits cleanly (no
    `.ips`) and launchd starts another within seconds. Such a clean session handoff is waited out, not counted as a
    crash: a pid change, or a gap of up to 15 s with no WindowServer, with no new `.ips` (at most two per boot). The
    window grows to fit it, and the respawned WindowServer must then keep its pid for 5 s with `debug.nvaccel_iop_ok`
    advancing after the handoff. A pid change with a new `.ips`, or no respawn within 15 s, still fails.
11. Task 038, frame pacing: after a successful verify it sets `debug.nvaccel_iop_vsync=1` (a copied frame completes on
    the next VBL tick instead of at once: no more two presents in one refresh followed by a skipped one), only once
    `debug.phxfb_vbl_locked` reads 1 (head 0's VBL on OTG0, accel patch 0014; waits up to 10 s). Already 1, no such
    sysctl, VBL not locked, `RDNA3BOOT_VSYNC=0` or the boot-arg `-rdna3-novsync`: left alone and logged. Never a failure.
12. Logs `SUCCESS` and stays asleep, so that launchd's shutdown TERM sets SHOWFULLNAME back to true for the next boot's
    first (non-Metal) WindowServer.

On any failure after the pending marker it does not reboot and does not restart WindowServer again. It leaves the
failure marker, sets SHOWFULLNAME true and keeps SSH up. Log: `/var/log/rdna3boot.log`.

- Install (guest, root): `sudo sh install.sh`. It takes effect at the next boot and is not loaded in the running session.
- Remove: `sudo sh uninstall.sh`.
- Test (host or guest, no root): `bash test_rdna3boot.sh [-v]`. Shims replace `sysctl`, `ioreg`, `pgrep`, `killall`,
  `pmset`, `defaults`, `PlistBuddy`, `launchctl`, `stat`, `sync` and `sleep`. `shutdown`, `reboot`, `halt` and `nvram`
  must never be called.

The login-window guard and the arm order are adapted from Vermilion's `tools/phxctl/phxboot-navi31.sh` (MIT, see
`THIRD_PARTY_NOTICES.md`).
