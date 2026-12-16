// SPDX-License-Identifier: MIT
// Copyright (c) 2026 rdna3-macos contributors
//
// Kernels for rdna3_refused_entry_test.
#include <metal_stdlib>
using namespace metal;

// A list of local nodes linked by local addresses and followed in a data-dependent order. Logical SPIR-V cannot keep a
// function-local address in memory, so the translator refuses it. If a later one accepts it, the test exits 2.
// The arithmetic only makes it long enough for a second translation to show in the time.
#define R1(x) x = (x ^ in[(x + __COUNTER__) & 1023].z) * 2654435761u + (x >> 7);
#define R8(x) R1(x) R1(x) R1(x) R1(x) R1(x) R1(x) R1(x) R1(x)
#define R64(x) R8(x) R8(x) R8(x) R8(x) R8(x) R8(x) R8(x) R8(x)
#define R512(x) R64(x) R64(x) R64(x) R64(x) R64(x) R64(x) R64(x) R64(x)
struct Node { uint value; thread Node *next; };
kernel void refused(device const uint4 *in [[buffer(0)]], device uint *out [[buffer(1)]], uint t [[thread_position_in_grid]])
{
	Node n[4];
	for (uint k = 0; k < 4; k++) {
		n[k].value = in[t + k].x;
		n[k].next = &n[in[t + k].y & 3];
	}
	thread Node *p = &n[0];
	uint sum = 0;
	while (p->value && sum < 99) {
		sum += p->value;
		p = p->next;
	}
	R512(sum) R512(sum)
	out[t] = sum;
}

// A local union read as bytes at a computed place through a helper, as in the iOS Simulator's ASTC decoder: refused before
// translator patch 0002, accepted since.
union Block { uint4 words; uchar bytes[16]; };
static __attribute__((noinline)) uint pick(thread const Block &b, uint i) { return b.bytes[i & 15]; }
kernel void accepted(device const uint4 *in [[buffer(0)]], device uint *out [[buffer(1)]], uint t [[thread_position_in_grid]])
{
	Block a;
	a.words = in[t];
	out[t] = pick(a, in[t].y);
}
