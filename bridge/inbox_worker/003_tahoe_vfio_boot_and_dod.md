# Task 003: macOS Tahoe VFIO 실부팅, 직렬 로그·GDB·SSH 배너 및 3회 연속 리셋 검증

- **Phase**: Phase 0 (Step 7 — Phase 0 DoD 핵심 검증)
- **우선순위**: 높음
- **참조 문서**:
  - `~/rdna3-macos/bridge/PROTOCOL.md`
  - `~/rdna3-macos/bridge/STATUS.md`
  - `~/rdna3-macos/docs/rdna3-linux-setup-guide.md` (7단계 및 트러블슈팅)

---

## 이전 보고서 피드백 (Report 002 검토 결과)
`PROTOCOL.md` 1절에 따라 `002_report.md`의 7건을 검토·판정했습니다:
1. **1차 실행 loop 잔존 사실 보고**: **확인 완료** — Director가 `losetup -a` 및 `/tmp/oc-vfio-mnt.*` 잔존 없음을 직접 재검증함.
2. **`--smp-legacy` (`cores=16,threads=1`) 옵션 건의**: **채택** — 본 Task 003에서 추가 승인.
3. **`pcie-root-port` `x-speed=16,x-width=16` 건의**: **반려 (불필요)** — Director가 `qemu-system-x86_64 -device pcie-root-port,help`를 직접 확인한 결과, QEMU 10.2.1 기본값이 이미 `x-speed=16, x-width=32`임. 추가 불필요.
4. **`--headless` (`-monitor unix:$VM_DIR/monitor.sock,server,nowait`) 건의**: **채택** — 본 Task 003 백그라운드·QMP 자동화에 필수이므로 우선 추가 승인.
5. **`OVMF_VARS-vfio.fd` 잔존 NVRAM (`OVMF_VARS.template.fd` 비교)**: **보류 (Fallback)** — 기본 부팅/GOP에 이상이 생길 때만 비교.
6. **`/dev/vfio/devices/` (`iommufd` cdev udev 규칙)**: **보류** — 현재 legacy `/dev/vfio/<group>` 사용 중이므로 불필요.
7. **`tahoe-base.qcow2` `444` 권한 참고**: **확인 완료** (의도된 보호 설계).

---

## 작업 목표 (순서대로 수행)

### 1. `~/rdna3-macos/vm/run-tahoe-vfio.sh`에 승인된 옵션 2개 추가
- `--headless`: `-monitor stdio` 대신 `-monitor unix:$VM_DIR/monitor.sock,server,nowait` 사용 (백그라운드/자동화 실행 시 stdin EOF 방지).
- `--smp-legacy`: `-smp 16,sockets=1,cores=16,threads=1` 사용 (기본값은 기존 `cores=8,threads=2` 유지).
- 수정 후 `bash -n ~/rdna3-macos/vm/run-tahoe-vfio.sh` 및 `--dry-run --headless --smp-legacy` 확인.

### 2. macOS Tahoe VFIO 1차 실부팅 및 관측
- 실행 전 `~/rdna3-macos/vm/serial.log` 및 `~/rdna3-macos/vm/qemu.stderr.log` 기존 파일 백업 또는 초기화.
- 백그라운드로 VM 기동 (`~/rdna3-macos/vm/run-tahoe-vfio.sh --headless > ~/rdna3-macos/vm/qemu.stdout.log 2> ~/rdna3-macos/vm/qemu.stderr.log &`), PID 기록.
- 최대 **180초** 동안 아래 3가지를 관측:
  1. `~/rdna3-macos/vm/serial.log`: OpenCore → XNU 커널 부팅 → 유저스페이스(`launchd` / `FIPSPOST_USER` / PCI 디바이스 탐색 등) 진행 여부.
  2. `~/rdna3-macos/vm/qemu.stderr.log`: VFIO/KVM/PCI/ReBAR/ROM 에러 유무.
  3. **SSH 포트 응답 (로그인 자격증명은 아직 미확인 상태이므로 로그인 시도 불필요)**:
     - `timeout 5 bash -c 'exec 3<>/dev/tcp/127.0.0.1/4445 && head -c 64 <&3'` 또는 `ssh-keyscan -T 5 -p 4445 127.0.0.1`로 **실제 게스트 `SSH-2.0-OpenSSH_...` 배너**가 수신되는지 확인.
     *(주의: QEMU `user` 네트워킹의 `hostfwd`는 TCP accept 자체는 호스트가 먼저 받으므로, 반드시 게스트 `sshd`가 보내는 `SSH-2.0-...` 배너 문자열 수신 여부로 부팅 완료를 판정할 것!)*
  4. **QMP (`127.0.0.1:4444`) 상태 확인**: `query-status` 응답(`running`) 확인.
  5. **GDB 스텁 (`127.0.0.1:1234`) 연결 확인**:
     - `gdb -batch -ex "set pagination off" -ex "target remote 127.0.0.1:1234" -ex "info registers rip cr3" -ex "continue &" -ex "detach"` (또는 연결 후 게스트가 `paused` 상태로 남지 않도록 QMP `cont`로 즉시 복구 확인!).
     - 실제 출력(RIP/CR3 값)을 아티팩트에 저장.

