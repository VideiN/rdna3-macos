# Report 007: 호스트 `resource0_resize` (1GB) 적용 및 macOS `BAR0` 매핑 최종 검증
- **Task**: `inbox_worker/007_resize_bar0_and_verify_phase0_dod.md`
- **Status**: `DONE` — **1GB(10)에서 macOS가 BAR0(오프셋 0x10)를 정상 인식·할당·KVM 매핑**했습니다. 256MB 폴백은 필요 없었습니다. 재기동 연속성 검증도 PASS입니다.
- **Completed At**: 2026-12-13 06:08

## 1. 수행 내역 (변경 파일 및 명령)
- `bridge/artifacts/007_privileged.sh [size_exp]` (멱등, 기본값 10). 비대화형 `sudo`가 불가해 사용자가 `sudo …/007_privileged.sh 10`을 1회 실행했습니다(06:04:10).
  - 안전 체크: QEMU 미실행 확인, 두 장치 ID(`1002:744c`/`ab30`) 확인, 현재 드라이버가 `vfio-pci`/없음이 아니면 거부.
  - 두 function에 `driver_override=vfio-pci`를 설정해, 언바인드된 동안에도 `amdgpu`/`snd_hda_intel`이 잡지 못하게 막았습니다(sysfs, 비영구).
  - `03:00.0`만 `vfio-pci` 언바인드 → `echo 10 > resource0_resize` → **첫 시도에 성공**(EBUSY 없음, `03:00.1`은 언바인드하지 않음) → `vfio-pci` 재바인드 → `udevadm trigger --subsystem-match=vfio`.
  - 실패해도 `trap`으로 재바인드하도록 했습니다(이번에는 해당 없음).
- 검증 도구: `007_snapshot.py`(006 버전에서 접두사만 007로 변경; 피커 시점 QMP `stop` → 덤프 → `cont` → `ssh tahoe` → 덤프·`ioreg` → `quit`), `007_bar_table.py`
- 부팅 2회: `bar1g`(06:04:26) → `quit` → 호스트 BAR0 크기 유지 확인 → `restart`(06:06). `send-key`는 0회입니다.
- `run-tahoe-vfio.sh`는 지시대로 수정 시도 1을 유지한 상태 그대로이며, 변경하지 않았습니다.

## 2. 검증 결과 (실제 명령 출력 요약)
### 2-1. 호스트 BAR0 리사이즈 (`artifacts/007_privileged_10.log`)
```text
[before] BAR0 size: 32768 MB; resource0_resize=000000000000ff00; drivers: 0000:03:00.0=vfio-pci 0000:03:00.1=vfio-pci
[unbind] 0000:03:00.0
[resize] wrote 10 to resource0_resize
[bind] 0000:03:00.0 -> vfio-pci
[after] BAR0 size: 1024 MB; drivers: 0000:03:00.0=vfio-pci 0000:03:00.1=vfio-pci
	Region 0: Memory at 840000000 (64-bit, prefetchable) [size=1G]
	Region 2: Memory at 880000000 (64-bit, prefetchable) [size=256M]
	Region 5: Memory at f6800000 (32-bit, non-prefetchable) [size=1M]
	Capabilities: [200 v1] Physical Resizable BAR
		BAR 0: current size: 1GB, supported: 256MB 512MB 1GB 2GB 4GB 8GB 16GB 32GB
		BAR 2: current size: 256MB, supported: 2MB 4MB 8MB 16MB 32MB 64MB 128MB 256MB
	Kernel driver in use: vfio-pci
crw-rw----  1 root kvm  511,   0 Dec 13 06:04 16
crw-rw----  1 root kvm  511,   1 Dec 13 06:04 17
$ cat /sys/bus/pci/devices/0000:03:00.{0,1}/driver_override → vfio-pci / vfio-pci
```

