// SPDX-License-Identifier: MIT
// RDNA3Graphics — task 032: OTG0 VBL info and the HUBP0 A/B flip (amd/dcn32_flip) for PhxAMDFB (VermilionAccel NMX_FB,
// IOService::callPlatformFunction "rdna3-dcn-vbl-info" / "rdna3-dcn-flip") and for root-only N48N selector 100.
//
// Live only while Stage E is: flipStart() after scanout::enable succeeded checks that HUBP0 scans A (the slice start)
// and that B (slice + 16 MiB) is inside DCN_VM_FB_LOCATION and the HUBPREQ0 system aperture; flipStop() is the first
// step of dcnScanoutOff (answer 032 Q3): back to A, then nothing more until the next Stage E. flipLock_ serialises
// every call with the stop. Flips write only HUBPREQ0_DCSURF_FLIP_CONTROL / PRIMARY_SURFACE_ADDRESS(_HIGH), already
// Stage E registers (wreg32Checked allowlist), and are counted in RDNA3DcnFlip, never in the scanout write log.
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>

#include "amd/dcn32_flip.hpp"
#include "iokit/RDNA3Graphics.hpp"

#define LOG(fmt, ...) IOLog("[RDNA3] " fmt "\n", ##__VA_ARGS__)

using namespace rdna3;

namespace {
uint64_t absNow(void *) { return mach_absolute_time(); }
inline void wcFence() { __asm__ volatile("sfence; mfence" ::: "memory"); }
constexpr uint32_t kHomeWaitUs = 50000;   // three frames at 60 Hz, six at 120 Hz
}  // namespace

void RDNA3Graphics::flipStart()
{
	if (!flipLock_)
		flipLock_ = IOLockAlloc();
	if (!flipLock_ || !scanLive_ || !scanRep_ || !dcnRegs_) {
		flipPublish("refused:not-live");
		return;
	}
	IOLockLock(flipLock_);
	const char *st = "live";
	dcnflip::Regs fr{};
	const scanout::FbActive a = scanout::fbActive(true, scanRep_->mode);
	const uint64_t surf = static_cast<uint64_t>(a.pitch) * a.height;
	const uint64_t fbMc = static_cast<uint64_t>(scanPre_.fbBase & 0xffffffu) << 24;
	const uint64_t fbHi = (static_cast<uint64_t>(scanPre_.fbTop & 0xffffffu) + 1u) << 24;
	const uint64_t apLo = static_cast<uint64_t>(scanPre_.apLo & 0x3fffffffu) << 18;
	const uint64_t apHi = (static_cast<uint64_t>(scanPre_.apHi & 0x3fffffffu) + 1u) << 18;
	const uint64_t bEnd = fbMc + dcnflip::bufVramOff(1) + dcnflip::kStride;
	int rc = dcnflip::kOk;
	if (!dcnflip::regsFrom(*dcnRegs_, &fr)) {
		st = "refused:regs";
	} else if (scanPre_.surfMc != fbMc + dcnflip::bufVramOff(0)) {
		st = "refused:slice-not-at-976M";
	} else if (bEnd > fbHi || fbMc + dcnflip::bufVramOff(0) < apLo || bEnd > apHi) {
		st = "refused:b-outside-aperture";
	} else if ((rc = dcnflip::init(makeIo(), fr, fbMc, surf, &flip_)) != dcnflip::kOk) {
		st = rc == dcnflip::kErrAddr ? "refused:hubp0-not-on-a" : "refused:surface";
	}
	flipRegs_ = fr;
	flipLive_ = !strcmp(st, "live");
	flipState_ = st;
	IOLockUnlock(flipLock_);
	LOG("dcn: flip %s: A MC 0x%llx B MC 0x%llx (16 MiB slots), surface %ux%u pitch %u = %llu B, aperture 0x%llx..0x%llx",
	    st, fbMc + dcnflip::bufVramOff(0), fbMc + dcnflip::bufVramOff(1), a.width, a.height, a.pitch, surf, apLo, apHi);
	flipPublish(st);
}

void RDNA3Graphics::flipStop(const char *why)
{
	if (!flipLock_)
		return;
	IOLockLock(flipLock_);
	if (flipLive_) {
		bool latched = true;
		const uint64_t w0 = flip_.writes;
		const int rc = dcnflip::home(makeIo(), flipRegs_, &flip_, kHomeWaitUs, &latched);
		LOG("dcn: flip stop (%s): home %s (%s), %llu writes, %llu flips, %llu refused, %llu busy", why,
		    dcnflip::statusName(rc), latched ? "latched at VUPDATE" : "immediate", flip_.writes - w0, flip_.flips,
		    flip_.refused, flip_.busy);
		flipLive_ = false;
		flipLastRc_ = rc;
	}
	char st[48];
	snprintf(st, sizeof(st), "stopped:%s", why ? why : "?");
	flipState_ = "stopped";
	IOLockUnlock(flipLock_);
	flipPublish(st);
}

IOReturn RDNA3Graphics::dcnVblInfo(rdna3_vbl_info *out)
{
	if (!out || out->version != RDNA3_FB_ABI_VERSION || out->size != sizeof(rdna3_vbl_info))
		return kIOReturnBadArgument;
	if (!flipLock_)
		return kIOReturnNotReady;
	IOLockLock(flipLock_);
	IOReturn r = kIOReturnNotReady;
	if (flipLive_ && scanLive_ && scanRep_) {
		const int rc = dcnflip::vblInfo(makeIo(), flipRegs_, flip_, absNow, nullptr, out);
		out->pclk_khz = scanRep_->mode.pclkKhz;
		out->refresh_millihz = scanout::refreshMhz(scanRep_->mode);
		r = rc == dcnflip::kOk ? kIOReturnSuccess : rc == dcnflip::kErrArgs ? kIOReturnBadArgument : kIOReturnNotReady;
		flipVblCalls_++;
	}
	IOLockUnlock(flipLock_);
	return r;
}

