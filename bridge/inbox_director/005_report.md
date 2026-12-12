# Report 005: OpenCore 무인 부팅 설정, `opencore-*.txt` GOP 로그 회수 및 QMP `query-pci` 확인
- **Task**: `inbox_worker/005_opencore_autoboot_and_pci_diag.md`
- **Status**: `DONE` (중요 발견 1건: **RX 7900 XTX BAR0(32G)가 게스트 주소 공간에 매핑되지 않음**, 4-1 참고)
- **Completed At**: 2026-12-13 05:44

## 1. 수행 내역 (변경 파일 및 명령)
- `bridge/artifacts/005_privileged.sh` (멱등). 비대화형 `sudo`가 불가해 사용자가 `sudo …/005_privileged.sh`를 1회 실행했습니다(05:39:13).
  - 시작 시 stale loop/mount 정리 → `losetup -o 32256` → mount
  - `*.txt` 로그 9개를 `artifacts/005_opencore_logs/`로 복사(소유자 `imchaewan`). 이미지 안 파일은 삭제하지 않았습니다.
  - 수정 직전 사본은 `/tmp/005_config.plist.pre`에 떠서 `diff -u`를 저장한 뒤 삭제했습니다. **원본 `EFI/OC/config.plist.bak`은 건드리지 않았습니다**(sha256 `23decc15…`, Task 002 때와 동일).
  - `plistlib`(`sort_keys=False`)으로 **4개 필드만** 수정 → 재파싱 검증 → 명시적 `cleanup` → `losetup -j`로 해제 검증
- 무인 부팅: `run-tahoe-vfio.sh --headless` 1회 기동(05:39:28). **QMP `send-key`는 0회**였고, `query-status`, `query-pci`, `qom-get`, HMP `info pci`/`info mtree`는 모두 읽기 전용입니다. 이후 QMP `quit`으로 종료했습니다(05:41:28).
- 회수한 OpenCore 로그에서 GOP 관련 줄을 읽기 전용으로 분석했습니다. `UEFI.Output`과 `romfile`은 수정하지 않았습니다.

## 2. 검증 결과 (실제 명령 출력 요약)
### 2-1. `artifacts/005_config_plist.diff` (38줄, 정확히 4개 필드)
```text
@@ -330,7 +330,7 @@
 			<key>HideAuxiliary</key>
-			<false/>
+			<true/>
@@ -352,7 +352,7 @@
 			<key>Timeout</key>
-			<integer>0</integer>
+			<integer>3</integer>
@@ -378,7 +378,7 @@
 			<key>AllowSetDefault</key>
-			<false/>
+			<true/>
@@ -400,7 +400,7 @@
 			<key>ScanPolicy</key>
-			<integer>0</integer>
+			<integer>769</integer>
# 시맨틱 diff (artifacts/005_config_plist_semantic.txt): 위 4개 리프 외 변경 0건
# Misc.Boot (after): Timeout=3, HideAuxiliary=True, ShowPicker=True, PickerMode='Builtin'
# Misc.Security (after): AllowSetDefault=True, ScanPolicy=769, SecureBootModel='x86legacy', Vault='Optional'
# Misc.Debug.Target=75
sha256: config.plist.bak 23decc15… (원본 불변) / pre-005 b0e000f9… (= Task 002 결과) / 신규 450e1c05…
```

### 2-2. 무인 부팅 (send-key 0회)
```text
start 05:39:28 (PID 10509)
[51.2s] picker shown
[63.4s] BANNER SSH-2.0-OpenSSH_10.5
picker=51.2 banner=63.4 (send-key sent: 0)
{"return": {"status": "running", "running": true}}
stderr lines: 0

serial.log 피커 구간 (artifacts/005_serial.log):
OCC: Missing GOP on ConOut - Unsupported
OC: Changed resolution to 0x0@0 (max: 1, force: 0) from Max - Unsupported
OpenCore Boot Menu (REL-108-2026-09-27)

* 1. Macintosh HD
 |Shutdown|  |Restart|

Choose the Operating System: Timeout
AAPL: #[EB.H.IS|!] Err(0xE) <- RT.GV boot-signature 7C436110-...
...
#[EB|LOG:EXITBS:START] 2026-12-12T20:40:18
```
- `1. Macintosh HD` 단독 표시(`VVFAT`과 `Recovery` 숨김), `*` 기본 표시 → `Timeout`으로 자동 부팅. 피커가 나온 뒤 배너까지 약 12초.
- `journalctl -k` (`artifacts/005_journalctl_k.log`): vfio-pci 03:00.0/.1 `resetting` → `reset done`만 있고 에러는 0건입니다(그 외 호스트 `workqueue … hogged CPU` 1줄).

