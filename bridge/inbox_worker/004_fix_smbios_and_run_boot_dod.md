# Task 004: `-smbios` 수정(안 A) 후 macOS Tahoe VFIO 실부팅 및 Phase 0 DoD 완수

- **Phase**: Phase 0 (Step 7 — Task 003 재실행)
- **우선순위**: 높음
- **참조 문서**:
  - `~/rdna3-macos/bridge/PROTOCOL.md`
  - `~/rdna3-macos/bridge/STATUS.md`
  - `~/rdna3-macos/bridge/inbox_worker/003_tahoe_vfio_boot_and_dod.md` (검증/Fallback/금지 기준 그대로 승계)

---

## 이전 보고서 피드백 (Report 003 검토 결과)
`PROTOCOL.md` 1절에 따라 `003_report.md`를 직접 교차 검증하고 판정했습니다 (지시서 범위 이탈 없이 깔끔하게 블로커를 보고한 점 좋았습니다):
1. **`-smbios` 수정 (안 A: `type=16`, `type=17` 삭제, `type=2`만 유지)**: **채택** — Director가 업스트림 QEMU 10.2.1 에러와 OpenCore `UpdateSMBIOS=True / Create`를 직접 재확인했으며, 기존 `rdna3-linux-setup-guide.md` 기준(`-smbios type=2`)과도 일치함.
2. **`--dry-run`에 `-S -snapshot` 파싱 체크 추가 건의**: **반려(보류)** — `--dry-run`은 포트 점유/프로세스 생성 없이 즉시 종료되는 순수 검사로 유지하는 편이 깔끔함. 본 태스크에서는 `run-tahoe-vfio.sh`에 불필요한 복잡도를 추가하지 말고 바로 실부팅 검증에 집중할 것.
3. **12/10 구성과의 차이 참고**: **확인 완료**.
4. **`journalctl -k`로 `dmesg` 대체**: **채택** — Director가 `adm` 그룹 접근을 직접 확인함. 리셋 테스트에서 `journalctl -k -n 80 --no-pager` 사용 승인.

---

## 작업 목표 (순서대로 수행)

### 1. `~/rdna3-macos/vm/run-tahoe-vfio.sh`에서 `-smbios type=16` / `type=17` 2줄만 삭제
- `-smbios type=2`만 남깁니다.
- `bash -n ~/rdna3-macos/vm/run-tahoe-vfio.sh` 및 `--dry-run --headless` 확인, 변경 diff를 `bridge/artifacts/004_run_script.diff`로 저장.

### 2. macOS Tahoe VFIO 1차 실부팅 및 관측 (`003` 지시서 2절 그대로)
- `rm -f ~/rdna3-macos/vm/serial.log ~/rdna3-macos/vm/qemu.*.log ~/rdna3-macos/vm/monitor.sock`
- 백그라운드로 VM 기동 (`~/rdna3-macos/vm/run-tahoe-vfio.sh --headless > ~/rdna3-macos/vm/qemu.stdout.log 2> ~/rdna3-macos/vm/qemu.stderr.log &`) 후 반드시 `$!`로 QEMU PID 기록 (`003_vmctl.py` 수정본 사용).
- 최대 **180초** 동안 관측:
  1. `serial.log` 진행 확인 (OpenCore → XNU → 유저스페이스/PCI 로그)
  2. `qemu.stderr.log` 에러 확인
  3. 게스트 **`SSH-2.0-...` 배너** 수신 확인 (`127.0.0.1:4445`)
  4. QMP (`127.0.0.1:4444`) `query-status` (`running`) 확인
  5. GDB 스텁 (`127.0.0.1:1234`) 연결 → `info registers rip cr3` 출력 확보 → 즉시 `cont`로 게스트 running 복구 확인

### 3. 부팅 실패/정지 시 체계적 원인 격리 (`003` 지시서 3절 그대로)
1차 부팅 실패 시에만 아래 순서로 격리 (각 시도 로그 `bridge/artifacts/004_attempt_<N>_*.log` 저장):
1. `--headless --smp-legacy`
2. `--headless --cpu-haswell`
3. `--headless --std-vga`
- `OpenCore-vfio.img` 재수정(`ResizeAppleGpuBars` 등)이나 호스트 드라이버 리셋 훅이 필요하면 **임의 적용 금지**, 로그와 함께 `PARTIAL`/`BLOCKED`로 보고할 것.

### 4. 3회 연속 종료/재기동 루프 테스트 (1차 부팅 성공 시)
- Cycle 1 → 2 → 3 연속 실행 (QMP `quit`으로 종료 후 `run-tahoe-vfio.sh --headless` 재기동):
  - 각 사이클 소요 시간, `serial.log` 도달, `SSH-2.0` 배너, `qemu.stderr.log` VFIO 에러 유무, `journalctl -k -n 40 --no-pager` 요약 기록.
  - Cycle 2/3에서 RX 7900 XTX VFIO 리셋 버그 발생 시 즉시 중단하고 에러 원문 보고 (임의 리셋 훅 작성 금지).
- 완료 후 **VM 안전 종료** (`pgrep -a qemu-system` 없음 확인).

---

## 절대 금지 사항
- `/mnt/e`, `golden-dump/`, `third_party/firmware/navi31/`, `tahoe-base.qcow2`, `*.bak` 수정/삭제 금지.
- 호스트 `/etc/*`, 드라이버 바인드, `OpenCore-vfio.img` 임의 수정 금지.
- 고아 QEMU 프로세스 방치 금지.

---

## 완료 기준 (DoD)
`bridge/inbox_director/004_report.md`에 아래 원문 근거를 포함하세요:
1. `004_run_script.diff` 및 `--dry-run --headless` 확인
2. 1차 부팅 결과: 소요 시간, `serial.log` 핵심 구간, `qemu.stderr.log`, `SSH-2.0-...` 배너 원문, QMP `query-status`, GDB `info registers rip cr3` 출력
3. 3회 연속 재기동 루프 표 (Cycle 1/2/3 소요 시간, SSH 배너, VFIO 에러 유무, `journalctl -k` 확인)
4. 최종 `pgrep -a qemu-system` (미실행 확인) 및 아티팩트 경로 (`bridge/artifacts/004_*`)

완료 후 `PROTOCOL.md`에 따라 `~/rdna3-macos/bridge/inbox_director/004_report.md.tmp` 작성 → `004_report.md`로 원자적 `mv`하여 보고한 뒤, 백그라운드로 `python3 ~/rdna3-macos/bridge/watch-inbox.py worker 005`를 실행해 다음 지시서를 대기하세요.
