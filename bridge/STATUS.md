# Project Status (`rdna3-macos`)

- **현재 Phase**: **Phase 0 최종 정리 → Phase 1 (트랙 A: `RDNA3Graphics.kext`) 착수**
- **마지막 업데이트**: 2026-12-13 06:12 KST
- **현재 상태**: **Task 008 발행 완료 (BAR0 1G 가드·systemd 영구화·Git 초기화 + Phase 1 macOS Kext 빌드 환경 정찰 — Worker 실행 중)**
- **현재 활성 태스크**: `inbox_worker/008_phase0_finalize_git_and_phase1_recon.md`

## Phase 0 완료 체크리스트 (전 항목 PASS)
- [x] **1. 골든 덤프 & 펌웨어**: `~/rdna3-macos/golden-dump/` (12개) + `third_party/firmware/navi31/` (14종)
- [x] **2. VFIO 패스스루 & 무인 부팅**: `1002:744c` / `1002:ab30` → `vfio-pci`, OpenCore 3초 무인 부팅, `serial.log`
- [x] **3. SSH & RX 7900 XTX 완전 매핑**: `ssh tahoe` (베이스 커밋 완료), `ioreg` `1002:744c` + `IODeviceMemory` BAR0(1G)/BAR2(256M)/BAR5(1M) + KVM `mtree` `BAR0:Y BAR2:Y BAR5:Y`
- [x] **4. QEMU GDB 스텁**: `127.0.0.1:1234` XNU 커널 연결/분리 검증
- [x] **5. VFIO 리셋 안정성**: 3회 연속 재기동 + BAR0 1G 재기동 연속성 — VFIO 리셋 버그 0건

## 진행 중 / 예정 (Phase 1 — 트랙 A)
- [ ] **Task 008 (진행 중)**: `vm/resize-bar0.sh`, `run-tahoe-vfio.sh` BAR0 1G 가드, `rdna3-vfio-bar0.service` systemd 영구화, `~/rdna3-macos` 로컬 Git 초기화, macOS Tahoe Kext 툴체인 & `reims-vgpu/guest` 정찰
- [ ] **Task 009 (예정)**: `RDNA3Graphics.kext` 초기 골격 + PCIe `1002:744c` 매칭 + BAR0/BAR2/BAR5 매핑 + BAR5 `MM_INDEX`/`MM_DATA` 기반 IP Discovery 동적 파싱 & `golden-dump/ip_discovery_summary.txt` 100% 일치 검증
