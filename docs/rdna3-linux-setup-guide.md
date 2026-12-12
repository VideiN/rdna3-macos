# Ubuntu 26.04.1 LTS 설치 및 RDNA 3 (RX 7900 XTX) macOS 드라이버 Phase 0 구축 가이드

이 문서는 `Lexar USB Flash Drive`에 제작된 **Ubuntu 26.04.1 LTS (Linux 7.0 커널)** 설치 미디어로 재부팅한 뒤, Linux 설치부터 **Phase 0 (AMD `amdgpu` 골든 레퍼런스 덤프 + KVM VFIO 패스스루 + macOS Tahoe 개발 VM)** 완료까지 수행해야 할 모든 작업을 순서대로 정리한 실행 가이드입니다.

- 기준 설계서: `C:\Users\888su\.gemini\antigravity-cli\brain\47962a9b-90e6-4723-b85b-0be3d8591a58\rdna3-macos-driver-plan.md`
- 타깃 GPU: **AMD Radeon RX 7900 XTX** (`1002:744c`, `SUBSYS_E4711DA2`, `REV_C8` / Navi 31 `gfx1100`) + 오디오(`1002:ab30`)
- 호스트 표시용 GPU: 내장 **Radeon 610M** (또는 헤드리스 SSH)
- **원칙**: Windows에 있는 기존 `E:\mac vm\macOS Tahoe\` 원본 및 `reims-vgpu` 환경은 절대 직접 수정하지 않고 복제본으로만 작업합니다.

---

## 0단계: Windows에서 재부팅 전 최종 체크

1. **`G:` 볼륨 삭제 (할당되지 않은 공간 만들기)**
   - `G:`(`새 볼륨`, 572.48GB)의 백업 완료를 최종 확인합니다.
   - `Win + X` → **디스크 관리**(`diskmgmt.msc`) 실행.
   - **디스크 2 (`SanDisk Extreme SSD`, 931.51GB, MBR)**에서 **`G:` 볼륨만 우클릭 → 볼륨 삭제** → `572.48GB 할당되지 않음` 상태로 둡니다.
   - **절대 건드리지 말 것**: 디스크 2의 `F:`(`ESD-USB`, 32GB FAT32) 및 `H:`(`새 볼륨`, 327GB exFAT).
2. **외부에서 이 문서 보기 위한 백업 (선택)**
   - 재부팅 중 BIOS 화면이나 Ubuntu 설치 화면에서도 보려면 이 파일(`rdna3-linux-setup-guide.md`)을 스마트폰이나 `H:`(exFAT) 드라이브에도 복사해 두면 편리합니다.
3. **반드시 "다시 시작(Restart)"으로 재부팅**
   - Windows의 "시스템 종료"는 빠른 시작(Fast Startup)으로 인해 NTFS 드라이브(`E:` 등)에 dirty flag를 남겨 Linux에서 마운트가 막힐 수 있습니다.
   - **시작 메뉴 → 다시 시작(Restart)** (또는 `shutdown /r /t 0`)으로 재부팅하세요.

---

## 1단계: BIOS / UEFI 설정

재부팅 직후 메인보드 BIOS 진입 키(`Del` 또는 `F2`)를 눌러 아래 항목을 설정하고 저장합니다.

| 항목 | 권장 설정 | 목적 |
|---|---|---|
| **SVM Mode** | `Enabled` | AMD CPU 하드웨어 가상화 (KVM 필수) |
| **IOMMU** | `Enabled` | PCIe 디바이스 격리 (VFIO 패스스루 필수) |
| **Above 4G Decoding** | `Enabled` | 64비트 MMIO / ReBAR 24GB VRAM 매핑 |
| **Re-Size BAR Support** | `Enabled` (또는 필요 시 테스트) | RX 7900 XTX BAR0 ReBAR 24GB 매핑 |
| **Integrated Graphics (Radeon 610M)** | `Enabled` / `Force` | Linux 호스트 디스플레이 유지 (RX 7900 XTX를 VFIO로 넘기기 위함) |
| **Primary Video Device** | `IGD` / `Integrated` | 모니터를 메인보드 HDMI/DP에 연결해 Linux 호스트로 사용할 경우 지정 |
| **Secure Boot** | `Disabled` 권장 | 추후 커널 디버깅·모듈 테스트 마찰 최소화 |

저장 후 재부팅하면서 부팅 메뉴 키(`F8` / `F11` / `F12`)를 눌러 **`UEFI: Lexar USB Flash Drive`**를 선택합니다.

---

## 2단계: Ubuntu 26.04.1 LTS 설치

1. GRUB 메뉴에서 **Try or Install Ubuntu** 선택 → **Install Ubuntu** 진행.
2. 언어, 키보드, 네트워크(유선 LAN 또는 Wi-Fi) 연결.
3. 앱 선택: **Default selection** (또는 Extended) + 추가 소프트웨어(서드파티 드라이버/코덱 체크 권장).
4. **디스크 설치 유형 — 매우 중요!**
   - 반드시 **수동 파티션(Manual partitioning)**을 선택합니다.
   - 디스크 목록에서 **약 1TB USB 외장 SSD (`SanDisk Extreme SSD`)**를 찾습니다.
     - 기존 `32GB FAT32` (`F:`)와 `327GB exFAT` (`H:`) 파티션이 보이는지 확인하세요(**절대 포맷/삭제 금지**).
   - 가운데 **약 572GB `free space` (할당되지 않음)**을 선택 → **`+`** 클릭:
     - 용량: 전체(약 572GB)
     - 파일시스템: **`ext4`**
     - 마운트 포인트: **`/`**
   - 하단 **Device for boot loader installation (부트로더 설치 장치)**:
     - Disk 2가 MBR이므로 기본 선택되는 **Disk 0 (`Samsung SSD 970 EVO Plus 2TB`, 100MB EFI 파티션)** 그대로 두면 Windows + Ubuntu GRUB 듀얼부팅이 자동 구성됩니다.
5. 사용자 계정(예: `user` 또는 원하는 ID), 비밀번호 설정 후 설치 완료.
6. 설치 완료 후 **Restart Now** → USB 제거 안내가 나오면 `Lexar USB Flash Drive` 분리 → `Enter`.
7. GRUB 메뉴에서 **Ubuntu**로 부팅되는지 확인합니다.

---

## 3단계: Ubuntu 최초 부팅 후 필수 패키지 & 스토리지 세팅

Ubuntu 터미널(`Ctrl + Alt + T`)을 열고 아래 순서대로 실행합니다.

### 3.1 시스템 업데이트 및 필수 패키지 설치

```bash
sudo apt update && sudo apt upgrade -y

