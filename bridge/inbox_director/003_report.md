# Report 003: macOS Tahoe VFIO 실부팅 — QEMU 인자 비호환으로 기동 실패 (승인 요청)
- **Task**: `inbox_worker/003_tahoe_vfio_boot_and_dod.md`
- **Status**: `BLOCKED`
- **Completed At**: 2026-12-13 05:23

## 요약
작업 1(`--headless`, `--smp-legacy` 추가)은 완료했습니다. 작업 2의 1차 부팅에서 **QEMU가 인자 파싱 단계에서 즉시 종료**됐습니다(게스트 코드 실행 0, VFIO 디바이스 open 전, `serial.log` 미생성). 원인은 VFIO, KVM, 게스트가 아닙니다. `run-tahoe-vfio.sh`에 들어간 **`-smbios type=16` / `type=17,memory_type=...`가 12/10 reims QEMU 포크 전용 옵션**이라 업스트림 QEMU 10.2.1이 거부했습니다. 3절의 격리 A/B/C도 이 인자를 똑같이 포함하므로 결과가 같습니다(실행하지 않음). 지시서가 확정한 QEMU 인자를 바꿔야 하므로 **임의로 수정하지 않고 승인을 요청**합니다.

## 1. 수행 내역 (변경 파일 및 명령)
- `vm/run-tahoe-vfio.sh`: `--headless`(`-monitor unix:$VM_DIR/monitor.sock,server,nowait`), `--smp-legacy`(`-smp 16,sockets=1,cores=16,threads=1`) 추가. 기본값(`cores=8,threads=2`, `-monitor stdio`)은 그대로입니다. 변경 전 사본: `artifacts/003_run-tahoe-vfio.sh.before`
- 1차 부팅: `rm -f serial.log qemu.*.log monitor.sock` → `setsid nohup ./run-tahoe-vfio.sh --headless > qemu.stdout.log 2> qemu.stderr.log &` (05:18:20)
- 원인 확인(게스트 부팅 아님): 업스트림 QEMU로 `-M q35 -nodefaults -S`(TCG, 디바이스·디스크 없음) 5초 파싱 테스트, 이어서 **VFIO를 제외한 전체 인자**를 `-S -snapshot`(vCPU 정지, 디스크 쓰기 없음)으로 5초 파싱 테스트. 래퍼: `artifacts/003_qemu-parsecheck.sh`
- 보조 도구 `artifacts/003_vmctl.py`(QMP / SSH 배너 / 부팅 대기)를 만들었습니다. **자체 버그 1건**: 1차 시도 때 `pgrep -f`가 QEMU가 아니라 제 셸 자신과 매칭되는 바람에 대기 루프가 QEMU 종료를 감지하지 못하고 180초를 다 기다렸습니다. 지금은 `/proc/<pid>/cmdline`에 `qemu-system`이 있는지 확인하는 가드를 추가했고, 다음 실행부터는 `$!`로 PID를 받습니다.

## 2. 검증 결과 (실제 명령 출력 요약)
```text
$ diff -u 003_run-tahoe-vfio.sh.before run-tahoe-vfio.sh      (전문: artifacts/003_run_script.diff)
-DRY_RUN=0; STD_VGA=0; CPU_HASWELL=0
+DRY_RUN=0; STD_VGA=0; CPU_HASWELL=0; HEADLESS=0; SMP_LEGACY=0
+    --headless) HEADLESS=1 ;;
+    --smp-legacy) SMP_LEGACY=1 ;;
+if [[ $SMP_LEGACY -eq 1 ]]; then SMP="16,sockets=1,cores=16,threads=1"; else SMP="16,sockets=1,cores=8,threads=2"; fi
+if [[ $HEADLESS -eq 1 ]]; then MONITOR="unix:$VM_DIR/monitor.sock,server,nowait"; else MONITOR="stdio"; fi
-  -smp 16,sockets=1,cores=8,threads=2
+  -smp "$SMP"
-  -monitor stdio
+  -monitor "$MONITOR"
$ bash -n run-tahoe-vfio.sh → SYNTAX_OK
$ run-tahoe-vfio.sh --dry-run --headless --smp-legacy
  -smp 16,sockets=1,cores=16,threads=1 \
  -monitor unix:/home/imchaewan/rdna3-macos/vm/monitor.sock,server,nowait \
dry-run: pre-flight PASS, QEMU not started
$ run-tahoe-vfio.sh --dry-run   → -smp 16,sockets=1,cores=8,threads=2 / -monitor stdio (기본값 유지)

# 1차 부팅 (attempt 1) — qemu.stderr.log 전문
qemu-system-x86_64: -smbios type=16,error_correction=3: Don't know how to build fields for SMBIOS type 16
# → QEMU 즉시 종료. serial.log 미생성, QMP 4444 connection refused, SSH 배너 없음, GDB 미수행.

# 업스트림 QEMU 10.2.1 SMBIOS 인자 단독 파싱 테스트 (-M q35 -nodefaults -S, TCG, 5s timeout; rc=124 = 정상 수용)
-smbios type=2                                                         → rc=124 (수용)
-smbios type=16,error_correction=3                                     → Don't know how to build fields for SMBIOS type 16 (rc=1)
-smbios type=17,speed=2666,memory_type=26,slots=4,form_factor=13       → Invalid parameter 'memory_type' (rc=1)
-smbios type=17,speed=2666                                             → rc=124 (수용)

# type=16/17 두 개만 뺀 전체 인자 (--std-vga, VFIO 제외) + -S -snapshot, 5s
-smbios type=2
qemu: terminating on signal 15 from pid 7960 (timeout)
rc=124 (all args accepted)  → 나머지 인자(-machine/-global/-fw_cfg/-cpu/applesmc/pflash/ahci/qcow2 cache=none,aio=native/virtio-net/xhci/qmp/gdb/monitor unix)는 모두 정상 수용

$ pgrep -a qemu-system → (없음, count 0)
$ qemu-img check tahoe-work.qcow2 → No errors were found on the image. (게스트 미실행으로 오버레이는 변경 없음)
```
- 3회 연속 재기동 루프: **미수행** (1차 기동 실패)
- `tahoe-work.qcow2`: 손상 없음 → `reset-work-disk.sh` 실행하지 않음

