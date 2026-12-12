# Task 002: macOS Tahoe VFIO 개발 VM 구축 (디스크·OpenCore 복제 및 실행 스크립트 작성)

- **Phase**: Phase 0 (Step 6)
- **우선순위**: 높음
- **참조 문서**:
  - `~/rdna3-macos/bridge/PROTOCOL.md` (거버넌스/원자적 보고 규칙 필독)
  - `~/rdna3-macos/bridge/STATUS.md`
  - `~/rdna3-macos/docs/rdna3-linux-setup-guide.md` (6단계 참고, 단 아래 Director 확정 보정안을 우선 적용)

---

## 이전 보고서 피드백 (Report 001 검토 결과)
`PROTOCOL.md` 1절에 따라 `001_report.md`의 건의 5건을 검토·처리했습니다:
1. **GRUB 메뉴 5초 표시 (`GRUB_TIMEOUT_STYLE=menu`, `TIMEOUT=5`)**: **채택 완료** — 사용자 승인 후 재부팅 전 반영됨.
2. **호스트 iGPU 디스플레이 출력 확인**: **기확인** — 재부팅 후 `08:00.0` `amdgpu` 유지 및 화면 출력 확인.
3. **`memlock` 범위 축소 & `ulimit -l` 확인**: **부분 채택** — 재부팅 후 `ulimit -l` = `unlimited` 실측 확인 완료; 개인 개발 호스트이므로 `*` 범위 축소는 보류.
4. **`kdump-tools.cfg`의 `crashkernel=...` 부가 정보**: **확인 완료(무해)**.
5. **재부팅 후 검증 커맨드 목록**: **채택 완료** — Director가 직접 실행해 `03:00.0`/`03:00.1`=`vfio-pci`, `08:00.0`=`amdgpu`, `/dev/vfio/{16,17}`, `ignore_msrs=Y`, `/mnt/e`=`ro` 전 항목 PASS 확인.

---

## Director 사전 조사 기반 확정 보정안 (가이드 초안 대비 변경)
Director가 `/mnt/e/mac vm/macOS Tahoe/` 및 최신 성공 부팅 로그(`logs/latest-20261210-030715/command.txt`)를 직접 교차 확인한 결과, 아래 3가지를 확정 적용합니다:
1. **디스크 복제 방식**: `current.qcow2`(81.2 GiB) 헤더에 Windows 경로(`E:\mac vm\macOS Tahoe\disks\base.qcow2`)가 저장되어 있어 `qemu-img convert`가 실패합니다. `base.qcow2`는 할당 블록 0개인 빈 이미지이므로, **`cp --sparse=auto` → `qemu-img rebase -u -b ""` → `qemu-img check`** 방식으로 독립 베이스 이미지를 생성합니다.
2. **OpenCore / OVMF / NIC 기준**: 12월 10일 최신 부팅 성공 구성인 `opencore-reims-latest/OpenCore.img` + `OVMF_VARS-reims-latest.fd` + **`virtio-net-pci`**(`vmxnet3` 아님)를 기준으로 복제·구성합니다.
3. **32GB ReBAR PCI Hole64 & `/dev/vfio` 권한**: QEMU 10.2.1 `q35-pcihost.pci-hole64-size` 기본값이 32G이므로 RX 7900 XTX(BAR0 32G + BAR2 256M)용으로 `64G`를 명시하고, `/etc/udev/rules.d/99-vfio.rules`로 `kvm` 그룹에 `0660` 권한을 부여해 비-root(`imchaewan`) 실행을 지원합니다.

---

## 작업 목표 (순서대로 수행)

### 1. macOS Tahoe 디스크 독립 복제 및 작업용 오버레이 생성 (`~/rdna3-macos/vm/`)
- `mkdir -p ~/rdna3-macos/vm`
- **사전 안전 검증**:
  - `findmnt /mnt/e`가 `ro`인지 확인.
  - `qemu-img map "/mnt/e/mac vm/macOS Tahoe/disks/base.qcow2"` 출력에 매핑된 데이터 엔트리가 **0개**인지 확인 (만약 0개가 아니면 즉시 `BLOCKED`로 보고하고 중단).
- **복제 & 독립화** (81.2 GiB 복사, 몇 분 소요):
  - `cp --sparse=auto "/mnt/e/mac vm/macOS Tahoe/disks/current.qcow2" ~/rdna3-macos/vm/tahoe-base.qcow2`
  - `qemu-img rebase -u -b "" ~/rdna3-macos/vm/tahoe-base.qcow2`
  - `chmod 444 ~/rdna3-macos/vm/tahoe-base.qcow2` (실수로 베이스 이미지 직접 수정 방지)
  - `qemu-img info ~/rdna3-macos/vm/tahoe-base.qcow2` (`backing file` 항목 없음 확인)
  - `qemu-img check ~/rdna3-macos/vm/tahoe-base.qcow2` (오류 0 확인)
