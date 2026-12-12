# Report 004: `-smbios` 수정(안 A) 후 macOS Tahoe VFIO 실부팅 및 3회 연속 재기동 검증
- **Task**: `inbox_worker/004_fix_smbios_and_run_boot_dod.md`
- **Status**: `DONE` (조건 1건, 4-1 참고: 부팅마다 OpenCore 피커에서 QMP 키 입력 필요)
- **Completed At**: 2026-12-13 05:33

## 요약
- RX 7900 XTX + HDMI Audio VFIO 패스스루 상태로 macOS Tahoe(Darwin 25.6.0)가 부팅되어 **게스트 `SSH-2.0-OpenSSH_10.5` 배너**를 수신했습니다. 1차 부팅과 3회 연속 재기동이 모두 성공했고, VFIO 에러, `qemu.stderr.log` 출력, 리셋 버그는 **0건**입니다.
- **조건**: OpenCore `Misc.Boot` 설정이 `Timeout=0`, `ShowPicker=true`라서 피커가 무한 대기합니다. 기본 선택은 `1. QEMU VVFAT`입니다. 게다가 `OCC: Missing compatible GOP`로 화면 출력도 없습니다. 그래서 **OpenCore 설정은 건드리지 않고**, 매 부팅마다 QMP `send-key`(`down`, `ret`)로 `2. Macintosh HD`를 선택했습니다. 키보드 입력과 같은 런타임 조작입니다.

## 1. 수행 내역 (변경 파일 및 명령)
- `vm/run-tahoe-vfio.sh`: `-smbios type=16,...`와 `-smbios type=17,...` 2줄만 삭제했습니다(`artifacts/004_run_script.diff`).
- 1차 부팅: `rm -f serial.log qemu.*.log monitor.sock` → `setsid nohup ./run-tahoe-vfio.sh --headless > qemu.stdout.log 2> qemu.stderr.log &` (05:24:34)
  - **PID 기록 정정**: `$!`(8607)는 `setsid`가 fork하면서 금방 사라진 PID였고, 실제 QEMU는 **8609**였습니다. `003_vmctl.py`의 cmdline 가드가 이를 감지해 "exited"로 표시했고, 저는 `pgrep -a`로 실제 PID를 확인한 뒤 남은 171초를 이어서 관측했습니다. 사이클 스크립트에서는 `pgrep -x qemu-system-x86`으로 PID를 잡습니다.
  - 05:24:54에 serial 첫 출력이 나왔습니다. 이후 **OpenCore 피커에서 무한 대기**를 확인(05:25, 839B에서 정지)했고, 180초 관측 시점에 QMP는 `running`, stderr는 0줄이었습니다.
  - 05:28:02에 QMP `send-key down` → `ret`로 `Macintosh HD`를 선택했고, **약 15초 후 SSH 배너를 수신**했습니다.
  - GDB 스텁 접속 → `info registers rip cr3` → `detach` 후, QMP `running`과 SSH 배너가 유지되는 것을 확인했습니다.
- 3회 연속 재기동: `artifacts/004_cycle.sh <N>` 한 사이클의 흐름은 QMP `quit` → 종료 확인 → `--headless` 재기동 → 피커 대기 → `send-key` → 배너 대기 → stderr와 `journalctl -k` 기록입니다.
- 마무리: QMP `quit` → `pgrep -a qemu-system` 없음, 포트 4444/4445/1234 해제 확인. `qemu-img check tahoe-work.qcow2` 오류 0건입니다.
- Fallback 3절(격리 A/B/C)은 1차 부팅이 성공했으므로 **실행하지 않았습니다**.

