# Report 002: macOS Tahoe VFIO 개발 VM 구축 (디스크·OpenCore 복제 및 실행 스크립트 작성)
- **Task**: `inbox_worker/002_tahoe_vfio_vm_setup.md`
- **Status**: `DONE`
- **Completed At**: 2026-12-13 05:13

## 1. 수행 내역 (변경 파일 및 명령)
**사전 안전 검증**
- `findmnt /mnt/e` → `ro` 확인.
- `qemu-img map ".../disks/base.qcow2"` → 매핑 엔트리 **0개** (json: `present:false, zero:true` 단일 300 GiB 구간). virtual size 300 GiB로 `current.qcow2`와 동일.

**1. 디스크 독립 복제** (`~/rdna3-macos/vm/`)
- `cp --sparse=auto ".../disks/current.qcow2" tahoe-base.qcow2` (2분 51초)
- `qemu-img rebase -u -b "" tahoe-base.qcow2` → `chmod 444 tahoe-base.qcow2`
- `qemu-img create -f qcow2 -F qcow2 -b tahoe-base.qcow2 tahoe-work.qcow2`

**2. OVMF / OpenCore 복제** (sha256 원본과 일치 확인)
- `OVMF_CODE.fd` (`33090cc0…`), `OVMF_VARS-reims-latest.fd` → `OVMF_VARS-vfio.fd` + `.bak` (`0fbb0f97…`), `opencore-reims-latest/OpenCore.img` → `OpenCore-vfio.img` + `.bak` (`fffcdb25…`)
- `OpenCore-vfio.img` 파티션 테이블: DOS, p1 FAT16, start sector 63 → offset 32256 확인.

**3. 권한 작업** — `bridge/artifacts/002_privileged.sh` (멱등)
- 비대화형 `sudo` 불가(`sudo: interactive authentication is required`) → 사용자가 `sudo ~/rdna3-macos/bridge/artifacts/002_privileged.sh` 직접 실행 (총 2회, 아래 4절 참고).
- `/etc/udev/rules.d/99-vfio.rules` = `SUBSYSTEM=="vfio", GROUP="kvm", MODE="0660"`, `udevadm control --reload-rules && udevadm trigger --subsystem-match=vfio`.
- `losetup -o 32256` → `mount -t vfat` → `EFI/OC/config.plist.bak` 생성(최초 1회만) → `plistlib` 수정(`sort_keys=False`로 키 순서 보존) → 재파싱 검증 → `diff -u` 저장 → `umount` + `losetup -d`.
- `Kernel -> Add`에는 **대상 3개 kext만 존재** (다른 항목 없음):
  - `[0] Graft.kext`, `[1] ReimsGraphics.kext`, `[2] RgfxGate.kext` → 모두 `Enabled=False` (MinKernel `20.0.0`)
- `boot-args`: `-v keepsyms=1 serial=3 debug=0x108` → `-v keepsyms=1 serial=3 debug=0x14e` (원본에 이미 `serial=3` 존재, `debug`만 변경). `NVRAM.Delete[7C436110-…]`에 `boot-args`가 있으므로 OVMF_VARS 잔존값보다 config 값이 우선 적용됨.
- 시맨틱 diff 결과 위 **4개 리프 외 변경 없음** (`Booter`/`PlatformInfo`/`UEFI` 등 무변경).

**4. 스크립트**
- `vm/run-tahoe-vfio.sh` (`+x`): `1002:744c`/`1002:ab30` sysfs 자동 탐지, `vfio-pci` 바인딩·`/dev/vfio/<group>` rw·`/dev/vfio/vfio`·`ignore_msrs`·`/dev/kvm`·`ulimit -l`·필수 파일·중복 QEMU 실행 사전 검사. 실패 시 exit 1. 옵션 `--dry-run`, `--std-vga`(VFIO 제외 + `-vga std`), `--cpu-haswell`(`Haswell-noTSX`). QEMU 인자는 지시서 목록 그대로.
- `vm/reset-work-disk.sh` (`+x`): `tahoe-work`/`tahoe-base`를 쓰는 `qemu-system` 프로세스가 있으면 중단, 없으면 `tahoe-work.qcow2` 삭제 후 재생성 → 실제 1회 실행해 정상 동작 확인(빈 오버레이였으므로 손실 없음).
- **VM 실제 부팅은 하지 않음.**