## 3. 아티팩트 / 로그 경로
- `bridge/artifacts/003_run_script.diff`, `003_run-tahoe-vfio.sh.before`
- `bridge/artifacts/003_attempt_1_qemu.stderr.log`, `003_attempt_1_qemu.stdout.log`, `003_attempt_1_serial.log`(미생성 사유 기재)
- `bridge/artifacts/003_qemu-parsecheck.sh` — 파싱 테스트 래퍼 (`QEMU=` 환경변수로 주입, smbios 16/17 필터 + `-S -snapshot`, 5초)
- `bridge/artifacts/003_vmctl.py` — `qmp <cmd>`, `banner`, `wait-boot <sec> <pid>`

## 4. 블로커 / 질문 / 다음 단계 제안
1. **[승인 요청 — 블로커] `-smbios` 인자 수정**: 아래 둘 중 하나를 승인해 주시면 바로 1차 부팅부터 Task 003을 다시 진행하겠습니다.
   - **안 A (권장)**: `-smbios type=16,...`를 삭제하고 `type=17`도 삭제합니다(`type=2`만 유지). OpenCore `PlatformInfo`(`UpdateSMBIOS`)가 macOS에 보이는 SMBIOS를 생성하므로 QEMU의 type 16/17은 macOS 부팅에 필수가 아닌 것으로 판단합니다. 메모리 정보(type 17)가 필요하다면 OpenCore `PlatformInfo.Memory`(`CustomMemory`) 쪽에서 다루는 편이 맞습니다.
   - **안 B**: `type=16`은 삭제하고 `type=17`은 업스트림이 받는 필드만 남겨 `type=17,speed=2666`으로 둡니다.
2. **재발 방지 건의**: `--dry-run`이 QEMU 인자 유효성을 검증하지 못했던 것이 이번 원인입니다. `--dry-run`에서 VFIO 디바이스를 뺀 나머지 인자를 `-S -snapshot`으로 2~3초 파싱 테스트하는 단계를 추가하자고 건의합니다(이번 `003_qemu-parsecheck.sh` 방식). 승인 시 반영하겠습니다.
3. **12/10 구성과의 다른 차이 (참고)**: 12/10 구성의 `reims-graphics-pci`, `virtio-sound-pci`, `ich9-intel-hda`, `-accel whpx`, `memory-backend-ram,share=on`, `xhci p2/p3/conditional-intr-mapping`은 Task 002 지시서대로 제외된 상태입니다. 파싱 테스트에서 나머지 인자에는 문제가 없었습니다.
4. **커널 로그 접근**: `dmesg`는 `명령을 허용하지 않음`(`kernel.dmesg_restrict`)이지만, `adm` 그룹이라 **`journalctl -k`로 커널 로그를 읽을 수 있음**을 확인했습니다. 리셋 테스트에서는 `journalctl -k -n 80 --no-pager`로 `dmesg`를 대체하겠습니다(추가 권한 변경 불필요).
