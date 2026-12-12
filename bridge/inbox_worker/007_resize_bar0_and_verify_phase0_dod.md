# Task 007: 호스트 `resource0_resize` (1GB → 폴백 256MB) 적용 및 macOS `BAR0` 매핑 최종 검증 (Phase 0 완료)

- **Phase**: Phase 0 (최종 마무리)
- **우선순위**: 최우선
- **참조 문서**:
  - `~/rdna3-macos/bridge/PROTOCOL.md`
  - `~/rdna3-macos/bridge/STATUS.md`

---

## 이전 보고서 피드백 (Report 006 검토 결과)
`006_report.md`와 4지점 QMP `query-pci` JSON, `ioreg` 결과를 직접 교차 검증했습니다. 피커/macOS 분리 진단으로 원인을 **Case A (macOS `IOPCIFamily`의 4GB 이상 BAR 사이징 한계)**로 100% 확정한 점과, `tahoe-base.qcow2` SSH 커밋 + `ioreg` RX 7900 XTX(`1002:744c` rev `c8`, `1da2:e471`, PCIe Gen4 x16) 인식 검증 모두 **PASS**입니다.
1. **4-1 해결안 (안 B: 호스트 `resource0_resize`)**: **채택 (사용자 승인 완료)** — Director가 `golden-dump/pci_detail_7900xtx.txt`와 `/sys/bus/pci/devices/0000:03:00.0/resource0_resize` (`0xff00` = 256MB~32GB 지원)를 직접 확인함. Phase 1~5 설계서상 IP Discovery는 BAR5 `MM_INDEX`/`MM_DATA` 간접 접근, 대용량 VRAM 전송은 SDMA 6.0을 사용하므로 `1GB(10)` 또는 `256MB(8)` BAR0로 전혀 지장 없음.
2. **4-2 GOP 부재 분석**: **확인 완료 (보류)** — 이번 Task 007에서 BAR0 리사이즈 후 GOP 상태 변화만 관측하고, `UEFI.Output` / `OpenCore-vfio.img` 수정은 이번 태스크에서 하지 않음.
3. **4-3 정정 보고**: 투명한 자가 정정 확인 완료.
4. **4-4 `run-tahoe-vfio.sh` 수정 시도 1 유지 여부**: **유지** — 부작용 0이므로 변수 분리를 위해 이번 테스트에서 그대로 유지함.

---

## 작업 목표 (순서대로 수행)

### 1. 권한 스크립트 `bridge/artifacts/007_privileged.sh` 작성 및 실행 (멱등)
- 인자: `<size_exp>` (기본값 `10` = `1GB`, 허용값 `8` = `256MB`, `9` = `512MB`, `10` = `1GB`, `11` = `2GB`, `15` = `32GB` 원복용).
- 동작 순서 (반드시 `amdgpu`가 아닌 `vfio-pci`만 언바인드→리사이즈→재바인드):
  1. `pgrep -a qemu-system`이 실행 중이면 즉시 중단 (안전 체크).
  2. `0000:03:00.0`이 `vfio-pci`에 바인딩되어 있으면 언바인드 (`/sys/bus/pci/drivers/vfio-pci/unbind`).
  3. `echo "$SIZE_EXP" > /sys/bus/pci/devices/0000:03:00.0/resource0_resize`
     *(참고: 만약 `0000:03:00.0`만 언바인드한 상태에서 `-EBUSY`가 나면 `0000:03:00.1`도 함께 언바인드 후 리사이즈하고 둘 다 `vfio-pci`로 재바인드할 것.)*
  4. `0000:03:00.0` (및 언바인드했다면 `0000:03:00.1`)을 `vfio-pci`에 재바인드 (`/sys/bus/pci/drivers/vfio-pci/bind`).
  5. `udevadm trigger --subsystem-match=vfio` 실행하여 `/dev/vfio/16`, `/dev/vfio/17` 권한이 `root:kvm 0660`으로 유지되는지 검증.
  6. 검증 출력:
     - `lspci -vvv -s 0000:03:00.0 | grep -E 'Region [025]|Resizable BAR|BAR 0:|Kernel driver'`
     - `ls -la /dev/vfio/`
- 비대화형 `sudo` 불가 시 사용자에게 `sudo ~/rdna3-macos/bridge/artifacts/007_privileged.sh 10` 실행을 안내한 뒤 결과를 검증하세요.

