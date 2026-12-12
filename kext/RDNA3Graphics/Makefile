# RDNA3Graphics.kext — Phase 1.0 (BAR mapping + IP Discovery, read-only)
#   make          build build/RDNA3Graphics.kext   (macOS guest, Xcode)
#   make test     host unit test of amd/discovery.cpp against the golden dump (Linux or macOS)
#   make clean
NAME     = RDNA3Graphics
BUNDLE   = com.rdna3macos.RDNA3Graphics
VERSION  = 0.1.1
BUILD    = build
KEXT     = $(BUILD)/$(NAME).kext
GOLDEN  ?= ../../golden-dump/ip_discovery_summary.txt

SRCS_CXX = iokit/RDNA3Graphics.cpp amd/discovery.cpp amd/reg_base.cpp
SRCS_C   = iokit/kmod_info.c
OBJS     = $(SRCS_CXX:%.cpp=$(BUILD)/obj/%.o) $(SRCS_C:%.c=$(BUILD)/obj/%.o)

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

$(BUILD)/obj/%.o: %.cpp
	@mkdir -p $(dir $@)
	xcrun clang++ $(CXXFLAGS) -c $< -o $@
$(BUILD)/obj/%.o: %.c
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
$(BUILD)/test_discovery: $(HOST_SRCS) amd/discovery.hpp amd/reg_base.hpp amd/navi31_regs.hpp
	@mkdir -p $(BUILD)
	$(HOSTCXX) -std=c++17 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
		$(HOST_SRCS) -o $@

test: $(BUILD)/test_discovery
	./$(BUILD)/test_discovery $(GOLDEN)
	./$(BUILD)/test_discovery $(GOLDEN) --emit > $(BUILD)/emit_selftest.log
	python3 tools/verify_discovery.py $(BUILD)/emit_selftest.log $(GOLDEN)
	@# negative tests: each must FAIL (exit != 0): empty kext log, swapped arguments, empty golden, tampered value
	@: > $(BUILD)/empty.log
	@sed 's/ ver=4\.0\.0 / ver=4.0.1 /' $(BUILD)/emit_selftest.log > $(BUILD)/tampered.log
	@set -e; for c in "$(BUILD)/empty.log $(GOLDEN)" "$(GOLDEN) $(BUILD)/emit_selftest.log" \
	         "$(BUILD)/emit_selftest.log $(BUILD)/empty.log" "$(BUILD)/tampered.log $(GOLDEN)"; do \
	    if python3 tools/verify_discovery.py $$c > $(BUILD)/neg.out 2>&1; then \
	        echo "NEGATIVE TEST FAILED (exit 0): verify_discovery.py $$c"; cat $(BUILD)/neg.out; exit 1; \
	    else echo "negative ok (exit != 0): verify_discovery.py $$c -> $$(grep -E 'FAIL|MISMATCH =' $(BUILD)/neg.out | tail -1)"; fi; \
	done

clean:
	rm -rf $(BUILD)
