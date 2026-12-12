# Report 006: SSH 베이스 커밋 + BAR0(32G) 원인 확정 (Case A: macOS IOPCIFamily) + `ssh tahoe` `ioreg` 검증
- **Task**: `inbox_worker/006_commit_ssh_fix_bar0_and_ioreg.md`
- **Status**: `PARTIAL` — 1절(베이스 커밋, SSH)과 2·3절(진단, 수정 시도 1)은 완료했습니다. **수정 시도 1 이후에도 macOS 부팅 후 BAR0가 미매핑이라 4절 Case A로 확정**했으며, 지시대로 `ResizeAppleGpuBars`와 `resource0_resize`는 적용하지 않고 승인을 요청합니다.
- **Completed At**: 2026-12-13 05:59

## 요약
1. **원인 분리 완료**: OVMF는 수정 전부터 이미 BAR0(32G)를 **정상 할당·KVM 매핑**하고 있었습니다(피커 시점 `0x1000000000`). **macOS `IOPCIConfigurator`가 부팅 중 PCI를 다시 구성하면서 BAR0(오프셋 0x10, 64bit 32G)를 인식하지 못하고**, 브리지 창을 32비트 256M로 줄이고, BAR0에 쓰레기값(`0x8012400000000000`)을 남깁니다. Task 005의 "OVMF 64비트 창 문제" 가설은 **틀렸습니다**(정정).
2. **수정 시도 1**(`host-phys-bits=on`, hole64 128G, `X-PciMmio64Mb=131072`, `pref64-reserve=64G`)은 OVMF 단계 창을 64G로 키웠습니다. 그러나 macOS 이후 결과는 **수정 전과 바이트 단위로 동일**합니다 → QEMU/OVMF 쪽으로는 해결할 수 없고, **Case A 확정**입니다.
3. **GOP 부재는 BAR0와 별개 문제**입니다. 피커 시점에 BAR0가 정상 매핑된 상태에서도 `OCC: Missing compatible GOP`이 그대로 나옵니다. 또 `ACPI: VFCT`의 Creator ID `0x33504F47` = **`"GOP3"`**이므로, **AMD GOP 드라이버(vBIOS UEFI 이미지)는 OVMF에서 실행되었습니다**(4-2 참고).

## 1. 수행 내역 (변경 파일 및 명령)
- **베이스 커밋** (`artifacts/006_commit.log`): `pgrep` 없음 확인, `qemu-img check tahoe-work.qcow2`(1.86 GiB) 오류 0건 → `chmod u+w` → `qemu-img commit -p tahoe-work.qcow2`(8.6초) → `chmod 444` → `qemu-img check tahoe-base.qcow2` 오류 0건 → `reset-work-disk.sh`.
- **진단 도구**: `artifacts/006_snapshot.py <tag>` — 기동 → serial에 `OpenCore Boot Menu`가 찍히면(50ms 폴링) **QMP `stop`** → `query-pci`/`info pci`/`info mtree -f` 저장 → **QMP `cont`** → `ssh tahoe` 대기 → 10초 후 동일 덤프 → `ioreg`/`system_profiler` 수집 → QMP `quit`. `send-key`는 0회입니다. 표는 `artifacts/006_bar_table.py`로 생성했습니다.
- **Baseline 부팅**(`before`, 05:54) → **`run-tahoe-vfio.sh` 수정 시도 1**(`006_run_script.diff`) → **수정 후 부팅**(`after`, 05:56).
- Case A에 해당하므로 `-debugcon` 진단 부팅(Case B 전용)은 수행하지 않았습니다.
- **현재 `run-tahoe-vfio.sh`에는 수정 시도 1이 적용된 상태**입니다(부작용 없음: stderr 0줄, 부팅 정상). 원복이 필요하면 `006_run-tahoe-vfio.sh.before`를 사용하시면 됩니다.

