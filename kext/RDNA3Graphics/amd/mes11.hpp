// SPDX-License-Identifier: MIT
// RDNA3Graphics — MES 11 scheduler API frames + submission (Phase 2.5, freestanding C++17, host-testable).
// Frames are built as plain 64-dword arrays at the byte offsets of upstream mes_v11_api_def.h (which is packed to
// 4 bytes: e.g. ADD_QUEUE.mqd_addr sits at byte 76); the offsets below were taken from that header with
// offsetof() and are re-checked by tools/test_mes.cpp. No upstream struct is copied.
//
// Reference: torvalds/linux 368c8aaaef5e
//   mes_v11_api_def.h  MES_API_HEADER (type:4, opcode:8, dwsize:8), MES_SCH_API_OPCODE, MESAPI_SET_HW_RESOURCES(_1),
//                      MESAPI__ADD_QUEUE, MESAPI__REMOVE_QUEUE, MESAPI__QUERY_MES_STATUS, MES_QUEUE_TYPE
//   mes_v11_0.c        set_hw_resources(), set_hw_resources_1(), query_sched_status(), map_legacy_queue(),
//                      unmap_legacy_queue(), submit_pkt_and_poll_completion() (status fence + trailing
//                      QUERY_SCHEDULER_STATUS whose fence = ++seq, 2100 ms timeout)
//   amdgpu_mes.c       amdgpu_mes_init(): hqd masks (amdgpu_mes_get_hqd_mask), sdma_hqd_mask 0xfc;
//   amdgpu_ids.c       amdgpu_vmid_uq_mask_init(): vmid_uq_mask_gfxhub = 0xffff & ~((1 << 8) - 1), mmhub 0xFF00
#pragma once

#include <stdint.h>

#include "gfx11_cp.hpp"

