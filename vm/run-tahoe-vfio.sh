#!/usr/bin/env bash
# macOS Tahoe dev VM with RX 7900 XTX VFIO passthrough (Linux KVM).
# Usage: run-tahoe-vfio.sh [--dry-run] [--std-vga] [--cpu-haswell] [--headless] [--smp-legacy] [--rombar] [--wifi] [--input]
#                          [--audio] [--no-audio]
#   --dry-run      run pre-flight checks and print the final QEMU command line only
#   --std-vga      debug mode: boot with -vga std and WITHOUT VFIO devices
#   --cpu-haswell  use Haswell-noTSX CPU model instead of Skylake-Client-noTSX-IBRS
#   --headless     monitor on unix socket $VM_DIR/monitor.sock instead of stdio (background runs)
#   --smp-legacy   -smp 16,sockets=1,cores=16,threads=1 (12/10 topology) instead of cores=8,threads=2
#   --rombar       expose the GPU option ROM to OVMF (rombar=1). Default rombar=0: the VBIOS ROM is not run in
#                  the guest, so a PSP left running by a previous boot cannot hang OVMF (task 011, C2PMSG_33 poll)
#   --wifi         pass through Intel AX210 Wi-Fi (8086:2725) via VFIO on pcie.2 (must be bound to vfio-pci)
#   --input        attach host keyboard + mouse via QEMU input-linux evdev (Left Ctrl + Right Ctrl toggles focus)
#   --audio        attach a USB audio device (usb-audio on xhci) so CoreAudio gets a 48 kHz output device: host
#                  PipeWire when its socket ($XDG_RUNTIME_DIR or /run/user/<uid>/pipewire-0) exists, else a silent
#                  -audiodev none (the guest still gets the device and its clock). --input turns it on too
#   --no-audio     no audio device, even with --input
set -euo pipefail

VM_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
QEMU="${QEMU:-qemu-system-x86_64}"
GPU_ID="1002:744c"
AUD_ID="1002:ab30"
WIFI_ID="8086:2725"

DRY_RUN=0; STD_VGA=0; CPU_HASWELL=0; HEADLESS=0; SMP_LEGACY=0; ROMBAR=0; WIFI_PT=0; INPUT_EVDEV=0
AUDIO=0; NO_AUDIO=0
for a in "$@"; do
  case "$a" in
    --dry-run) DRY_RUN=1 ;;
    --std-vga) STD_VGA=1 ;;
    --cpu-haswell) CPU_HASWELL=1 ;;
    --headless) HEADLESS=1 ;;
    --smp-legacy) SMP_LEGACY=1 ;;
    --rombar) ROMBAR=1 ;;
    --wifi) WIFI_PT=1 ;;
    --input) INPUT_EVDEV=1 ;;
    --audio) AUDIO=1 ;;
    --no-audio) NO_AUDIO=1 ;;
    -h|--help) sed -n '2,17p' "$0"; exit 0 ;;
    *) echo "unknown option: $a" >&2; exit 2 ;;
  esac
done

FAIL=0
ok()   { echo "[ OK ] $*"; }
bad()  { echo "[FAIL] $*"; FAIL=1; }
warn() { echo "[WARN] $*"; }