## 2. 검증 결과 (실제 명령 출력 요약)
### 2-1. 베이스 커밋 + SSH 무비밀번호 (커밋 후 새 오버레이로 2회 부팅 모두 성공)
```text
Image committed.
real	0m8.572s
-r--r--r-- 1 imchaewan imchaewan 87478894592 Dec 13 05:53 tahoe-base.qcow2
No errors were found on the image.
1334608/4915200 = 27.15% allocated, 2.65% fragmented, 0.00% compressed clusters
tahoe-work.qcow2 reset OK   (backing file: tahoe-base.qcow2)

$ ssh -o BatchMode=yes tahoe "whoami && sw_vers"     (before/after 부팅 모두 동일; 006_*_ssh_whoami_sw_vers.txt)
imchaewan
ProductName:		macOS
ProductVersion:		26.7.3
BuildVersion:		25G342
```

### 2-2. `006_run_script.diff`
```diff
-CPU="${CPU_MODEL},...,-arat,-pcid,-tsc-deadline"
+CPU="${CPU_MODEL},...,-arat,-pcid,-tsc-deadline,host-phys-bits=on"
-  -global q35-pcihost.pci-hole64-size=64G
-  -fw_cfg name=opt/ovmf/X-PciMmio64Mb,string=65536
+  -global q35-pcihost.pci-hole64-size=128G
+  -fw_cfg name=opt/ovmf/X-PciMmio64Mb,string=131072
-    -device pcie-root-port,id=pcie.1,bus=pcie.0,addr=0x1,slot=1,chassis=1,multifunction=on
+    -device pcie-root-port,id=pcie.1,bus=pcie.0,addr=0x1,slot=1,chassis=1,multifunction=on,pref64-reserve=64G
$ bash -n → SYNTAX_OK ; --dry-run --headless → pre-flight PASS (006_dry_run.txt)
```

### 2-3. 4지점 BAR / 브리지 창 / KVM mtree 비교 (`artifacts/006_bar_table.md`)
| point | BAR0 (32G) | BAR2 (256M) | BAR5 (1M) | bridge pref window | bridge mem window | KVM mtree BAR0/2/5 |
|---|---|---|---|---|---|---|
| (1) 수정 전 피커 | `0x1000000000` | `0x1800000000` | `0x80000000` | `0x1000000000-0x180fffffff` (32.25G) | `0x80000000-0x801fffff` | **BAR0:Y** BAR2:Y BAR5:Y |
| (2) 수정 전 macOS | `0x8012400000000000` | `0x40000000` | `0x80000000` | `0x40000000-0x4fffffff` (256M) | `0x80000000-0x801fffff` | **BAR0:N** BAR2:Y BAR5:Y |
| (3) 수정 후 피커 | `0x2000000000` | `0x2800000000` | `0x80000000` | `0x2000000000-0x2fffffffff` (64G) | `0x80000000-0x801fffff` | **BAR0:Y** BAR2:Y BAR5:Y |
| (4) 수정 후 macOS | `0x8012400000000000` | `0x40000000` | `0x80000000` | `0x40000000-0x4fffffff` (256M) | `0x80000000-0x801fffff` | **BAR0:N** BAR2:Y BAR5:Y |
- (1)→(2), (3)→(4)에서 동일한 변화가 나타나므로, **OVMF 할당은 정상이고 macOS가 재구성하면서 깨뜨립니다.**
- 피커 시점 HMP: `BAR0: 64 bit prefetchable memory at 0x1000000000 [0x17ffffffff]` (수정 전), `0x2000000000` (수정 후). BAR6(ROM)은 두 경우 모두 `not mapped`입니다(OVMF가 ROM 실행 후 해제하는 정상 동작으로 추정).

