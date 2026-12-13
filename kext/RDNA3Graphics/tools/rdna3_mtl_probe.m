// SPDX-License-Identifier: MIT
// Copyright (c) 2026 rdna3-macos contributors
//
// rdna3_mtl_probe: load-time check of the Metal plugin (NVMTLDriver.bundle, built by userland/metal-plugin/build.sh)
// without making a Metal device (task 020, Phase 3.2). A device needs an IOAccelerator port (Phase 4); until then:
//   - the bundle's executable dlopens (ad-hoc signed, every Metal/IOKit symbol it imports resolves)
//   - NVMTLDevice exists and its superclass chain resolves to Apple's MTLIOAccelDevice (MTLIOAccelDevice is the
//     private base every vendor Metal driver subclasses; the plugin cannot be instantiated without it)
//   - NVMTLDevice conforms to <MTLDevice> and implements the selectors a Metal client uses first
//   - MTLCopyAllDevices() lists no device of ours yet (recorded; expected until Phase 4)
//   - the runtime files the plugin would load next to itself (libvulkan_radeon.dylib, libnvmtl_translate.dylib) are
//     present, so the bundle-relative lookup of userland/metal-plugin/patches/0001 finds them
//
// Build (macOS): clang -fobjc-arc -O2 -Wall -Wextra -Werror rdna3_mtl_probe.m -framework Foundation -framework Metal
// Run:  ./rdna3_mtl_probe <path>/NVMTLDriver.bundle
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <stdio.h>
#include <unistd.h>

static int g_pass, g_fail;
#define EXPECT(cond, ...)                                                                                              \
	do {                                                                                                           \
		if (cond) {                                                                                            \
			g_pass++;                                                                                      \
		} else {                                                                                               \
			g_fail++;                                                                                      \
			printf("  FAIL %s:%d: ", __FILE__, __LINE__);                                                  \
			printf(__VA_ARGS__);                                                                           \
			printf("\n");                                                                                  \
		}                                                                                                      \
	} while (0)

int main(int argc, char **argv)
{
	@autoreleasepool {
		if (argc != 2) {
			fprintf(stderr, "usage: %s <NVMTLDriver.bundle>\n", argv[0]);
			return 2;
		}
		NSString *bpath = @(argv[1]);
		NSBundle *b = [NSBundle bundleWithPath:bpath];
		EXPECT(b != nil, "no bundle at %s", argv[1]);
		NSString *exe = b.executablePath;
		EXPECT(exe != nil, "bundle has no executable (Info.plist CFBundleExecutable)");
		if (!exe)
			goto done;
		printf("bundle %s\n  executable %s\n  identifier %s\n", argv[1], exe.UTF8String,
		       b.bundleIdentifier.UTF8String ?: "(none)");

		// 1: load (RTLD_NOW: every imported symbol must bind now)
		void *h = dlopen(exe.fileSystemRepresentation, RTLD_NOW | RTLD_LOCAL);
		EXPECT(h != NULL, "dlopen: %s", dlerror());
		if (!h)
			goto done;
		printf("  dlopen OK\n");

		// 2: NVMTLDevice -> ... -> MTLIOAccelDevice
		Class dev = objc_getClass("NVMTLDevice");
		EXPECT(dev != Nil, "class NVMTLDevice not registered");
		if (!dev)
			goto done;
		Class accel = objc_getClass("MTLIOAccelDevice");
		EXPECT(accel != Nil, "MTLIOAccelDevice not found in Metal.framework");
		printf("  superclass chain: NVMTLDevice");
		bool chain = false;
		for (Class s = class_getSuperclass(dev); s; s = class_getSuperclass(s)) {
			printf(" -> %s", class_getName(s));
			chain |= s == accel;
		}
		printf("\n");
		EXPECT(chain, "MTLIOAccelDevice is not a superclass of NVMTLDevice");
		EXPECT(class_getSuperclass(dev) == accel, "direct superclass %s (want MTLIOAccelDevice)",
		       class_getName(class_getSuperclass(dev)));
		const char *img = class_getImageName(dev);
		EXPECT(img && strstr(img, "NVMTLDriver"), "NVMTLDevice comes from %s", img ? img : "(null)");
		const char *aimg = class_getImageName(accel);
		printf("  MTLIOAccelDevice from %s\n", aimg ? aimg : "(null)");

		// 3: <MTLDevice> and the selectors a client calls first
		EXPECT(class_conformsToProtocol(dev, @protocol(MTLDevice)), "NVMTLDevice does not conform to MTLDevice");
		static const char *kSel[] = {
			"initWithAcceleratorPort:",
			"name",
			"registryID",
			"newCommandQueue",
			"newCommandQueueWithMaxCommandBufferCount:",
			"newBufferWithLength:options:",
			"newBufferWithBytes:length:options:",
			"newTextureWithDescriptor:",
			"newLibraryWithSource:options:error:",
			"newLibraryWithData:error:",
			"newDefaultLibrary",
			"newComputePipelineStateWithFunction:error:",
			"newRenderPipelineStateWithDescriptor:error:",
			"supportsFamily:",
			"maxThreadsPerThreadgroup",
			"recommendedMaxWorkingSetSize",
		};
		unsigned nimpl = 0;
		for (size_t i = 0; i < sizeof kSel / sizeof kSel[0]; i++) {
			const bool ok = [dev instancesRespondToSelector:sel_registerName(kSel[i])];
			nimpl += ok;
			EXPECT(ok, "NVMTLDevice does not respond to -%s", kSel[i]);
		}
		unsigned own = 0;
		Method *m = class_copyMethodList(dev, &own);
		free(m);
		printf("  <MTLDevice> conformance OK, %u/%zu key selectors, %u methods on NVMTLDevice itself\n", nimpl,
		       sizeof kSel / sizeof kSel[0], own);

		// 4: no Metal device of ours yet (no IOAccelerator: Phase 4)
		NSArray<id<MTLDevice>> *all = MTLCopyAllDevices();
		unsigned ours = 0;
		printf("  MTLCopyAllDevices(): %lu device(s)\n", (unsigned long)all.count);
		for (id<MTLDevice> d in all) {
			const bool mine = [(id)d isKindOfClass:dev];
			ours += mine;
			printf("    %s (%s)%s\n", d.name.UTF8String, object_getClassName(d), mine ? " <- NVMTLDevice" : "");
		}
		printf("  NVMTLDevice instances: %u (expected 0 until the Phase 4 accelerator exists)\n", ours);
		EXPECT(ours == 0, "an NVMTLDevice exists before Phase 4 (%u)", ours);

		// 5: the runtime files next to the executable (bundle-relative lookup, patches/0001)
		NSString *dir = exe.stringByDeletingLastPathComponent;
		for (NSString *f in @[ @"libvulkan_radeon.dylib", @"libnvmtl_translate.dylib" ]) {
			NSString *p = [dir stringByAppendingPathComponent:f];
			const bool ok = access(p.fileSystemRepresentation, R_OK) == 0;
			printf("  %s: %s\n", p.UTF8String, ok ? "present" : "MISSING");
			EXPECT(ok, "%s missing next to the plugin", f.UTF8String);
		}
	}
done:
	printf("rdna3_mtl_probe: %d passed, %d failed -> %s\n", g_pass, g_fail, g_fail ? "FAIL" : "PASS");
	return g_fail ? 1 : 0;
}