find_bdf() {  # first PCI device matching vendor:device
  local id="$1" ven dev d
  ven="0x${id%%:*}"; dev="0x${id##*:}"
  for d in /sys/bus/pci/devices/*; do
    if [[ "$(cat "$d/vendor")" == "$ven" && "$(cat "$d/device")" == "$dev" ]]; then
      basename "$d"; return 0
    fi
  done
  return 1
}

check_vfio_dev() {  # $1=label $2=bdf
  local label="$1" bdf="$2" drv grp node
  drv="$(basename "$(readlink -f "/sys/bus/pci/devices/$bdf/driver" 2>/dev/null)" 2>/dev/null || true)"
  if [[ "$drv" == "vfio-pci" ]]; then ok "$label $bdf driver=vfio-pci"
  else bad "$label $bdf driver=${drv:-none} (expected vfio-pci)"; fi
  grp="$(basename "$(readlink -f "/sys/bus/pci/devices/$bdf/iommu_group")")"
  node="/dev/vfio/$grp"
  if [[ -r "$node" && -w "$node" ]]; then ok "$label IOMMU group $grp: $node is rw for $(id -un)"
  else bad "$label IOMMU group $grp: $node not rw for $(id -un) ($(stat -c '%U:%G %a' "$node" 2>/dev/null || echo missing))"; fi
}

echo "== pre-flight checks =="
GPU_BDF=""; AUD_BDF=""; WIFI_BDF=""
if [[ $STD_VGA -eq 0 ]]; then
  if GPU_BDF="$(find_bdf "$GPU_ID")"; then
    check_vfio_dev GPU "$GPU_BDF"
    # macOS IOPCIFamily cannot size BARs >= 4 GiB (Task 006/007): BAR0 must be resized on the host
    read -r _bs _be _ < "/sys/bus/pci/devices/$GPU_BDF/resource"
    BAR0_MIB=$(( (_be - _bs + 1) >> 20 ))
    if (( BAR0_MIB <= 2048 )); then ok "GPU BAR0 size=${BAR0_MIB} MiB"
    else bad "GPU BAR0 size=${BAR0_MIB} MiB (>= 4 GiB: macOS cannot map it) -> run: sudo $VM_DIR/resize-bar0.sh 10"; fi
  else bad "GPU $GPU_ID not found"; fi
  if AUD_BDF="$(find_bdf "$AUD_ID")"; then check_vfio_dev AUDIO "$AUD_BDF"; else warn "audio $AUD_ID not found; GPU only"; AUD_BDF=""; fi
  if [[ $WIFI_PT -eq 1 ]]; then
    if WIFI_BDF="$(find_bdf "$WIFI_ID")"; then check_vfio_dev WIFI "$WIFI_BDF"; else bad "Wi-Fi $WIFI_ID not found"; fi
  fi
  [[ -c /dev/vfio/vfio ]] && ok "/dev/vfio/vfio present" || bad "/dev/vfio/vfio missing"
else
  warn "--std-vga: VFIO devices excluded, using -vga std"
fi

MSRS="$(cat /sys/module/kvm/parameters/ignore_msrs 2>/dev/null || echo '?')"
[[ "$MSRS" == "Y" || "$MSRS" == "1" ]] && ok "kvm.ignore_msrs=$MSRS" || bad "kvm.ignore_msrs=$MSRS (need Y)"
[[ -r /dev/kvm && -w /dev/kvm ]] && ok "/dev/kvm rw" || bad "/dev/kvm not rw"
command -v "$QEMU" >/dev/null && ok "qemu: $("$QEMU" --version | head -1)" || bad "$QEMU not found"
MEMLOCK="$(ulimit -l)"
[[ "$MEMLOCK" == "unlimited" ]] && ok "ulimit -l=unlimited" || warn "ulimit -l=$MEMLOCK (VFIO needs >= guest RAM)"
for f in OVMF_CODE.fd OVMF_VARS-vfio.fd OpenCore-vfio.img tahoe-work.qcow2 tahoe-base.qcow2; do
  [[ -f "$VM_DIR/$f" ]] && ok "file $f" || bad "missing $VM_DIR/$f"
done
if pgrep -f "qemu-system.*tahoe-work.qcow2" >/dev/null; then bad "another QEMU is already using tahoe-work.qcow2"; fi

# task 032: USB audio (--audio, or implied by --input; --no-audio wins). PipeWire if this user's socket exists, else
# a silent backend: CoreAudio still gets a 48 kHz output device (no device at all left coreaudiod spinning).
[[ $INPUT_EVDEV -eq 1 ]] && AUDIO=1
[[ $NO_AUDIO -eq 1 ]] && AUDIO=0
AUDIODEV=""
if [[ $AUDIO -eq 1 ]]; then
  _xdg="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}"
  _pw="${PIPEWIRE_RUNTIME_DIR:-$_xdg}/${PIPEWIRE_REMOTE:-pipewire-0}"
  if [[ -S "$_pw" ]] && "$QEMU" -audiodev help 2>/dev/null | grep -qw pipewire; then
    AUDIODEV="pipewire,id=snd0"
    export XDG_RUNTIME_DIR="$_xdg"
    ok "audio: PipeWire ($_pw) -> usb-audio"
  else
    AUDIODEV="none,id=snd0"
    warn "audio: no PipeWire socket at $_pw (or QEMU without pipewire): usb-audio on a silent backend"
  fi
fi

if [[ $CPU_HASWELL -eq 1 ]]; then
  CPU_MODEL="Haswell-noTSX"
else
  CPU_MODEL="Skylake-Client-noTSX-IBRS"
fi
if [[ $SMP_LEGACY -eq 1 ]]; then SMP="16,sockets=1,cores=16,threads=1"; else SMP="16,sockets=1,cores=8,threads=2"; fi
if [[ $HEADLESS -eq 1 ]]; then MONITOR="unix:$VM_DIR/monitor.sock,server,nowait"; else MONITOR="stdio"; fi
CPU="${CPU_MODEL},kvm=on,vendor=GenuineIntel,+invtsc,vmware-cpuid-freq=on,+ssse3,+sse4.2,+popcnt,+avx,+avx2,+aes,+xsave,+xsaveopt,-arat,-pcid,-tsc-deadline,host-phys-bits=on"

ARGS=(
  -name "macOS Tahoe (vfio)"
  -enable-kvm
  -machine q35,accel=kvm,kernel-irqchip=on,sata=off,max-ram-below-4g=1G
  -global q35-pcihost.pci-hole64-size=128G
  -fw_cfg name=opt/ovmf/X-PciMmio64Mb,string=131072
  -global ICH9-LPC.acpi-pci-hotplug-with-bridge-support=off
  -global ICH9-LPC.disable_s3=1
  -m 12288
  -smp "$SMP"
  -cpu "$CPU"
  -smbios type=2
  -device 'isa-applesmc,osk=ourhardworkbythesewordsguardedpleasedontsteal(c)AppleComputerInc'
  -drive "if=pflash,format=raw,readonly=on,file=$VM_DIR/OVMF_CODE.fd"
  -drive "if=pflash,format=raw,file=$VM_DIR/OVMF_VARS-vfio.fd"
  -device ich9-ahci,id=sata,addr=0x2
  -drive "id=opencore,if=none,format=raw,file=$VM_DIR/OpenCore-vfio.img"
  -device ide-hd,bus=sata.2,drive=opencore,bootindex=1
  -drive "id=disk,if=none,format=qcow2,cache=none,aio=native,l2-cache-size=32M,file=$VM_DIR/tahoe-work.qcow2"
  -device ide-hd,bus=sata.3,drive=disk,rotation_rate=1
  -netdev user,id=net0,ipv6=off,hostfwd=tcp:127.0.0.1:4445-:22
  -device virtio-net-pci,netdev=net0,id=net0,mac=ac:bc:32:fd:92:f0,addr=0x3
  -device qemu-xhci,id=xhci,addr=0x5
  -device usb-kbd,id=kbd,bus=xhci.0
)

if [[ $INPUT_EVDEV -eq 1 ]]; then
  # Use relative usb-mouse ONLY (never alongside usb-tablet, whose (0,0) abs state teleports clicks to top-left)
  ARGS+=( -device usb-mouse,id=mouse_rel,bus=xhci.0 )
  _ev_idx=0
  for _ev in /dev/input/by-id/*-event-kbd; do
    [[ -r "$_ev" ]] || continue
    _ev_idx=$((_ev_idx + 1))
    ARGS+=( -object "input-linux,id=kbd${_ev_idx},evdev=${_ev},grab_all=on,repeat=on" )
  done
  _ev_idx=0
  for _ev in /dev/input/by-id/*-event-mouse; do
    [[ -r "$_ev" ]] || continue
    _ev_idx=$((_ev_idx + 1))
    ARGS+=( -object "input-linux,id=mouse${_ev_idx},evdev=${_ev}" )
  done
else
  ARGS+=( -device usb-tablet,id=tablet,bus=xhci.0 )
fi

if [[ -n "$AUDIODEV" ]]; then
  ARGS+=( -audiodev "$AUDIODEV" -device usb-audio,id=uaudio1,audiodev=snd0,bus=xhci.0 )
fi

if [[ $STD_VGA -eq 1 ]]; then
  ARGS+=( -vga std )
else
  ARGS+=(
    -device pcie-root-port,id=pcie.1,bus=pcie.0,addr=0x1,slot=1,chassis=1,multifunction=on,pref64-reserve=64G
    -device "vfio-pci,host=$GPU_BDF,bus=pcie.1,addr=0x0,multifunction=on,rombar=$ROMBAR"
  )
  [[ -n "$AUD_BDF" ]] && ARGS+=( -device "vfio-pci,host=$AUD_BDF,bus=pcie.1,addr=0x0.1" )
  if [[ -n "$WIFI_BDF" ]]; then
    ARGS+=(
      -device pcie-root-port,id=pcie.2,bus=pcie.0,addr=0x6,slot=2,chassis=2
      -device "vfio-pci,host=$WIFI_BDF,bus=pcie.2,addr=0x0"
    )
  fi
  ARGS+=( -vga none -display none )
fi

ARGS+=(
  -serial "file:$VM_DIR/serial.log"
  -qmp tcp:127.0.0.1:4444,server=on,wait=off
  -gdb tcp:127.0.0.1:1234
  -monitor "$MONITOR"
  -msg timestamp=on
)

echo
echo "== QEMU command line =="
q() { if [[ "$1" =~ ^[A-Za-z0-9_./:=,+@%-]+$ ]]; then printf '%s' "$1"; else printf "'%s'" "${1//\'/\'\\\'\'}"; fi; }
printf '%s' "$QEMU"
i=0
while (( i < ${#ARGS[@]} )); do
  printf ' \\\n  %s' "$(q "${ARGS[i]}")"
  if (( i + 1 < ${#ARGS[@]} )) && [[ "${ARGS[i+1]}" != -* ]]; then printf ' %s' "$(q "${ARGS[i+1]}")"; i=$((i+2)); else i=$((i+1)); fi
done
echo

if [[ $FAIL -ne 0 ]]; then
  echo; echo "pre-flight FAILED"
  exit 1
fi
if [[ $DRY_RUN -eq 1 ]]; then
  echo; echo "dry-run: pre-flight PASS, QEMU not started"
  exit 0
fi
exec "$QEMU" "${ARGS[@]}"