### 2-4. macOS `ioreg` — RX 7900 XTX (`IODeviceTree`, `S00@0`, `pcidebug = "1:0:0"`)
```text
+-o S00@0  <class IOPCIDevice, id 0x1000001a3, registered, matched, active, busy 0 (501 ms), retain 13>
"compatible" = <"pci1da2,e471","pci1002,744c","pciclass,030000","S00">
"IOPCIResourced" = Yes
"IOPCIExpressLinkStatus" = 4356        (0x1104: Gen4 x16)
"IOPCIExpressLinkCapabilities" = 4487428
"IOPCIMatch" = "0x00001002&0x0000FFFF"

디코드 (006_*_iodt.txt; 수정 전/후 완전히 동일)
reg                 0x00:cfg  0x14:m32/0x10  0x18:m32P/0x10000000  0x20:io/0x100  0x24:m32/0x100000  0x30:m32/0x20000
assigned-addresses  0x14:m32@0x80124000/0x10  0x18:m32P@0x40000000/0x10000000  0x20:io@0x6000/0x100  0x24:m32@0x80000000/0x100000  0x30:m32@0x80100000/0x20000
```
- **macOS의 `reg`에는 BAR0(오프셋 `0x10`)가 아예 없습니다.** 대신 64bit BAR0의 **상위 dword(`0x14`)를 크기 16바이트짜리 독립 32bit BAR로 오인**합니다. BAR2(`0x18`)도 64bit가 아닌 `m32P`로 봅니다. 32G BAR는 하위 dword의 크기 마스크가 0이므로(크기 ≥ 4G), IOPCIFamily의 BAR 사이징이 이를 "BAR 없음"으로 처리하고 다음 dword로 넘어가는 동작과 정확히 일치합니다. `assigned-addresses 0x14 @0x80124000`이 그대로 BAR0 상위 dword에 기록되어 `0x80124000_00000000` 쓰레기값이 생겼습니다(qemu가 보는 `0x8012400000000000`와 일치).
- HDMI Audio(`pci1002,ab30`): `assigned-addresses 0x10:m32@0x80120000/0x4000` → 정상입니다.

```text
$ ssh tahoe "system_profiler SPDisplaysDataType"   (수정 전/후 동일)
Graphics/Displays:
    Display:
      Type: GPU
      Bus: PCIe
      PCIe Lane Width: x16
      Vendor: AMD (0x1002)
      Device ID: 0x744c
      Revision ID: 0x00c8
      Kernel Extension Info: No Kext Loaded
```
- macOS는 RX 7900 XTX(`1002:744c` rev c8, PCIe x16)를 **PCI 디바이스로 인식**합니다. 드라이버 kext는 없습니다(macOS에 Navi 31 드라이버가 없으므로 예상된 결과이며, 본 프로젝트의 개발 대상입니다).

### 2-5. GOP 및 부팅 시간
| | `OCC: Missing compatible GOP` | `Missing GOP on ConOut` | 피커 도달 | `ssh tahoe` 성공 | stderr |
|---|---|---|---|---|---|
| 수정 전 | 있음 | 있음 | 46.5s | 67.9s | 0B |
| 수정 후 | 있음 (변화 없음) | 있음 | 46.1s | 67.5s | 0B |
- 부팅 시간 변화는 없습니다. Task 005의 "OVMF 단계 지연이 BAR 할당 실패 때문" 추정도 **틀렸습니다**(정상 할당 상태에서도 같은 시간).
- `journalctl -k`(`006_*_journalctl_k.txt`): 두 부팅 모두 vfio-pci reset 정상, 에러 0건입니다.

### 2-6. 최종 상태
```text
$ pgrep -a qemu-system   → (none)
```

## 3. 아티팩트 / 로그 경로 (`bridge/artifacts/`)
- 커밋: `006_commit.log`
- 스크립트: `006_run-tahoe-vfio.sh.before`, `006_run_script.diff`, `006_dry_run.txt`, `006_snapshot.py`, `006_bar_table.py`, `006_bar_table.md`
- 수정 전: `006_before_picker_{query_pci.json,info_pci.txt,mtree_f.txt}`, `006_before_macos_{query_pci.json,info_pci.txt,mtree_f.txt}`, `006_before_{ioreg_grep,iodt,ioreg_pcidevices,spdisplays,ssh_whoami_sw_vers,journalctl_k}.txt`, `006_before_serial.log`, `006_before_qemu.stderr.log`, `006_before_run.log`
- 수정 후: `006_after_*` (위와 동일 구성)

