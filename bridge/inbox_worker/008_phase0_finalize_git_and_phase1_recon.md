# Task 008: Phase 0 최종 정리 (BAR0 1G 가드·systemd 영구화·Git 초기화) + 트랙 A(Phase 1 Kext) 빌드 환경 정찰

- **Phase**: Phase 0 최종 마감 → Phase 1 (트랙 A) 착수
- **우선순위**: 높음
- **참조 문서**:
  - `~/rdna3-macos/bridge/PROTOCOL.md`
  - `~/rdna3-macos/bridge/STATUS.md`
  - `~/rdna3-macos/docs/rdna3-macos-driver-plan.md` (4절, 5절, Phase 1)

---

## 이전 보고서 피드백 (Report 007 검토 결과)
`007_report.md`와 `007_bar1g_iodt.txt` (`IODeviceMemory`에 BAR0 1G / BAR2 256M / BAR5 1M 완벽 등록), `mtree` (`BAR0:Y`), 호스트 `lspci`를 교차 검증하여 **Phase 0 100% PASS** 판정했습니다. 4절 건의 처리:
1. **BAR0 1GB 영구화 (안 A + 안 B)**: **채택 (사용자 승인 완료)** — `run-tahoe-vfio.sh` BAR0 1G 사전 검사 가드(안 A) + `systemd` 부팅 oneshot 서비스(안 B) 둘 다 본 태스크에서 적용함.
2. **`driver_override=vfio-pci`**: **유지 확인**.
3. **BAR 크기 1GB 유지 (2GB 미승격)**: **채택** — 1GB로 고정.
4. **GOP 부재**: **보류** — Phase 1 헤드리스 커널 개발(`RDNA3Graphics.kext` PCIe/BAR/IP Discovery) 우선 착수.

---

## 작업 목표 (순서대로 수행)

### 1. BAR0 1GB 정식 스크립트, `run-tahoe-vfio.sh` 가드 및 `systemd` 영구화
1. **`~/rdna3-macos/vm/resize-bar0.sh`** (`chmod +x`):
   - `007_privileged.sh` 로직을 정식 스크립트로 승격(기본 인자 `10` = 1GB, QEMU 실행 중 중단 가드, `driver_override=vfio-pci`, 이미 목표 크기면 불필요한 언바인드 생략하는 완전 멱등 동작, `udevadm trigger --subsystem-match=vfio`).
2. **`~/rdna3-macos/vm/run-tahoe-vfio.sh`** 수정:
   - `--std-vga`가 아닐 때 pre-flight 검사에 **GPU BAR0 크기 체크** 추가:
     - `/sys/bus/pci/devices/$GPU_BDF/resource` 첫 줄에서 BAR0 크기(`end - start + 1`) 계산.
     - `<= 2 GiB` (`1 GiB` 권장)이면 `[ OK ] GPU BAR0 size=1024 MiB`, 만약 `>= 4 GiB`(예: 재부팅 후 32G 원복)이면 `[FAIL]` 출력 + `sudo ~/rdna3-macos/vm/resize-bar0.sh 10` 안내.
   - 수정 후 `bash -n` 및 `--dry-run --headless` 검증 (`008_run_script.diff` 저장).
3. **권한 스크립트 `bridge/artifacts/008_privileged.sh`** 작성 및 실행 (비대화형 sudo 불가 시 사용자에게 `sudo ~/rdna3-macos/bridge/artifacts/008_privileged.sh` 실행 안내):
   - `/etc/systemd/system/rdna3-vfio-bar0.service` 생성:
     ```ini
     [Unit]
     Description=Resize RX 7900 XTX (1002:744c) BAR0 to 1GB for macOS VFIO
     After=systemd-modules-load.service systemd-udev-settle.service
     ConditionPathExists=/home/imchaewan/rdna3-macos/vm/resize-bar0.sh

     [Service]
     Type=oneshot
     ExecStart=/home/imchaewan/rdna3-macos/vm/resize-bar0.sh 10
     RemainAfterExit=yes

     [Install]
     WantedBy=multi-user.target
     ```
   - `systemctl daemon-reload && systemctl enable rdna3-vfio-bar0.service && systemctl start rdna3-vfio-bar0.service`
   - `systemctl is-enabled rdna3-vfio-bar0.service` 및 `systemctl status --no-pager rdna3-vfio-bar0.service` 확인.

### 2. 로컬 Git 저장소 초기화 (`~/rdna3-macos`)
- Phase 1부터 모든 코드 변경을 `git diff`로 교차 검증할 수 있도록 `~/rdna3-macos`를 로컬 Git 저장소로 초기화합니다.
- **`~/rdna3-macos/.gitignore`** 작성 (대용량 이미지·바이너리·일시 로그·아티팩트 제외):
  ```gitignore
  # VM disk images, firmware copies, runtime logs
  vm/*.qcow2
  vm/*.img
  vm/*.img.bak
  vm/*.fd
  vm/*.fd.bak
  vm/*.log
  vm/qemu.pid
  vm/monitor.sock

  # Binary firmware blobs & build outputs
  third_party/firmware/navi31/*.bin
  **/build/
  *.o
  *.d
  *.tmp

  # Bridge verbose artifacts (kept locally, not committed)
  bridge/artifacts/

  # OS / editor noise
  .DS_Store
  ```
