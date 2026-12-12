# Task 005: OpenCore 무인 부팅 설정, `opencore-*.txt` GOP 로그 회수 및 QMP `query-pci` 확인

- **Phase**: Phase 0 (마무리 사전 작업 — SSH 세팅 직전)
- **우선순위**: 높음
- **참조 문서**:
  - `~/rdna3-macos/bridge/PROTOCOL.md`
  - `~/rdna3-macos/bridge/STATUS.md`

---

## 이전 보고서 피드백 (Report 004 검토 결과)
`004_report.md`의 1차 부팅 + 3회 연속 재기동(VFIO 리셋 버그 0건, stderr 0줄)을 교차 검증해 **PASS** 판정했습니다. 4절 제안 검토 결과:
1. **OpenCore 피커 무인 부팅 건의**: **채택 (안 A 확장)** — 사용자 승인 완료. Director가 `config.plist`의 `Misc.Security.ScanPolicy=0`을 직접 확인했으며, FAT16(`QEMU VVFAT`)이 1번으로 잡히는 원인이므로 `ScanPolicy=769 (0x301: FILE_SYSTEM_LOCK | APFS | HFS)` + `HideAuxiliary=True` + `AllowSetDefault=True` + `Timeout=3` 조합으로 `Macintosh HD` 단독 1번 자동 부팅을 적용함.
2. **`OpenCore-vfio.img`의 `opencore-*.txt` 로그 회수 건의**: **채택** — `Misc.Debug.Target=75` 확인됨. 본 태스크 마운트 시 함께 회수하여 GOP 원인 진단에 활용.
3. **GOP 부재 관찰 (`OCC: Missing compatible GOP` vs `ACPI: VFCT AMD GOP3`)**: **확인 및 분석 대기** — 사용자도 부팅 중 7900 XTX 모니터 응답 없었음을 확인함. 이번 태스크에서 `opencore-*.txt` 로그와 QMP `query-pci` 결과를 확보해 원인을 진단하되, **이번 태스크에서는 `UEFI.Output` / `romfile` 수정은 하지 않음** (SSH 세팅 우선).
4. **`ioreg` 확인**: 사용자 SSH 세팅 완료 직후 진행 예정.
5. **부팅 시간 참고**: 확인 완료.

---

## 작업 목표 (순서대로 수행)

### 1. 권한 스크립트 `bridge/artifacts/005_privileged.sh` 작성 및 실행 (멱등)
비대화형 `sudo` 불가 시 사용자에게 `sudo ~/rdna3-macos/bridge/artifacts/005_privileged.sh` 실행을 안내한 뒤 결과를 검증하세요.
1. `~/rdna3-macos/vm/OpenCore-vfio.img` 파티션 1(FAT16, offset 32256) 마운트 (시작 시 stale loop 정리 + 종료 시 명시적 `cleanup` 및 `losetup -j` 검증, `002_privileged.sh` 개선 패턴 유지).
2. **OpenCore 로그 회수**:
   - 마운트 루트 및 `EFI/` 하위의 `opencore-*.txt` (또는 `*.txt` 로그)를 `~/rdna3-macos/bridge/artifacts/005_opencore_logs/`로 복사하고 소유자를 `imchaewan:imchaewan`으로 변경.
   - *(로그 파일이 너무 많으면 최신 2개 내용을 보고서 요약 대상으로 삼고, 이미지 내 파일 삭제 여부는 건드리지 말 것.)*
3. **`EFI/OC/config.plist` 안전 수정** (`plistlib`, `sort_keys=False`):
   - **주의**: 최초 원본 백업 `EFI/OC/config.plist.bak`은 절대 덮어쓰지 말 것. 이번 수정 직전 사본만 `/tmp` 등에 떠서 `diff -u`를 `bridge/artifacts/005_config_plist.diff`로 저장.
   - 정확히 아래 **4개 필드만** 수정:
     - `Misc -> Boot -> Timeout`: `3` (int)
     - `Misc -> Boot -> HideAuxiliary`: `True` (bool)
     - `Misc -> Security -> AllowSetDefault`: `True` (bool)
     - `Misc -> Security -> ScanPolicy`: `769` (int, `0x301`: `FILE_SYSTEM_LOCK | ALLOW_FS_APFS | ALLOW_FS_HFS`)
   - `Kernel.Add`, `NVRAM.Add`, `Booter`, `PlatformInfo`, `UEFI` 등 다른 섹션은 **절대 변경하지 말 것**.
   - 수정 직후 `plistlib.load()` 검증 및 시맨틱 diff 확인.