# KVM / QEMU / VFIO / 디버깅 / SSH
sudo apt install -y \
  qemu-system-x86 qemu-utils ovmf \
  libvirt-daemon-system libvirt-clients virt-manager bridge-utils \
  openssh-server gdb pciutils usbutils zstd htop tmux git curl jq ripgrep

# Phase 3 오프라인 셰이더 컴파일러(트랙 B: metal2vulkan-air + Mesa ACO)용 빌드 도구
sudo apt install -y \
  build-essential cmake ninja-build meson clang lld llvm \
  pkg-config python3-mako python3-yaml python3-pip
```

### 3.2 사용자 권한 및 SSH 활성화

```bash
sudo usermod -aG kvm,libvirt,input "$USER"
sudo systemctl enable --now ssh libvirtd

# 원격 SSH 접속용 IP 확인 (헤드리스/듀얼 PC 작업 시 유용)
ip -br a
```

> 그룹 변경(`kvm`, `libvirt`)은 재로그인 또는 재부팅 후 적용됩니다.

### 3.3 Windows `E:` 드라이브 (`SSD 2`, WDC 1TB NVMe) 마운트

기존 `E:\mac vm\macOS Tahoe\`, `E:\reims-vgpu-latest\`, `E:\metal2vulkan-latest\`에 접근하기 위해 `E:` 드라이브를 마운트합니다.

```bash
# 파티션 목록 확인 (약 931.5G, LABEL="SSD 2"인 nvme 파티션 찾기)
lsblk -f

# 예시: /dev/nvme1n1p2 가 LABEL="SSD 2" 인 경우 (실제 장치명으로 교체)
sudo mkdir -p /mnt/e
sudo mount -t ntfs3 -o ro,uid=$(id -u),gid=$(id -g) /dev/nvme1n1p2 /mnt/e

