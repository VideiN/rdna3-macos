// SPDX-License-Identifier: MIT
// kmod_info for RDNA3Graphics. libkern runs the C++ constructors of an IOKit kext itself
// (OSRuntimeInitializeCPP), so _start/_stop only have to succeed.
#include <mach/mach_types.h>

kern_return_t _start(kmod_info_t *ki, void *data);
kern_return_t _stop(kmod_info_t *ki, void *data);

kern_return_t _start(kmod_info_t *ki, void *data)
{
	(void)ki; (void)data;
	return KERN_SUCCESS;
}

kern_return_t _stop(kmod_info_t *ki, void *data)
{
	(void)ki; (void)data;
	return KERN_SUCCESS;
}

// The macro stringifies its first argument, so the bundle id is spelled out here (keep in sync with Info.plist).
__attribute__((visibility("default"))) KMOD_EXPLICIT_DECL(com.rdna3macos.RDNA3Graphics, BUNDLE_VERSION, _start, _stop)
__private_extern__ kmod_start_func_t *_realmain = 0;
__private_extern__ kmod_stop_func_t *_antimain = 0;
__private_extern__ int _kext_apple_cc = __APPLE_CC__;
