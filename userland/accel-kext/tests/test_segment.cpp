// SPDX-License-Identifier: MIT
// Copyright (c) 2026 rdna3-macos contributors
// Host test of accel/nmx_segment.h (accel patch 0015, task 052) on scattered pages.
// Run: sh run.sh (it takes the header from the patch, so the test covers what is built)
#include "nmx_segment.h"
#include <stdio.h>
#include <stdlib.h>
#include <vector>

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)
static const uint64_t kPage = 4096;

struct Model {   // a wired buffer: page i lives at page[i]; like IOMemoryDescriptor it joins neighbouring pages into one run
    std::vector<uint64_t> page;
    uint64_t operator()(uint64_t off, uint64_t *len) const {
        size_t i = off / kPage;
        if (i >= page.size()) { *len = 0; return 0; }
        size_t j = i + 1;
        while (j < page.size() && page[j] == page[j - 1] + kPage) j++;
        *len = (j - i) * kPage - off % kPage;
        return page[i] + off % kPage;
    }
};

static void walk(const Model &m, uint64_t total)
{
    uint64_t off = 0, steps = 0;
    bool right = true;
    while (off < total) {
        uint64_t len = 0;
        const uint64_t p = nmxSegment(m, total, off, &len);
        if (!p || !len || off + len > total) { right = false; break; }
        for (uint64_t k = 0; k < len; k += kPage - (off + k) % kPage)   // each page of the run is the page the model says
            right &= p + k == m.page[(off + k) / kPage] + (off + k) % kPage;
        off += len;
        steps++;
    }
    CHECK(right);
    CHECK(off == total);
    CHECK(nmxIsOneRun(m, total) == (steps == 1));
    for (int n = 0; n < 200; n++) {   // any single offset, as getPhysicalOffset asks
        const uint64_t o = (uint64_t)rand() * 7919u % total;
        uint64_t len = 0;
        CHECK(nmxSegment(m, total, o, &len) == m.page[o / kPage] + o % kPage);
        CHECK(len && o + len <= total);
    }
    uint64_t len = 1;
    CHECK(nmxSegment(m, total, total, &len) == 0 && len == 0);
    CHECK(nmxSegment(m, total, total + 12345, &len) == 0 && len == 0);
    CHECK(nmxSegment(m, total, ~0ull, &len) == 0 && len == 0);
    CHECK(nmxSegment(m, total, 0, nullptr) == m.page[0]);
}

int main()
{
    srand(52);
    const uint64_t qhd = 2560ull * 1440 * 4, dqhd = 5120ull * 1440 * 4;
    for (uint64_t total : { (uint64_t)256, kPage, kPage + 1, 3 * kPage - 7, qhd, dqhd }) {
        const size_t n = (total + kPage - 1) / kPage;
        Model one, reversed, scattered, runs;
        for (size_t i = 0; i < n; i++) {
            one.page.push_back(0x100000000ull + i * kPage);
            reversed.page.push_back(0x200000000ull - i * kPage);
            scattered.page.push_back(((uint64_t)(i * 2654435761u % 0xffffffu) + 1) * 2 * kPage);   // never neighbours
            runs.page.push_back(i && rand() % 64 ? runs.page.back() + kPage : ((uint64_t)rand() + 1) * 16 * kPage);
        }
        walk(one, total); walk(reversed, total); walk(scattered, total); walk(runs, total);
        CHECK(nmxIsOneRun(one, total));
        if (n > 1) CHECK(!nmxIsOneRun(reversed, total) && !nmxIsOneRun(scattered, total));
    }
    // a descriptor that has no address somewhere must stop the walk, not loop or return a made-up address
    auto hole = [](uint64_t off, uint64_t *len) -> uint64_t { *len = off < kPage ? kPage : 0; return off < kPage ? 0x5000 : 0; };
    uint64_t len = 1;
    CHECK(nmxSegment(hole, 4 * kPage, kPage, &len) == 0 && len == 0);
    CHECK(!nmxIsOneRun(hole, 4 * kPage));
    CHECK(!nmxIsOneRun(hole, 0));
    printf("test_segment: %d checks, %d failed -> %s\n", checks, fails, fails ? "FAIL" : "PASS");
    return fails != 0;
}