# 확인
ls -la "/mnt/e/mac vm/macOS Tahoe"
```

> **팁**: 읽기 전용(`ro`)으로 마운트하면 Windows 쪽 원본을 실수로 손상시킬 위험이 완전히 차단됩니다.
> 만약 `H:`(exFAT)도 마운트하려면 `lsblk -f`에서 `327G exfat` 파티션을 확인해 `sudo mkdir -p /mnt/h && sudo mount -o uid=$(id -u),gid=$(id -g) /dev/sdX3 /mnt/h`로 마운트하면 됩니다.

---

## 4단계: [필수·순서 엄수] VFIO 바인딩 전 RX 7900 XTX `amdgpu` 골든 레퍼런스 덤프

> **중요**: 5단계에서 `vfio-pci`를 바인딩하면 Linux 호스트의 `amdgpu`가 RX 7900 XTX에 붙지 않습니다.
> **반드시 VFIO 설정 전에** 기본 Linux `amdgpu`가 RX 7900 XTX를 초기화한 상태에서 아래 골든 데이터를 모두 저장해야 합니다. (Phase 1 IP Discovery 검증 & Phase 2 PSP/SMU/MES 디버깅의 생명줄입니다.)

### 4.1 PCI 주소 및 IOMMU 그룹 확인

```bash
mkdir -p ~/rdna3-macos/golden-dump
cd ~/rdna3-macos/golden-dump

# AMD GPU / 오디오 PCI 장치 및 드라이버 확인
lspci -nnk -d 1002: | tee lspci_amd.txt

# 전체 IOMMU 그룹 매핑 저장 (1002:744c 와 1002:ab30 이 독립 그룹인지 확인!)
for g in /sys/kernel/iommu_groups/*; do
  echo "=== IOMMU Group ${g##*/} ==="
  for d in "$g"/devices/*; do
    printf '  %s\n' "$(lspci -nns "${d##*/}")"
  done
done | tee iommu_groups.txt
```

- `lspci_amd.txt`에서 RX 7900 XTX (`1002:744c`)의 PCI 버스 주소(예: `03:00.0`)와 오디오(`1002:ab30`, 예: `03:00.1`)를 메모해 둡니다.
- `iommu_groups.txt`에서 `1002:744c`와 `1002:ab30`이 다른 필수 장치(NVMe/USB/네트워크 등)와 섞이지 않고 독립 그룹에 있는지 확인합니다.

### 4.2 상세 PCI BAR / `ip_discovery` / `amdgpu` 펌웨어·부트 로그 덤프

아래 명령에서 `GPU_BDF`만 위에서 확인한 RX 7900 XTX 주소(예: `03:00.0`)로 맞춰 실행합니다.

```bash
# RX 7900 XTX (1002:744c) PCI 주소 자동 탐지
GPU_BDF=$(lspci -Dn -d 1002:744c | awk '{print $1}' | head -n1)
echo "Detected RX 7900 XTX BDF: $GPU_BDF"

# 1) PCIe 상세 정보 (BAR0 24GB ReBAR 여부, BAR2 Doorbell, BAR5 MMIO, MSI-X)
sudo lspci -vvv -s "$GPU_BDF" | tee pci_detail_7900xtx.txt

# 2) 어떤 DRM card 번호가 RX 7900 XTX인지 확인 (iGPU와 구분!)
DRM_CARD=$(basename "$(readlink -f /sys/bus/pci/devices/"$GPU_BDF"/drm/card*)")
DRM_IDX="${DRM_CARD#card}"
echo "RX 7900 XTX DRM card: $DRM_CARD (debugfs dri/$DRM_IDX)"

# 3) IP Discovery 바이너리 파싱 트리 전체 복사 (Phase 1 100% 대조 기준)
cp -r "/sys/bus/pci/devices/$GPU_BDF/ip_discovery" ./ip_discovery_tree
find ./ip_discovery_tree -type f | sort | while read -r f; do
  echo "=== ${f#./ip_discovery_tree/} ==="
  cat "$f"
done > ip_discovery_summary.txt

# 4) debugfs 펌웨어 버전·VRAM/GTT·PM 상태 덤프
sudo cat "/sys/kernel/debug/dri/$DRM_IDX/amdgpu_firmware_info" | tee amdgpu_firmware_info.txt
sudo cat "/sys/kernel/debug/dri/$DRM_IDX/amdgpu_pm_info" | tee amdgpu_pm_info.txt
sudo cat "/sys/kernel/debug/dri/$DRM_IDX/amdgpu_vram_mm" > amdgpu_vram_mm.txt
sudo cat "/sys/kernel/debug/dri/$DRM_IDX/amdgpu_gtt_mm" > amdgpu_gtt_mm.txt

