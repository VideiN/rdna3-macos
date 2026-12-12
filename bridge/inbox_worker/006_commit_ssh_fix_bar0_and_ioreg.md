# Task 006: SSH 베이스 커밋 + BAR0(32G) 매핑/GOP 원인 확정·복구 + `ssh tahoe` `ioreg` 최종 검증

- **Phase**: Phase 0 (최종 마무리)
- **우선순위**: 최우선
- **참조 문서**:
  - `~/rdna3-macos/bridge/PROTOCOL.md`
  - `~/rdna3-macos/bridge/STATUS.md`

---

## 이전 보고서 피드백 (Report 005 검토 결과)
`005_report.md`와 `005_config_plist.diff`, `005_qmp_query_pci.json`을 교차 검증해 **PASS** 판정했습니다. 특히 QMP `query-pci`로 **RX 7900 XTX BAR0(32G) 미매핑(`0x8012400000000000`)**을 Phase 0 단계에서 조기 발견한 것은 매우 큰 성과입니다.
1. **BAR0(32G) 진단 및 수정 제안 (4-1)**: **채택** — 본 Task 006에서 (a) 피커 시점 vs macOS 부팅 후 `query-pci` 비교로 OVMF vs XNU 원인을 먼저 100% 분리하고, (b) `host-phys-bits=on` + `pci-hole64-size=128G` + `X-PciMmio64Mb=131072` + `pcie-root-port` `pref64-reserve=64G` (Director가 `pcie-root-port,help`로 존재 확인 완료)를 적용해 검증함.
   - 단, 호스트 `resource0_resize` 또는 `OpenCore-vfio.img` 수정(`ResizeAppleGpuBars`)이 필요해질 경우 **임의 적용 금지**, 증거와 함께 보고하여 승인받을 것.
2. **무인 부팅 시간 재측정 (4-2)**: **채택** — BAR0 수정 전/후 부팅 시간도 함께 기록.
3. **OpenCore 로그 누적 (4-3)**: **보류** — 당장 문제없으므로 이번 태스크에서 건드리지 않음.

## 사전 완료 사항 (Director & 사용자 수행)
- 사용자가 `--std-vga`로 macOS Tahoe 로그인 후 `~/.ssh/id_ed25519.pub` 등록 완료, VM 정상 종료 확인 (`pgrep` 없음).
- Director가 `~/.ssh/config`에 `Host tahoe` (`imchaewan@127.0.0.1:4445`) 설정 및 무비밀번호 SSH 접속(`macOS 26.7.3 Build 25G342`) 검증 완료.

---

## 작업 목표 (순서대로 수행)

### 1. SSH 세팅을 `tahoe-base.qcow2`에 영구 커밋 & 깨끗한 오버레이 재생성
1. `pgrep -a qemu-system` 미실행 확인 및 `qemu-img check ~/rdna3-macos/vm/tahoe-work.qcow2` (오류 0 확인).
2. 베이스 커밋:
   ```bash
   chmod u+w ~/rdna3-macos/vm/tahoe-base.qcow2
   qemu-img commit ~/rdna3-macos/vm/tahoe-work.qcow2
   chmod 444 ~/rdna3-macos/vm/tahoe-base.qcow2
   qemu-img check ~/rdna3-macos/vm/tahoe-base.qcow2
   ~/rdna3-macos/vm/reset-work-disk.sh
   ```
   *(이후 부팅에서 `ssh tahoe`가 여전히 무비밀번호로 동작하는지 확인하여 커밋 무결성을 최종 검증함.)*

### 2. [Baseline 진단] 수정 전 피커 시점 vs macOS 부팅 후 `query-pci` 및 `ioreg` 비교
현재 `run-tahoe-vfio.sh --headless` 그대로 1회 기동하여 원인을 **OVMF vs macOS XNU**로 정확히 분리합니다:
1. **피커 시점 스냅샷 (macOS 진입 전)**:
   - `serial.log`에 `OpenCore Boot Menu`가 찍히는 즉시 QMP `stop` → QMP `query-pci`, HMP `info pci`, HMP `info mtree -f`를 `bridge/artifacts/006_before_picker_*.{json,txt}`에 저장 → 즉시 QMP `cont`로 부팅 재개.
2. **macOS 부팅 완료 후 스냅샷 (`ssh tahoe` 사용)**:
   - `ssh -o BatchMode=yes tahoe "whoami && sw_vers"` 실행 (커밋 후 `ssh tahoe` 동작 검증!).
   - QMP `query-pci` + HMP `info mtree -f`를 `bridge/artifacts/006_before_macos_*.{json,txt}`에 저장.
   - macOS 내부에서 PCI/GPU 인식 수집:
     - `ssh tahoe "ioreg -l -w0 | grep -i -E '744c|e471|1002|ab30|assigned-addresses|ATY|AMDRadeon'"` → `bridge/artifacts/006_before_ioreg_grep.txt`
     - `ssh tahoe "ioreg -p IODeviceTree -l -w0"` 전체 저장 → `bridge/artifacts/006_before_iodt.txt` (이 중 `1002:744c` / `pcie` / `PXSX` / `assigned-addresses` / `reg` 노드 발췌)
     - `ssh tahoe "system_profiler SPDisplaysDataType"` → `bridge/artifacts/006_before_spdisplays.txt`
