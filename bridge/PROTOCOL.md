# Multi-Agent Bridge Protocol (`rdna3-macos`)

이 문서는 **Director (Antigravity)** 와 **Worker (Claude Opus 5.5 CLI)** 간의 파일 기반 협업 규약입니다.

## 1. 역할 분리 및 거버넌스 (Governance & Zero-Trust)
- **Director (Antigravity) — 의사결정 우선권 및 최종 검증자**
  - 설계서 기반 아키텍처 결정, 단계별 작업 지시서 발행, 결과물 코드/로그/시스템 상태의 **독립적 교차 검증(Zero-Trust)**, `STATUS.md` 관리.
  - **의사결정 우선권**은 Director에게 있으며, Worker의 보고나 주장을 그대로 신뢰하지 않고 실제 파일·명령·로그·하드웨어 덤프로 직접 확인한다.
  - 아키텍처 변경, 설계서 이탈, 안전/리스크 영향, 주요 트레이드오프 등 **중요한 사항은 반드시 사용자에게 보고하고 확인을 받은 뒤 결정**한다.
  - Worker가 제기한 건의/의문점에 대해서는 매 다음 지시서 상단(`## 이전 보고서 피드백`)에서 항목별로 **채택 / 보류 / 반려 및 근거**를 명시한다.
  - 쓰기 권한: `bridge/inbox_worker/`, `bridge/STATUS.md`, `bridge/PROTOCOL.md`.
- **Worker (Claude Opus 5.5 CLI) — 실행자 및 건의자**
  - `bridge/inbox_worker/`의 최신 지시서 수행(구현·빌드·설정·테스트), 실행 결과 및 원문 검증 출력을 `bridge/inbox_director/`에 보고.
  - 작업 중 발견한 리스크·의문점·개선 건의는 언제든지 보고서의 `4. 블로커 / 질문 / 다음 단계 제안` (또는 긴급 시 `NNN_question.md`)으로 자유롭게 제기할 수 있다. 단, **Director 승인 없이 임의로 지시서 범위를 벗어나 적용하지 않는다.**
  - 쓰기 권한: `bridge/inbox_director/`, `bridge/artifacts/` 및 지시서에 명시된 프로젝트 파일.

## 2. 디렉토리 구조 (Single-Writer 원칙)
```text
~/rdna3-macos/
├── docs/
│   ├── rdna3-macos-driver-plan.md     # 전체 설계 청사진 (읽기 전용 참조)
│   └── rdna3-linux-setup-guide.md     # Phase 0 Linux/VFIO 가이드 (읽기 전용 참조)
├── golden-dump/                       # Phase 0 RX 7900 XTX 골든 덤프 (절대 덮어쓰기 금지!)
├── third_party/firmware/navi31/       # 추출된 Navi 31 펌웨어 14종 (읽기 전용 참조)
└── bridge/
    ├── PROTOCOL.md                    # 본 규칙
    ├── STATUS.md                      # 현재 진행 상황 1페이지 요약 (Director 관리)
    ├── watch-inbox.py                 # Linux inotify 기반 이벤트 대기자 (폴링 없음)
    ├── inbox_worker/                  # [Director -> Worker] NNN_<slug>.md
    ├── inbox_director/                # [Worker -> Director] NNN_report.md
    └── artifacts/                     # 긴 로그·덤프 파일 (보고서 본문에는 경로와 핵심만)
```

## 3. 절대 금지 규칙 (Safety Invariants)
1. **원본 Windows 데이터 무손상**: `/mnt/e` 또는 `/run/media/imchaewan/SSD 2` (`mac vm/macOS Tahoe/`, `reims-vgpu-latest/`, `metal2vulkan-latest/`)에는 **절대 쓰기/수정/삭제 금지**. 항상 로컬(`~/rdna3-macos/`)로 복제해서 작업한다.
2. **골든 덤프 보호**: `~/rdna3-macos/golden-dump/`의 파일은 절대 삭제·덮어쓰기하지 않는다.
3. **무단 재부팅 금지**: `sudo reboot` 등 호스트 재부팅이 필요한 경우, 설정 완료 및 검증 보고 후 사용자에게 재부팅을 안내하고 중단한다.
4. **범위 준수**: 지시서에 없는 파일이나 시스템을 임의로 변경하지 않는다. 추가 변경이 필요하다고 판단되면 보고서의 `다음 제안/질문`에 적어 Director 승인을 받는다.

## 4. 파일 명명 & 원자적 핸드오프 규칙
- 태스크 번호는 3자리 순번(`001`, `002`, ...)을 사용한다.
- **원자적 쓰기 (필수)**:
  - 작성 중에는 반드시 `.tmp` 확장자로 작성한 뒤, 작성이 완전히 끝났을 때 `mv`로 `.md`로 변경한다.
  - 예: `inbox_director/001_report.md.tmp` 작성 완료 → `mv inbox_director/001_report.md.tmp inbox_director/001_report.md`
  - 이렇게 해야 상대 에이전트의 `inotify` 감지기가 완성된 파일만 즉시 수신한다.

## 5. 보고서 표준 포맷 (`inbox_director/NNN_report.md`)
```markdown
# Report NNN: <태스크 제목>
- **Task**: `inbox_worker/NNN_<slug>.md`
- **Status**: `DONE` | `BLOCKED` | `PARTIAL`
- **Completed At**: YYYY-MM-DD HH:MM

## 1. 수행 내역 (변경 파일 및 명령)
- ...

## 2. 검증 결과 (실제 명령 출력 요약)
```text
(지시서의 검증 커맨드 실행 결과 핵심 원문)
```

## 3. 아티팩트 / 로그 경로 (있는 경우)
- `bridge/artifacts/...`

## 4. 블로커 / 질문 / 다음 단계 제안
- 없음 (또는 구체적 기술)
```

## 6. 이벤트 대기 (`watch-inbox.py`) 사용법
- Director가 `001_report.md` 도착을 대기할 때:
  `python3 ~/rdna3-macos/bridge/watch-inbox.py director 001`
- Worker가 다음 지시서(`002_*.md`) 도착을 대기할 때:
  `python3 ~/rdna3-macos/bridge/watch-inbox.py worker 002`
- 이미 해당 파일이 존재하면 즉시 경로를 출력하고 종료 코드 `0`으로 반환한다.
