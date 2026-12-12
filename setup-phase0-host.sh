#!/usr/bin/env bash
set -euo pipefail

if [[ "${EUID}" -ne 0 ]]; then
  echo "Please run with sudo: sudo $0"
  exit 1
fi

TARGET_USER="${SUDO_USER:-imchaewan}"
TARGET_HOME="$(getent passwd "$TARGET_USER" | cut -d: -f6)"
BASE_DIR="$TARGET_HOME/rdna3-macos"
DUMP_DIR="$BASE_DIR/golden-dump"

mkdir -p "$DUMP_DIR"

echo "================================================================"
echo "[1/4] RX 7900 XTX (1002:744c) amdgpu 골든 레퍼런스 덤프 (sudo)"
echo "================================================================"

GPU_BDF="$(lspci -Dn -d 1002:744c | awk '{print $1}' | head -n1)"
AUD_BDF="$(lspci -Dn -d 1002:ab30 | awk '{print $1}' | head -n1)"
if [[ -z "$GPU_BDF" ]]; then
  echo "ERROR: RX 7900 XTX (1002:744c) not found!"
  exit 1
fi

DRM_CARD="$(basename "$(readlink -f /sys/bus/pci/devices/"$GPU_BDF"/drm/card*)")"
DRM_IDX="${DRM_CARD#card}"
echo "Detected GPU=$GPU_BDF Audio=$AUD_BDF DRM=$DRM_CARD (debugfs dri/$DRM_IDX)"

lspci -vvv -s "$GPU_BDF" > "$DUMP_DIR/pci_detail_7900xtx.txt"
if [[ -n "$AUD_BDF" ]]; then
  lspci -vvv -s "$AUD_BDF" > "$DUMP_DIR/pci_detail_7900xtx_audio.txt"
fi

# debugfs 덤프 (dri/$DRM_IDX 우선, 혹시 다르면 PCI 주소로 탐색)
DEBUG_DRI="/sys/kernel/debug/dri/$DRM_IDX"
if [[ ! -f "$DEBUG_DRI/amdgpu_firmware_info" ]]; then
  for d in /sys/kernel/debug/dri/*; do
    if [[ -f "$d/name" ]] && grep -q "$GPU_BDF" "$d/name"; then
      DEBUG_DRI="$d"
      break
    fi
  done
fi
echo "Using debugfs dir: $DEBUG_DRI"

for f in amdgpu_firmware_info amdgpu_pm_info amdgpu_vram_mm amdgpu_gtt_mm; do
  if [[ -f "$DEBUG_DRI/$f" ]]; then
    cat "$DEBUG_DRI/$f" > "$DUMP_DIR/${f}.txt"
    echo "  Saved ${f}.txt ($(wc -l < "$DUMP_DIR/${f}.txt") lines)"
  else
    echo "  WARNING: $DEBUG_DRI/$f not found"
  fi
done

dmesg | grep -iE 'amdgpu|drm|psp|smu|mes|sdma|dcn|iommu|vfio|rebar|744c' > "$DUMP_DIR/dmesg_amdgpu.txt" || true
dmesg > "$DUMP_DIR/dmesg_full.txt"
echo "  Saved dmesg_amdgpu.txt ($(wc -l < "$DUMP_DIR/dmesg_amdgpu.txt") lines)"

chown -R "$TARGET_USER:$TARGET_USER" "$BASE_DIR"

echo "================================================================"
echo "[2/4] 필수 패키지 설치 및 KVM / libvirt / SSH 설정"
echo "================================================================"

export DEBIAN_FRONTEND=noninteractive
apt-get update
apt-get upgrade -y

apt-get install -y \
  qemu-system-x86 qemu-utils ovmf \
  libvirt-daemon-system libvirt-clients virt-manager bridge-utils \
  openssh-server gdb pciutils usbutils zstd htop tmux git curl jq ripgrep \
  build-essential cmake ninja-build meson clang lld llvm \
  pkg-config python3-mako python3-yaml python3-pip

usermod -aG kvm,libvirt,input "$TARGET_USER"
systemctl enable --now ssh libvirtd

echo "================================================================"
echo "[3/4] Windows E: 드라이브 (SSD 2, /dev/nvme1n1p2) 읽기 전용(/mnt/e) 마운트"
echo "================================================================"

mkdir -p /mnt/e
if mountpoint -q /mnt/e; then
  echo "/mnt/e is already mounted."
else
  # udisks2가 /run/media/imchaewan/SSD 2 에 rw로 마운트해 둔 경우 안전하게 해제 후 ro 마운트
  CURRENT_MNT="$(findmnt -nr -S /dev/nvme1n1p2 -o TARGET | head -n1 || true)"
  if [[ -n "$CURRENT_MNT" ]]; then
    echo "Unmounting existing rw mount at: $CURRENT_MNT"
    umount "$CURRENT_MNT"
  fi
  TARGET_UID="$(id -u "$TARGET_USER")"
  TARGET_GID="$(id -g "$TARGET_USER")"
  mount -t ntfs3 -o "ro,uid=${TARGET_UID},gid=${TARGET_GID}" /dev/nvme1n1p2 /mnt/e
  echo "Mounted /dev/nvme1n1p2 read-only at /mnt/e"
fi

echo "================================================================"
echo "[4/4] VFIO 패스스루 + KVM ignore_msrs + memlock 설정 (재부팅 전)"
echo "================================================================"

if [[ ! -f /etc/default/grub.bak ]]; then
  cp /etc/default/grub /etc/default/grub.bak
fi

NEW_CMDLINE='GRUB_CMDLINE_LINUX_DEFAULT="quiet splash amd_iommu=on iommu=pt vfio-pci.ids=1002:744c,1002:ab30"'
if grep -q '^GRUB_CMDLINE_LINUX_DEFAULT=' /etc/default/grub; then
  sed -i "s|^GRUB_CMDLINE_LINUX_DEFAULT=.*|${NEW_CMDLINE}|" /etc/default/grub
else
  echo "$NEW_CMDLINE" >> /etc/default/grub
fi

for mod in vfio vfio_iommu_type1 vfio_pci; do
  grep -qxF "$mod" /etc/initramfs-tools/modules || echo "$mod" >> /etc/initramfs-tools/modules
done

cat <<'EOF' > /etc/modprobe.d/vfio.conf
options vfio-pci ids=1002:744c,1002:ab30
softdep amdgpu pre: vfio-pci
softdep snd_hda_intel pre: vfio-pci
EOF

cat <<'EOF' > /etc/modprobe.d/kvm.conf
options kvm ignore_msrs=1 report_ignored_msrs=0
EOF

cat <<'EOF' > /etc/security/limits.d/99-vfio.conf
* soft memlock unlimited
* hard memlock unlimited
EOF

update-grub
update-initramfs -u -k all

echo "================================================================"
echo "완료! 재부팅 전에 골든 덤프 파일을 확인한 뒤 재부팅하세요."
echo "  덤프 경로: $DUMP_DIR"
echo "  재부팅 명령: sudo reboot"
echo "================================================================"
