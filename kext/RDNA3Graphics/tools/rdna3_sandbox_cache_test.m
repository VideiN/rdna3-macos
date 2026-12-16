// SPDX-License-Identifier: MIT
// Copyright (c) 2026 rdna3-macos contributors
//
// rdna3_sandbox_cache_test (task 054): does the shader cache work inside Safari's GPU process?
// Each Safari launch translated its shaders again: the sandbox lets the plug-in make its cache folder, but Foundation's
// file writers are refused there, so nothing was ever stored (metal-plugin patch 0013).
//   rdna3_sandbox_cache_test [-read <folder>]... [-max <functions per file>] <file.metallib>...
// The test starts itself twice. Each run takes a user folder suffix as WebKit's GPU process does, enters the sandbox with
// Safari's own profile, and only then makes the device and asks for every function (with zeros for its constants).
// PASS: the first run stores its files with no failed store, and the second one stores nothing and replaces nothing, which
// means that every lookup was a hit. -read: a folder the sandbox shall also let it read, for a plug-in that is not
// installed. The folders stay behind, and their names are printed.
// Build: clang -fobjc-arc -O2 -Wall -Wextra -Werror rdna3_sandbox_cache_test.m -framework Foundation -framework IOSurface
//          -framework Metal
//          -o rdna3_sandbox_cache_test
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>

extern int sandbox_init_with_parameters(const char *profile, uint64_t flags, const char *const parameters[], char **error);
extern bool _set_user_dir_suffix(const char *suffix);
extern void _CFPrefsSetDirectModeEnabled(Boolean enabled);
extern char **environ;

#define SAFARI "/System/Volumes/Preboot/Cryptexes/App/System/Library/StagedFrameworks/Safari"
#define PROFILE SAFARI "/WebKit.framework/Versions/A/Resources/com.apple.WebKit.GPUProcess.sb"

static NSString *user_dir(int which)
{
	char b[PATH_MAX];
	const size_t n = confstr(which, b, sizeof b);
	char real[PATH_MAX];
	if (!n || n > sizeof b) return nil;
	return realpath(b, real) ? @(real) : @(b);
}

// file name -> inode: a file that is stored again gets a new one
static NSDictionary *entries(NSString *dir)
{
	NSMutableDictionary *d = [NSMutableDictionary dictionary];
	for (NSString *sub in @[ @"aircache", @"spvcache" ])
		for (NSString *f in [NSFileManager.defaultManager contentsOfDirectoryAtPath:[dir stringByAppendingPathComponent:sub] error:nil]) {
			struct stat st;
			NSString *p = [NSString stringWithFormat:@"%@/%@/%@", dir, sub, f];
			if (stat(p.fileSystemRepresentation, &st) == 0 && S_ISREG(st.st_mode)) d[[sub stringByAppendingPathComponent:f]] = @(st.st_ino);
		}
	return d;
}