## 2. 검증 결과 (실제 명령 출력 요약)
```text
$ cat artifacts/004_run_script.diff
@@ -95,8 +95,6 @@
   -smp "$SMP"
   -cpu "$CPU"
   -smbios type=2
-  -smbios type=16,error_correction=3
-  -smbios type=17,speed=2666,memory_type=26,slots=4,form_factor=13
   -device 'isa-applesmc,osk=...'
$ bash -n run-tahoe-vfio.sh → SYNTAX_OK
$ run-tahoe-vfio.sh --dry-run --headless   (전문: artifacts/004_dry_run.txt)
  -smp 16,sockets=1,cores=8,threads=2 \
  -smbios type=2 \
  -monitor unix:/home/imchaewan/rdna3-macos/vm/monitor.sock,server,nowait \
dry-run: pre-flight PASS, QEMU not started

# ── 1차 부팅 (기본 구성: Skylake-Client-noTSX-IBRS, cores=8,threads=2) ──
05:24:34 기동 → 05:24:54 serial 첫 출력(+20s) → 피커 대기 → 05:28:02 send-key → 05:28:17 SSH 배너(+15s)

serial.log (피커까지, 전문: artifacts/004_attempt_1_picker_serial.log)
BdsDxe: starting Boot0001 "UEFI QEMU HARDDISK QM00005 " from PciRoot(0x0)/Pci(0x2,0x0)/Sata(0x2,0xFFFF,0x0)
OCC: Missing compatible GOP - Not Found
OCC: Missing GOP on ConOut - Unsupported
OC: Changed resolution to 0x0@0 (max: 1, force: 0) from Max - Unsupported
OpenCore Boot Menu (REL-108-2026-09-27)
> 1. QEMU VVFAT
  2. Macintosh HD
  3. Recovery 26.7.3 (dmg)
Choose the Operating System:

serial.log (선택 후 핵심 구간, 전문 168 KB: artifacts/004_attempt_1_serial.log)
AAPL: #[EB|BUILD] <"BUILD-INFO[395]:{"DisplayName":"boot.efi","DisplayVersion":"583~6005",...
#[EB|LOG:EXITBS:START] 2026-12-12T20:28:03
Darwin Kernel Version 25.6.0: Mon Oct 12 00:33:09 PDT 2026; root:xnu-12377.161.15.701.48~2/RELEASE_X86_64
CPU identification: Intel Core Processor (Skylake, IBRS, no TSX)
FIPSPOST_KEXT ... PASSED: fipspost_post_hmac / integrity / aes / rsa_sig / ecdsa ... (전 항목 PASSED)
ACPI: VFCT 0x000000003E669000 00E284 (v01 BOCHS  BXPC 00000001 AMD 33504F47)   ← AMD VBIOS 테이블(VFCT) 게스트 노출
[ PCI configuration begin ]
[IOPCIConfigurator::configure()] PCI configuration PCI0
[ PCI configuration end, bridges 2, devices 8 ]
... apfs ... disk2s3 mount-complete volume Recovery, requested by: mount_apfs (pid 409); parent: mount (pid 408)
... unmounting volume Recovery, requested by: diskarbitrationd (pid 127); parent: launchd (pid 1)
AMFI: [non-fatal] unable to accelerate context: com.apple.adid | 65285
(panic 문자열 0건)

qemu.stderr.log: 0줄 (빈 파일)

SSH 배너 원문 (127.0.0.1:4445, 게스트 sshd 송신):
SSH-2.0-OpenSSH_10.5

QMP query-status (부팅 후, GDB detach 전/후 모두):
{"return": {"status": "running", "running": true}}

GDB (artifacts/004_gdb_info_registers.txt):
0xffffff8019d122ef in ?? ()
rip            0xffffff8019d122ef  0xffffff8019d122ef
cr3            0x1d66c000          [ PDBR=120428 PCID=0 ]
[Inferior 1 (process 1) detached]
→ detach 후 QMP running, SSH 배너 재수신 OK (RIP = XNU 커널 공간 0xffffff80...)

journalctl -k (1차 기동):
vfio-pci 0000:03:00.0: enabling device (0002 -> 0003)
vfio-pci 0000:03:00.0: resetting / reset done
vfio-pci 0000:03:00.1: enabling device (0000 -> 0002)
vfio-pci 0000:03:00.0: resetting / 0000:03:00.1: resetting / reset done ×2
```

### 3회 연속 재기동 루프 (`artifacts/004_cycle{1,2,3}.log`)
| Cycle | 종료(QMP quit) | 재기동 | 피커 도달 | SSH 배너 (기동 기준) | 배너 | stderr | journalctl -k |
|---|---|---|---|---|---|---|---|
| 1 | 05:28:57 → 1s 내 종료 | 05:29:03 | 47.2s | **63.3s** | `SSH-2.0-OpenSSH_10.5` | 0줄 | 03:00.0/.1 resetting → reset done (정상) |
| 2 | 05:30:03 → 1s 내 종료 | 05:30:09 | 46.4s | **62.5s** | `SSH-2.0-OpenSSH_10.5` | 0줄 | 동일, 에러 없음 |
| 3 | 05:31:08 → 1s 내 종료 | 05:31:14 | 46.4s | **62.5s** | `SSH-2.0-OpenSSH_10.5` | 0줄 | 동일, 에러 없음 |
- 각 사이클 모두 QMP `running`. `Unable to power on device`, D3 hang, BAR/ROM 에러는 **0건**입니다.
- 테스트 구간 전체 `journalctl -k`는 44줄입니다(`artifacts/004_journalctl_k.log`). vfio reset/enable 외 항목은 호스트 측 `workqueue: netstamp_clear hogged CPU for >10000us` 2줄뿐이며, 경고 수준이라 무해한 것으로 판단합니다.

```text
$ pgrep -a qemu-system      → (출력 없음, count=0)
$ ss -ltn | grep 4444|4445|1234 → ports free
$ qemu-img check tahoe-work.qcow2 → No errors were found on the image. (disk size 1.21 GiB, backing file: tahoe-base.qcow2)
```
- `tahoe-work.qcow2`: 손상 없음, **초기화하지 않고 유지**했습니다(4회 부팅분 변경 1.21 GiB 포함).