## 4. 블로커 / 질문 / 다음 단계 제안
1. **[승인 요청 — Case A] macOS에서 BAR0를 살리는 방법** (모두 미적용)
   - **안 A: OpenCore `Booter.Quirks.ResizeAppleGpuBars`** (현재 `-1`) → `0`(1MB)~`10`(1G) 등. macOS가 이해하는 크기로 BAR를 줄이는 공식 경로입니다. 다만 이 quirk는 **장치가 PCI Resizable BAR capability로 크기를 바꿀 수 있을 때** 동작하며, VFIO 게스트에 ReBAR capability가 노출되는지는 확인이 필요합니다(QEMU vfio-pci는 기본적으로 ReBAR cap을 가상화/숨김 처리하는 것으로 알고 있음 — 미검증). `UEFI.Quirks.ResizeGpuBars`(현재 `-1`)도 같은 제약이 있습니다.
   - **안 B: 호스트 `resource0_resize`로 물리 BAR0 축소** (예: 32G → 256M 또는 8G 이하). `vfio-pci`에 바인딩된 상태에서 `echo <n> > /sys/bus/pci/devices/0000:03:00.0/resource0_resize`(장치가 미사용일 때만 가능)로 적용합니다. 게스트에 보이는 BAR0가 4G 미만이면 macOS IOPCIFamily가 정상 사이징할 것으로 예상합니다(macOS 공식 지원 dGPU의 BAR0는 256M~수 GB). **호스트 sysfs 변경이라 사용자 승인과 sudo가 필요**합니다. 재부팅하면 원복되므로 리스크는 낮습니다. 진단 우선순위로는 안 B → 결과 확인 → 영구화(udev 또는 스크립트) 순서를 권장합니다.
   - 참고: Phase 1 드라이버 개발 관점에서는 결국 macOS 게스트가 VRAM에 접근할 aperture가 필요합니다. 32G 전체가 아니어도 256M BAR + SDMA 방식으로 개발할 수 있는지는 설계서(`rdna3-macos-driver-plan.md`) 기준으로 Director가 판단해 주십시오.
2. **[분석] GOP 부재는 별개 원인 — AMD GOP 드라이버는 실행됨**
   - `ACPI: VFCT … AMD 33504F47`의 Creator ID = ASCII **`GOP3`**입니다. AMD GOP가 VFCT를 설치했다는 뜻이므로 **vBIOS ROM 로드와 GOP 드라이버 실행은 성공**했습니다. 그런데 OpenCore 시점에는 GOP 프로토콜이 없거나 ConOut에 연결되지 않습니다.
   - 추정 원인 후보: (a) GOP가 연결된 모니터를 찾지 못해(EDID 미검출) `Start` 실패, (b) OVMF가 ConOut을 `-vga none` 기준으로 설정해 GOP를 콘솔에 연결하지 않음(BDS ConOut 변수), (c) OpenCore 시작 전에 GOP 핸들이 해제됨. 사용자가 부팅 중 모니터에 아무것도 안 나왔다고 한 점으로 보아 (a)·(b)를 우선 의심합니다.
   - 진단 제안(설정 변경 없음): OpenCore 내장 쉘이나 `-debugcon` OVMF 로그로 GOP 핸들 존재 여부를 확인하는 방법이 있습니다. 설정 변경 후보는 `UEFI.Output.ProvideConsoleGop`(이미 `true`), `ReconnectGraphicsOnConnect=true`, `UEFI.ConnectDrivers` 확인입니다. 모두 승인 후 진행하겠습니다.
3. **[정정 보고]** Task 005 4-1에서 "OVMF가 64비트 창을 못 만듦"과 4-2의 "부팅 지연이 PCI 할당 실패 때문"이라고 추정한 것은 이번 피커 시점 스냅샷으로 **둘 다 틀린 것으로 확인**됐습니다. Director가 제안한 피커/macOS 분리 진단 덕분에 정확히 판별할 수 있었습니다.
4. **[참고] `run-tahoe-vfio.sh` 수정 시도 1 유지 여부**: BAR0 문제는 해결하지 못했지만 부작용이 없습니다. 안 B로 BAR0를 줄이면 불필요해질 수 있으니, 유지할지 원복할지 결정해 주십시오.