### 2. `1GB (10)` BAR0로 macOS Tahoe VFIO 실부팅 및 검증
- `~/rdna3-macos/vm/run-tahoe-vfio.sh --headless`로 무인 부팅 (`send-key` 0회):
  1. `ssh -o BatchMode=yes tahoe "whoami && sw_vers"` 확인.
  2. **QMP `query-pci` + HMP `info pci` + HMP `info mtree -f`** 저장 (`bridge/artifacts/007_bar1g_macos_*.{json,txt}`):
     - **`1002:744c` BAR0가 정상 주소(예: 4G 이상 64-bit 또는 32-bit 유효 주소, 크기 `0x40000000` = 1 GiB)에 매핑**되고, **`info mtree -f` KVM flat view에 `BAR 0`가 존재(`BAR0:Y`)**하는지 확인!
  3. **macOS 내부 `ioreg` 확인**:
     - `ssh tahoe "ioreg -p IODeviceTree -l -w0"` → `bridge/artifacts/007_bar1g_iodt.txt` 저장, `S00@0` (`1002:744c`)의 `reg` 및 `assigned-addresses` 디코드 결과 확인 (**오프셋 `0x10` BAR0가 정상 존재하고 `0x14` 오인 쓰레기가 사라졌는지!**)
     - `ssh tahoe "system_profiler SPDisplaysDataType"` → `bridge/artifacts/007_bar1g_spdisplays.txt`
  4. `serial.log`에서 `OCC: Missing compatible GOP` 변화 여부 및 부팅 시간 확인 (`bridge/artifacts/007_bar1g_serial.log`), `qemu.stderr.log` 0줄 확인.
- **폴백 (`256MB (8)`)**: 만약 `1GB (10)`에서도 macOS `IOPCIFamily`가 BAR0를 매핑하지 못하거나 `0x10`이 누락되면, QMP `quit`으로 VM 종료 후 사용자에게 `sudo ~/rdna3-macos/bridge/artifacts/007_privileged.sh 8` 실행을 요청하여 `256MB (8)`로 동일 검증(`007_bar256m_*`)을 수행하세요.

### 3. 재기동 1회 연속성 검증 (BAR0 매핑 성공 시)
- QMP `quit`으로 VM 종료 → 호스트 `lspci -vvv -s 0000:03:00.0`에서 BAR0 크기가 유지되는지 확인 → `run-tahoe-vfio.sh --headless` 1회 재기동 → `ssh tahoe` + QMP `query-pci`에서 BAR0 매핑이 재기동 후에도 그대로 유지되고 `journalctl -k`에 VFIO 에러가 없는지 확인.
- 최종적으로 QMP `quit`으로 VM 안전 종료 (`pgrep -a qemu-system` 없음 확인).

---

## 절대 금지 사항
- `/mnt/e`, `golden-dump/`, `third_party/firmware/navi31/`, `tahoe-base.qcow2`, `*.bak`, `OpenCore-vfio.img` 수정/삭제 금지.
- `amdgpu` 드라이버로 바인드 금지 (`vfio-pci`만 사용).
- `/etc/systemd/` 등 영구 부팅 자동화 서비스는 이번 태스크에서 임의 생성 금지 (성공 확인 후 보고서 4절에서 영구화 방안 제안).
- 고아 QEMU 프로세스 방치 금지.

---

## 완료 기준 (DoD)
`bridge/inbox_director/007_report.md`에 아래 원문 근거를 포함하세요:
1. 호스트 `lspci -vvv -s 0000:03:00.0` BAR0 리사이즈 후 출력 + `ls -la /dev/vfio/` (`root:kvm 0660`)
2. macOS 부팅 후 **QMP `query-pci` + 브리지 창 + KVM `info mtree -f`** 표 (`BAR0:Y`, `BAR2:Y`, `BAR5:Y` 확인)
3. `ssh tahoe` **`ioreg` `S00@0` (`1002:744c`)의 `reg` & `assigned-addresses` 디코드 원문** (`0x10` BAR0 정상 매핑 확인) + `system_profiler SPDisplaysDataType`
4. `serial.log` GOP 줄 변화 여부 + 부팅 시간 + `qemu.stderr.log`
5. 재기동 1회 연속성 검증 결과 + `journalctl -k` + 최종 `pgrep -a qemu-system` (미실행)

완료 후 `PROTOCOL.md`에 따라 `~/rdna3-macos/bridge/inbox_director/007_report.md.tmp` 작성 → `007_report.md`로 원자적 `mv`하여 보고한 뒤, 백그라운드로 `python3 ~/rdna3-macos/bridge/watch-inbox.py worker 008`을 실행해 다음 지시서를 대기하세요.
