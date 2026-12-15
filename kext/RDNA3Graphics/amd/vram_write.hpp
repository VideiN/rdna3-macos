// SPDX-License-Identifier: MIT
// RDNA3Graphics: the BAR0 (write-combined) dword copy behind vramWrite(), shared with the host tests (task 039).
//
// verify = true (bring-up): store, HDP flush, then read the head and tail (up to 256 B each) back through the caller's
// indirect read and compare. verify = false (user-queue submissions): store only; the caller orders the stores and
// flushes the HDP (gfx11cp::Mem::flush before the wptr shadow, the doorbell write after it). The read-back costs one
// non-posted PCIe read per dword: 523 reads, ~0.6 ms, for every 256-dword submission while it ran there too.
// Range checks are the caller's and do not depend on verify.
#pragma once
#include <stdint.h>
#include <string.h>

namespace rdna3 {
namespace vramwr {

enum Rc { kOk = 0, kReadFailed, kMismatch };
struct Bad {
	uint64_t off;
	uint32_t got, want;
};

// Io: void store32(uint64_t off, uint32_t v); void flush(); bool read(uint64_t off, uint32_t *dst, uint32_t bytes)
template <class Io> Rc write(Io &io, uint64_t off, const void *src, uint32_t len, bool verify, Bad *bad)
{
	const uint8_t *data = static_cast<const uint8_t *>(src);
	const uint32_t full = len / 4;
	for (uint32_t i = 0; i < full; i++) {
		uint32_t w;
		memcpy(&w, data + 4 * i, 4);
		io.store32(off + 4ull * i, w);
	}
	if (len & 3) {
		uint32_t w = 0;
		memcpy(&w, data + 4 * full, len & 3);
		io.store32(off + 4ull * full, w);
	}
	if (!verify)
		return kOk;
	io.flush();
	uint32_t back[64];
	const uint32_t padded = (len + 3) & ~3u;
	const uint32_t win = padded < sizeof(back) ? padded : (uint32_t)sizeof(back);
	const uint32_t starts[2] = {0, padded - win};
	for (uint32_t s0 : starts) {
		if (!io.read(off + s0, back, win))
			return kReadFailed;
		for (uint32_t i = 0; i < win / 4; i++) {
			const uint32_t o = s0 + 4 * i;
			uint32_t want = 0;
			memcpy(&want, data + o, o + 4 <= len ? 4 : len - o);
			if (back[i] != want) {
				if (bad) *bad = Bad{off + o, back[i], want};
				return kMismatch;
			}
		}
	}
	return kOk;
}

}  // namespace vramwr
}  // namespace rdna3
