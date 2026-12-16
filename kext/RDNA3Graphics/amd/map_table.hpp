// SPDX-License-Identifier: MIT
// Copyright (c) 2026 RDNA3Graphics contributors
//
// Task 048: the GPU VA mappings of one N48N client. Kernel-free (no allocation, no locking): the user client supplies
// the memory and holds its lock; tools/test_vm.cpp runs the same code on the host.
//
// Until 0.16.1 this was a flat array of 1024 slots that every lookup walked. WindowServer reached 1024 live mappings,
// every further GEMVA returned kIOReturnNoMemory and its new textures (app icons) stayed transparent.
//
// Now: slots plus an index. ix[0, n) are the used slots in VA order, ix[n, cap) the free ones. Used ranges never
// overlap (GEMVA refuses that; a range whose unmap is still deferred counts as used), so one binary search answers "what
// is mapped at this VA", which SUBMIT asks for every IB. RADV maps every BO executable, so a list of the executable
// mappings alone would not be shorter. The table starts at kMapFirstCap and grows 4x or 2x, up to kMaxMaps.
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "n48n_abi.h"

namespace rdna3 {
namespace gpuvm {

struct Map {
	uint32_t handle;
	uint32_t flags;
	uint64_t va, size, off;
	uint64_t unmapSeq;        // deferred UNMAP: gone once this seqno retired
};

constexpr uint32_t kMapFirstCap = 256;
// RADV maps a BO at most twice (RADEON_FLAG_VM_PAD_1PAGE), so the BO table always fills first
constexpr uint32_t kMaxMaps = 8192;
static_assert(kMaxMaps >= 2 * PHXN_MAX_BOS, "the map table must not fill before the BO table");
static_assert(kMaxMaps <= 0xFFFF, "slot numbers fit 16 bits");

struct MapTable {
	Map *m = nullptr;
	uint16_t *ix = nullptr;
	uint32_t cap = 0, n = 0;

	static constexpr size_t bytes(uint32_t c) { return (size_t)c * (sizeof(Map) + sizeof(uint16_t)); }
	static constexpr uint32_t nextCap(uint32_t c)   // 0 = already at the limit
	{
		return c == 0 ? kMapFirstCap : c >= kMaxMaps ? 0 : c == 4096 ? 8192 : c * 4;
	}

	// Move into `mem` (bytes(newCap) bytes, newCap >= cap). Returns the old memory for the caller to free (bytes(old cap)).
	void *adopt(void *mem, uint32_t newCap)
	{
		Map *nm = static_cast<Map *>(mem);
		uint16_t *nix = reinterpret_cast<uint16_t *>(nm + newCap);
		for (uint32_t i = 0; i < newCap; i++) {
			nm[i] = i < cap ? m[i] : Map{};
			nix[i] = i < cap ? ix[i] : (uint16_t)i;   // the new slots extend the free part
		}
		void *old = m;
		m = nm;
		ix = nix;
		cap = newCap;
		return old;
	}
	void reset() { n = 0; }   // ix stays a permutation of the slots

	Map &at(uint32_t pos) { return m[ix[pos]]; }
	const Map &at(uint32_t pos) const { return m[ix[pos]]; }

	// the first position whose range ends above va (n: none)
	uint32_t firstEndingAfter(uint64_t va) const
	{
		uint32_t lo = 0, hi = n;
		while (lo < hi) {
			const uint32_t mid = (lo + hi) / 2;
			const Map &e = at(mid);
			if (e.va + e.size > va) hi = mid;
			else lo = mid + 1;
		}
		return lo;
	}
	bool overlaps(uint64_t va, uint64_t size) const
	{
		const uint32_t p = firstEndingAfter(va);
		return p < n && at(p).va < va + size;
	}
	// the position of the range that contains va, n if none
	uint32_t find(uint64_t va) const
	{
		const uint32_t p = firstEndingAfter(va);
		return p < n && at(p).va <= va ? p : n;
	}
	// false: full, empty or overlapping range; nothing changed
	bool insert(const Map &e)
	{
		if (n >= cap || !e.size || overlaps(e.va, e.size))
			return false;
		const uint32_t p = firstEndingAfter(e.va);
		const uint16_t slot = ix[n];
		for (uint32_t i = n; i > p; i--) ix[i] = ix[i - 1];
		ix[p] = slot;
		m[slot] = e;
		n++;
		return true;
	}
	void removeAt(uint32_t p)
	{
		const uint16_t slot = ix[p];
		for (uint32_t i = p; i + 1 < n; i++) ix[i] = ix[i + 1];
		ix[--n] = slot;
	}
};

}  // namespace gpuvm
}  // namespace rdna3
