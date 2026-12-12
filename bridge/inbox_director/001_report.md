# Report 001: VFIO 패스스루 바인딩, KVM 설정 및 `/mnt/e` 읽기 전용 마운트 마무리
- **Task**: `inbox_worker/001_finish_vfio_and_mount_e.md`
- **Status**: `DONE`
- **Completed At**: 2026-12-13 04:50

## 1. 수행 내역 (변경 파일 및 명령)
- Worker 세션의 `sudo`는 비대화형이라 비밀번호 입력이 불가 → 지시서 1~4단계를 멱등 스크립트 `bridge/artifacts/001_apply.sh`로 작성, **사용자가 별도 터미널에서 `sudo`로 실행**함. 실행 후 Worker가 검증을 수행.
- 변경 파일:
  - `/etc/fstab` — `UUID=F2149A7B149A4291 /mnt/e ntfs3 ro,nofail,uid=1000,gid=1000 0 0` 추가 (백업 `/etc/fstab.bak`는 04:11에 이전 호스트 스크립트가 이미 생성했으며 원본 내용임을 확인 → 덮어쓰지 않음)
  - `/etc/default/grub` — `GRUB_CMDLINE_LINUX_DEFAULT` 한 줄만 수정 (백업 `/etc/default/grub.bak` 기존본 유지, 원본 `"quiet splash"` 확인)
  - `/etc/initramfs-tools/modules` — `vfio`, `vfio_iommu_type1`, `vfio_pci` 추가 (중복 검사)
  - `/etc/modprobe.d/vfio.conf`, `/etc/modprobe.d/kvm.conf`, `/etc/security/limits.d/99-vfio.conf` 생성
- 마운트: `/run/media/imchaewan/SSD 2`의 `umount`가 이번에는 **성공** → bind 폴백 없이 `mount /mnt/e` (fstab 항목, ro)로 직접 마운트됨. 현재 `/dev/nvme1n1p2`는 `/mnt/e`에만 ro로 마운트 (rw 마운트 없음).
- `update-grub` (exit 0), `update-initramfs -u -k all` (exit 0, 7.0.0-48 / 7.0.0-30 두 커널 모두 재생성).
- **재부팅은 수행하지 않음.**

## 2. 검증 결과 (실제 명령 출력 요약)
```text
$ grep '^GRUB_CMDLINE_LINUX_DEFAULT=' /etc/default/grub
GRUB_CMDLINE_LINUX_DEFAULT="quiet splash amd_iommu=on iommu=pt vfio-pci.ids=1002:744c,1002:ab30"
$ grep -E 'vfio' /etc/initramfs-tools/modules
vfio
vfio_iommu_type1
vfio_pci
$ cat /etc/modprobe.d/vfio.conf
options vfio-pci ids=1002:744c,1002:ab30
softdep amdgpu pre: vfio-pci
softdep snd_hda_intel pre: vfio-pci
$ cat /etc/modprobe.d/kvm.conf
options kvm ignore_msrs=1 report_ignored_msrs=0
$ cat /etc/security/limits.d/99-vfio.conf
* soft memlock unlimited
* hard memlock unlimited
$ grep '/mnt/e' /etc/fstab
UUID=F2149A7B149A4291 /mnt/e ntfs3 ro,nofail,uid=1000,gid=1000 0 0
$ findmnt /mnt/e
TARGET SOURCE         FSTYPE OPTIONS
/mnt/e /dev/nvme1n1p2 ntfs3  ro,relatime,uid=1000,gid=1000,acl,iocharset=utf8,prealloc
$ ls -la "/mnt/e/mac vm/macOS Tahoe"
backups/ disks/ firmware/ logs/ "macOS Tahoe.reimsvm" media/ state/ support/ tools/   (읽기 정상)

update-grub exit=0   (Found Windows Boot Manager on /dev/nvme0n1p1 — os-prober 실행됨)
update-initramfs exit=0
```

## 3. 아티팩트 / 로그 경로
- `bridge/artifacts/001_apply.sh` — 적용 스크립트 (멱등, 재부팅 없음)
- `bridge/artifacts/001_apply.log` — 실행 전체 로그

## 4. 블로커 / 질문 / 다음 단계 제안
블로커 없음. 사용자 재부팅 준비 완료. 아래는 **제안**이며 Director 판단에 따름 (Worker는 미적용):
1. **[권장, 재부팅 전] GRUB 메뉴 숨김 상태**: `GRUB_TIMEOUT_STYLE=hidden`, `GRUB_TIMEOUT=0`. VFIO 첫 부팅에서 화면 출력 문제 발생 시 복구용 커널 파라미터 편집이 어려움. 첫 검증 부팅 동안만 `GRUB_TIMEOUT_STYLE=menu`, `GRUB_TIMEOUT=5` 로 임시 변경 고려.
2. **[권장, 재부팅 전] 디스플레이 출력 확인**: 재부팅 후 RX 7900 XTX는 vfio-pci에 잡혀 호스트 출력 불가. 모니터가 iGPU(`card2-HDMI-A-3`, 메인보드 HDMI)에 연결되어 있고, BIOS의 Primary Display/IGFX 설정이 iGPU 우선인지 사용자 확인 필요. 아니면 부팅 후 화면이 안 나올 수 있음(SSH는 활성 상태이므로 원격 복구 경로는 있음).
3. **memlock 범위**: `* unlimited` 는 모든 사용자에 적용. `@kvm` 또는 `imchaewan` 으로 좁히는 것을 고려 (기능상 문제는 없음). 또한 libvirt/qemu를 systemd 서비스로 실행하면 limits.d 대신 `LimitMEMLOCK=infinity`가 필요할 수 있음 → Task 002 `run-tahoe-vfio.sh` 작성 시 `ulimit -l` 확인 권장.
4. **cmdline 참고**: `/etc/default/grub.d/kdump-tools.cfg` 가 `crashkernel=...` 을 추가로 덧붙임 (지시서 값은 정확히 반영됨, 실제 커널 cmdline에는 crashkernel도 포함). 문제 없음, 정보 공유용.
5. **재부팅 후 검증 커맨드 제안**: `lspci -nnk -s 03:00.0; lspci -nnk -s 03:00.1; lspci -nnk -s 08:00.0; cat /proc/cmdline; findmnt /mnt/e; cat /sys/module/kvm/parameters/ignore_msrs; ulimit -l`