IOReturn RDNA3Graphics::dcnFlip(rdna3_flip_req *q)
{
	if (!q)
		return kIOReturnBadArgument;
	if (!flipLock_)
		return kIOReturnNotReady;
	IOLockLock(flipLock_);
	IOReturn r = kIOReturnNotReady;
	if (flipLive_ && scanLive_) {
		const int rc = dcnflip::request(makeIo(), flipRegs_, &flip_, q);
		flipLastRc_ = rc;
		flipCalls_++;
		r = rc == dcnflip::kOk ? kIOReturnSuccess
		    : rc == dcnflip::kErrBusy ? kIOReturnBusy
		    : rc == dcnflip::kErrArgs || rc == dcnflip::kErrSize ? kIOReturnBadArgument
		    : rc == dcnflip::kErrAddr ? kIOReturnNotPermitted : kIOReturnNotReady;
	}
	// the first 64 flips each (a test, or PhxAMDFB's first ~0.5 s), then every 1200 calls (~10 s of 120 Hz flips)
	const bool pub = (q->action == RDNA3_FLIP_TO && flip_.flips + flip_.refused + flip_.busy <= 64) ||
	                 (flipCalls_ && (flipCalls_ % 1200u) == 0);
	IOLockUnlock(flipLock_);
	if (pub)
		flipPublish(nullptr);
	return r;
}

// Selector 100 action 3 (the --flip-test): copy A's surface bytes into B through the BAR0 mapping, so a flip to B shows
// the same picture. Only while A is the latched front (B is not scanned) and only inside the slice (cp_layout window 5).
IOReturn RDNA3Graphics::dcnFlipPrimeB(rdna3_flip_req *q)
{
	if (!q || !flipLock_)
		return kIOReturnNotReady;
	IOLockLock(flipLock_);
	IOReturn r = kIOReturnNotReady;
	if (flipLive_ && scanLive_ && bar0_.map && pciLinkCheck()) {
		rdna3_flip_req s = *q;
		s.action = RDNA3_FLIP_QUERY;
		dcnflip::request(makeIo(), flipRegs_, &flip_, &s);
		const uint64_t n = flip_.surfBytes, aOff = dcnflip::bufVramOff(0), bOff = dcnflip::bufVramOff(1);
		const int ws = cplayout::checkCpuWrite(bOff, n, bar0_.size, true);
		if (s.front != 0 || s.pending || !n || n > dcnflip::kStride || (n & 7)) {
			r = kIOReturnBusy;
		} else if (ws != cplayout::kWinOk) {
			r = kIOReturnNotPermitted;
		} else {
			const uint64_t t0 = mach_absolute_time();
			const volatile uint64_t *a = reinterpret_cast<const volatile uint64_t *>(bar0_.map->getVirtualAddress() + aOff);
			volatile uint64_t *b = reinterpret_cast<volatile uint64_t *>(bar0_.map->getVirtualAddress() + bOff);
			for (uint64_t i = 0; i < n / 8; i++)
				b[i] = a[i];
			wcFence();
			(void)b[n / 8 - 1];   // a read after the writes: they reached VRAM before any flip to B
			uint64_t ns = 0;
			absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
			LOG("dcn: flip test: B primed from A, %llu bytes in %llu us", n, ns / 1000);
			*q = s;
			q->action = RDNA3_FLIP_PRIME_B;
			r = kIOReturnSuccess;
		}
	}
	IOLockUnlock(flipLock_);
	return r;
}

IOReturn RDNA3Graphics::callPlatformFunction(const OSSymbol *fn, bool wait, void *p1, void *p2, void *p3, void *p4)
{
	if (fn && fn->isEqualTo(RDNA3_FN_DCN_VBL_INFO)) {
		flipPlatformCalls_++;
		return dcnVblInfo(static_cast<rdna3_vbl_info *>(p1));
	}
	if (fn && fn->isEqualTo(RDNA3_FN_DCN_FLIP)) {
		flipPlatformCalls_++;
		return dcnFlip(static_cast<rdna3_flip_req *>(p1));
	}
	return IOService::callPlatformFunction(fn, wait, p1, p2, p3, p4);
}

void RDNA3Graphics::flipPublish(const char *st)
{
	OSDictionary *d = OSDictionary::withCapacity(16);
	if (!d)
		return;
	auto num = [d](const char *k, uint64_t v) {
		if (OSNumber *n = OSNumber::withNumber(v, 64)) {
			d->setObject(k, n);
			n->release();
		}
	};
	if (flipLock_)
		IOLockLock(flipLock_);
	if (OSString *s = OSString::withCString(st ? st : flipState_ ? flipState_ : "off")) {
		d->setObject("state", s);
		s->release();
	}
	num("front", flip_.front);
	num("request_mc", flip_.reqMc);
	num("buf_a_mc", dcnflip::bufferMc(flip_, 0));
	num("buf_b_mc", dcnflip::bufferMc(flip_, 1));
	num("surface_bytes", flip_.surfBytes);
	num("flips", flip_.flips);
	num("refused", flip_.refused);
	num("busy", flip_.busy);
	num("writes", flip_.writes);
	num("homes", flip_.homes);
	num("flip_calls", flipCalls_);
	num("vbl_info_calls", flipVblCalls_);
	num("platform_calls", flipPlatformCalls_);
	num("last_rc", static_cast<uint64_t>(static_cast<int64_t>(flipLastRc_)));
	if (flipLock_)
		IOLockUnlock(flipLock_);
	setProperty("RDNA3DcnFlip", d);
	d->release();
}
