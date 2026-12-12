# Task 001: VFIO 패스스루 바인딩, KVM 설정 및 `/mnt/e` 읽기 전용 마운트 마무리

- **Phase**: Phase 0 (Step 3.3 & Step 5 마무리)
- **우선순위**: 높음 (호스트 재부팅 전 필수 완료)
- **참조 문서**:
  - `~/rdna3-macos/bridge/PROTOCOL.md` (필독)
  - `~/rdna3-macos/bridge/STATUS.md`
  - `~/rdna3-macos/docs/rdna3-linux-setup-guide.md` (3.3단계, 5단계, 6.3단계 참고)

---

## 배경
이전 호스트 설정 스크립트 실행에서 **[1/4] 골든 레퍼런스 덤프**와 **[2/4] 패키지·그룹·서비스 설정**은 모두 정상 완료되었습니다.
다만 `/run/media/imchaewan/SSD 2`가 사용 중(busy)이라 `umount`에서 중단되면서 **[3/4] `/mnt/e` 마운트**와 **[4/4] VFIO/KVM/GRUB 설정**이 아직 반영되지 않았습니다.

---

## 작업 목표 (순서대로 수행)

### 1. `/etc/fstab`에 Windows `E:` 드라이브 (`SSD 2`) 읽기 전용 자동 마운트 등록 및 현재 마운트 적용
- 대상 파티션: `/dev/nvme1n1p2` (`ntfs3`, `UUID=F2149A7B149A4291`)
- `/etc/fstab` 백업(`/etc/fstab.bak` 없을 때만 생성) 후 아래 항목이 없으면 추가:
  ```text
  UUID=F2149A7B149A4291 /mnt/e ntfs3 ro,nofail,uid=1000,gid=1000 0 0
  ```
  *(재부팅 후 udisks2가 rw로 자동 마운트하지 않고 `/mnt/e`에 항상 읽기 전용으로 마운트되게 함)*
- 현재 세션에서도 `/mnt/e`를 읽기 전용으로 접근 가능하게 설정:
  - `/run/media/imchaewan/SSD 2`가 언마운트 가능하면 `umount` 후 `mount /mnt/e` 실행.
  - 만약 busy 상태여서 언마운트가 실패하면 강제 종료하지 말고, 현재 세션용으로 읽기 전용 bind mount 적용:
    `sudo mount --bind "/run/media/imchaewan/SSD 2" /mnt/e && sudo mount -o remount,ro,bind /mnt/e`
- `ls -la "/mnt/e/mac vm/macOS Tahoe"`로 읽기 접근 확인.

### 2. GRUB 커널 파라미터 설정 (VFIO 바인딩)
- `/etc/default/grub` 백업(`/etc/default/grub.bak` 없을 때만 생성).
- `GRUB_CMDLINE_LINUX_DEFAULT`를 정확히 아래로 수정:
  ```ini
  GRUB_CMDLINE_LINUX_DEFAULT="quiet splash amd_iommu=on iommu=pt vfio-pci.ids=1002:744c,1002:ab30"
  ```
  *(주의: `GRUB_TIMEOUT` 등 다른 설정은 건드리지 말 것.)*

### 3. initramfs 및 modprobe 설정
- `/etc/initramfs-tools/modules`에 아래 3개 모듈이 없으면 추가 (중복 방지):
  ```text
  vfio
  vfio_iommu_type1
  vfio_pci
  ```
- `/etc/modprobe.d/vfio.conf` 생성:
  ```text
  options vfio-pci ids=1002:744c,1002:ab30
  softdep amdgpu pre: vfio-pci
  softdep snd_hda_intel pre: vfio-pci
  ```
- `/etc/modprobe.d/kvm.conf` 생성:
  ```text
  options kvm ignore_msrs=1 report_ignored_msrs=0
  ```
- `/etc/security/limits.d/99-vfio.conf` 생성:
  ```text
  * soft memlock unlimited
  * hard memlock unlimited
  ```

### 4. GRUB 및 initramfs 갱신 (재부팅은 금지!)
- 실행:
  ```bash
  sudo update-grub
  sudo update-initramfs -u -k all
  ```
- **절대 `sudo reboot`을 직접 실행하지 말 것.** 재부팅은 Director 검증 후 사용자가 수행합니다.

---

## 금지 사항
- `~/rdna3-macos/golden-dump/` 및 `~/rdna3-macos/third_party/firmware/navi31/` 수정/삭제 절대 금지.
- `/mnt/e` 또는 `/run/media/imchaewan/SSD 2` 내부 파일 쓰기/수정 절대 금지.
- 호스트 자동 재부팅 금지.

---

## 검증 커맨드 및 완료 기준 (DoD)
아래 명령들의 실행 결과를 보고서에 포함할 것:
```bash
grep '^GRUB_CMDLINE_LINUX_DEFAULT=' /etc/default/grub
grep -E 'vfio' /etc/initramfs-tools/modules
cat /etc/modprobe.d/vfio.conf
cat /etc/modprobe.d/kvm.conf
cat /etc/security/limits.d/99-vfio.conf
grep '/mnt/e' /etc/fstab
findmnt /mnt/e
ls -la "/mnt/e/mac vm/macOS Tahoe"
```
- 위 모든 설정이 의도대로 반영되었고, `update-grub` 및 `update-initramfs -u -k all`이 오류(exit 0) 없이 완료되어야 함.

---

## 보고 방법
`~/rdna3-macos/bridge/PROTOCOL.md` 규격에 따라 작성 후 원자적으로 커밋:
1. `~/rdna3-macos/bridge/inbox_director/001_report.md.tmp` 작성
2. `mv ~/rdna3-macos/bridge/inbox_director/001_report.md.tmp ~/rdna3-macos/bridge/inbox_director/001_report.md`
