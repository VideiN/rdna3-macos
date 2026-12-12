# AMD RDNA 3 (`gfx1100` / RX 7900 XTX) 네이티브 macOS 드라이버 최종 설계서

> [!NOTE]
> 이 문서는 `/grill-me` 설계 인터뷰를 통해 확정된 **7가지 아키텍처 결정**을 모두 반영한 개인 실험용 최종 설계 명세서입니다. 실제 코드 작성 전 청사진으로 사용하며, 현재 동작 중인 `reims-vgpu` / `metal2vulkan` / WSM 환경은 건드리지 않습니다.

---

## 1. 확정된 설계 결정 요약 (`/grill-me` 합의안)

| # | 설계 항목 | 확정된 결정 | 핵심 근거 |
|---|---|---|---|
| 1 | **개발·디버깅 환경 (Phase 0)** | **Linux(외장 SSD/듀얼부트) + KVM VFIO 패스스루** (BIOS에서 내장 Radeon 610M 활성화 또는 헤드리스 SSH로 호스트 유지) | 커널 패닉 시 10초 복구, QEMU 직렬/GDB 디버깅, 동일 하드웨어에서 Linux `amdgpu` 골든 MMIO 트레이스 확보 |
| 2 | **타깃 하드웨어 & OS** | **RX 7900 XTX (`1002:744c`, `SUBSYS_E4711DA2`, `REV_C8` / Navi 31 `gfx1100`) + macOS Tahoe 26.x (`x86_64`) 단일 집중** | 다중 칩셋 SMU/DCN 변형 및 다중 macOS XNU ABI 분기 제거로 초기 완성 속도 극대화 (단, IP Discovery는 동적 파싱) |
| 3 | **커널 Kext 아키텍처** | **하이브리드 C/C++ Kext** (`IOKit` 코어는 `reims-vgpu` 스타일 C++, Navi 31 레지스터 헤더와 IP 시퀀스는 Linux `amdgpu` 선택적 포팅) | LinuxKPI 심 부채 없이 XNU 네이티브 메모리/인터럽트/IOAccelerator 구조 유지 + 검증된 AMD 초기화 시퀀스 활용 |
| 4 | **셰이더 컴파일러** | **`metal2vulkan-air` (Apple AIR → SPIR-V) + Mesa `spirv_to_nir` → `ACO` (`gfx1100` ISA)** | 기존 `metal2vulkan`의 Apple AIR 번역 재활용 + RDNA 3 Wave32/64·POPS 최적화 및 초고속 컴파일 |
| 5 | **커맨드 제출 방식** | **단순 스트리밍 PM4 Type-3 / SDMA 6.0 인코더 유지 (DAG Planner 없음)** | RX 7900 XTX(960 GB/s + 96 MB Infinity Cache) 체급을 활용해 재배치 버그 제거 및 `WindowServer` 부팅 기간 대폭 단축 |
| 6 | **디스플레이 전략** | **2단계 분리**: Phase 1~4 UEFI GOP 선형 프레임버퍼(+ SDMA 스캔아웃 복사) → Phase 5 AMD **DCN 3.2** 네이티브 모드셋(5120×1440@120Hz/VSync/멀티모니터) + **SMU 13.0.0 DPM** | 30만 줄대 DCN 3.2와 3D/Metal 초기 가속을 분리해 위험 분산 |
| 7 | **프로젝트 성격** | **개인 실험용 프로젝트** (오픈소스 라이선스 정리 부담 없이 속도·기술 검증 우선) | 레퍼런스 코드/펌웨어/도구 통합 제약 최소화 |

---

## 2. 타깃 하드웨어 프로파일 (`Navi 31 XTX` / `1002:744c` Rev `C8`)

