// SPDX-License-Identifier: MIT
// RDNA3Graphics — task 046: the PCIe dead-link latch, freestanding C++17 (the kext and tools/test_link share it).
//
// A GPU that fell off the bus answers every read with all ones. Writes to it are posted into a dead link, which the
// root port may escalate to a fatal error (the host hard reset of 2026-12-15). So every BAR5 access goes through
// linkRead() / linkWrite(): an all-ones read is checked against RCC_CONFIG_MEMSIZE (24560 on this card, never all
// ones while the link is up; a register that really holds 0xFFFFFFFF does not latch). Once latched, for good:
// no read and no write reaches the device; reads answer 0xFFFFFFFF.
// A posted write cannot report the loss itself: writes issued between the loss and the next read still go out. The
// callers bound that window (stage gates, linkProbe() inside long BAR0 copies, the HDP flush read before a doorbell).
#pragma once

#include <stdint.h>

namespace rdna3 {

constexpr uint32_t kLinkAllOnes = 0xFFFFFFFFu;

struct LinkGuard {
	uint32_t dead = 0;            // sticky; atomic access only
	uint32_t deadDw = 0;          // the register whose read showed it
	uint32_t blockedReads = 0, blockedWrites = 0;   // after the latch (statistics)
	bool isDead() const { return __atomic_load_n(&dead, __ATOMIC_ACQUIRE) != 0; }
	// true for the one caller that latched it
	bool latch(uint32_t dw)
	{
		if (__atomic_exchange_n(&dead, 1u, __ATOMIC_ACQ_REL))
			return false;
		deadDw = dw;
		return true;
	}
};

// Bus: uint32_t rd(uint32_t dw); void wr(uint32_t dw, uint32_t v). *first: this call latched the guard.
template <class Bus>
uint32_t linkRead(LinkGuard &g, Bus &bus, uint32_t dw, uint32_t memsizeDw, bool *first)
{
	if (g.isDead()) {
		__atomic_fetch_add(&g.blockedReads, 1u, __ATOMIC_RELAXED);
		return kLinkAllOnes;
	}
	const uint32_t v = bus.rd(dw);
	if (v == kLinkAllOnes && (dw == memsizeDw || bus.rd(memsizeDw) == kLinkAllOnes) && g.latch(dw))
		*first = true;
	return v;
}

// false: refused, nothing reached the device
template <class Bus>
bool linkWrite(LinkGuard &g, Bus &bus, uint32_t dw, uint32_t v)
{
	if (g.isDead()) {
		__atomic_fetch_add(&g.blockedWrites, 1u, __ATOMIC_RELAXED);
		return false;
	}
	bus.wr(dw, v);
	return true;
}

// The stage gate: PCI config vendor ID (read by the caller) and RCC_CONFIG_MEMSIZE. vfio-pci may emulate the vendor ID,
// so in a guest the BAR5 read is the one that decides.
template <class Bus>
bool linkProbe(LinkGuard &g, Bus &bus, uint16_t vendor, uint16_t wantVendor, uint32_t memsizeDw, bool *first)
{
	if (g.isDead())
		return false;
	(void)linkRead(g, bus, memsizeDw, memsizeDw, first);
	if (vendor != wantVendor && g.latch(memsizeDw))
		*first = true;
	return !g.isDead();
}

}  // namespace rdna3