### 2-2. QMP `query-pci` / 브리지 창 / KVM `info mtree -f` (`artifacts/007_bar_table.md`)
| point | BAR0 | BAR2 (256M) | BAR5 (1M) | bridge pref window | bridge mem window | KVM mtree BAR0/2/5 |
|---|---|---|---|---|---|---|
| (참고) 006 수정 후 macOS, BAR0 32G | `0x8012400000000000` | `0x40000000` | `0x80000000` | `0x40000000-0x4fffffff` (256M) | `0x80000000-0x801fffff` | **BAR0:N** BAR2:Y BAR5:Y |
| bar1g 피커 | `0x2000000000` | `0x2040000000` | `0x80000000` | `0x2000000000-0x2fffffffff` (64G) | `0x80000000-0x801fffff` | BAR0:Y BAR2:Y BAR5:Y |
| **bar1g macOS** | **`0x80000000`** | `0xc0000000` | `0xf0000000` | `0x80000000-0xcfffffff` (1.25G) | `0xf0000000-0xf01fffff` | **BAR0:Y BAR2:Y BAR5:Y** |
| restart 피커 | `0x2000000000` | `0x2040000000` | `0x80000000` | `0x2000000000-0x2fffffffff` (64G) | `0x80000000-0x801fffff` | BAR0:Y BAR2:Y BAR5:Y |
| **restart macOS** | **`0x80000000`** | `0xc0000000` | `0xf0000000` | `0x80000000-0xcfffffff` (1.25G) | `0xf0000000-0xf01fffff` | **BAR0:Y BAR2:Y BAR5:Y** |
```text
HMP info pci (bar1g macOS):
      BAR0: 64 bit prefetchable memory at 0x80000000 [0xbfffffff]
      BAR2: 64 bit prefetchable memory at 0xc0000000 [0xcfffffff]
      BAR4: I/O at 0x6000 [0x60ff]
      BAR5: 32 bit memory at 0xf0000000 [0xf00fffff]
info mtree -f:
  0000000080000000-00000000bfffffff (prio 0, ramd): 0000:03:00.0 BAR 0 mmaps[0] KVM
  00000000c0000000-00000000cfffffff (prio 0, ramd): 0000:03:00.0 BAR 2 mmaps[0] KVM
  00000000f0000000-00000000f00fffff (prio 0, ramd): 0000:03:00.0 BAR 5 mmaps[0] KVM
```
- macOS는 64bit BAR0/BAR2를 **4G 아래 32비트 주소(`0x80000000`, `0xc0000000`)에 재배치**하지만, 모두 KVM에 정상 매핑됩니다.

