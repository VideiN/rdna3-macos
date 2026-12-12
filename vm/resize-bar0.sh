#!/usr/bin/env bash
# Resize RX 7900 XTX (1002:744c) BAR0 on the host for macOS VFIO (macOS IOPCIFamily cannot size BARs >= 4 GiB).
# Non-persistent sysfs change; applied at boot by rdna3-vfio-bar0.service. Fully idempotent.
# Usage: sudo resize-bar0.sh [size_exp]   8=256MB 9=512MB 10=1GB (default) 11=2GB 15=32GB (restore)
# Only vfio-pci is ever unbound/bound; driver_override=vfio-pci keeps amdgpu/snd_hda_intel away.
set -euo pipefail
[[ $EUID -eq 0 ]] || { echo "ERROR: run as root (sudo)" >&2; exit 1; }

SIZE_EXP="${1:-10}"
case "$SIZE_EXP" in 8|9|10|11|15) ;; *) echo "ERROR: size_exp must be one of 8 9 10 11 15" >&2; exit 2 ;; esac
TARGET=$(( (1 << SIZE_EXP) * 1024 * 1024 ))
DEV=/sys/bus/pci/devices; VFIO=/sys/bus/pci/drivers/vfio-pci

find_bdf() {  # $1 = vendor:device
  local d
  for d in "$DEV"/*; do
    [[ "$(cat "$d/vendor"):$(cat "$d/device")" == "0x${1%%:*}:0x${1##*:}" ]] && { basename "$d"; return 0; }
  done
  return 1
}
GPU="$(find_bdf 1002:744c)" || { echo "ERROR: 1002:744c not found" >&2; exit 1; }
AUD="$(find_bdf 1002:ab30 || true)"
FUNCS=("$GPU"); [[ -n $AUD ]] && FUNCS+=("$AUD")

drv() { if [[ -e "$DEV/$1/driver" ]]; then basename "$(readlink -f "$DEV/$1/driver")"; else echo none; fi; }
bar0_bytes() { local s e _; read -r s e _ < "$DEV/$GPU/resource"; echo $(( e - s + 1 )); }

echo "resize-bar0: target $((TARGET >> 20)) MiB; current $(( $(bar0_bytes) >> 20 )) MiB; GPU=$GPU($(drv "$GPU")) AUD=${AUD:-none}${AUD:+($(drv "$AUD"))}"

if pgrep -a qemu-system; then echo "ERROR: QEMU is running; stop the VM first" >&2; exit 1; fi
for d in "${FUNCS[@]}"; do
  d_drv="$(drv "$d")"
  [[ $d_drv == vfio-pci || $d_drv == none ]] || { echo "ERROR: $d bound to $d_drv (expected vfio-pci); refusing" >&2; exit 1; }
  [[ "$(cat "$DEV/$d/driver_override")" == vfio-pci ]] || echo vfio-pci > "$DEV/$d/driver_override"
done

if (( $(bar0_bytes) == TARGET )); then
  echo "resize-bar0: BAR0 already $((TARGET >> 20)) MiB, nothing to do"
else
  UNBOUND=()
  unbind() { if [[ "$(drv "$1")" == vfio-pci ]]; then echo "$1" > "$VFIO/unbind"; UNBOUND+=("$1"); echo "unbind $1"; fi; }
  rebind() { local d; for d in "${FUNCS[@]}"; do [[ "$(drv "$d")" == vfio-pci ]] || { echo "$d" > "$VFIO/bind"; echo "bind $d -> vfio-pci"; }; done; }
  trap rebind EXIT
  unbind "$GPU"
  if ! echo "$SIZE_EXP" > "$DEV/$GPU/resource0_resize" 2>/dev/null; then
    echo "resize-bar0: first attempt failed, unbinding ${AUD:-<no audio fn>} too and retrying"
    [[ -n $AUD ]] && unbind "$AUD"
    echo "$SIZE_EXP" > "$DEV/$GPU/resource0_resize"
  fi
  rebind
  trap - EXIT
fi

udevadm trigger --subsystem-match=vfio
udevadm settle || true

NOW=$(bar0_bytes)
echo "resize-bar0: BAR0 now $((NOW >> 20)) MiB; GPU=$(drv "$GPU") AUD=${AUD:+$(drv "$AUD")}"
for d in "${FUNCS[@]}"; do [[ "$(drv "$d")" == vfio-pci ]] || { echo "ERROR: $d not bound to vfio-pci" >&2; exit 1; }; done
(( NOW == TARGET )) || { echo "ERROR: BAR0 size mismatch" >&2; exit 1; }
for g in /dev/vfio/[0-9]*; do echo "  $(stat -c '%n %U:%G %a' "$g")"; done
