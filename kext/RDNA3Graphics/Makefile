# RDNA3Graphics.kext — Phase 2.6 (user VM + N48N user client; see iokit/RDNA3Graphics.hpp); earlier: Phase 2.2 (BAR mapping + IP Discovery + PSP 13.0.0 SOS load + KM ring / TOC / SMC / TMR
#                                + SMU 13.0.0 version queries + IH 6.0 MSI ring + non-PSP FW load + AUTOLOAD_RLC)
#   make          build build/RDNA3Graphics.kext   (macOS guest, Xcode)
#   make test     host unit tests (discovery/reg_base vs golden dump; psp_ucode/smu_ucode/smu13/psp13 vs firmware +
#                 simulators)
#   FW=<dir>      directory holding psp_13_0_0_sos.bin, smu_13_0_0.bin, sdma_6_0_0.bin and
#                 gc_11_0_0_{pfp,me,mec,mes_2,mes1,imu,rlc}.bin (default ../../third_party/firmware/navi31; never committed)
#   make clean
NAME     = RDNA3Graphics
BUNDLE   = com.rdna3macos.RDNA3Graphics
VERSION  = 0.16.3
BUILD    = build
KEXT     = $(BUILD)/$(NAME).kext
GOLDEN  ?= ../../golden-dump/ip_discovery_summary.txt
FW      ?= ../../third_party/firmware/navi31
SOS_BIN  = $(FW)/psp_13_0_0_sos.bin
SMU_BIN  = $(FW)/smu_13_0_0.bin
# Phase 2.2 autoload set (gfx_ucode.hpp FileId order): file name -> C symbol rdna3_fw_<name with . and - as _>
GFX_FW   = sdma_6_0_0 gc_11_0_0_pfp gc_11_0_0_me gc_11_0_0_mec gc_11_0_0_mes_2 gc_11_0_0_mes1 gc_11_0_0_imu \
           gc_11_0_0_rlc dcn_3_2_0_dmcub vcn_4_0_0
GFX_OBJS = $(GFX_FW:%=$(BUILD)/obj/gen/%_fw.o)
GEN      = $(BUILD)/gen
.DEFAULT_GOAL := all

SRCS_CXX = iokit/RDNA3Graphics.cpp amd/discovery.cpp amd/reg_base.cpp amd/psp_ucode.cpp amd/smu_ucode.cpp amd/smu13.cpp amd/smu13_setup.cpp amd/smu13_pin.cpp amd/smu13_dal.cpp amd/gfx11_recover.cpp amd/sdma6.cpp amd/gfxhub3.cpp \
           amd/psp13.cpp amd/gfx_ucode.cpp amd/ih6.cpp amd/gfx11_cp.cpp amd/mes11.cpp amd/gpuvm.cpp \
           iokit/RDNA3UserVm.cpp iokit/RDNA3UserClient.cpp amd/dcn32.cpp amd/dmub32.cpp amd/dcn32_ddc.cpp amd/dcn32_dplink.cpp amd/dcn32_scanout.cpp amd/dcn32_dpwatch.cpp amd/dcn32_lowpower.cpp amd/dcn32_flip.cpp iokit/RDNA3Dcn32.cpp iokit/RDNA3DcnFlip.cpp iokit/RDNA3LowPower.cpp \
           iokit/RDNA3FBSquatter.cpp iokit/RDNA3SmuPin.cpp iokit/RDNA3GfxCg.cpp amd/gfx11_cg.cpp \
           amd/vcn4.cpp amd/mmhub3.cpp iokit/RDNA3Vcn4.cpp
SRCS_C   = iokit/kmod_info.c
OBJS     = $(SRCS_CXX:%.cpp=$(BUILD)/obj/%.o) $(SRCS_C:%.c=$(BUILD)/obj/%.o) $(BUILD)/obj/gen/psp_13_0_0_sos_fw.o \
           $(BUILD)/obj/gen/smu_13_0_0_fw.o $(GFX_OBJS)