- **작업용 오버레이 생성**:
  - `qemu-img create -f qcow2 -F qcow2 -b tahoe-base.qcow2 ~/rdna3-macos/vm/tahoe-work.qcow2`

### 2. OVMF 및 OpenCore 복제
- `/mnt/e/mac vm/macOS Tahoe/firmware/`에서 아래 3개 파일을 `~/rdna3-macos/vm/`로 복사:
  - `OVMF_CODE.fd` → `~/rdna3-macos/vm/OVMF_CODE.fd`
  - `OVMF_VARS-reims-latest.fd` → `~/rdna3-macos/vm/OVMF_VARS-vfio.fd` (원본 백업 `OVMF_VARS-vfio.fd.bak`도 함께 보존)
  - `opencore-reims-latest/OpenCore.img` → `~/rdna3-macos/vm/OpenCore-vfio.img` (원본 백업 `OpenCore-vfio.img.bak`도 함께 보존)

### 3. 권한 필요 작업 (OpenCore `config.plist` 수정 + `/dev/vfio` udev 규칙)
- Worker 세션의 `sudo`가 비대화형일 수 있으므로, 아래 두 권한 작업을 **하나의 멱등 스크립트 `~/rdna3-macos/bridge/artifacts/002_privileged.sh`**로 작성하고 실행하세요. (비대화형 `sudo` 불가 시 사용자에게 `sudo ~/rdna3-macos/bridge/artifacts/002_privileged.sh` 실행을 안내한 뒤 결과를 검증하세요.)
  1. **`/etc/udev/rules.d/99-vfio.rules` 생성 및 적용**:
     ```text
     SUBSYSTEM=="vfio", GROUP="kvm", MODE="0660"
     ```
     적용: `udevadm control --reload-rules && udevadm trigger --subsystem-match=vfio`
     검증: `ls -la /dev/vfio/`에서 `16`, `17`이 `root kvm`, `crw-rw----`인지 확인.
  2. **`~/rdna3-macos/vm/OpenCore-vfio.img` 파티션 1 (FAT16, offset 32256) 마운트 및 `EFI/OC/config.plist` 안전 수정**:
     - `EFI/OC/config.plist.bak` 백업 생성 (없을 때만).
     - Python `plistlib`으로 XML 손상 없이 아래 항목만 정확히 수정:
       - `Kernel -> Add`: `Graft.kext`, `ReimsGraphics.kext`, `RgfxGate.kext`의 `Enabled`를 모두 `False`로 변경 (다른 항목이 있으면 이름과 상태를 보고서에 기재).
       - `NVRAM -> Add -> 7C436110-AB2A-4BBB-A880-FE41995C9F82 -> boot-args`: `-v keepsyms=1 serial=3 debug=0x14e` 로 설정.
       - 나머지 `Booter.Quirks`, `PlatformInfo`, `UEFI.Quirks` 등은 원본 그대로 유지 (변경하지 말 것).
     - 수정 직후 `plistlib.load()`로 파싱 검증 및 `diff -u config.plist.bak config.plist`를 `bridge/artifacts/002_config_plist.diff`로 저장.
     - 반드시 `umount` + `losetup -d` 깔끔하게 해제 (실패 시 trap으로 정리).