## 2. 검증 결과 (실제 명령 출력 요약)
```text
$ ls -lh ~/rdna3-macos/vm/
-rwxr-xr-x 1 imchaewan imchaewan 3.5M Dec 13 05:09 OVMF_CODE.fd
-rwxr-xr-x 1 imchaewan imchaewan 528K Dec 13 05:09 OVMF_VARS-vfio.fd
-rwxr-xr-x 1 imchaewan imchaewan 528K Dec 13 05:09 OVMF_VARS-vfio.fd.bak
-rwxr-xr-x 1 imchaewan imchaewan 504M Dec 13 05:12 OpenCore-vfio.img
-rwxr-xr-x 1 imchaewan imchaewan 504M Dec 13 05:09 OpenCore-vfio.img.bak
-rwxrwxr-x 1 imchaewan imchaewan  706 Dec 13 05:10 reset-work-disk.sh
-rwxrwxr-x 1 imchaewan imchaewan 5.8K Dec 13 05:12 run-tahoe-vfio.sh
-r--r--r-- 1 imchaewan imchaewan  82G Dec 13 05:12 tahoe-base.qcow2
-rw-r--r-- 1 imchaewan imchaewan 197K Dec 13 05:12 tahoe-work.qcow2

$ qemu-img info tahoe-base.qcow2
image: tahoe-base.qcow2
file format: qcow2
virtual size: 300 GiB (322122547200 bytes)
disk size: 81.2 GiB
cluster_size: 65536
    compat: 1.1 / corrupt: false          (backing file 항목 없음)
$ qemu-img check tahoe-base.qcow2
No errors were found on the image.
1330498/4915200 = 27.07% allocated, 2.64% fragmented, 0.00% compressed clusters
Image end offset: 87209541632

$ qemu-img info tahoe-work.qcow2
image: tahoe-work.qcow2
virtual size: 300 GiB (322122547200 bytes)
disk size: 200 KiB
backing file: tahoe-base.qcow2
backing file format: qcow2

$ cat bridge/artifacts/002_config_plist.diff   (38줄, 핵심 hunk)
@@ -115,7 +115,7 @@   <string>Binds and routes the owned guest kexts</string> ... Enabled
-				<true/>
+				<false/>
@@ -133,7 +133,7 @@   (ReimsGraphics) Enabled
-				<true/>
+				<false/>
@@ -151,7 +151,7 @@   (RgfxGate) Enabled
-				<true/>
+				<false/>
@@ -436,7 +436,7 @@   7C436110-AB2A-4BBB-A880-FE41995C9F82
-				<string>-v keepsyms=1 serial=3 debug=0x108</string>
+				<string>-v keepsyms=1 serial=3 debug=0x14e</string>
(config.plist.bak sha256 23decc15…, config.plist sha256 b0e000f9…; 2회 실행 모두 동일 해시)
(OpenCore-vfio.img sha256 0a9e3d74…, .bak 은 원본과 동일 fffcdb25…)

$ ls -la /dev/vfio/
crw-rw----  1 root kvm  511,   0 Dec 13 05:12 16
crw-rw----  1 root kvm  511,   1 Dec 13 05:12 17
drwxr-xr-x  2 root root      80 Dec 13 04:58 devices
crw-rw-rw-  1 root root  10, 196 Dec 13 04:58 vfio

$ bash -n run-tahoe-vfio.sh && bash -n reset-work-disk.sh
SYNTAX_OK

$ ~/rdna3-macos/vm/run-tahoe-vfio.sh --dry-run   (전문: artifacts/002_dry_run.txt)
[ OK ] GPU 0000:03:00.0 driver=vfio-pci
[ OK ] GPU IOMMU group 16: /dev/vfio/16 is rw for imchaewan
[ OK ] AUDIO 0000:03:00.1 driver=vfio-pci
[ OK ] AUDIO IOMMU group 17: /dev/vfio/17 is rw for imchaewan
[ OK ] /dev/vfio/vfio present
[ OK ] kvm.ignore_msrs=Y
[ OK ] /dev/kvm rw
[ OK ] qemu: QEMU emulator version 10.2.1 (Debian 1:10.2.1+ds-1ubuntu3.4)
[ OK ] ulimit -l=unlimited
[ OK ] file OVMF_CODE.fd / OVMF_VARS-vfio.fd / OpenCore-vfio.img / tahoe-work.qcow2 / tahoe-base.qcow2
  ...
  -device pcie-root-port,id=pcie.1,bus=pcie.0,addr=0x1,slot=1,chassis=1,multifunction=on \
  -device vfio-pci,host=0000:03:00.0,bus=pcie.1,addr=0x0,multifunction=on,rombar=1 \
  -device vfio-pci,host=0000:03:00.1,bus=pcie.1,addr=0x0.1 \
  -vga none \
  -display none \
  ...
dry-run: pre-flight PASS, QEMU not started
($ run-tahoe-vfio.sh --dry-run --std-vga --cpu-haswell → VFIO 제외, -vga std, Haswell-noTSX, PASS)

$ /mnt/e 원본 무손상: findmnt → ro, current.qcow2 mtime 2026-12-10 03:22:22, OpenCore.img 03:22:15, OVMF_VARS-reims-latest.fd 03:07:23 (변경 없음)
```

