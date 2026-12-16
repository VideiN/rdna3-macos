// SPDX-License-Identifier: MIT
// Copyright (c) 2026 rdna3-macos contributors
//
// rdna3_refused_entry_test (task 053): a kernel the translator refuses must be translated once, not at every request.
// The iOS Simulator makes a library from the same bytes again and again and asks for its ASTC kernel each time; every
// request cost 0.3 s or more of CPU and failed (metal-plugin patch 0012).
//   rdna3_refused_entry_test <file.metallib> <refused function> [<working function>]
//   rdna3_refused_entry_test build/rdna3_refused_entry_test.metallib refused accepted
// Both functions are asked for N times from new libraries. PASS: the refused one is nil every time, and later requests
// take under 20 ms and under a fifth of the first; the working one is found every time. Exit 2 = the translator accepts the
// function, so the test says nothing (the simulator's own `astc` since translator patch 0002, task 054). Uses the
// installed plugin.
// Build: clang -fobjc-arc -O2 -Wall -Wextra -Werror rdna3_refused_entry_test.m -framework Foundation -framework Metal
//          -o rdna3_refused_entry_test
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

int main(int argc, char **argv)
{
	@autoreleasepool {
		if (argc < 3) { fprintf(stderr, "usage: %s <metallib> <refused function> [<working function>]\n", argv[0]); return 64; }
		id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
		NSData *raw = [NSData dataWithContentsOfFile:@(argv[1])];
		if (!dev || !raw) { fprintf(stderr, "no device or no %s\n", argv[1]); return 1; }
		enum { N = 8 };
		double first = 0, worst = 0; int bad = 0;
		for (int i = 0; i < N; i++) @autoreleasepool {
			// a new copy of the bytes each time, as the simulator's renderer gets them
			dispatch_data_t d = dispatch_data_create(raw.bytes, raw.length, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
			NSError *e = nil;
			id<MTLLibrary> lib = [dev newLibraryWithData:d error:&e];
			if (!lib) { fprintf(stderr, "library: %s\n", e.localizedDescription.UTF8String); return 1; }
			const uint64_t t = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
			id<MTLFunction> f = [lib newFunctionWithName:@(argv[2])];
			const double ms = (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t) / 1e6;
			if (f) { printf("%s is accepted: nothing to test\n", argv[2]); return 2; }
			if (i == 0) first = ms; else if (ms > worst) worst = ms;
			if (argc > 3 && ![lib newFunctionWithName:@(argv[3])]) { printf("%s not found, request %d\n", argv[3], i); bad++; }
		}
		const BOOL ok = !bad && worst < 20 && worst < first / 5;
		printf("%s on %s: first %.1f ms, slowest of the next %d %.3f ms, working function missing %d times -> %s\n",
		       argv[2], dev.name.UTF8String, first, N - 1, worst, bad, ok ? "PASS" : "FAIL");
		return ok ? 0 : 1;
	}
}