# 5) 커널 부트 로그 (BAR, VRAM/GTT, PSP/SMU/RLC/MES/SDMA/DCN 초기화 순서)
sudo dmesg | grep -iE 'amdgpu|drm|psp|smu|mes|sdma|dcn|iommu|vfio|rebar|744c' > dmesg_amdgpu.txt
sudo dmesg > dmesg_full.txt
```

### 4.3 Navi 31 필수 펌웨어 블롭 추출 (`linux-firmware`)

Phase 2 Kext 번들에 넣을 공식 Navi 31 펌웨어를 호스트 `/lib/firmware/amdgpu/`에서 미리 확보해 둡니다.

```bash
mkdir -p ~/rdna3-macos/third_party/firmware/navi31
cd ~/rdna3-macos/third_party/firmware/navi31

FW_LIST=(
  psp_13_0_0_sos.bin
  psp_13_0_0_ta.bin
  smu_13_0_0.bin
  gc_11_0_0_pfp.bin
  gc_11_0_0_me.bin
  gc_11_0_0_mec.bin
  gc_11_0_0_rlc.bin
  gc_11_0_0_mes_2.bin
  gc_11_0_0_mes1.bin
  sdma_6_0_0.bin
  dcn_3_2_0_dmcub.bin
  vcn_4_0_0.bin
)

for fw in "${FW_LIST[@]}"; do
  if [ -f "/lib/firmware/amdgpu/$fw" ]; then
    cp "/lib/firmware/amdgpu/$fw" "./$fw"
  elif [ -f "/lib/firmware/amdgpu/${fw}.zst" ]; then
    zstd -d -f "/lib/firmware/amdgpu/${fw}.zst" -o "./$fw"
  else
    echo "MISSING: $fw"
  fi
done

ls -lh ~/rdna3-macos/third_party/firmware/navi31
```

> 모든 파일이 정상 생성되었고 `~/rdna3-macos/golden-dump/ip_discovery_summary.txt`와 `amdgpu_firmware_info.txt`에 내용이 차 있는지 확인한 뒤 5단계로 넘어갑니다.

---

## 5단계: VFIO 패스스루 바인딩 설정

이제 RX 7900 XTX (`1002:744c`)와 HDMI/DP 오디오 (`1002:ab30`)만 `vfio-pci`로 바인딩합니다. 내장 Radeon 610M은 Linux 호스트용 `amdgpu`로 그대로 유지됩니다.

### 5.1 GRUB 커널 파라미터 설정

```bash
sudo cp /etc/default/grub /etc/default/grub.bak
sudo nano /etc/default/grub
```

`GRUB_CMDLINE_LINUX_DEFAULT` 줄을 아래와 같이 수정합니다:

```ini
GRUB_CMDLINE_LINUX_DEFAULT="quiet splash amd_iommu=on iommu=pt vfio-pci.ids=1002:744c,1002:ab30"
```

### 5.2 initramfs에 VFIO 모듈 우선 로드 등록

```bash
sudo tee -a /etc/initramfs-tools/modules >/dev/null <<'EOF'
vfio
vfio_iommu_type1
vfio_pci
EOF

sudo tee /etc/modprobe.d/vfio.conf >/dev/null <<'EOF'
options vfio-pci ids=1002:744c,1002:ab30
softdep amdgpu pre: vfio-pci
softdep snd_hda_intel pre: vfio-pci
EOF

sudo update-grub
sudo update-initramfs -u
sudo reboot
```

### 5.3 재부팅 후 VFIO 바인딩 검증

```bash
lspci -nnk -d 1002:
```

아래처럼 출력되면 성공입니다:
- **RX 7900 XTX (`1002:744c`)**: `Kernel driver in use: vfio-pci`
- **RX 7900 XTX Audio (`1002:ab30`)**: `Kernel driver in use: vfio-pci`
- **내장 Radeon 610M**: `Kernel driver in use: amdgpu`

---

## 6단계: macOS Tahoe VFIO 개발 VM 구축

기존 Windows `E:\mac vm\macOS Tahoe\state\config.json`의 구성을 기반으로, 원본은 건드리지 않고 Linux 로컬(`ext4`)에 독립된 VFIO 테스트 VM을 만듭니다.

### 6.1 VM 디스크·OVMF·OpenCore 복제 (원본 무손상)

> 주의: `E:\mac vm\macOS Tahoe\disks\current.qcow2`는 `base.qcow2`를 backing file로 사용합니다. `qemu-img convert`로 합쳐서 독립 복제본(`tahoe-base.qcow2`)을 만든 뒤, 그 위에 작업용 스냅샷(`tahoe-work.qcow2`)을 얹으면 커널 패닉으로 파일시스템이 손상되어도 1초 만에 롤백할 수 있습니다.

```bash
mkdir -p ~/rdna3-macos/vm
cd ~/rdna3-macos/vm