## 3. 아티팩트 / 로그 경로
- `bridge/artifacts/004_run_script.diff`, `004_dry_run.txt`
- `bridge/artifacts/004_attempt_1_picker_serial.log` (피커 대기 시점), `004_attempt_1_serial.log` (부팅 완료 시점), `004_attempt_1_qemu.stderr.log` (빈 파일)
- `bridge/artifacts/004_gdb_info_registers.txt`
- `bridge/artifacts/004_cycle.sh` (사이클 자동화), `004_cycle{1,2,3}.log`, `004_cycle{1,2,3}_serial.log`, `004_cycle{1,2,3}_qemu.stderr.log`, `004_cycle{0,1,2}_prev_*` (직전 실행 로그 보존)
- `bridge/artifacts/004_journalctl_k.log` (테스트 전체 구간 커널 로그)
- `bridge/artifacts/003_vmctl.py` (QMP / banner / wait-boot)

## 4. 블로커 / 질문 / 다음 단계 제안
1. **[건의] OpenCore 피커 무인 부팅**: `Misc.Boot.Timeout=0` + `ShowPicker=true` 조합이라 매 부팅마다 키 입력이 필요하고, 기본 항목이 `1. QEMU VVFAT`입니다. 자동화를 위해 아래 중 하나를 건의합니다(**미적용**, `OpenCore-vfio.img` 수정이라 승인 필요). 승인 시 `002_privileged.sh`와 같은 멱등 스크립트로 처리하겠습니다.
   - 안 A: `Timeout=5` 설정 + `Macintosh HD`를 기본값으로 지정(OpenCore가 `Misc.Security.AllowSetDefault`/NVRAM의 마지막 선택을 따르도록, 또는 `Misc.Boot.HideAuxiliary=true`로 Recovery·VVFAT 숨김)
   - 안 B: `ShowPicker=false` (기본 항목이 `Macintosh HD`로 잡혀 있을 때만 유효)
   - 그때까지는 `004_cycle.sh` 방식(QMP `send-key down,ret`)으로 충분히 자동화할 수 있습니다.
2. **[사실 보고] `OpenCore-vfio.img` 런타임 쓰기**: 부팅 후 이미지 sha256이 `0a9e3d74…`에서 `89c71cc0…`로 바뀌었습니다. 저는 이미지를 수정하지 않았습니다. `.bak` 대비 다른 섹터 227개는 FAT 테이블 2사본, 루트 디렉터리, 이전 `config.plist` 편집 영역이고, 루트 디렉터리 엔트리에 `opencore-2026-12-1x-…txt` 형태의 LFN 조각이 보였습니다. **OpenCore 파일 로깅(`Misc.Debug.Target`)이 부팅마다 로그 파일을 EFI 파티션에 쓰는 것으로 추정**하지만, 마운트하지 않아 확정하지 못했습니다. 다음 권한 작업 때 `ls EFI/../opencore-*.txt`로 확인하고 로그를 회수하자고 건의합니다. 이 로그는 피커와 GOP 진단에 유용합니다. `OVMF_VARS-vfio.fd`도 NVRAM 쓰기로 해시가 바뀌었으며(`222eaf32…`), 이는 정상입니다(`.bak` 보존).
3. **[관찰] GOP 부재**: `OCC: Missing compatible GOP`, `Changed resolution to 0x0@0`이 나타납니다. RX 7900 XTX의 UEFI GOP가 OVMF에서 동작하지 않거나 ROM이 노출되지 않은 상태로 보입니다(`rombar=1`이지만 ROM 실행 여부는 미확인). 헤드리스 개발에는 영향이 없지만, 물리 모니터 출력이 필요하면 `romfile=`로 덤프한 vBIOS를 지정하는 방안(골든 덤프에 VBIOS가 있다면)을 검토해 주십시오. 게스트에 `ACPI: VFCT`(AMD VBIOS 테이블)가 노출된 것은 확인했습니다.
4. **[다음 단계] `ioreg` 확인**: 게스트 로그인 자격증명이 없어 SSH 로그인과 `ioreg -l | grep -i 744c`는 수행하지 않았습니다. serial에 `PCI configuration ... bridges 2, devices 8`까지만 확인되며, RX 7900 XTX `IOPCIDevice` 인식 여부는 SSH 로그인 후 확인이 필요합니다(STATUS.md의 사용자 SSH 확인 항목).
5. **[참고] 부팅 시간**: 기동부터 피커까지 약 46초가 걸리는데, 이 중 대부분은 OVMF 단계입니다(serial 첫 출력까지 약 20초 + 32G BAR 매핑/VFIO 초기화로 추정). 피커 선택부터 SSH 배너까지는 약 14초입니다.