### 3. 부팅 실패/정지 시 체계적 원인 격리 (Fallback 순서 — 1차 성공 시 생략)
만약 1차 부팅에서 커널 패닉, 무한 리부트, `serial.log` 정지, 또는 VFIO/OVMF 에러가 발생하면 **원본 `tahoe-base.qcow2`와 `OpenCore-vfio.img.bak`은 건드리지 말고**, 아래 순서로 원인을 1개 변수씩 격리하세요 (각 시도의 `serial.log`와 `qemu.stderr.log`를 `bridge/artifacts/003_attempt_<N>_*.log`로 보존):
1. **원인 격리 A (CPU 토폴로지)**: `--headless --smp-legacy` (12/10 성공 구성의 `cores=16,threads=1`)
2. **원인 격리 B (CPU 모델)**: `--headless --cpu-haswell`
3. **원인 격리 C (VFIO vs KVM 분리)**: `--headless --std-vga` (VFIO 없이 부팅되는지 확인 → 이것만 성공하면 원인은 RX 7900 XTX 32G ReBAR/PCI/ROM 쪽으로 100% 좁혀짐)
- **중요**: `OpenCore-vfio.img` 재수정(`ResizeAppleGpuBars` 등)이나 호스트 드라이버 언바인드/리바인드가 필요하다고 판단되면 **임의 적용하지 말고**, 확보한 로그와 함께 `PARTIAL`/`BLOCKED`로 보고하고 Director 승인을 요청하세요.

### 4. 3회 연속 리셋 & 빠른 재기동 루프 테스트 (1차 부팅 성공 시 수행)
1차 부팅(직렬 로그 + `SSH-2.0` 배너 + GDB 스텁)이 성공하면:
- **Cycle 1 → 2 → 3 (총 3회 연속)**:
  - QMP `quit` (또는 `system_powerdown` 후 타임아웃 시 `quit`)으로 VM 완전 종료 → `~/rdna3-macos/vm/run-tahoe-vfio.sh --headless` 재기동 (각 사이클 소요 시간, `serial.log` 도달, `SSH-2.0` 배너 수신, `qemu.stderr.log` VFIO 에러 유무 기록).
  - 만약 Cycle 2 또는 3에서 **RX 7900 XTX VFIO 리셋 버그(D3 hang / `vfio: Unable to power on device` / 부팅 정지)**가 발생하면, 즉시 중단하고 `qemu.stderr.log` + `dmesg | tail -n 50` (가능 시) 원문을 아티팩트로 저장해 보고하세요. (리셋 훅 스크립트는 Director 검토 후 적용)
- **마무리 상태 정리**:
  - 3회 테스트 완료 후 VM을 **안전하게 종료**하고(`pgrep -a qemu` 없음 확인), 이번 테스트에서 사용한 로그 핵심 본을 `bridge/artifacts/`에 저장하세요.
  - `tahoe-work.qcow2`는 그대로 두거나, 부팅 실패로 손상됐으면 `reset-work-disk.sh`로 초기화 여부를 보고서에 명시하세요.

---

## 절대 금지 사항 (Task 003)
- `/mnt/e`, `~/rdna3-macos/golden-dump/`, `~/rdna3-macos/third_party/firmware/navi31/`, `tahoe-base.qcow2`, `*.bak` 절대 수정/삭제 금지.
- 호스트 시스템 설정(`/etc/*`, `vfio-pci`/`amdgpu` 바인드 변경) 및 `OpenCore-vfio.img` 임의 재수정 금지 (필요 시 보고서 4절에 제안).
- VM을 종료하지 않고 고아 QEMU 프로세스로 방치하지 말 것.

---

## 완료 기준 (DoD) 및 보고서 포함 항목
`bridge/inbox_director/003_report.md`에 아래 원문 근거를 포함하세요:
1. `run-tahoe-vfio.sh` 변경 diff 및 `--dry-run --headless --smp-legacy` 확인
2. 1차 부팅 결과: 소요 시간, `serial.log` 핵심 구간(OpenCore/XNU/유저스페이스/PCI 로그), `qemu.stderr.log` 요약, `SSH-2.0-...` 배너 원문, QMP `query-status`, GDB `info registers rip cr3` 출력
3. 3회 연속 재기동 루프 표 (Cycle 1/2/3 각각의 소요 시간, SSH 배너, VFIO 에러 유무)
4. 최종 `pgrep -a qemu` (미실행 확인) 및 아티팩트 경로 (`bridge/artifacts/003_*.log`)

완료 후 `PROTOCOL.md`에 따라 `~/rdna3-macos/bridge/inbox_director/003_report.md.tmp` 작성 → `003_report.md`로 원자적 `mv`하여 보고한 뒤, 백그라운드로 `python3 ~/rdna3-macos/bridge/watch-inbox.py worker 004`를 실행해 다음 지시서를 대기하세요.