3. QMP `quit`으로 VM 종료.

### 3. [수정 시도 1] QEMU 64-bit 주소 공간 & Root Port `pref64-reserve` 확장
`run-tahoe-vfio.sh` 변경 전 사본을 `bridge/artifacts/006_run-tahoe-vfio.sh.before`에 보존한 뒤, 아래 3곳을 수정 (`006_run_script.diff` 저장):
1. `CPU` 문자열에 `,host-phys-bits=on` 추가 (`phys-bits` 40 → 호스트 48비트 확장).
2. `-global q35-pcihost.pci-hole64-size=128G` 및 `-fw_cfg name=opt/ovmf/X-PciMmio64Mb,string=131072` (64G → 128G).
3. `-device pcie-root-port,id=pcie.1,bus=pcie.0,addr=0x1,slot=1,chassis=1,multifunction=on,pref64-reserve=64G`

수정 후 `bash -n` + `--dry-run --headless` 확인 → VFIO 부팅하여 2절과 동일하게 수집:
- **피커 시점** QMP `query-pci` + HMP `info pci` + `info mtree -f` (`006_after_picker_*`)
- **macOS 부팅 후** QMP `query-pci` + HMP `info mtree -f` (`006_after_macos_*`)
- `serial.log`의 `GOP` / `ConOut` / `VFCT` / `PCI configuration` 줄 및 부팅 소요 시간 (`006_after_serial.log`)
- `ssh tahoe`로 `ioreg` (`1002:744c`, `1002:ab30`, `assigned-addresses`, `IODeviceTree` GPU 노드) 및 `system_profiler SPDisplaysDataType` (`006_after_ioreg_*.txt`, `006_after_spdisplays.txt`)
- 검증 후 QMP `quit`으로 VM 안전 종료 (`pgrep -a qemu-system` 없음 확인).

### 4. 만약 시도 1 후에도 BAR0가 미매핑인 경우의 분기 규칙 (임의 변경 금지!)
- **Case A (피커 시점 BAR0 정상 매핑 + GOP 정상인데, macOS 부팅 후에만 미매핑/깨짐)**:
  - 원인은 macOS `IOPCIFamily`의 32G ReBAR 제약으로 확정됨. `OpenCore-vfio.img` 수정(`ResizeAppleGpuBars`)이나 호스트 `resource0_resize`를 **임의 적용하지 말고**, 확보한 피커 vs macOS 증거와 함께 `PARTIAL`로 보고할 것.
- **Case B (피커 시점부터 여전히 BAR0 미매핑)**:
  - `-debugcon file:$VM_DIR/ovmf-debug.log -global isa-debugcon.iobase=0x402`를 임시 인자로 붙인 1회 진단 부팅으로 OVMF 디버그 로그 출력 여부를 확인하고, `/usr/share/OVMF/`의 시스템 OVMF 파일 목록만 조사해 함께 `PARTIAL`로 보고할 것 (`OVMF_CODE.fd` 덮어쓰기 금지).

---

## 절대 금지 사항
- `/mnt/e`, `golden-dump/`, `third_party/firmware/navi31/`, `*.bak` 수정/삭제 금지.
- `OpenCore-vfio.img`, `OVMF_CODE.fd`, 호스트 `/sys/bus/pci/.../resource0_resize` 임의 수정 금지.
- 고아 QEMU 프로세스 방치 금지.

---

## 완료 기준 (DoD)
`bridge/inbox_director/006_report.md`에 아래 원문 근거를 포함하세요:
1. `tahoe-base.qcow2` 커밋 + `qemu-img check` + `reset-work-disk.sh` 후 `ssh tahoe` 무비밀번호 접속 원문 출력
2. `006_run_script.diff` 원문
3. **4지점 BAR0/BAR2/BAR5 + 브리지 창 + KVM `mtree` 비교 표**:
   - (1) 수정 전 피커 시점 / (2) 수정 전 macOS 부팅 후 / (3) 수정 후 피커 시점 / (4) 수정 후 macOS 부팅 후
4. `serial.log`의 GOP / `OCC: Missing compatible GOP` 변화 여부 및 부팅 시간 변화
5. `ssh tahoe`에서 수집한 **`ioreg` RX 7900 XTX (`1002:744c`, `1da2:e471`, `assigned-addresses`) 및 `system_profiler SPDisplaysDataType`** 핵심 원문
6. 최종 `pgrep -a qemu-system` (미실행) 및 아티팩트 목록 (`bridge/artifacts/006_*`)

완료 후 `PROTOCOL.md`에 따라 `~/rdna3-macos/bridge/inbox_director/006_report.md.tmp` 작성 → `006_report.md`로 원자적 `mv`하여 보고한 뒤, 백그라운드로 `python3 ~/rdna3-macos/bridge/watch-inbox.py worker 007`을 실행해 다음 지시서를 대기하세요.
