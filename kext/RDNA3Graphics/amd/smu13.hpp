// SPDX-License-Identifier: MIT
// RDNA3Graphics — SMU 13.0.0 (MP1) message mailbox, freestanding C++17.
// Protocol = torvalds/linux 368c8aaaef5e drivers/gpu/drm/amd/pm/swsmu/smu_cmn.c smu_msg_v1_send_msg():
//   1. pre-poll:  wait until RESP (C2PMSG_90) != 0 (previous message finished); abort if it stays 0 (busy) or
//                 holds an undefined code (-EREMOTEIO).  [SMU_FW_INIT skip_pre_poll is not used: PMFW already runs]
//   2. send:      RESP <- 0; ARG (C2PMSG_82) <- param; MSG (C2PMSG_66) <- index        (__smu_msg_v1_send)
//   3. post-poll: wait until RESP != 0, decode (smu_msg_v1_decode_response); on OK read ARG as the output.
// Poll: udelay(1) per iteration up to ctl->default_timeout = adev->usec_timeout * 20 = 2,000,000 us.
// Message indices: pm/swsmu/inc/pmfw_if/smu_v13_0_0_ppsmc.h (MSG_MAP in smu_v13_0_0_ppt.c maps 1:1):
//   PPSMC_MSG_TestMessage 0x1, PPSMC_MSG_GetSmuVersion 0x2, PPSMC_MSG_GetDriverIfVersion 0x3.
// Safety: sendMsg() refuses any message outside this query-only allowlist (no DPM / clock / power / fan writes).
#pragma once

#include "hwio.hpp"

namespace rdna3 {
namespace smu13 {

constexpr uint32_t kMsgTestMessage = 0x1;
constexpr uint32_t kMsgGetSmuVersion = 0x2;
constexpr uint32_t kMsgGetDriverIfVersion = 0x3;

// smu_cmn.c SMU_RESP_*
constexpr uint32_t kRespNone = 0x00;
constexpr uint32_t kRespOk = 0x01;
constexpr uint32_t kRespCmdFail = 0xFF;
constexpr uint32_t kRespCmdUnknown = 0xFE;
constexpr uint32_t kRespCmdBadPrereq = 0xFD;
constexpr uint32_t kRespBusyOther = 0xFC;

constexpr uint32_t kDefaultTimeoutUs = 2000000;  // AMDGPU_MAX_USEC_TIMEOUT (100000) * 20
constexpr uint32_t kPollStepUs = 10;

enum Status : int {
	kOk = 0,
	kErrArgs,            // bad RegIo / mailbox / null result
	kErrNotAllowed,      // message not in the query-only allowlist (nothing written)
	kErrPreBusy,         // pre-poll: RESP stayed 0 (SMU busy with an earlier message; nothing written)
	kErrPreUndefined,    // pre-poll: RESP holds an undefined code (Linux -EREMOTEIO; nothing written)
	kErrTimeout,         // post-poll: no response
	kErrResponse,        // post-poll: RESP != OK (see resp)
};

struct Mailbox {
	uint32_t msgDw;   // C2PMSG_66
	uint32_t argDw;   // C2PMSG_82
	uint32_t respDw;  // C2PMSG_90
};

struct MsgResult {
	int status;
	uint32_t preResp;   // RESP seen by the pre-poll
	uint32_t resp;      // RESP after the message
	uint32_t out;       // ARG after the message (valid when status == kOk)
	uint32_t pollUs;    // approximate post-poll time
	uint32_t writes;    // register writes issued (0 when refused before sending)
};

bool isAllowed(uint32_t msg);
int sendMsg(const RegIo &io, const Mailbox &mb, uint32_t msg, uint32_t param, uint32_t timeoutUs, MsgResult *r);
const char *statusName(int s);
const char *respName(uint32_t resp);

}  // namespace smu13
}  // namespace rdna3