static bool enter_sandbox(NSArray<NSString *> *readable)
{
	NSMutableString *text = [NSMutableString stringWithContentsOfFile:@PROFILE encoding:NSUTF8StringEncoding error:nil];
	if (!text) { printf("no " PROFILE "\n"); return false; }
	for (NSString *d in readable) [text appendFormat:@"\n(allow file-read* file-map-executable (subpath \"%@\"))\n", d];
	const char *p[] = {
		"ENABLE_SANDBOX_MESSAGE_FILTER", "NO", "WEBKIT2_FRAMEWORK_DIR", SAFARI, "WK_FRAMEWORKS_ARE_RELOCATED", "YES",
		"CPU", "x86_64", "HOME_DIR", NSHomeDirectory().UTF8String,
		"HOME_LIBRARY_PREFERENCES_DIR", [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Preferences"].UTF8String,
		"DARWIN_USER_CACHE_DIR", user_dir(_CS_DARWIN_USER_CACHE_DIR).UTF8String,
		"DARWIN_USER_TEMP_DIR", user_dir(_CS_DARWIN_USER_TEMP_DIR).UTF8String, NULL
	};
	char *e = NULL;
	if (sandbox_init_with_parameters(text.UTF8String, 0, p, &e) != 0) { printf("sandbox: %s\n", e ? e : "?"); return false; }
	return true;
}

static int child(const char *suffix, NSArray<NSString *> *readable, NSArray<NSString *> *files, unsigned max)
{
	_CFPrefsSetDirectModeEnabled(true);   // as WebKit's processes do: the preferences service does not answer in there
	NSMutableArray<NSData *> *libs = [NSMutableArray array];
	for (NSString *f in files) {
		NSData *d = [NSData dataWithContentsOfFile:f];
		if (!d) { printf("cannot read %s\n", f.UTF8String); return 3; }
		[libs addObject:d];
	}
	// IOSurface reads its preferences once, when it is first used. Safari's process has them by then; here the request
	// made in the sandbox gets no answer. No Metal, and so no plug-in, until the sandbox is closed.
	IOSurfaceRef warm = IOSurfaceCreate((__bridge CFDictionaryRef)@{ (id)kIOSurfaceWidth: @16, (id)kIOSurfaceHeight: @16, (id)kIOSurfaceBytesPerElement: @4 });
	if (warm) CFRelease(warm);
	if (!_set_user_dir_suffix(suffix)) { printf("no user folder suffix\n"); return 3; }
	setenv("TMPDIR", user_dir(_CS_DARWIN_USER_TEMP_DIR).UTF8String, 1);
	if (!enter_sandbox(readable)) return 3;
	// both must be refused, or this is no test of a sandbox
	NSString *home = [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Caches/rdna3_sandbox_cache_test"];
	if (open(home.fileSystemRepresentation, O_WRONLY | O_CREAT, 0600) >= 0) { printf("the sandbox lets it write %s\n", home.UTF8String); return 3; }

	id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
	if (!dev) { printf("no Metal device in the sandbox\n"); return 3; }
	unsigned made = 0, constants = 0, refused = 0;
	uint64_t spent = 0;
	for (NSData *raw in libs) @autoreleasepool {
		uint64_t t = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
		id<MTLLibrary> lib = [dev newLibraryWithData:dispatch_data_create(raw.bytes, raw.length, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT) error:nil];
		spent += clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t;
		if (!lib) { printf("a library was refused\n"); return 3; }
		unsigned n = 0;
		for (NSString *name in [lib.functionNames sortedArrayUsingSelector:@selector(compare:)]) @autoreleasepool {
			if (n++ == max) break;
			t = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
			id<MTLFunction> f = [lib newFunctionWithName:name];
			NSDictionary<NSString *, MTLFunctionConstant *> *fc = f.functionConstantsDictionary;
			if (fc.count) {
				static const uint8_t zero[256];
				MTLFunctionConstantValues *v = [MTLFunctionConstantValues new];
				for (MTLFunctionConstant *c in fc.allValues) [v setConstantValue:zero type:c.type atIndex:c.index];
				f = [lib newFunctionWithName:name constantValues:v error:nil];
				constants++;
			}
			spent += clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t;
			if (f) made++; else refused++;
		}
	}
	printf("%u functions (%u with constants, %u refused) in %.1f ms\n", made, constants, refused, (double)spent / 1e6);
	return made ? 0 : 3;
}

static int run(char **argv, const char *suffix)
{
	setenv("RDNA3_SANDBOX_CACHE_SUFFIX", suffix, 1);
	pid_t pid;
	int st;
	if (posix_spawn(&pid, argv[0], NULL, NULL, argv, environ) != 0) return -1;
	for (int i = 0; i < 1800; i++) {
		if (waitpid(pid, &st, WNOHANG) == pid) return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
		usleep(100000);
	}
	printf("no end after 180 s\n");
	kill(pid, SIGKILL);
	waitpid(pid, &st, 0);
	return -1;
}

static unsigned failed_stores(NSString *log)
{
	NSString *t = [NSString stringWithContentsOfFile:log encoding:NSUTF8StringEncoding error:nil];
	return (unsigned)([t componentsSeparatedByString:@"STORE FAILED"].count - (t ? 1 : 0));
}

int main(int argc, char **argv)
{
	@autoreleasepool {
		setvbuf(stdout, NULL, _IOLBF, 0);
		NSMutableArray *readable = [NSMutableArray array], *files = [NSMutableArray array];
		unsigned max = 40;
		for (int i = 1; i < argc; i++) {
			if (!strcmp(argv[i], "-read") && i + 1 < argc) {
				char real[PATH_MAX];
				[readable addObject:@(realpath(argv[++i], real) ? real : argv[i])];
			} else if (!strcmp(argv[i], "-max") && i + 1 < argc) max = (unsigned)atoi(argv[++i]);
			else [files addObject:@(argv[i])];
		}
		if (!files.count) { fprintf(stderr, "usage: %s [-read <folder>]... [-max <n>] <file.metallib>...\n", argv[0]); return 64; }
		const char *suffix = getenv("RDNA3_SANDBOX_CACHE_SUFFIX");
		if (suffix) return child(suffix, readable, files, max);

		unsetenv("NVMTL_AIRCACHE");   // the folder choice is part of the test
		char own[80];
		snprintf(own, sizeof own, "com.apple.WebKit.GPU+rdna3.test.%d.%ld", getpid(), (long)time(NULL));
		NSString *cache = [[user_dir(_CS_DARWIN_USER_CACHE_DIR) stringByAppendingPathComponent:@(own)] stringByAppendingPathComponent:@"nvmtl"];
		NSString *temp = [user_dir(_CS_DARWIN_USER_TEMP_DIR) stringByAppendingPathComponent:@(own)];

		printf("run 1 (empty cache): ");
		const int r1 = run(argv, own);
		NSDictionary *first = entries(cache), *firstT = entries([temp stringByAppendingPathComponent:@"nvmtl"]);
		const unsigned bad1 = failed_stores([temp stringByAppendingPathComponent:@"nvmtl.log"]);
		printf("run 2 (same cache):  ");
		const int r2 = run(argv, own);
		NSDictionary *second = entries(cache), *secondT = entries([temp stringByAppendingPathComponent:@"nvmtl"]);
		const unsigned bad2 = failed_stores([temp stringByAppendingPathComponent:@"nvmtl.log"]);

		unsigned air = 0, spv = 0, half = 0;
		for (NSDictionary *d in @[ first, firstT ]) for (NSString *f in d) {
			if ([f hasSuffix:@".op.ll"]) air++;
			else if ([f hasSuffix:@".c3.spv"]) spv++;
			else if ([f hasSuffix:@".tmp"]) half++;
		}
		const BOOL same = [first isEqual:second] && [firstT isEqual:secondT];
		printf("stored by run 1: %u AIR texts, %u translated shaders (%lu files in the cache folder, %lu in the temporary one), "
		       "%u unfinished, %u failed stores\n", air, spv, (unsigned long)first.count, (unsigned long)firstT.count, half, bad1);
		printf("run 2: %s, %u failed stores\n", same ? "stored and replaced nothing" : "STORED AGAIN", bad2 - bad1);
		printf("left behind: %s %s\n", cache.stringByDeletingLastPathComponent.UTF8String, temp.UTF8String);
		const BOOL ok = r1 == 0 && r2 == 0 && air && spv && !half && !bad2 && same;
		printf("%s\n", ok ? "PASS" : "FAIL");
		return ok ? 0 : 1;
	}
}