# /mnt/e가 마운트되어 있지 않다면 먼저 3.3단계대로 마운트
# 1) 독립 macOS 베이스 이미지 복제 (약 87GB -> NVMe/SSD에서 몇 분 소요)
qemu-img convert -p -O qcow2 \
  "/mnt/e/mac vm/macOS Tahoe/disks/current.qcow2" \
  ~/rdna3-macos/vm/tahoe-base.qcow2

# 2) 실제 부팅·실험용 얇은 스냅샷(overlay) 생성 (언제든 재생성 가능!)
qemu-img create -f qcow2 -F qcow2 -b tahoe-base.qcow2 tahoe-work.qcow2

# 3) OVMF 및 OpenCore 복제
cp "/mnt/e/mac vm/macOS Tahoe/firmware/OVMF_CODE.fd" ./OVMF_CODE.fd
cp "/mnt/e/mac vm/macOS Tahoe/firmware/OVMF_VARS.fd" ./OVMF_VARS.fd
cp "/mnt/e/mac vm/macOS Tahoe/firmware/guest-bridge-cf6654418a9f47188268c01f7a2c77b2/OpenCore.img" ./OpenCore-vfio.img
```

### 6.2 OpenCore `config.plist` 디버그 옵션 조정 (복제본 `OpenCore-vfio.img`)

복제본 `OpenCore-vfio.img`를 루프 마운트해 커널 디버그 인자 추가 및 기존 가상 GPU Kext 비활성화를 진행합니다.

```bash
sudo mkdir -p /mnt/oc
LOOP_DEV=$(sudo losetup --find --show --partscan ~/rdna3-macos/vm/OpenCore-vfio.img)
echo "Loop device: $LOOP_DEV"
lsblk "$LOOP_DEV"

# EFI 파티션 마운트 (보통 ${LOOP_DEV}p1)
sudo mount "${LOOP_DEV}p1" /mnt/oc
ls -la /mnt/oc/EFI/OC/

# 편집 전 백업
sudo cp /mnt/oc/EFI/OC/config.plist /mnt/oc/EFI/OC/config.plist.bak
```

`/mnt/oc/EFI/OC/config.plist`를 편집(`sudo nano /mnt/oc/EFI/OC/config.plist`)해 다음을 확인·수정합니다:
1. `NVRAM -> Add -> 7C436110-AB2A-4BBB-A880-FE41995C9F82 -> boot-args`:
   - `debug=0x14e keepsyms=1 -v` 추가 (직렬 로그 출력 + 커널 패닉 심볼 유지 + `agdpmod=pikera`는 추후 Phase 5 필요 시 검토)
2. `Kernel -> Add`:
   - 기존 `ReimsGraphics.kext` 및 `Graft.kext` 항목이 있으면 `<key>Enabled</key>`를 `<false/>`로 변경 (Phase 0 순수 VFIO 인식 확인용)

편집 완료 후 안전하게 언마운트:

```bash
sudo umount /mnt/oc
sudo losetup -d "$LOOP_DEV"
```

### 6.3 KVM + VFIO QEMU 실행 스크립트 작성 (`run-tahoe-vfio.sh`)

> 아래 스크립트는 `E:\mac vm\macOS Tahoe\state\config.json`의 CPU 플래그(`Haswell-noTSX`), 16 vCPU, 12GB RAM, MAC(`ac:bc:32:fd:92:f0`), SSH 포트(`4445`), QMP(`4444`)를 그대로 반영하고, **VFIO 패스스루 + 직렬 로그(`serial.log`) + GDB 스텁(`:1234`)**을 추가한 버전입니다.

```bash
cat <<'EOF' > ~/rdna3-macos/vm/run-tahoe-vfio.sh
#!/usr/bin/env bash
set -euo pipefail