- `cd ~/rdna3-macos && git init -b main`
- **로컬 config만 설정** (`--global` 금지): `git config user.name "imchaewan"`, `git config user.email "imchaewan@local"`
- 추적 파일 목록(`git status --short`) 확인 — **82GB qcow2, 504MB OpenCore.img, `.bin` 펌웨어, `bridge/artifacts/`가 절대 포함되지 않았는지 확인!**
- 초기 커밋: `git add -A && git commit -m "chore(phase0): finalize VFIO host setup, golden dump, and bridge"`
- `git log --stat -1` 및 `du -sh ~/rdna3-macos/.git` 확인 (`.git` 크기가 수 MB 이내여야 함!).

### 3. 트랙 A (Phase 1 — `RDNA3Graphics.kext`) 착수 정찰 (읽기 전용 조사)
1. **macOS Tahoe VM 내부 빌드/로드 환경 조사**:
   - `run-tahoe-vfio.sh --headless`로 1회 기동 → `ssh tahoe`로 아래 항목 수집 (`bridge/artifacts/008_macos_toolchain.txt`):
     - `xcode-select -p`
     - `xcrun --sdk macosx --show-sdk-path`
     - `xcrun clang++ --version`
     - `ls -la "$(xcrun --sdk macosx --show-sdk-path)/System/Library/Frameworks/Kernel.framework/Headers/IOKit/pci/" 2>&1 || true`
     - `csrutil status`
     - `which make python3 rsync git`
     - `kextstat | grep -iE 'graft|reims|amd|radeon|iographics|ioaccel' || true`
     - `ls -la /Library/Developer/CommandLineTools /Applications/Xcode* 2>&1 || true`
   - 조사 완료 후 QMP `quit`으로 VM 안전 종료 (`pgrep -a qemu-system` 없음 확인).
2. **레퍼런스 구조 조사 (읽기 전용 — `/mnt/e` 절대 수정 금지)**:
   - `/mnt/e/reims-vgpu-latest/guest/graft/` 및 `guest/kext/src/` 파일 목록 요약 (Graft `sdk/consumer.mk` 및 `graft.json` 구조, `ReimsGraphics`가 `Graft.kext`로 macOS 26에 바인딩되는 방식 요약).
   - Linux 호스트에서 `/usr/src/` 커널 헤더 또는 `rdna3-macos/golden-dump/ip_discovery_summary.txt` 내 Navi 31 주요 IP 블록(`GC 11.0.0`, `MMHUB 3.0.0`, `NBIO`, `SDMA 6.0.0`, `PSP 13.0.0`, `SMU 13.0.0`, `IH 6.0`, `DCN 3.2.0`) 존재 여부 확인.

---

## 절대 금지 사항
- `/mnt/e`, `golden-dump/`, `third_party/firmware/navi31/`, `tahoe-base.qcow2`, `*.bak`, `OpenCore-vfio.img` 수정/삭제 금지.
- 대용량 바이너리(`*.qcow2`, `*.img`, `*.bin`)를 Git에 커밋하지 말 것.
- 이번 태스크에서는 아직 `RDNA3Graphics.kext` 소스 코드를 작성하지 말 것 (정찰 결과를 바탕으로 Director가 Task 009 설계/지시서 발행).
- 고아 QEMU 프로세스 방치 금지.

---

## 완료 기준 (DoD)
`bridge/inbox_director/008_report.md`에 아래 원문 근거를 포함하세요:
1. `008_run_script.diff` + `run-tahoe-vfio.sh --dry-run --headless` (BAR0 1024 MiB `[ OK ]` 출력 포함)
2. `systemctl is-enabled rdna3-vfio-bar0.service` 및 `systemctl status --no-pager rdna3-vfio-bar0.service`
3. `git log --stat -1`, `git status --short`, `du -sh ~/rdna3-macos/.git`
4. macOS Tahoe 내부 툴체인 조사 결과(`xcode-select`, SDK, `Kernel.framework`, `csrutil`, `rsync`, `kextstat`) — Xcode/CLT 미설치 시 정확한 상태 보고
5. `reims-vgpu-latest/guest/graft` & `kext/src` 요약 및 Phase 1 Kext 빌드·로드 경로 제안(OpenCore `Kernel -> Add` + `Graft.kext` vs 직접 로드)
6. 최종 `pgrep -a qemu-system` (미실행)

완료 후 `PROTOCOL.md`에 따라 `~/rdna3-macos/bridge/inbox_director/008_report.md.tmp` 작성 → `008_report.md`로 원자적 `mv`하여 보고한 뒤, 백그라운드로 `python3 ~/rdna3-macos/bridge/watch-inbox.py worker 009`를 실행해 다음 지시서를 대기하세요.