| 항목 | 상세 | 비고 |
|---|---|---|
| **PCI ID** | Vendor `0x1002`, Device `0x744C`, Subsys `0xE4711DA2` (Sapphire), Revision `0xC8` | |
| **PCI BAR 구성** | **BAR0**: VRAM (24 GB ReBAR 또는 256 MB 레거시), **BAR2**: Doorbell (8 MB+), **BAR5**: MMIO (512 KB / 1 MB) | Kext에서 ReBAR/비-ReBAR 양쪽 분기 |
| **IP 블록 버전** | `GC 11.0.0`, `MES 11.0`, `SDMA 6.0.0`, `PSP 13.0.0`, `SMU 13.0.0`, `IH 6.0`, `MMHUB 3.0.0`, `ATHUB 3.0.0`, `DCN 3.2.0`, `VCN 4.0.0` | VRAM 끝단 `IP Discovery` 바이너리에서 동적 로드 |
| **필수 `linux-firmware` 블롭** | `psp_13_0_0_sos.bin`, `psp_13_0_0_ta.bin`, `smu_13_0_0.bin`, `gc_11_0_0_pfp.bin`, `gc_11_0_0_me.bin`, `gc_11_0_0_mec.bin`, `gc_11_0_0_rlc.bin`, `gc_11_0_0_mes_2.bin`, `gc_11_0_0_mes1.bin`, `sdma_6_0_0.bin`, `dcn_3_2_0_dmcub.bin` (`vcn_4_0_0.bin`은 Phase 6 선택) | Kext 번들 내 `Contents/Resources/firmware/` 또는 `IOService` 유저랜드 로더로 주입 |

---

## 3. 전체 시스템 아키텍처

```mermaid
flowchart TD
    subgraph Userland["macOS Tahoe Userland (x86_64)"]
        Apps["WindowServer / CoreAnimation / Metal 3 Apps"]
        Frontend["RDNA3Metal.bundle (reims-vgpu/guest/bundle 프론트엔드 재활용)"]
        Compiler["Shader Compiler: libmetal2vulkan_air.a (AIR->SPIR-V) + libmesa_aco.a (SPIR-V->NIR->ACO gfx1100)"]
        Addr["AMD addrlib (GFX11 ADDR3 타일링/SW_64KB_R_X 계산)"]
        PM4["Streaming PM4 Type-3 & SDMA 6.0 Emitter (직접 IB 기록)"]
        UC["IOAcceleratorUserClient / Shared Command IB & Fence Wait"]
    end

    subgraph Kernel["macOS XNU Kernel (RDNA3Graphics.kext + Graft.kext)"]
        IOAccel["IOAccelerator2 / IOSurface VRAM-GTT Backing"]
        IOFB["IOFramebuffer / AGDC (Phase 1-4: UEFI GOP -> Phase 5: DCN 3.2)"]
        Core["RDNA3 IOKit Core (PCIe, BAR, MSI-X IH 6.0, GPUVM 4-Level PT, Buddy Allocator)"]
        IP["Selectively Ported AMD Navi 31 IP Modules (Discovery, PSP 13.0, SMU 13.0, RLC, GC 11.0, MES 11.0, SDMA 6.0, DCN 3.2)"]
    end

    subgraph Hardware["AMD Radeon RX 7900 XTX (1002:744c Rev C8, Navi 31)"]
        GPU["GC 11.0.0 / MES 11.0 / SDMA 6.0 / DCN 3.2 / 24GB GDDR6"]
    end

    Apps --> Frontend
    Frontend --> Compiler
    Frontend --> Addr
    Frontend --> PM4
    PM4 --> UC
    UC --> IOAccel
    Apps --> IOFB
    IOAccel --> Core
    IOFB --> Core
    Core --> IP
    IP --> GPU
```

---

## 4. 코드 재활용 & 레퍼런스 매핑 (실제 파일 단위)

