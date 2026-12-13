// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Vermilion contributors (PhxFBSquatter, adapted)
// RDNA3Graphics — task 025 / Phase 4.2b: RDNA3FBSquatter.
// Adapted from Vermilion src/vermilion-boot/phx_classes.cpp (PhxFBSquatter) and its Info.plist personality. MIT;
// THIRD_PARTY_NOTICES.md.
//
// Holds the IOFramebuffer match category on the RX 7900 XTX's IOPCIDevice (IONameMatch "display", score 30000 >
// IONDRVFramebuffer's 20000), so Apple's generic IONDRVFramebuffer never starts there. PhxAMDFB (VermilionAccel, on
// its own PhxDisplay nub) is then the only framebuffer CoreDisplay can drive: no pipe 0 for IONDRV, no "Fallback GPU
// Display Pipe" (task 025 w1c). Only kexts in the boot kernel collection probe before IONDRV; OpenCore injects
// RDNA3Graphics there. It touches no hardware and publishes nothing (no registerService), as in Vermilion.
// Differences from PhxFBSquatter: no one-shot NVRAM arming (phxfb-squat); instead it backs off on any of
// -rdna3-nofb, -rdna3-noaccel, -phxfboff (no PhxAMDFB this boot, so IONDRV keeps the display) or -rdna3-nosquat.
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <pexpert/pexpert.h>

class RDNA3FBSquatter : public IOService {
	OSDeclareDefaultStructors(RDNA3FBSquatter)
public:
	IOService *probe(IOService *provider, SInt32 *score) override;
	bool start(IOService *provider) override;
};

OSDefineMetaClassAndStructors(RDNA3FBSquatter, IOService)

namespace {
const char *const kBackOff[] = {"-rdna3-nofb", "-rdna3-noaccel", "-phxfboff", "-rdna3-nosquat"};

const char *backOffArg()
{
	for (const char *a : kBackOff) {
		uint32_t v = 0;
		if (PE_parse_boot_argn(a, &v, sizeof(v)))
			return a;
	}
	return nullptr;
}
}  // namespace

IOService *RDNA3FBSquatter::probe(IOService *provider, SInt32 *score)
{
	if (const char *a = backOffArg()) {
		IOLog("RDNA3FBSquatter: %s: not squatting, IONDRVFramebuffer keeps %s\n", a,
		      provider ? provider->getName() : "the GPU");
		return nullptr;
	}
	if (score)
		*score = 30000;
	return this;
}

bool RDNA3FBSquatter::start(IOService *provider)
{
	if (!IOService::start(provider))
		return false;
	IOLog("RDNA3FBSquatter: holding IOFramebuffer on %s\n", provider->getName());
	return true;
}