4. `umount` + `losetup -d` 완전 해제 확인.

### 2. 무인 부팅 검증 (QMP `send-key` 절대 사용 금지!) + QMP `query-pci` 덤프
- `~/rdna3-macos/vm/run-tahoe-vfio.sh --headless`로 1회 기동 (`serial.log`, `qemu.stderr.log` 초기화).
- **QMP `send-key`를 일절 보내지 않고** 최대 120초 대기하여:
  1. `serial.log`의 OpenCore 메뉴에서 `1. Macintosh HD`가 기본으로 뜨고 3초 후 자동 부팅되는지 확인.
  2. `SSH-2.0-OpenSSH_10.5` 배너가 **무인**으로 수신되는지 확인 (기동→피커→배너 소요 시간 기록).
  3. **QMP `query-pci` 실행**: 전체 JSON을 `bridge/artifacts/005_qmp_query_pci.json`에 저장하고, `vendor=0x1002` (`device=0x744c`, `0xab30`) 엔트리의 `bus`, `slot`, `function`, `regions`(BAR0/BAR2/BAR5 주소·크기·type)를 파싱해 보고서에 요약.
- 검증 완료 후 QMP `quit`으로 **VM을 안전하게 종료** (`pgrep -a qemu-system` 없음 확인 — 사용자가 바로 `--std-vga`로 SSH 세팅할 수 있게 비워둠).

### 3. 회수된 `opencore-*.txt`에서 GOP 관련 단서만 읽기 전용 분석
- `bridge/artifacts/005_opencore_logs/`의 최신 로그에서 `GOP`, `ConOut`, `Display`, `Graphics`, `744C`, `1002`, `PCI`, `Resolution` 관련 핵심 줄을 추출해 보고서 2절/4절에 정리하세요. (설정 변경 금지, 분석만 수행)

---

## 절대 금지 사항
- `/mnt/e`, `golden-dump/`, `third_party/firmware/navi31/`, `tahoe-base.qcow2`, `*.bak`, `EFI/OC/config.plist.bak` 수정/삭제 금지.
- `UEFI.Output` / `romfile` 등 GOP 관련 설정은 이번 태스크에서 임의 수정 금지.
- 고아 QEMU 프로세스 및 잔존 loop 디바이스 방치 금지.

---

## 완료 기준 (DoD)
`bridge/inbox_director/005_report.md`에 아래 원문 근거를 포함하세요:
1. `bridge/artifacts/005_config_plist.diff` 원문 (정확히 4개 필드만 변경 확인)
2. **무인 부팅(send-key 0회)** `serial.log` 피커 구간 + `SSH-2.0-...` 배너 수신 시간 + `qemu.stderr.log` 0줄 확인
3. QMP `query-pci`에서 `1002:744c` 및 `1002:ab30`의 BAR 매핑(주소·크기) 요약 + JSON 경로
4. `opencore-*.txt` 회수 목록 및 GOP 관련 핵심 로그 발췌
5. 최종 `pgrep -a qemu-system` 및 `losetup -a` (OpenCore loop 없음) 확인

완료 후 `PROTOCOL.md`에 따라 `~/rdna3-macos/bridge/inbox_director/005_report.md.tmp` 작성 → `005_report.md`로 원자적 `mv`하여 보고한 뒤, 백그라운드로 `python3 ~/rdna3-macos/bridge/watch-inbox.py worker 006`을 실행해 다음 지시서를 대기하세요.