### 4. QEMU 실행 스크립트 및 롤백 유틸리티 작성
1. **`~/rdna3-macos/vm/run-tahoe-vfio.sh`** (`chmod +x`):
   - `GPU_BDF` (`1002:744c`), `AUD_BDF` (`1002:ab30`) 자동 탐지 및 둘 다 `vfio-pci` 바인딩 상태인지 사전 검사.
   - `/dev/vfio/<iommu_group>` 읽기/쓰기 권한 및 `ignore_msrs` (`Y` or `1`) 사전 검사.
   - 주요 QEMU 인자 (12/10 성공 구성 + Linux KVM VFIO 반영):
     - `-enable-kvm`
     - `-machine q35,accel=kvm,kernel-irqchip=on,sata=off,max-ram-below-4g=1G`
     - `-global q35-pcihost.pci-hole64-size=64G`
     - `-fw_cfg name=opt/ovmf/X-PciMmio64Mb,string=65536`
     - `-global ICH9-LPC.acpi-pci-hotplug-with-bridge-support=off`
     - `-global ICH9-LPC.disable_s3=1`
     - `-m 12288`
     - `-smp 16,sockets=1,cores=8,threads=2`
     - `-cpu Skylake-Client-noTSX-IBRS,kvm=on,vendor=GenuineIntel,+invtsc,vmware-cpuid-freq=on,+ssse3,+sse4.2,+popcnt,+avx,+avx2,+aes,+xsave,+xsaveopt,-arat,-pcid,-tsc-deadline` *(옵션 `--cpu-haswell` 전달 시 `Haswell-noTSX`로 전환 가능하게 지원)*
     - `-smbios type=2` / `type=16,error_correction=3` / `type=17,speed=2666,memory_type=26,slots=4,form_factor=13`
     - `-device isa-applesmc,osk="ourhardworkbythesewordsguardedpleasedontsteal(c)AppleComputerInc"`
     - `-drive if=pflash,format=raw,readonly=on,file="$VM_DIR/OVMF_CODE.fd"`
     - `-drive if=pflash,format=raw,file="$VM_DIR/OVMF_VARS-vfio.fd"`
     - `-device ich9-ahci,id=sata,addr=0x2`
     - `OpenCore-vfio.img` (`sata.2,bootindex=1`), `tahoe-work.qcow2` (`sata.3,rotation_rate=1`, `cache=none,aio=native,l2-cache-size=32M`)
     - `-device pcie-root-port,id=pcie.1,bus=pcie.0,addr=0x1,slot=1,chassis=1,multifunction=on`
     - `-device vfio-pci,host="$GPU_BDF",bus=pcie.1,addr=0x0,multifunction=on,rombar=1`
     - `${AUD_BDF:+-device vfio-pci,host="$AUD_BDF",bus=pcie.1,addr=0x0.1}`
     - `-netdev user,id=net0,ipv6=off,hostfwd=tcp:127.0.0.1:4445-:22`
     - `-device virtio-net-pci,netdev=net0,id=net0,mac=ac:bc:32:fd:92:f0,addr=0x3`
     - `-device qemu-xhci,id=xhci,addr=0x5` + `usb-kbd` + `usb-tablet`
     - 기본 디스플레이: `-vga none -display none` (물리 RX 7900 XTX UEFI GOP 출력용), 단 `--std-vga` 플래그를 주면 VFIO 제외/디버깅용 `-vga std`로 부팅할 수 있도록 편의 옵션 제공.
     - `-serial file:"$VM_DIR/serial.log"`, `-qmp tcp:127.0.0.1:4444,server=on,wait=off`, `-gdb tcp:127.0.0.1:1234`, `-monitor stdio`, `-msg timestamp=on`
   - `--dry-run` 옵션 지원: 실제 QEMU를 실행하지 않고 최종 명령줄과 사전 검사 결과만 출력 후 종료.
2. **`~/rdna3-macos/vm/reset-work-disk.sh`** (`chmod +x`):
   - QEMU 프로세스가 실행 중이면 중단(안전 체크), `tahoe-work.qcow2` 삭제 후 `tahoe-base.qcow2` 기반 오버레이 재생성.

---

## 절대 금지 사항 (Task 002)
- `/mnt/e` 원본 파일 수정/삭제 절대 금지.
- `~/rdna3-macos/golden-dump/` 및 `~/rdna3-macos/third_party/firmware/navi31/` 수정/삭제 절대 금지.
- **이번 Task 002에서는 VM을 실제로 부팅하지 마세요** (실제 부팅·SSH·GDB·3회 리셋 테스트는 Director 검증 후 **Task 003**에서 수행합니다).

---

## 완료 기준 (DoD) 및 검증 커맨드
보고서(`bridge/inbox_director/002_report.md`)에 아래 검증 명령의 실제 출력을 포함하세요:
1. `ls -lh ~/rdna3-macos/vm/`
2. `qemu-img info ~/rdna3-macos/vm/tahoe-base.qcow2` (backing file 없음) 및 `qemu-img check ~/rdna3-macos/vm/tahoe-base.qcow2`
3. `qemu-img info ~/rdna3-macos/vm/tahoe-work.qcow2` (backing file = `tahoe-base.qcow2`)
4. `cat ~/rdna3-macos/bridge/artifacts/002_config_plist.diff` (핵심 변경 확인)
5. `ls -la /dev/vfio/` (`16`, `17`이 `root kvm` `0660`)
6. `bash -n ~/rdna3-macos/vm/run-tahoe-vfio.sh && bash -n ~/rdna3-macos/vm/reset-work-disk.sh`
7. `~/rdna3-macos/vm/run-tahoe-vfio.sh --dry-run` 출력 확인

완료 후 `PROTOCOL.md`에 따라 `~/rdna3-macos/bridge/inbox_director/002_report.md.tmp` 작성 → `002_report.md`로 원자적 `mv`하여 보고하세요.