### 4.1 `reims-vgpu/guest`에서 그대로 재활용할 파일 vs 교체할 파일
현재 로컬 `E:\reims-vgpu-latest\guest\`에 이미 **macOS Tahoe 26.7 (Darwin 25.6.0) 검증 완료** 코드가 있습니다.

| 구분 | 유지/적응 (macOS ABI 계층) | 교체 (가상 PCI RPC → RDNA 3 네이티브 백엔드) |
|---|---|---|
| **번들 주입 (`guest/graft`)** | `Graft.kext` 전체 + `graft.json` (번들 경로만 `RDNA3Metal.bundle`로 변경) | 없음 |
| **커널 (`guest/kext/src`)** | `ReimsGraphics.cpp` (`IOFramebuffer`), `RgfxAccelerator*.cpp` (`IOAccelerator2`), `RgfxAcceleratorUserClient*.cpp`, `RgfxDeviceControl.cpp` (`AGDC`), `RgfxBootConsole.hpp`, `RgfxDisplayBounds.hpp` | `RgfxControlRing.hpp`, `RgfxCompletionArm.hpp`, 가상 PCI MMIO/ring 계층 → **`RDNA3Device` / `RDNA3GpuVm` / `RDNA3Mes` / `RDNA3Sdma` / `RDNA3Ih`**로 교체 |
| **Metal 유저랜드 (`guest/bundle/src`)** | `RgfxMetalDevice*.mm`, `RgfxBuffer.mm`, `RgfxTexture.mm`, `RgfxHeap.mm`, `RgfxIOSurface.mm`, `RgfxLibrary*.mm`, `RgfxFunction*.mm`, `RgfxRenderPipelineState.mm`, `RgfxComputePipelineState.mm`, `RgfxDepthStencilState.mm`, `RgfxSampler.mm`, `RgfxArgumentEncoder.mm`, `RgfxBinaryArchive*.mm`, `RgfxEvent.mm`, `RgfxSharedEvent.mm`, `RgfxFence.mm`, `RgfxReflection*.mm`, `RgfxSpiForwarders.mm`, `RgfxCaps.cpp`, `RgfxCompletionThread.cpp` | `RgfxSerializer.cpp`, `RgfxRingWriter.cpp`, `RgfxReplyReader.cpp`, `RgfxWireLayout.cpp`, `RgfxEncoder.cpp`, `RgfxDoorbellPage.hpp` → **Streaming PM4 Type-3 / SDMA 6.0 Emitter + `libmetal2vulkan_air` + `libmesa_aco` + `addrlib`**로 교체 |

### 4.2 Linux `amdgpu` / Mesa 핵심 참조 파일 맵

| 하위 시스템 | 참조 원본 (Linux 커널 / Mesa) | 포팅 범위 |
|---|---|---|
| **IP Discovery** | `drivers/gpu/drm/amd/amdgpu/amdgpu_discovery.c` | VRAM 끝단 바이너리 파싱 + IP 베이스 오프셋 테이블 |
| **SOC21 / MMHUB / GFXHUB** | `soc21.c`, `gfxhub_v3_0.c`, `mmhub_v3_0.c`, `gmc_v11_0.c` | 4-level GPUVM 페이지 테이블, TLB flush, FB/AGP/GART 주소 맵 |
| **PSP 13.0.0** | `psp_v13_0.c`, `amdgpu_psp.c` | SOS/TMR 초기화, ASD/TA/AUTOLOAD 펌웨어 검증 및 로드 |
| **SMU 13.0.0** | `pm/swsmu/smu13/smu_v13_0.c`, `smu_v13_0_0_ppt.c` | Phase 2: 최소 메시징/부트 클럭 유지 → Phase 6: 풀 DPM/팬/전력 |
| **GC 11.0.0 + RLC + MES 11.0** | `gfx_v11_0.c`, `mes_v11_0.c`, `amdgpu_mes.c` | RLC/CP/MEC 펌웨어, MES 11.0 파이프 초기화, 커널/유저 GFX·Compute 큐 매핑 |
| **SDMA 6.0.0** | `sdma_v6_0.c` | DMA linear/tiled 복사, 버퍼 fill, PTE 업데이트, GOP 스캔아웃 Blit |
| **Interrupts (IH 6.0)** | `ih_v6_0.c`, `amdgpu_irq.c` | MSI-X 인터럽트 링, Fence 완료/페이지폴트/VSync 이벤트 디스패치 |
| **3D 상태 & PM4 패킷** | Mesa `src/amd/vulkan/radv_cmd_buffer.c`, `si_cmd_buffer.c`, `radv_pipeline_graphics.c` | GFX11 Context/SH 레지스터, SRD 디스크립터, POPS(interlock), `ACQUIRE_MEM`/`RELEASE_MEM` |
| **셰이더 컴파일러 & 타일링** | `E:\metal2vulkan-latest\crates\metal2vulkan-air` + Mesa `src/compiler/spirv`, `src/compiler/nir`, `src/amd/compiler` (`ACO`), `src/amd/addrlib` | `x86_64-apple-darwin` 정적 라이브러리 빌드 |
| **DCN 3.2 (Phase 5)** | `drivers/gpu/drm/amd/display/dc/dcn32/`, `dmub/` | DP/HDMI 링크 트레이닝, DMCUB, CRTC/HUBP 페이지플립, EDID |

---

## 5. 권장 프로젝트 디렉토리 구조 (`rdna3-macos`)

```text
rdna3-macos/
├── kext/
│   ├── RDNA3Graphics/
│   │   ├── iokit/              # IOFramebuffer, IOAccelerator2, UserClient, AGDC, PCIe
│   │   ├── hal/                # GPUVM(4-level PT), VRAM/GTT Buddy Allocator, Fence, IRQ
│   │   ├── amd/                # 선택적 포팅된 Navi 31 IP (discovery, psp13, smu13, gfx11, mes11, sdma6, ih6)
│   │   ├── display/            # Phase 1-4: gop_fb.cpp | Phase 5: dcn32/
│   │   └── include/asic_reg/   # AMD Navi 31 레지스터 헤더 (gc_11_0_0, mmhub_3_0_0, dcn_3_2_0 등)
│   └── Graft/                  # reims-vgpu/guest/graft 기반 번들 주입 Kext
├── userland/
│   ├── RDNA3Metal.bundle/
│   │   ├── metal/              # reims-vgpu/guest/bundle의 Metal 3 ObjC++ 프론트엔드
│   │   ├── pm4/                # Streaming GFX11 PM4 Type-3 & SDMA 6.0 인코더, SRD 빌더
│   │   ├── shader/             # AIR -> SPIR-V -> NIR -> ACO 브릿지 + 디스크 셰이더 캐시
│   │   └── surface/            # IOSurface <-> addrlib GFX11 타일링 매핑
│   └── tools/
│       ├── rdna3-probe/        # Phase 1-2: IP Discovery 덤프, SDMA 복사/Compute 셰이더 CLI 테스트
│       └── air2aco/            # 오프라인 AIR -> SPIR-V -> NIR -> ACO gfx1100 디스어셈블리 CLI
├── third_party/
│   ├── metal2vulkan-air/       # Rust staticlib (x86_64-apple-darwin)
│   ├── mesa-aco/               # 추출된 Mesa util + spirv + nir + amd/common + aco + addrlib
│   └── firmware/navi31/        # linux-firmware Navi 31 바이너리 블롭
└── env/
    ├── linux-vfio/             # KVM QEMU 실행 스크립트, VFIO 바인딩, MMIO trace 스크립트
    └── opencore/               # 테스트용 OpenCore config.plist + Kext 로드 구성