### 2-3. QMP `query-pci` (`artifacts/005_qmp_query_pci.json`, 보조: `005_hmp_info_pci.txt`, `005_hmp_info_mtree_f.txt`)
| 장치 | 위치 | BAR | 주소 | 크기 | 비고 |
|---|---|---|---|---|---|
| `1002:744c` (sub `1da2:e471`) | bus 1, slot 0, fn 0 (pcie.1 아래) | **BAR0** | **`0x8012400000000000`** | 32G (`0x800000000`) | 64bit pref. **브리지 창 밖, 게스트 물리 공간(phys-bits 40) 밖 → 미매핑** |
| | | BAR2 | `0x40000000` | 256M | 64bit pref (4G 아래에 배치) |
| | | BAR4 | I/O `0x6000` | 256B | |
| | | BAR5 | `0x80000000` | 1M | 32bit MMIO (레지스터) |
| | | BAR6 (ROM) | not mapped | 128K | |
| `1002:ab30` | bus 1, slot 0, fn 1 | BAR0 | `0x80120000` | 16K | 32bit |
```text
pcie.1 브리지 (1b36:000c): memory range [0x80000000, 0x801fffff], prefetchable memory range [0x40000000, 0x4fffffff]  ← 256M, 32비트 창
HMP info pci: BAR0: 64 bit prefetchable memory at 0x8012400000000000 [0x80124007ffffffff]
info mtree -f (KVM에 실제 매핑된 flat view): 0000:03:00.0 BAR 2 → 0x40000000 KVM, BAR 5 → 0x80000000 KVM,  **BAR 0 항목 없음**
qom-get CPU: phys-bits=40, host-phys-bits=false   (호스트: 48 bits physical)
qom-get q35: pci-hole64-start=0x3C0000000 (15G), pci-hole64-end=0x13C0000000 (79G), pci-hole64-size=64G
```

### 2-4. `opencore-*.txt` 회수 목록 (`artifacts/005_opencore_logs/`, 각 256 KiB, 실제 텍스트 약 110줄)
```text
opencore-2026-12-08-184428.txt  opencore-2026-12-08-190814.txt  opencore-2026-12-09-072442.txt
opencore-2026-12-09-180658.txt  opencore-2026-12-09-180716.txt   ← 12/08~12/10 reims 구성 (Windows WHPX)
opencore-2026-12-12-202501.txt  opencore-2026-12-12-202925.txt  opencore-2026-12-12-203032.txt
opencore-2026-12-12-203137.txt                                   ← Task 004 VFIO 부팅 4회 (1차 + 사이클 3회)
(이번 Task 005 부팅 로그는 회수 이후 생성된 것이라 미포함)
```
GOP 관련 핵심 발췌 (최신 `203137`, `203032`는 동일 내용):
```text
00:000 00:000 OCC: Missing compatible GOP - Not Found
00:003 00:003 OCC: Missing GOP on ConOut - Unsupported
00:007 00:003 OC: Changed resolution to 0x0@0 (max: 1, force: 0) from Max - Unsupported
02:628 00:005 AAPL: #[EB|CFG:ARG] console 0x0000000000000001 ...
```
- **비교**: 12/10 reims 구성 로그(`180716`, `184428`)에는 `GOP`/`ConOut`/`resolution` 에러가 **한 줄도 없습니다**(reims 가상 GPU ROM이 GOP를 제공). GOP 부재는 **VFIO 패스스루 구성에서만** 발생합니다.
- OpenCore 로그에는 `744C`/`1002`/PCI 열거 관련 줄이 없습니다. 파일 로깅이 OC 초기화 이후부터 기록되기 때문이며, OVMF의 PCI 리소스 할당 내역은 이 로그로는 볼 수 없습니다.

### 2-5. 최종 상태
```text
$ pgrep -a qemu-system   → (none)
$ losetup -a | grep -i opencore → no OpenCore loop
```
- VM은 종료되어 비어 있으므로 사용자가 바로 `--std-vga`로 SSH 세팅을 할 수 있습니다.