VM_DIR="$HOME/rdna3-macos/vm"

# RX 7900 XTX (1002:744c) 및 오디오 (1002:ab30) BDF 자동 탐지
GPU_BDF=$(lspci -Dn -d 1002:744c | awk '{print $1}' | head -n1)
AUD_BDF=$(lspci -Dn -d 1002:ab30 | awk '{print $1}' | head -n1)

if [[ -z "$GPU_BDF" ]]; then
  echo "ERROR: RX 7900 XTX (1002:744c) not found!"
  exit 1
fi

echo "Launching macOS Tahoe VFIO VM with GPU=$GPU_BDF Audio=$AUD_BDF"

# Apple SMC OSK (KVM macOS 표준 키)
OSK="ourhardworkbythesewordsguardedpleasedontsteal(c)AppleComputerInc"

# 참고:
# - Phase 0 초기 부팅/SSH 확인 시에는 아래 '-vga std' 또는 '-display none'을 상황에 맞게 전환하세요.
# - 물리 모니터를 RX 7900 XTX에 연결해 UEFI GOP 출력을 직접 보려면 '-vga none -nographic'을 사용합니다.
exec qemu-system-x86_64 \
  -enable-kvm \
  -machine q35,accel=kvm,kernel-irqchip=on \
  -m 12288 \
  -smp 16,cores=8,threads=2,sockets=1 \
  -cpu Haswell-noTSX,kvm=on,vendor=GenuineIntel,+invtsc,vmware-cpuid-freq=on,+ssse3,+sse4.2,+popcnt,+avx,+avx2,+aes,+xsave,+xsaveopt,-arat,-pcid,-tsc-deadline \
  -smbios type=2 \
  -device isa-applesmc,osk="$OSK" \
  -drive if=pflash,format=raw,readonly=on,file="$VM_DIR/OVMF_CODE.fd" \
  -drive if=pflash,format=raw,file="$VM_DIR/OVMF_VARS.fd" \
  -device ich9-ahci,id=sata \
  -drive id=OpenCore,if=none,format=raw,file="$VM_DIR/OpenCore-vfio.img" \
  -device ide-hd,bus=sata.0,drive=OpenCore \
  -drive id=MacHDD,if=none,format=qcow2,cache=none,aio=native,file="$VM_DIR/tahoe-work.qcow2" \
  -device ide-hd,bus=sata.1,drive=MacHDD \
  -device pcie-root-port,id=pcie.1,bus=pcie.0,slot=1,chassis=1,multifunction=on \
  -device vfio-pci,host="$GPU_BDF",bus=pcie.1,addr=0x0,multifunction=on,rombar=1 \
  ${AUD_BDF:+-device vfio-pci,host="$AUD_BDF",bus=pcie.1,addr=0x0.1} \
  -netdev user,id=net0,hostfwd=tcp::4445-:22 \
  -device vmxnet3,netdev=net0,id=net0,mac=ac:bc:32:fd:92:f0 \
  -device qemu-xhci,id=xhci \
  -device usb-kbd,bus=xhci.0 \
  -device usb-tablet,bus=xhci.0 \
  -vga none \
  -serial file:"$VM_DIR/serial.log" \
  -qmp tcp:127.0.0.1:4444,server,nowait \
  -gdb tcp:127.0.0.1:1234 \
  -monitor stdio
EOF