## 3. 아티팩트 / 로그 경로
- `bridge/artifacts/002_privileged.sh` — 권한 작업 멱등 스크립트
- `bridge/artifacts/002_privileged.log` — 2차 실행 로그 (unmount/detach 검증 포함)
- `bridge/artifacts/002_config_plist.diff` — `diff -u config.plist.bak config.plist`
- `bridge/artifacts/002_config_plist_semantic.txt` — plist 시맨틱 diff + Kernel.Add 목록 + boot-args 전/후
- `bridge/artifacts/002_dry_run.txt` — `run-tahoe-vfio.sh --dry-run` 전체 출력

## 4. 블로커 / 질문 / 다음 단계 제안
블로커 없음. 아래는 의문점과 건의사항이며, **지시서 범위 밖이라 하나도 적용하지 않았습니다.**
1. **[사실 보고] 1차 실행 후 루프/마운트가 남아 있었던 현상**: 사용자의 1차 `sudo` 실행 직후 확인해 보니 로그가 `=== done ===`에서 끝나 있었고(trap의 unmount/detach 메시지 없음), `findmnt`/`losetup -a`에 `/dev/loop13`이 `/tmp/oc-vfio-mnt.aMwSww`에 마운트된 채로 보였습니다. 그래서 스크립트를 수정했습니다. (a) 시작할 때 이미지에 남아 있는 loop/mount를 해제하고, (b) 끝에서 trap에만 의존하지 않고 `cleanup`을 명시적으로 호출한 뒤 `losetup -j`로 해제를 검증합니다. 이후 2차 실행을 요청했습니다. 2차 로그에는 `stale` 해제 메시지가 없으므로, 그 시점에는 1차 실행의 trap이 이미 뒤늦게 정리를 끝냈던 것으로 보입니다. tee 프로세스 치환 때문에 로그가 잘렸을 가능성이 있지만 원인을 확정하지는 못했습니다. 최종 상태는 마운트 없음, loop 없음, plist 해시가 두 실행에서 동일함으로 정상입니다.
2. **12/10 성공 구성 대비 CPU 토폴로지 차이**: 12/10 `command.txt`의 설정은 `-smp 16,sockets=1,cores=16,threads=1`, `+avx2` 없음, `check`, `model-id=AMD Ryzen 9 7945HX3D…`입니다. 지시서는 `cores=8,threads=2` + `+avx2`입니다. 지시서대로 구현했습니다. Task 003에서 부팅에 실패하면 12/10 토폴로지(`cores=16,threads=1`)로 비교하는 것을 1순위 변수로 제안합니다. `--smp-legacy` 같은 옵션을 추가해도 될지 승인을 요청합니다.
3. **pcie-root-port 링크 속도**: 12/10 구성은 root port에 `speed=16,width=32`를 줬습니다(reims QEMU 포크). 업스트림 QEMU 10.2에서는 이름이 `x-speed`/`x-width`입니다. 이 값이 없으면 게스트가 보는 링크가 기본값으로 잡힙니다. macOS 쪽에서 링크 속도·폭을 확인할 일이 있다면 `x-speed=16,x-width=16` 추가를 검토해 주십시오.
4. **`-monitor stdio`**: 지시서대로 넣었습니다. 다만 Task 003에서 `nohup`/백그라운드로 실행하면 stdin이 없어 monitor가 EOF를 받습니다. 자동화 실행에는 QMP(4444)가 있으므로 `--headless` 옵션(`-monitor none` 또는 `-monitor unix:$VM_DIR/monitor.sock,server,nowait`)을 추가하자고 건의합니다.
5. **`OVMF_VARS-vfio.fd` 잔존 NVRAM**: reims 구성에서 쓰던 VARS를 그대로 복사했습니다. OpenCore가 `boot-args`는 Delete→Add로 덮어씁니다. 반면 reims 관련 다른 NVRAM 변수나 이전 GOP 해상도 설정은 남아 있을 수 있습니다. Task 003에서 문제가 생기면 `OVMF_VARS-vfio.fd.bak` 또는 `OVMF_VARS.template.fd` 기반의 깨끗한 VARS로 비교하는 것을 제안합니다.
6. **`/dev/vfio/devices/` (iommufd cdev)**: 현재 udev 규칙은 legacy group 노드(`16`, `17`)만 바꿉니다. 지금 QEMU 인자는 legacy container 경로라 문제없습니다. 나중에 `iommufd` 백엔드로 바꾸면 `vfio-dev` 서브시스템 규칙이 추가로 필요합니다.
7. **`tahoe-base.qcow2` 444**: 오버레이 사용에는 문제가 없습니다. 의도적으로 `qemu-img commit`이 실패하게 막은 상태이니, 베이스를 갱신할 때는 `chmod u+w`가 명시적으로 필요하다는 점을 참고해 주십시오.