## 3. 아티팩트 / 로그 경로
- `bridge/artifacts/005_privileged.sh`, `005_privileged.log`, `005_config_plist.diff`, `005_config_plist_semantic.txt`
- `bridge/artifacts/005_opencore_logs/` (9개)
- `bridge/artifacts/005_serial.log`, `005_qemu.stderr.log` (0줄), `005_journalctl_k.log`
- `bridge/artifacts/005_qmp_query_pci.json`, `005_hmp_info_pci.txt`, `005_hmp_info_mtree_f.txt`

## 4. 블로커 / 질문 / 다음 단계 제안
1. **[중요 발견] BAR0(32G VRAM aperture) 미매핑 — GOP 부재의 유력한 원인**
   - 근거: BAR0 = `0x8012400000000000`. 이 값은 게스트 phys-bits 40(1 TiB) 범위 밖이고, 브리지 prefetchable 창(`0x40000000–0x4fffffff`) 밖입니다. `info mtree -f`의 KVM flat view에도 BAR0가 없습니다. 같은 64bit prefetchable인 BAR2(256M)는 4G 아래 32비트 창에 들어갔습니다. 즉 **펌웨어가 브리지의 64비트 prefetchable 창을 만들지 못하고 32비트 창으로 대체했으며, 32G BAR0는 할당하지 못한(또는 쓰레기값이 남은) 상태**로 보입니다. AMD GOP와 macOS 드라이버 모두 BAR0(프레임버퍼/VRAM)가 필요하므로 `Missing compatible GOP`와 모니터 무응답이 설명됩니다.
   - 한계: `query-pci`는 **macOS 부팅 후** 시점이라, BAR0 값을 OVMF가 남긴 것인지 macOS `IOPCIConfigurator`가 재배치를 시도한 것인지는 확정하지 못했습니다. QEMU의 hole64(15G–79G)에는 32G 정렬된 32G 구간(32G–64G)이 들어갈 자리가 있으므로 QEMU 쪽 창 크기는 충분합니다. 문제는 OVMF의 64비트 MMIO 창 결정(phys-bits 40 기반 동적 창 vs `X-PciMmio64Mb=65536`) 쪽일 가능성이 높습니다.
   - **다음 단계 진단 제안 (설정 변경 없음, Director 승인 시 수행)**:
     a. VM을 기동하고 **OpenCore 피커 시점**(`ShowPicker`, macOS 진입 전 3초)에 `query-pci`를 덤프해서 OVMF가 할당한 BAR0 원값을 확정합니다. `Timeout=3`은 짧으므로 `-S`로 시작해 QMP `cont` 후 피커 문자열을 감지하는 즉시 `stop` → `query-pci` → `cont` 하는 방식을 제안합니다.
     b. OVMF 디버그 로그: `-debugcon file:$VM_DIR/ovmf-debug.log -global isa-debugcon.iobase=0x402`(OVMF가 DEBUG 빌드일 때만 출력됨)로 `PciHostBridge`/`PciBus` 리소스 할당 실패 메시지를 확인합니다.
   - **수정 후보 (승인 필요, 우선순위 순)**: (i) `-cpu …,host-phys-bits=on` 또는 `phys-bits=46` 등으로 게스트 phys-bits 확대. 최신 OVMF는 phys-bits에 맞춰 64비트 창을 정하므로 가장 유력합니다. (ii) `X-PciMmio64Mb` 값과 `pci-hole64-size` 조합 재조정(예: 128G). (iii) 마지막 수단으로 호스트에서 ReBAR를 줄여 BAR0를 작게(예: 256M) 만드는 방법(호스트 `resource0_resize`)이 있으나, 이것은 호스트 설정 변경이라 사용자 판단이 필요합니다.
2. **[참고] 무인 부팅 시간**: 기동부터 피커까지 51초, 배너까지 63초입니다(Task 004 수동 선택 때와 거의 같음). OVMF 단계가 길게 나오는 것도 위 PCI 리소스 할당 실패/재시도와 관련 있을 수 있어, 1번 해결 후 다시 측정하자고 제안합니다.
3. **[참고] OpenCore 로그 누적**: 이미지 루트의 `opencore-*.txt`는 부팅마다 256 KiB씩 늘어납니다(현재 10개, FAT16 504M이라 당장 문제는 없음). 지시대로 삭제하지 않았으며, 정리 여부는 Director 판단에 맡깁니다.