chmod +x ~/rdna3-macos/vm/run-tahoe-vfio.sh
```

> **참고 (VM 실행 시 호스트 메모리 잠금 한도)**:
> VFIO 패스스루는 12GB RAM을 DMA용으로 핀(pin)하므로 일반 사용자 실행 시 `RLIMIT_MEMLOCK` 오류가 날 수 있습니다.
> 우선 `sudo ~/rdna3-macos/vm/run-tahoe-vfio.sh`로 실행하거나, `/etc/security/limits.d/99-vfio.conf`에 `* soft memlock unlimited` / `* hard memlock unlimited`를 추가하세요.

> **KVM `ignore_msrs` 설정 (macOS 부팅 필수!)**:
> macOS XNU 커널은 KVM에서 미구현 MSR을 읽으므로 아래 설정을 반드시 적용하세요:
> ```bash
> sudo tee /etc/modprobe.d/kvm.conf >/dev/null <<'EOF'
> options kvm ignore_msrs=1 report_ignored_msrs=0
> EOF
> echo 1 | sudo tee /sys/module/kvm/parameters/ignore_msrs
> ```

---

## 7단계: Phase 0 완료 기준 (DoD) 검증 체크리스트

아래 5가지가 모두 통과하면 **Phase 0 완료**입니다.

- [ ] **1. 골든 덤프 확보 완료**: `~/rdna3-macos/golden-dump/`에 `ip_discovery_summary.txt`, `amdgpu_firmware_info.txt`, `dmesg_amdgpu.txt`, `pci_detail_7900xtx.txt` 및 `third_party/firmware/navi31/*.bin` 11종 이상 존재.
- [ ] **2. macOS Tahoe 부팅 & 직렬 로그 확인**:
  ```bash
  tail -f ~/rdna3-macos/vm/serial.log
  ```
- [ ] **3. SSH 접속 및 물리 RX 7900 XTX 인식 확인**:
  ```bash
  ssh -p 4445 <macOS_사용자명>@127.0.0.1
  # macOS 내부에서 실행:
  ioreg -l | grep -i -E '744c|e471|1002'
  system_profiler SPDisplaysDataType
  ```
- [ ] **4. QEMU GDB 스텁 연결 확인**:
  - 호스트에서 `gdb -ex "target remote 127.0.0.1:1234"` 연결 가능 여부 확인.
- [ ] **5. GPU 리셋 & 15초 빠른 재기동 루프 확인**:
  - QEMU 모니터에서 `system_reset` 또는 VM 종료 후 `run-tahoe-vfio.sh` 재실행을 **3회 연속** 수행했을 때 RX 7900 XTX가 리셋 버그 없이 매번 정상 인식되는지 확인.
  - *(만약 재기동 시 검은 화면/D3 hang이 발생하면, 호스트에서 `vfio-pci` 언바인드 → `amdgpu` 바인드 → 언바인드 → `vfio-pci` 재바인드 리셋 훅 스크립트를 `run-tahoe-vfio.sh` 상단에 추가합니다.)*

---

## 8단계: Phase 0 완료 후 바로 시작할 다음 작업 (병렬 트랙)

Phase 0가 끝나면 [rdna3-macos-driver-plan.md](file:///C:/Users/888su/.gemini/antigravity-cli/brain/47962a9b-90e6-4723-b85b-0be3d8591a58/rdna3-macos-driver-plan.md)의 두 트랙으로 바로 진입합니다.

1. **트랙 A (Phase 1 — 커널 드라이버)**:
   - `RDNA3Graphics.kext` 초기 골격 생성 (`IOPCIDevice` `1002:744c` 매칭 → BAR0/BAR2/BAR5 매핑 → VRAM 끝단 IP Discovery 동적 파싱).
   - 파싱 결과를 4단계의 `ip_discovery_summary.txt`와 100% 일치 검증 + UEFI GOP `IOFramebuffer` 연결.
2. **트랙 B (Phase 3 선행 — 오프라인 셰이더 컴파일러 `air2aco`)**:
   - `/mnt/e/metal2vulkan-latest/crates/metal2vulkan-air` + Mesa `spirv_to_nir` + `ACO`를 Linux에서 추출·빌드해 실제 macOS Metal 셰이더 1개를 `gfx1100` ISA 어셈블리로 컴파일 검증.

---

## 트러블슈팅 빠른 메모

- **QEMU 부팅 시 macOS가 커널 패닉/무한 리부트**:
  - `ignore_msrs=1` 적용 여부 확인 (`cat /sys/module/kvm/parameters/ignore_msrs`가 `Y` 또는 `1`이어야 함).
  - `-cpu` 옵션에서 호스트 AMD CPU에 맞게 `Haswell-noTSX` 외에 `Penryn` 또는 `Skylake-Client` 테스트.
- **스냅샷 롤백(VM 디스크 초기화)**:
  ```bash
  cd ~/rdna3-macos/vm
  rm -f tahoe-work.qcow2
  qemu-img create -f qcow2 -F qcow2 -b tahoe-base.qcow2 tahoe-work.qcow2
  ```
- **Windows로 다시 돌아가고 싶을 때**:
  - 재부팅 시 GRUB 메뉴에서 **Windows Boot Manager** 선택 (만약 Disk 2 외장 SSD를 뽑은 상태라면 BIOS 부팅 순서에서 Samsung 970 EVO Plus의 Windows Boot Manager를 선택).