HDRS     = $(wildcard amd/*.hpp amd/*.h iokit/*.hpp)

# firmware embedded at build time (tools/bin2c.py); build/ is git-ignored
$(GEN)/psp_13_0_0_sos_fw.c: $(SOS_BIN) tools/bin2c.py
	python3 tools/bin2c.py $(SOS_BIN) $@ rdna3_psp_13_0_0_sos
$(GEN)/smu_13_0_0_fw.c: $(SMU_BIN) tools/bin2c.py
	python3 tools/bin2c.py $(SMU_BIN) $@ rdna3_smu_13_0_0
$(GEN)/%_fw.c: $(FW)/%.bin tools/bin2c.py
	python3 tools/bin2c.py $< $@ rdna3_fw_$*

.PHONY: all test clean
all: $(KEXT)

ifeq ($(shell uname -s),Darwin)
SDK      := $(shell xcrun --sdk macosx --show-sdk-path)
KERNEL    = $(SDK)/System/Library/Frameworks/Kernel.framework/Headers
COMMON    = -arch x86_64 -isysroot $(SDK) -mmacosx-version-min=11.0 -mkernel -nostdinc -isystem $(KERNEL) \
            -DKERNEL -DBUNDLE_ID='"$(BUNDLE)"' -DBUNDLE_VERSION='"$(VERSION)"' \
            -Os -Wall -Wextra -Werror -Wno-deprecated-declarations -I.  # IOPCIDevice is marked "Use PCIDriverKit"
CXXFLAGS  = $(COMMON) -std=c++17 -fapple-kext -fno-rtti -fno-exceptions
CFLAGS    = $(COMMON) -std=c11
LDFLAGS   = -arch x86_64 -isysroot $(SDK) -mmacosx-version-min=11.0 -mkernel -nostdlib -lkmod -lcc_kext -Xlinker -kext

$(BUILD)/obj/%.o: %.cpp $(HDRS)
	@mkdir -p $(dir $@)
	xcrun clang++ $(CXXFLAGS) -c $< -o $@
$(BUILD)/obj/%.o: %.c
	@mkdir -p $(dir $@)
	xcrun clang $(CFLAGS) -c $< -o $@
$(BUILD)/obj/gen/%.o: $(GEN)/%.c
	@mkdir -p $(dir $@)
	xcrun clang $(CFLAGS) -c $< -o $@

$(KEXT): $(OBJS) Info.plist
	@mkdir -p $(KEXT)/Contents/MacOS
	xcrun clang++ $(LDFLAGS) $(OBJS) -o $(KEXT)/Contents/MacOS/$(NAME)
	sed -e 's/@VERSION@/$(VERSION)/g' Info.plist > $(KEXT)/Contents/Info.plist
	plutil -lint $(KEXT)/Contents/Info.plist
	codesign --force --sign - --timestamp=none $(KEXT)
	@echo "built $(KEXT)"
else
$(KEXT):
	@echo "kext build requires macOS (run 'make' in the guest); 'make test' works here" && false
endif

# ---- host unit test (no kernel headers; plain C++17) ----
HOSTCXX ?= $(shell command -v clang++ 2>/dev/null || echo g++)
HOST_SRCS = tools/test_discovery.cpp amd/discovery.cpp amd/reg_base.cpp
HOSTFLAGS = -std=c++17 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.
$(BUILD)/test_discovery: $(HOST_SRCS) amd/discovery.hpp amd/reg_base.hpp amd/navi31_regs.hpp
	@mkdir -p $(BUILD)
	$(HOSTCXX) $(HOSTFLAGS) $(HOST_SRCS) -o $@
PSP_SRCS = tools/test_psp.cpp amd/psp_ucode.cpp amd/smu_ucode.cpp amd/smu13.cpp amd/psp13.cpp
$(BUILD)/test_psp: $(PSP_SRCS) amd/psp_ucode.hpp amd/smu_ucode.hpp amd/smu13.hpp amd/psp13.hpp amd/hwio.hpp
	@mkdir -p $(BUILD)
	$(HOSTCXX) $(HOSTFLAGS) $(PSP_SRCS) -o $@

GFX_SRCS = tools/test_gfx.cpp amd/gfx_ucode.cpp amd/ih6.cpp amd/psp13.cpp amd/psp_ucode.cpp
$(BUILD)/test_gfx: $(GFX_SRCS) amd/gfx_ucode.hpp amd/ih6.hpp amd/psp13.hpp amd/hwio.hpp
	@mkdir -p $(BUILD)
	$(HOSTCXX) $(HOSTFLAGS) $(GFX_SRCS) -o $@

SMU_SRCS = tools/test_smu.cpp amd/smu13.cpp amd/smu13_setup.cpp amd/smu13_pin.cpp amd/smu13_dal.cpp
$(BUILD)/test_smu: $(SMU_SRCS) tools/test_smu_pin.inc tools/test_smu_dal.inc amd/smu13_dal.hpp amd/smu13.hpp amd/smu13_setup.hpp amd/smu13_pin.hpp amd/n48n_abi.h amd/hwio.hpp
	@mkdir -p $(BUILD)
	$(HOSTCXX) $(HOSTFLAGS) $(SMU_SRCS) -o $@
# task 046: the PCIe dead-link latch
LINK_SRCS = tools/test_link.cpp amd/smu13.cpp amd/smu13_pin.cpp
$(BUILD)/test_link: $(LINK_SRCS) amd/link_guard.hpp amd/smu13.hpp amd/smu13_pin.hpp amd/vram_write.hpp amd/hwio.hpp
	@mkdir -p $(BUILD)
	$(HOSTCXX) $(HOSTFLAGS) $(LINK_SRCS) -o $@
SDMA_SRCS = tools/test_sdma.cpp amd/sdma6.cpp amd/gfxhub3.cpp amd/psp_ucode.cpp
$(BUILD)/test_sdma: $(SDMA_SRCS) amd/sdma6.hpp amd/gfxhub3.hpp amd/navi31_regs.hpp amd/psp_ucode.hpp amd/hwio.hpp
	@mkdir -p $(BUILD)
	$(HOSTCXX) $(HOSTFLAGS) $(SDMA_SRCS) -o $@
CG_SRCS = tools/test_cg.cpp amd/sdma6.cpp amd/gfx11_cg.cpp
$(BUILD)/test_cg: $(CG_SRCS) amd/sdma6.hpp amd/gfx11_cg.hpp amd/cp_layout.hpp amd/navi31_regs.hpp amd/hwio.hpp
	@mkdir -p $(BUILD)
	$(HOSTCXX) $(HOSTFLAGS) $(CG_SRCS) -o $@
CP_SRCS = tools/test_cp.cpp amd/gfx11_cp.cpp
CP_HDRS = amd/gfx11_cp.hpp amd/cp_layout.hpp amd/nbio43_db.hpp amd/csb_gfx11_data.hpp amd/navi31_regs.hpp amd/hwio.hpp
$(BUILD)/test_cp: $(CP_SRCS) $(CP_HDRS)
	@mkdir -p $(BUILD)
	$(HOSTCXX) $(HOSTFLAGS) $(CP_SRCS) -o $@
MES_SRCS = tools/test_mes.cpp amd/mes11.cpp amd/gfx11_cp.cpp
$(BUILD)/test_mes: $(MES_SRCS) amd/mes11.hpp $(CP_HDRS)
	@mkdir -p $(BUILD)
	$(HOSTCXX) $(HOSTFLAGS) $(MES_SRCS) -o $@
LINUX_REF ?= $(HOME)/.cache/rdna3-ref/linux-ref
GC_OFFSET_H = $(LINUX_REF)/gc_11_0_0_offset.h
SMUIO_OFFSET_H = $(LINUX_REF)/smuio_13_0_6_offset.h
DCN_OFFSET_H = $(LINUX_REF)/dcn_3_2_0_offset.h
NBIO_OFFSET_H = $(LINUX_REF)/nbio_4_3_0_offset.h
DCN_SRCS = tools/test_dcn.cpp amd/dcn32.cpp amd/dmub32.cpp amd/dcn32_ddc.cpp amd/dcn32_dplink.cpp amd/dcn32_scanout.cpp amd/dcn32_dpwatch.cpp amd/dcn32_lowpower.cpp amd/dcn32_flip.cpp
DMCUB_BIN = $(FW)/dcn_3_2_0_dmcub.bin
$(BUILD)/test_dcn: $(DCN_SRCS) amd/dcn32.hpp amd/dcn32_regs.inc amd/vbios_obj.hpp amd/hwio.hpp amd/dmub32.hpp amd/dcn32_ddc.hpp amd/dcn32_dplink.hpp amd/dcn32_scanout.hpp amd/dcn32_dpwatch.hpp amd/dcn32_lowpower.hpp amd/dcn32_flip.hpp amd/rdna3_fb_abi.h tools/test_dcn_flip.inc tools/test_dcn_bc.inc tools/test_dcn_dl.inc tools/test_dcn_so.inc tools/test_dcn_watch.inc tools/test_dcn_lowpower.inc
	@mkdir -p $(BUILD)
	$(HOSTCXX) $(HOSTFLAGS) $(DCN_SRCS) -o $@
REC_SRCS = tools/test_recover.cpp amd/gfx11_recover.cpp
$(BUILD)/test_recover: $(REC_SRCS) amd/gfx11_recover.hpp amd/gpuvm.hpp amd/hwio.hpp
	@mkdir -p $(BUILD)
	$(HOSTCXX) $(HOSTFLAGS) $(REC_SRCS) -o $@
# task 031: VCN 4.0 + MMHUB 3.0 (headers vendored in third_party/amdgpu-headers)
AMDGPU_HDRS ?= ../../third_party/amdgpu-headers
VCN_BIN   = $(FW)/vcn_4_0_0.bin
VCN_SRCS = tools/test_vcn.cpp amd/vcn4.cpp amd/mmhub3.cpp amd/smu13.cpp
$(BUILD)/test_vcn: $(VCN_SRCS) amd/vcn4.hpp amd/mmhub3.hpp amd/gpuvm.hpp amd/cp_layout.hpp amd/smu13.hpp amd/hwio.hpp amd/gfx11_cp.hpp
	@mkdir -p $(BUILD)
	$(HOSTCXX) $(HOSTFLAGS) $(VCN_SRCS) -o $@
VM_SRCS = tools/test_vm.cpp amd/gpuvm.cpp amd/gfx11_cp.cpp
$(BUILD)/test_vm: $(VM_SRCS) amd/map_table.hpp amd/gpuvm.hpp amd/vm_tables.hpp amd/n48n_abi.h amd/rdna3_surfmark_abi.h amd/vram_write.hpp $(CP_HDRS)
	@mkdir -p $(BUILD)
	$(HOSTCXX) $(HOSTFLAGS) $(VM_SRCS) -o $@
# guest tool (macOS): N48N user-client end-to-end test, tests 1-5 of task 018
$(BUILD)/rdna3_submit_test: tools/rdna3_submit_test.c tools/fd3_shader.h amd/n48n_abi.h
	@mkdir -p $(BUILD)
	xcrun clang -std=c11 -O2 -Wall -Wextra -Werror -I. tools/rdna3_submit_test.c -framework IOKit \
	    -framework CoreFoundation -o $@
submit_test: $(BUILD)/rdna3_submit_test
# task 044: Hi-VRAM (VRAM above BAR0): placement, zeroing, GPU copies, accounting (no root needed)
$(BUILD)/rdna3_hivram_test: tools/rdna3_hivram_test.c tools/fd3_shader.h amd/n48n_abi.h
	@mkdir -p $(BUILD)
	xcrun clang -std=c11 -O2 -Wall -Wextra -Werror -I. tools/rdna3_hivram_test.c -framework IOKit \
	    -framework CoreFoundation -o $@
hivram_test: $(BUILD)/rdna3_hivram_test
.PHONY: hivram_test
# task 048: 2,500 live BOs and mappings on one connection (no root needed)
$(BUILD)/rdna3_map_cap_test: tools/rdna3_map_cap_test.c tools/fd3_shader.h amd/n48n_abi.h
	@mkdir -p $(BUILD)
	xcrun clang -std=c11 -O2 -Wall -Wextra -Werror -I. tools/rdna3_map_cap_test.c -framework IOKit \
	    -framework CoreFoundation -o $@
map_cap_test: $(BUILD)/rdna3_map_cap_test
.PHONY: map_cap_test
# task 033: 24 N48N connections (VM contexts) through the 7 hardware VMIDs, WRITE_DATA waves, no root needed
$(BUILD)/rdna3_ctx_stress: tools/rdna3_ctx_stress.c amd/n48n_abi.h
	@mkdir -p $(BUILD)
	xcrun clang -std=c11 -O2 -Wall -Wextra -Werror -I. tools/rdna3_ctx_stress.c -framework IOKit \
	    -framework CoreFoundation -o $@
ctx_stress: $(BUILD)/rdna3_ctx_stress
# task 031: VCN decode create / destroy through N48N in a user VMID (MMHUB), then GFX / compute (run with sudo)
$(BUILD)/rdna3_vcn_test: tools/rdna3_vcn_test.c tools/fd3_shader.h amd/n48n_abi.h
	@mkdir -p $(BUILD)
	xcrun clang -std=c11 -O2 -Wall -Wextra -Werror -I. tools/rdna3_vcn_test.c -framework IOKit \
	    -framework CoreFoundation -o $@
vcn_test: $(BUILD)/rdna3_vcn_test
.PHONY: vcn_test
# task 029 (W4): live fault injection + SQ_CMD soft recovery (run with sudo)
$(BUILD)/rdna3_recover_test: tools/rdna3_recover_test.c tools/fd3_shader.h amd/n48n_abi.h
	@mkdir -p $(BUILD)
	xcrun clang -std=c11 -O2 -Wall -Wextra -Werror -I. tools/rdna3_recover_test.c -framework IOKit \
	    -framework CoreFoundation -o $@
recover_test: $(BUILD)/rdna3_recover_test
# task 022: selector 99 framebuffer read-back (run with sudo) and the IOSurface Metal test (allow-listed by name)
$(BUILD)/rdna3_fb_read: tools/rdna3_fb_read.c amd/n48n_abi.h amd/rdna3_fb_abi.h
	@mkdir -p $(BUILD)
	xcrun clang -std=c11 -O2 -Wall -Wextra -Werror -I. tools/rdna3_fb_read.c -framework IOKit -framework CoreFoundation -o $@
$(BUILD)/rdna3_iosurface_test: tools/rdna3_iosurface_test.m
	@mkdir -p $(BUILD)
	xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror tools/rdna3_iosurface_test.m -framework Foundation -framework Metal \
	    -framework IOSurface -o $@
# task 036: IOSurfaces with rows off RADV's 256-byte pitch (metal-plugin 0004); --bundle tests a staged plugin
$(BUILD)/rdna3_unaligned_surface_test: tools/rdna3_unaligned_surface_test.m
	@mkdir -p $(BUILD)
	xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror tools/rdna3_unaligned_surface_test.m -framework Foundation -framework Metal \
	    -framework IOSurface -framework IOKit -o $@
# task 037: Fish Bowl reduced to Metal calls (framebuffer-fetch splitting) and Safari's CGIOSurface canvas path
$(BUILD)/rdna3_fishbowl_bench: tools/rdna3_fishbowl_bench.m
	@mkdir -p $(BUILD)
	xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror tools/rdna3_fishbowl_bench.m -framework Foundation -framework Metal \
	    -framework IOSurface -framework IOKit -o $@
$(BUILD)/rdna3_cgcanvas_bench: tools/rdna3_cgcanvas_bench.m
	@mkdir -p $(BUILD)
	xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror tools/rdna3_cgcanvas_bench.m -framework Foundation -framework CoreGraphics \
	    -framework IOSurface -o $@
# task 043: passes that read what the pass before them wrote, as early as a pipeline can
$(BUILD)/rdna3_pass_hazard_test: tools/rdna3_pass_hazard_test.m
	@mkdir -p $(BUILD)
	xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror tools/rdna3_pass_hazard_test.m -framework Foundation -framework Metal -o $@
# task 050: app icons drawn by IconServices' generator, and the defects that left them transparent
$(BUILD)/rdna3_icon_test: tools/rdna3_icon_test.m
	@mkdir -p $(BUILD)
	xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror tools/rdna3_icon_test.m -framework Cocoa -framework Metal \
	    -framework CoreImage -framework QuartzCore -o $@
# task 051: a draw that reads its own render target behind a barrier asked for before the first pipeline
$(BUILD)/rdna3_dest_read_test: tools/rdna3_dest_read_test.m
	@mkdir -p $(BUILD)
	xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror tools/rdna3_dest_read_test.m -framework Foundation -framework Metal \
	    -framework IOSurface -o $@
# task 053: a kernel the translator refuses is translated once, not at every request
$(BUILD)/rdna3_refused_entry_test: tools/rdna3_refused_entry_test.m tools/rdna3_refused_entry_test.metal
	@mkdir -p $(BUILD)
	xcrun metal -O2 -std=metal3.0 tools/rdna3_refused_entry_test.metal -o $@.metallib
	xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror tools/rdna3_refused_entry_test.m -framework Foundation -framework Metal -o $@
# task 055: what Icon Composer 2 needs: dropped draws, empty HDR exports, specks in targets that read themselves
$(BUILD)/rdna3_iconcomposer_test: tools/rdna3_iconcomposer_test.m
	@mkdir -p $(BUILD)
	xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror tools/rdna3_iconcomposer_test.m -framework Foundation -framework Metal \
	    -framework IOSurface -framework ImageIO -framework CoreGraphics -o $@
# task 058: a CPU read of an IOSurface right after its GPU writer was scheduled (CoreGraphics canvas reads)
$(BUILD)/rdna3_surface_lock_test: tools/rdna3_surface_lock_test.m
	@mkdir -p $(BUILD)
	xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror tools/rdna3_surface_lock_test.m -framework Foundation -framework Metal \
	    -framework IOSurface -framework CoreGraphics -o $@
# task 054: the shader cache inside Safari's GPU process sandbox
$(BUILD)/rdna3_sandbox_cache_test: tools/rdna3_sandbox_cache_test.m
	@mkdir -p $(BUILD)
	xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror tools/rdna3_sandbox_cache_test.m -framework Foundation \
	    -framework IOSurface -framework Metal -o $@
# task 054: the iOS Simulator's ASTC decoder against Mesa's. Needs a configured Mesa tree: make astc_test MESA=<dir>
# MESABUILD=<its build dir>; Mesa's decoder is compiled in from there
MESABUILD ?= $(MESA)/build-x86_64
$(BUILD)/rdna3_astc_test: tools/rdna3_astc_test.mm
	@mkdir -p $(BUILD)
	@[ -n "$(MESA)" ] || { echo "MESA=<Mesa source dir> is needed" >&2; exit 1; }
	xcrun clang++ -std=c++17 -fobjc-arc -O2 -Wno-everything -I$(MESA)/include -I$(MESA)/src -I$(MESA)/src/util \
	    -I$(MESABUILD)/src -I$(MESABUILD)/src/util -DHAVE_PTHREAD -DHAVE_STRUCT_TIMESPEC -DUTIL_ARCH_LITTLE_ENDIAN=1 \
	    -DUTIL_ARCH_BIG_ENDIAN=0 tools/rdna3_astc_test.mm -framework Foundation -framework Metal -o $@
astc_test: $(BUILD)/rdna3_astc_test
# task 026 R-f: selector 97 telemetry (run with sudo)
$(BUILD)/rdna3_telemetry: tools/rdna3_telemetry.c amd/n48n_abi.h
	@mkdir -p $(BUILD)
	xcrun clang -std=c11 -O2 -Wall -Wextra -Werror -I. tools/rdna3_telemetry.c -framework IOKit -framework CoreFoundation -o $@
fb_read: $(BUILD)/rdna3_fb_read
telemetry: $(BUILD)/rdna3_telemetry
.PHONY: submit_test ctx_stress fb_read telemetry
# Phase 3.1 (task 019): SPIR-V headers (glslangValidator, committed) and the loader-free Vulkan test (macOS).
# MESA_DIR provides include/vulkan only; the ICD is passed at run time (--icd).
GLSLANG ?= glslangValidator
SHADERS  = tools/shaders/scale.comp tools/shaders/tri.vert tools/shaders/tri.frag
SPV_HDRS = $(SHADERS:%=%.spv.h)
tools/shaders/%.spv.h: tools/shaders/%
	$(GLSLANG) -V --target-env vulkan1.1 --vn $(subst .,_,$(notdir $<)) -o $@ $<
shaders: $(SPV_HDRS)
$(BUILD)/rdna3_vk_test: tools/rdna3_vk_test.c $(SPV_HDRS)
	@test -n "$(MESA_DIR)" || { echo "set MESA_DIR (Mesa tree with include/vulkan)"; exit 1; }
	@mkdir -p $(BUILD)
	xcrun clang -std=gnu11 -O2 -Wall -Wextra -Werror -I$(MESA_DIR)/include -Itools tools/rdna3_vk_test.c -o $@
vk_test: $(BUILD)/rdna3_vk_test
.PHONY: shaders vk_test

# Phase 3.2 (task 020): MSL through the Metal plugin's shader pipeline. The .air files are built here with Apple's
# metal compiler (Metal Toolchain component) and never committed; rdna3_msl_test reads them at run time (--air).
MSL_SRCS = tools/shaders/add.metal tools/shaders/tri.metal
MSL_AIRS = $(patsubst tools/shaders/%.metal,$(BUILD)/%.air,$(MSL_SRCS))
$(BUILD)/%.air: tools/shaders/%.metal
	@mkdir -p $(BUILD)
	xcrun -sdk macosx metal -c $< -o $@
$(BUILD)/rdna3_msl_test: tools/rdna3_msl_test.m tools/rdna3_vk_test.c $(MSL_AIRS)
	@test -n "$(MESA_DIR)" || { echo "set MESA_DIR (Mesa tree with include/vulkan)"; exit 1; }
	@mkdir -p $(BUILD)
	xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror -I$(MESA_DIR)/include -Itools tools/rdna3_msl_test.m \
		-framework Foundation -o $@
$(BUILD)/rdna3_mtl_probe: tools/rdna3_mtl_probe.m
	@mkdir -p $(BUILD)
	xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror tools/rdna3_mtl_probe.m -framework Foundation -framework Metal -o $@
# task 021: real Metal.framework tests on NMXAccel + NVMTLDriver. The binary names are the allow-list entries
# in /Library/GPUBundles/nvmtl-allow.txt, so they must stay metaltest and rdna3_metal3d_test.
$(BUILD)/metaltest: tools/metaltest.m
	@mkdir -p $(BUILD)
	xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror tools/metaltest.m -framework Foundation -framework Metal -o $@
$(BUILD)/rdna3_metal3d_test: tools/rdna3_metal3d_test.m
	@mkdir -p $(BUILD)
	xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror tools/rdna3_metal3d_test.m -framework Foundation -framework Metal -o $@
msl_test: $(BUILD)/rdna3_msl_test
mtl_probe: $(BUILD)/rdna3_mtl_probe
metal_tests: $(BUILD)/metaltest $(BUILD)/rdna3_metal3d_test $(BUILD)/rdna3_iosurface_test $(BUILD)/rdna3_unaligned_surface_test \
    $(BUILD)/rdna3_fishbowl_bench $(BUILD)/rdna3_cgcanvas_bench $(BUILD)/rdna3_pass_hazard_test \
    $(BUILD)/rdna3_icon_test $(BUILD)/rdna3_dest_read_test $(BUILD)/rdna3_refused_entry_test \
    $(BUILD)/rdna3_sandbox_cache_test $(BUILD)/rdna3_iconcomposer_test $(BUILD)/rdna3_surface_lock_test
.PHONY: msl_test mtl_probe metal_tests astc_test
test: $(BUILD)/test_discovery $(BUILD)/test_psp $(BUILD)/test_gfx $(BUILD)/test_smu $(BUILD)/test_sdma $(BUILD)/test_cg \
      $(BUILD)/test_cp $(BUILD)/test_mes $(BUILD)/test_vm $(BUILD)/test_dcn $(BUILD)/test_recover $(BUILD)/test_vcn $(BUILD)/test_link
	python3 tools/check_infoplist.py Info.plist
	./$(BUILD)/test_psp $(SOS_BIN) $(SMU_BIN)
	./$(BUILD)/test_gfx $(FW)
	./$(BUILD)/test_smu
	./$(BUILD)/test_link
	./$(BUILD)/test_sdma
	./$(BUILD)/test_cg $(GC_OFFSET_H)
	./$(BUILD)/test_cp $(FW)
	./$(BUILD)/test_mes
	./$(BUILD)/test_vm $(GC_OFFSET_H) $(SMUIO_OFFSET_H)
	./$(BUILD)/test_recover $(GC_OFFSET_H)
	./$(BUILD)/test_vcn $(AMDGPU_HDRS) $(VCN_BIN) $(FW)
	./$(BUILD)/test_dcn $(DCN_OFFSET_H) $(SMUIO_OFFSET_H) $(NBIO_OFFSET_H) $(DMCUB_BIN)
	./$(BUILD)/test_discovery $(GOLDEN)
	./$(BUILD)/test_discovery $(GOLDEN) --emit > $(BUILD)/emit_selftest.log
	python3 tools/verify_discovery.py $(BUILD)/emit_selftest.log $(GOLDEN)
	@# ioreg plist source (primary from task 014): positive + tampered negative
	python3 tools/verify_discovery.py --to-plist $(BUILD)/emit_selftest.log $(BUILD)/emit_selftest.plist
	python3 tools/verify_discovery.py $(BUILD)/emit_selftest.plist $(GOLDEN)
	@# negative tests: each must FAIL (exit != 0): empty kext log, swapped arguments, empty golden, tampered value
	@: > $(BUILD)/empty.log
	@sed 's/ ver=4\.0\.0 / ver=4.0.1 /' $(BUILD)/emit_selftest.log > $(BUILD)/tampered.log
	@python3 tools/verify_discovery.py --to-plist $(BUILD)/tampered.log $(BUILD)/tampered.plist
	@: > $(BUILD)/empty.plist
	@set -e; for c in "$(BUILD)/empty.log $(GOLDEN)" "$(GOLDEN) $(BUILD)/emit_selftest.log" \
	         "$(BUILD)/emit_selftest.log $(BUILD)/empty.log" "$(BUILD)/tampered.log $(GOLDEN)" \
	         "$(BUILD)/tampered.plist $(GOLDEN)" "$(BUILD)/empty.plist $(GOLDEN)"; do \
	    if python3 tools/verify_discovery.py $$c > $(BUILD)/neg.out 2>&1; then \
	        echo "NEGATIVE TEST FAILED (exit 0): verify_discovery.py $$c"; cat $(BUILD)/neg.out; exit 1; \
	    else echo "negative ok (exit != 0): verify_discovery.py $$c -> $$(grep -E 'FAIL|MISMATCH =' $(BUILD)/neg.out | tail -1)"; fi; \
	done

clean:
	rm -rf $(BUILD)