### 2-3. macOS `ioreg` `S00@0` (`1002:744c`) — `artifacts/007_bar1g_iodt.txt`
```text
+-o S00@0  <class IOPCIDevice, id 0x1000001be, registered, matched, active, busy 0 (426 ms), retain 13>
reg = <000001000000000000000000000000000000000010000142000000000000000000000000000000401800014200000000...>
   reg=0x00 space=cfg addr=0x0 size=0x0
   reg=0x10 space=mem32P addr=0x0 size=0x40000000        ← BAR0 1GiB 정상 인식 (006: 누락)
   reg=0x18 space=mem32P addr=0x0 size=0x10000000
   reg=0x20 space=io addr=0x0 size=0x100
   reg=0x24 space=mem32 addr=0x0 size=0x100000
   reg=0x30 space=mem32 addr=0x0 size=0x20000
assigned-addresses = <100001c200000000000000800000000000000040180001c2...>
   reg=0x10 space=mem32P addr=0x80000000 size=0x40000000 ← BAR0 할당 OK
   reg=0x18 space=mem32P addr=0xc0000000 size=0x10000000
   reg=0x20 space=io addr=0x6000 size=0x100
   reg=0x24 space=mem32 addr=0xf0000000 size=0x100000
   reg=0x30 space=mem32 addr=0xf0100000 size=0x20000
IOPCIResourced = Yes
IOPCIExpressLinkStatus = 4356   (Gen4 x16)
pcidebug = "1:0:0"
```
- **`0x10` BAR0가 정상 존재하고, 006에서 보이던 `0x14:m32/0x10` 오인 엔트리는 사라졌습니다.** (재기동 후 `assigned-addresses`: `0x10@0x80000000/0x40000000 0x18@0xc0000000/0x10000000 0x20@0x6000/0x100 0x24@0xf0000000/0x100000 0x30@0xf0100000/0x20000`, 동일)
```text
$ ssh tahoe "system_profiler SPDisplaysDataType"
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

### 2-4. GOP / 부팅 시간 / stderr
| 부팅 | `OCC: Missing compatible GOP` | 피커 도달 | `ssh tahoe` 성공 | `qemu.stderr.log` |
|---|---|---|---|---|
| 006 after (BAR0 32G) | 있음 | 46.1s | 67.5s | 0B |
| 007 bar1g (BAR0 1G) | **있음 (변화 없음)** | 45.6s | **60.2s** | 0B |
| 007 restart (BAR0 1G) | 있음 | 46.0s | **60.5s** | 0B |
- GOP 부재는 BAR0 크기와 무관한 것으로 재확인했습니다(`OCC: Missing compatible GOP - Not Found`, `Missing GOP on ConOut`, `Changed resolution to 0x0@0`; VFCT Creator `GOP3`는 계속 존재).
- 피커 이후 macOS 부팅 시간이 **약 7초 단축**됐습니다(피커→SSH: 21.4s → 14.6s). 32G BAR0 사이징 실패/재구성 비용이 줄어든 것으로 추정합니다.

### 2-5. 재기동 연속성 + journalctl + 최종 상태
```text
(quit 후) 호스트 lspci: Region 0: Memory at 840000000 (64-bit, prefetchable) [size=1G]   ← 유지
(재기동 후) query-pci macOS: BAR0 0x80000000 / KVM BAR0:Y BAR2:Y BAR5:Y, ssh tahoe OK (60.5s)
(재기동 종료 후) 호스트 lspci: Region 0: ... [size=1G]   ← 유지
journalctl -k (007_bar1g_journalctl_k.txt, 007_restart_journalctl_k.txt): vfio 관련 각 10줄, 모두 resetting / reset done → "no vfio errors"
$ pgrep -a qemu-system → (none)
```
- `007_bar1g_journalctl_k.txt`에 섞인 `apparmor="DENIED" profile="os-prober"`(`grub-mount`/`blkid`)와 XFS/JFS/Btrfs/raid6 모듈 로드 메시지(06:05:00~03)는 같은 시각 호스트에서 돈 **`os-prober`(update-grub 계열)** 활동입니다. VM/VFIO와는 무관합니다(제가 실행한 명령이 아님).

## 3. 아티팩트 / 로그 경로 (`bridge/artifacts/`)
- `007_privileged.sh`, `007_privileged_10.log`
- `007_snapshot.py`, `007_bar_table.py`, `007_bar_table.md`
- `007_bar1g_{picker,macos}_{query_pci.json,info_pci.txt,mtree_f.txt}`, `007_bar1g_{iodt,ioreg_grep,ioreg_pcidevices,spdisplays,ssh_whoami_sw_vers,journalctl_k}.txt`, `007_bar1g_serial.log`, `007_bar1g_qemu.stderr.log`, `007_bar1g_run.log`
- `007_restart_*` (위와 동일 구성), `007_restart_host_lspci_pre.txt`

## 4. 블로커 / 질문 / 다음 단계 제안
블로커 없음. 아래는 건의 사항이며, 모두 **미적용**입니다.
1. **[건의] BAR0 1GB 영구화 방안** — 현재 설정은 sysfs라서 **호스트를 재부팅하면 32G로 원복**되고, 그러면 macOS에서 BAR0가 다시 사라집니다.
   - **안 A (권장, 가장 단순)**: `run-tahoe-vfio.sh` 사전 검사에 "BAR0 크기 == 1G" 체크를 추가합니다. 불일치하면 `sudo …/007_privileged.sh 10` 실행을 안내하고 `[FAIL]` 처리합니다. 시스템 설정 변경이 없고, 재부팅 후 실수로 32G로 부팅하는 것을 막습니다.
   - **안 B**: 부팅 시 자동 적용하는 systemd oneshot unit(`After=systemd-modules-load`, vfio-pci 바인딩 후 `007_privileged.sh 10` 실행). 이번 태스크 금지 사항이라 생성하지 않았습니다.
   - 안 C: 커널 파라미터 방식(`pci=resource_alignment`는 해당 없음). 현재 커널에는 ReBAR 크기를 지정하는 표준 커맨드라인 옵션이 없는 것으로 알고 있습니다(미검증). 따라서 A+B 조합을 권장합니다.
2. **[참고] `driver_override=vfio-pci`**: 두 function에 설정된 상태로 남아 있습니다(비영구, 재부팅 시 해제). `amdgpu` 오바인딩을 막는 쪽이라 유지를 권장하지만, 해제가 필요하면 `echo > driver_override`로 지울 수 있습니다.
3. **[참고] BAR 크기 여유**: macOS가 BAR0/BAR2를 4G 아래(`0x80000000–0xcfffffff`)에 배치합니다. 현재 `max-ram-below-4g=1G` 덕분에 32비트 홀이 약 3G라 1G+256M가 들어갑니다. **2G(11)는 32비트 홀 배치를 고려하면 실패할 수 있으니**, 크기를 올릴 필요가 생기면 사전에 별도 검증하는 편이 좋겠습니다. 설계서 기준(BAR5 MMIO + SDMA)으로는 1G로 충분합니다.
4. **[보류 항목 재확인] GOP 부재**: BAR0 크기와 무관함을 이번에 재확인했습니다. 헤드리스 개발에는 영향이 없으므로 Director 일정에 따라 별도 태스크로 진행하면 됩니다(006 4-2 진단안 유효).
5. **[Phase 0 DoD 관점 요약]** VFIO 패스스루 부팅, 무인 부팅, `serial.log`, `ssh tahoe`(무비밀번호, 베이스 커밋), GDB 스텁, QMP, 3회 연속 재기동, VFIO 리셋 에러 0건, macOS `ioreg`에서 RX 7900 XTX 인식 + BAR0/BAR2/BAR5 정상 매핑까지 모두 실측으로 확인했습니다.