namespace rdna3 {
namespace mes11 {

constexpr uint32_t kFrameDw = 64;   // API_FRAME_SIZE_IN_DWORDS
constexpr uint32_t kTypeScheduler = 1;
constexpr uint32_t kOpSetHwRsrc = 0, kOpAddQueue = 2, kOpRemoveQueue = 3, kOpQueryStatus = 11, kOpSetHwRsrc1 = 19;
constexpr uint32_t kQueueTypeGfx = 0, kQueueTypeCompute = 1;
constexpr uint32_t header(uint32_t opcode) { return (kTypeScheduler & 0xF) | ((opcode & 0xFF) << 4) | (kFrameDw << 12); }
static_assert(header(kOpAddQueue) == 0x00040021u, "MES_API_HEADER encoding");

// byte offsets (mes_v11_api_def.h, pack(4))
namespace hwres {
constexpr uint32_t kVmidMaskMmhub = 4, kVmidMaskGfxhub = 8, kGdsSize = 12, kPagingVmid = 16, kComputeHqdMask = 20,
                   kGfxHqdMask = 52, kSdmaHqdMask = 60, kAggregatedDoorbells = 68, kSchCtx = 88, kQueryFence = 96,
                   kGcBase = 104, kMmhubBase = 136, kOsssysBase = 168, kApiStatus = 200, kFlags = 216,
                   kOversubTimer = 220;
// flags: disable_reset 0, use_different_vmid_compute 1, disable_mes_log 2, enable_level_process_quantum_check 6,
// enable_reg_active_poll 10
constexpr uint32_t kFlagsUpstream = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 6) | (1u << 10);
static_assert(kFlagsUpstream == 0x447u, "SET_HW_RESOURCES flags");
}  // namespace hwres
namespace hwres1 {
constexpr uint32_t kApiStatus = 4, kFlags = 28, kMesInfoCtx = 32, kMesInfoCtxSize = 40, kCleanerFence = 52;
constexpr uint32_t kEnableMesInfoCtx = 1u;
}  // namespace hwres1
namespace addq {
constexpr uint32_t kDoorbellOffset = 72, kMqdAddr = 76, kWptrAddr = 84, kQueueType = 108, kGdsSize = 116,
                   kVmContextCntl = 140, kFlags = 144, kApiStatus = 148, kPipeId = 192, kQueueId = 196;
constexpr uint32_t kMapLegacyKq = 1u << 13;
}  // namespace addq
namespace remq {
constexpr uint32_t kDoorbellOffset = 4, kGangCtx = 8, kFlags = 16, kApiStatus = 20, kPipeId = 36, kQueueId = 40,
                   kQueueType = 56;
constexpr uint32_t kUnmapLegacyQueue = 1u << 3;
}  // namespace remq
namespace query {
constexpr uint32_t kSubopcode = 4, kApiStatus = 8;
}

struct Frame {
	uint32_t dw[kFrameDw];
	uint32_t apiStatusOff;   // byte offset of struct MES_API_STATUS
};
void put32(Frame &f, uint32_t byteOff, uint32_t v);
void put64(Frame &f, uint32_t byteOff, uint64_t v);
uint32_t get32(const Frame &f, uint32_t byteOff);
uint64_t get64(const Frame &f, uint32_t byteOff);

struct HwResParams {
	uint32_t vmidMaskMmhub, vmidMaskGfxhub;
	uint32_t computeHqdMask[8], gfxHqdMask[2], sdmaHqdMask[2];
	uint64_t schCtxMc, queryFenceMc;
	uint32_t gcBase[8], mmhubBase[8], osssysBase[8];   // dynamic IP Discovery bases (first 5 used, rest 0)
};
// Upstream values for GC 11.0.0 (Director answer 017 decision 7)
constexpr uint32_t kVmidMaskUq = 0xFF00;
constexpr uint32_t hqdMask(uint32_t numHqdPerPipe, uint32_t numPipes, uint32_t numReserved)
{
	return numPipes == 0 ? 0
	                     : (uint32_t)((1ull << numHqdPerPipe) - 1) &
	                           ~(uint32_t)((1ull << ((numReserved + numPipes - 1) / numPipes)) - 1);
}
constexpr uint32_t kComputeHqdMask = hqdMask(4, 4, 8);   // mec 4 pipes x 4 queues, num_compute_rings 8
constexpr uint32_t kGfxHqdMask = hqdMask(2, 1, 1);       // me 1 pipe x 2 queues, num_gfx_rings 1
constexpr uint32_t kSdmaHqdMask = 0xfc;
static_assert(kComputeHqdMask == 0xC && kGfxHqdMask == 0x2, "upstream HQD masks");

void buildSetHwResources(Frame &f, const HwResParams &p);
void buildSetHwResources1(Frame &f, uint64_t cleanerShaderFenceMc);
void buildQueryStatus(Frame &f);
// mes_v11_0_map_legacy_queue(): pipe/queue/doorbell/mqd/wptr/queue_type + map_legacy_kq 1
void buildAddLegacyQueue(Frame &f, uint32_t pipe, uint32_t queue, uint32_t doorbellIndex, uint64_t mqdMc,
                         uint64_t wptrMc, uint32_t queueType);
// mes_v11_0_unmap_legacy_queue(action != PREEMPT_QUEUES_NO_UNMAP): unmap_legacy_queue 1
void buildRemoveLegacyQueue(Frame &f, uint32_t pipe, uint32_t queue, uint32_t doorbellIndex, uint32_t queueType);

// ---- submission (mes_v11_0_submit_pkt_and_poll_completion) ----
struct Sched {
	gfx11cp::Ring ring;
	uint64_t fbStart;
	uint64_t seq;            // ring->fence_drv.sync_seq
	uint32_t submits, failures;
};
struct SubmitResult {
	int status;
	uint64_t apiStatus;      // u64 at the API status slot after completion (non-zero = done)
	uint32_t fence;          // ring fence low dword
	uint32_t waitedUs;
	uint64_t seq;
};
// statusOff / fenceOff: VRAM offsets of the API status slot and the ring fence (both u64, 8-aligned, in the arena).
int submit(Sched &s, const gfx11cp::Mem &m, const RegIo &io, Frame &f, uint64_t statusOff, uint64_t fenceOff,
           uint32_t timeoutUs, SubmitResult *res);
constexpr uint32_t kTimeoutUs = 2100000;   // 2100 ms

}  // namespace mes11
}  // namespace rdna3