```

---

## 6. 단계별 상세 실행 계획 (Phase 0 ~ Phase 6)

### Phase 0: Linux KVM VFIO 패스스루 개발 환경 & 골든 레퍼런스 구축
1. **BIOS & Linux 호스트 설정**:
   - BIOS에서 **내장 GPU(Radeon 610M) 활성화** 및 Primary Display를 iGPU로 지정(또는 헤드리스 SSH 접근 구성), `IOMMU` + `SVM` + `Above 4G Decoding` 활성화.
   - 외장 SSD(또는 별도 파티션)에 Linux(Arch/Fedora/Ubuntu 최신 커널 6.12+) 설치.
   - RX 7900 XTX (`1002:744c`) 및 오디오 함수(`1002:ab30`)의 IOMMU 그룹 격리 확인 후 `vfio-pci` 바인딩 스크립트 구성.
   - *(주의: RX 7900 XTX는 Reset Bug이 거의 없지만, VM 재시작 반복 안정성을 위해 `vendor-reset` 필요 여부 및 Linux FLR/BOCO 리셋 동작 사전 확인!)*
2. **골든 레퍼런스 트레이스 확보**:
   - VFIO 바인딩 전, Linux 네이티브 `amdgpu`로 RX 7900 XTX 부팅 시:
     - `/sys/kernel/debug/dri/0/amdgpu_firmware_info`
     - `/sys/class/drm/card*/device/ip_discovery/` 전체 트리 덤프
     - `dmesg`의 `amdgpu` 부트 로그(BAR 크기, VRAM/GTT 주소, PSP/SMU/MES/RLC 로드 순서, 클럭/전압 초기값) 저장.
3. **macOS Tahoe VFIO VM 구성**:
   - 기존 `E:\mac vm\macOS Tahoe\disks\current.qcow2` 복제본(또는 별도 테스트 디스크)을 Linux KVM QEMU에서 부팅.
   - `-device vfio-pci,host=XX:00.0,multifunction=on,rombar=1` + `-serial file:serial.log` + QEMU GDB 스텁(`-s`) + OpenCore `debug=0x14e keepsyms=1` 활성화.
- **완료 기준 (DoD)**: macOS Tahoe VM이 VFIO로 넘어온 물리 RX 7900 XTX (`1002:744c` Rev `C8`)를 `ioreg`에서 인식하고, 테스트용 빈 Kext 로드/언로드 및 패닉 후 15초 내 VM 재기동 루프가 안정 동작.

---

### Phase 1: PCIe 프로브, IP Discovery & UEFI GOP `IOFramebuffer`
1. **PCIe & BAR 매핑**:
   - `IOPCIDevice` 매칭 (`1002:744c`), Bus Master + Memory Space 활성화.
   - BAR0 (VRAM), BAR2 (Doorbell), BAR5 (MMIO) `mapDeviceMemoryWithRegister` 매핑 및 레지스터 read/write 헬퍼(`RREG32`/`WREG32`) 구현.
   - ReBAR 24 GB 환경과 256 MB 레거시 BAR 환경(`MM_INDEX`/`MM_DATA` 간접 접근 포함) 분기.
2. **IP Discovery 동적 파싱**:
   - VRAM 끝(`VRAM_SIZE - 64KB`)에서 `binary_header` 시그니처 검증 후 `GC 11.0.0`, `MES 11.0`, `SDMA 6.0.0`, `PSP 13.0.0`, `SMU 13.0.0`, `IH 6.0`, `MMHUB 3.0.0`, `DCN 3.2.0`의 인스턴스별 레지스터 베이스 오프셋 테이블 구축.
   - Phase 0에서 Linux `amdgpu`로 덤프한 `ip_discovery` 값과 100% 일치 검증.
3. **최소 `IOFramebuffer` (UEFI GOP 래퍼)**:
   - macOS 부트 인자(`PE_state.video`)의 GOP 물리 주소·폭·높이·스트라이드를 `reims-vgpu/guest/kext/src/ReimsGraphics.cpp` 구조에 연결.
- **완료 기준 (DoD)**: `RDNA3Graphics.kext`가 RX 7900 XTX의 모든 IP 오프셋을 Linux 골든 덤프와 100% 일치하게 출력하고, UEFI GOP 프레임버퍼로 macOS 데스크톱 부팅 성공.

---

### Phase 2: 펌웨어 부트, GPUVM, SDMA 복사 & 첫 Compute 셰이더 ("Hello GPU")
1. **펌웨어 부트 파이프라인**:
   - `PSP 13.0.0` 초기화 → `TMR` 예약 → `AUTOLOAD` 모드로 `SMU 13.0.0`, `RLC`, `GC 11.0.0 (PFP/ME/MEC)`, `MES 11.0`, `SDMA 6.0.0` 펌웨어 순차 로드 및 완료 확인.
   - `SMU 13.0.0`은 초기엔 부트 기본 상태(Safe Clock) 유지.
2. **GPUVM & 메모리 관리자**:
   - VRAM Buddy Allocator (고정 24 GB 중 GOP 영역·PSP TMR·커널 예약 영역 제외).
   - 시스템 메모리(GTT) `IOBufferMemoryDescriptor` + `IODMACommand` 64-bit DMA 주소 매핑.
   - `gfxhub_v3_0` / `mmhub_v3_0` **4-Level GPUVM 페이지 테이블** (`PDB2 → PDB1 → PDB0 → PTB`) 및 컨텍스트별 VMID 할당 + TLB 무효화.
3. **MSI-X 인터럽트 & 큐 실행**:
   - `IH 6.0` 링 버퍼 + MSI-X 핸들러 등록.
   - **SDMA 6.0.0** 커널 링 기동 → Doorbell write → Linear Copy + Fence Write + Interrupt 수신.
   - **MES 11.0** 파이프 기동 → Compute 큐(HQD) 생성 및 매핑 → `DISPATCH_DIRECT` 실행.
- **완료 기준 (DoD)**:
  - `rdna3-probe` CLI 도구로 **SDMA 6.0 시스템 메모리 ↔ VRAM 복사(16 MB)** 바이트 단위 100% 일치 확인.
  - 수동 어셈블리한 최소 `gfx1100` Compute 커널(`buffer[tid] = tid * 2 + 1`) 실행 및 Fence 인터럽트 수신 성공!

---

### Phase 3: `metal2vulkan-air` + Mesa `ACO` 통합 & 스트리밍 PM4 오프스크린 Metal 3
> [!TIP]
> 이 단계의 **셰이더 컴파일러(`air2aco`) 작업은 Linux/macOS에서 실제 GPU 없이도 Phase 0~2와 병렬로 미리 검증**할 수 있습니다!

1. **셰이더 컴파일러 정적 라이브러리 구축 (`air2aco`)**:
   - `E:\metal2vulkan-latest\crates\metal2vulkan-air`를 `x86_64-apple-darwin` Rust `staticlib`으로 빌드 (`AIR` → `SPIR-V` + 리소스 바인딩 메타데이터).
   - Mesa에서 `util`, `spirv`, `nir`, `amd/common`, `amd/compiler (ACO)`만 추출해 `x86_64-apple-darwin`용 `libmesa_aco.a` 빌드 (Linux 전용 헤더 최소 shim).
   - ABI 규약 정의: Metal Buffer/Texture/Sampler 슬롯 → GFX11 **User Data SGPR + SRD 디스크립터 테이블** 매핑 규약 확정 (RADV의 descriptor set 레이아웃 방식 차용).
2. **단순 스트리밍 PM4 Type-3 인코더 구현**:
   - 인코더 호출(`setRenderPipelineState`, `setVertexBuffer`, `drawPrimitives`, `dispatchThreadgroups` 등) 시점에 **즉시 커맨드 버퍼 IB(Indirect Buffer)에 GFX11 PM4 패킷 기록** (DAG 재배치 없음).
   - GFX11 필수 상태 설정: Golden Context Registers, `PA_SC_*`, `CB_COLOR0_*`, `DB_Z_INFO`, `SPI_SHADER_PGM_*`, `VGT_PRIMITIVE_TYPE`, `PKT3_DRAW_INDEX_AUTO` / `PKT3_DRAW_INDEX_2`.
   - 보수적이지만 확실한 동기화: 패스/블릿 경계마다 GFX11 `PKT3_ACQUIRE_MEM` / `PKT3_RELEASE_MEM` (GL0/GL1/GL2/CB/DB flush) 발행.
3. **`RDNA3Metal.bundle` 1차 통합**:
   - `reims-vgpu/guest/bundle`의 ObjC++ Metal 3 프론트엔드에 `RDNA3UserClient` ioctl + 스트리밍 PM4 + `air2aco` 연결.
   - `Graft.kext`로 macOS Tahoe에 주입.
- **완료 기준 (DoD)**:
  - `MTLCreateSystemDefaultDevice()`가 `"AMD Radeon RX 7900 XTX"` 반환.
  - 실제 Metal 3 샘플 앱(삼각형 렌더링 + 텍스처 샘플링 + Compute 커널)이 오프스크린 `MTLTexture`에 렌더링되고 PNG 덤프 픽셀이 레퍼런스와 일치.

---

### Phase 4: `WindowServer` / CoreAnimation / Liquid Glass 구동
1. **`IOSurface` ↔ GFX11 `addrlib` 타일링 공유**:
   - Mesa `src/amd/addrlib` (`ADDR3` / GFX11)를 링크해 `IOSurface` 텍스처의 타일링 모드(`SW_64KB_R_X`, `SW_64KB_D_X`, Linear)와 stride/offset을 프로세스 간 공유.
   - `WindowServer`가 최종 스캔아웃 `IOSurface`를 커밋할 때마다 **SDMA 6.0(또는 Compute Blit)으로 Phase 1의 UEFI GOP 선형 프레임버퍼에 복사** → DCN 3.2 없이도 실제 모니터에 가속 데스크톱 표시!
2. **Apple TBDR Programmable Blending(`[[color(n)]]`) → RDNA 3 POPS 구현**:
   - `metal2vulkan-air`가 방출하는 `BeginInvocationInterlockEXT` / `EndInvocationInterlockEXT`를 Mesa `ACO`의 **GFX11 POPS (`DB_SHADER_CONTROL.PRIMITIVE_ORDERED_PIXEL_SHADING` + `s_wait_event` / `export_ready`)**로 낮춰 Liquid Glass와 CoreAnimation 블렌딩 구현.
3. **macOS 시스템 앱 필수 Metal 3 기능 보강**:
   - Argument Buffers (Tier 2), Binary Archive / 디스크 셰이더 캐시(부팅/앱 실행 스터터링 방지), MSAA Resolve, Depth/Stencil, sRGB/BGRA10A2 포맷, `MTLSharedEvent` (프로세스 간 GPU Fence 동기화).
- **완료 기준 (DoD)**:
  - macOS Tahoe **`WindowServer` 부팅 성공** — 로그인 화면, Dock, Safari, Control Center(Liquid Glass), HTML5 Fishbowl이 RX 7900 XTX 네이티브 Metal 가속으로 정상 렌더링!
  - *(이 시점에서 실측 프레임타임 프로파일링 후, Control Center 등에서 실제 병목이 확인될 경우에만 선택적으로 `DontCare` store 복원이나 배리어 축소를 추가.)*

---

### Phase 5: AMD DCN 3.2 네이티브 디스플레이 엔진 & SMU 13.0.0 DPM
1. **DCN 3.2 + DMCUB 펌웨어 포팅**:
   - `drivers/gpu/drm/amd/display/dc`에서 `dcn32` / `dcn321` / `dmub` / `link` / `clk_mgr/dcn32`만 발췌해 포팅.
   - **XNU 커널 FPU 제약 해결**: `DC_FP_START()` / `DC_FP_END()`가 호출되는 대역폭/DML(Display Mode Library) 계산부를 XNU 커널 FPU 저장/복원 래퍼 또는 전용 유저랜드 모드셋 헬퍼로 격리.
   - DisplayPort 1.4/2.1 & HDMI 2.1 링크 트레이닝, AUX/EDID 파싱, **5120×1440@120Hz** 모드셋.
2. **네이티브 스캔아웃 & `AGDC`**:
   - GOP Blit 제거 → HUBP Primary Plane을 `WindowServer` 스캔아웃 `IOSurface`에 직접 바인딩 + **CRTC PFLIP 하드웨어 VSync 인터럽트** + 하드웨어 커서 + 멀티모니터 핫플러그(HPD) + DPMS 절전.
3. **SMU 13.0.0 풀 DPM**:
   - 유휴 클럭/전압 다운스케일링(유휴 20~30W대), 부하 시 부스트 클럭·온도 기반 팬 제어 활성화.
- **완료 기준 (DoD)**:
  - RX 7900 XTX DP/HDMI 포트에서 5120×1440@120Hz 네이티브 출력, 테어링 0, 유휴 전력 정상화, 다중 모니터 연결/해제 안정 동작.

---

### Phase 6: 안정성(GPU Reset), 미디어(VCN 4.0 선택) & 베어메탈 이식
1. **GPU Hang 감지 & 복구**:
   - Fence 타임아웃 감시 워치독 → MES 큐 선점/리셋 → 필요 시 Mode-1 GPU Reset 후 `WindowServer` 재연결.
2. **(선택) VCN 4.0.0 하드웨어 비디오 디코더**:
   - H.264 / HEVC / AV1 디코딩 링 + `VideoToolbox` 연동.
3. **베어메탈 OpenCore macOS 전환**:
   - KVM VFIO에서 100% 검증된 `RDNA3Graphics.kext` + `Graft.kext` + `RDNA3Metal.bundle`을 베어메탈 macOS Tahoe OpenCore EFI에 탑재 (BIOS에서 iGPU를 다시 끄거나 유지 선택 가능).

---

## 7. 핵심 리스크 체크리스트 & 완화 대책

| 리스크 | 발생 시점 | 완화 대책 |
|---|---|---|
| **PSP 13.0 / MES 11.0 부트 중 침묵(Hang)** | Phase 2 | Phase 0 Linux `amdgpu` 골든 MMIO 트레이스 및 펌웨어 로딩 순서/레지스터 값 1:1 대조 |
| **VFIO 패스스루 VM 재부팅 시 GPU 리셋 실패** | Phase 0 | Linux 호스트에서 `vfio-pci` 바인딩/언바인딩 반복 테스트 선행, 필요 시 `amdgpu` 바인드→언바인드 리셋 훅 추가 |
| **Mesa `ACO` macOS `x86_64` 빌드 마찰** | Phase 3 | `src/compiler/nir` + `src/amd/compiler` 최소 서브트리만 별도 CMake/Meson 타깃으로 분리하고 `air2aco` CLI로 먼저 단독 검증 |
| **단순 스트리밍 PM4에서 Liquid Glass 1% low 저하** | Phase 4 | Phase 4 동작 확인 후 실측 프로파일링으로 확인 → 필요 시에만 `STORE_OP_DONT_CARE` 복원·배리어 경량화를 국소 추가 |
| **DCN 3.2 커널 FPU 패닉 (`kernel_fpu_begin` 부재)** | Phase 5 | Phase 1~4는 GOP로 격리; Phase 5에서는 DML 모드 계산을 유저랜드 데몬(또는 안전 FPU 래퍼)으로 분리해 XNU 커널 패닉 원천 차단 |

---

## 8. 바로 시작할 때의 권장 첫 스텝 (병렬 트랙)

나중에 실제 구현에 착수하실 때는 아래 **두 트랙을 병렬로 시작**하면 대기 시간 없이 가장 빠르게 진척됩니다:

- **트랙 A (하드웨어/커널 — Phase 0 → Phase 1)**:
  1. BIOS에서 Radeon 610M iGPU 활성화 여부 및 Linux 외장 SSD 부팅 시 RX 7900 XTX(`1002:744c` Rev `C8`) IOMMU 그룹 분리 확인.
  2. Linux 네이티브 `amdgpu`에서 `ip_discovery`, `amdgpu_firmware_info`, `dmesg` 골든 덤프 확보.
  3. Linux KVM macOS Tahoe VM에 RX 7900 XTX VFIO 패스스루 부팅 성공.
- **트랙 B (오프라인 셰이더/ABI — 지금 Windows/macOS VM에서도 즉시 착수 가능)**:
  1. `E:\metal2vulkan-latest\crates\metal2vulkan-air`를 `x86_64-apple-darwin` 라이브러리로 빌드 테스트.
  2. Mesa `spirv_to_nir` + `ACO`를 추출해 `air2aco` CLI로 실제 macOS Metal 셰이더 1개를 **`gfx1100` 어셈블리**까지 컴파일 성공 확인.
  3. `E:\reims-vgpu-latest\guest\`에서 가상 PCI RPC 파일과 순수 macOS ABI 파일을 분리한 초기 `rdna3-macos` 스켈레톤 생성.
