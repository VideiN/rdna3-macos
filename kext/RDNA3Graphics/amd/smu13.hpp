// SPDX-License-Identifier: MIT
// RDNA3Graphics — SMU 13.0.0 (MP1) message mailbox, freestanding C++17.
// Protocol = torvalds/linux 368c8aaaef5e drivers/gpu/drm/amd/pm/swsmu/smu_cmn.c smu_msg_v1_send_msg():
//   1. pre-poll:  wait until RESP (C2PMSG_90) != 0 (previous message finished); abort if it stays 0 (busy) or
//                 holds an undefined code (-EREMOTEIO). Skipped for the first message after PSP loaded the PMFW:
//                 amdgpu_smu.c smu_start_smc_engine() sets smc_fw_state = SMU_FW_INIT, and smu_msg_v1_send_msg()
//                 then sets skip_pre_poll = true once and moves to SMU_FW_RUNTIME.
//   2. send:      RESP <- 0; ARG (C2PMSG_82) <- param; MSG (C2PMSG_66) <- index        (__smu_msg_v1_send)
//   3. post-poll: wait until RESP != 0, decode (smu_msg_v1_decode_response); on OK read ARG as the output.
// Poll: udelay(1) per iteration up to ctl->default_timeout = adev->usec_timeout * 20 = 2,000,000 us.
// Message indices: pm/swsmu/inc/pmfw_if/smu_v13_0_0_ppsmc.h (MSG_MAP in smu_v13_0_0_ppt.c maps 1:1):
//   PPSMC_MSG_TestMessage 0x1, PPSMC_MSG_GetSmuVersion 0x2, PPSMC_MSG_GetDriverIfVersion 0x3.
// Safety: sendMsg() refuses any message outside the query-only allowlist {GetSmuVersion, GetDriverIfVersion}
//   (task 012: TestMessage removed from the runtime set; no DPM / clock / power / fan writes).
// Bring-up order (amdgpu_smu.c smu_start_smc_engine() -> smu_v13_0_check_fw_status() -> smu_check_fw_version()
//   -> smu_cmn_get_smc_version()): MP1_FIRMWARE_FLAGS.INTERRUPTS_ENABLED == 1, then GetDriverIfVersion (first
//   message, pre-poll skipped), then GetSmuVersion. Linux prints the version as (v>>16)&0xff.(v>>8)&0xff.v&0xff.
#pragma once

#include "hwio.hpp"

namespace rdna3 {
namespace smu13 {

constexpr uint32_t kMsgTestMessage = 0x1;  // not allowed at runtime (kept for the refusal test)
constexpr uint32_t kMsgGetSmuVersion = 0x2;
constexpr uint32_t kMsgGetDriverIfVersion = 0x3;
// Phase 2.3 setup messages (smu_v13_0_0_ppsmc.h), Director answer 014 Q1(a)+Q2(a)+Q3(a): sendSetupMsg() only.
constexpr uint32_t kMsgEnableAllSmuFeatures = 0x06;
constexpr uint32_t kMsgGetRunningSmuFeaturesLow = 0x0C;   // MSG_MAP(GetEnabledSmuFeaturesLow, ...)
constexpr uint32_t kMsgGetRunningSmuFeaturesHigh = 0x0D;  // MSG_MAP(GetEnabledSmuFeaturesHigh, ...)
constexpr uint32_t kMsgSetDriverDramAddrHigh = 0x0E;
constexpr uint32_t kMsgSetDriverDramAddrLow = 0x0F;
constexpr uint32_t kMsgSetToolsDramAddrHigh = 0x10;
constexpr uint32_t kMsgSetToolsDramAddrLow = 0x11;
constexpr uint32_t kMsgTransferTableSmu2Dram = 0x12;
constexpr uint32_t kMsgDisallowGfxOff = 0x29;
constexpr uint32_t kMsgPowerUpVcn = 0x2A;     // task 031, smu_v13_0_0_ppsmc.h PPSMC_MSG_PowerUpVcn
constexpr uint32_t kMsgPowerDownVcn = 0x2B;   // task 031, PPSMC_MSG_PowerDownVcn
constexpr uint32_t kMsgRunDcBtc = 0x36;
// Task 026 Stage R (answer 026-3 R-a / R-b / R-f): clock pins, the PCIe freeze and the metrics read, main mailbox
// only (smu_v13_0_0_ppsmc.h). sendPinMsg() only.
constexpr uint32_t kMsgSetHardMinByFreq = 0x1B;
constexpr uint32_t kMsgGetDpmFreqByIndex = 0x1F;
constexpr uint32_t kMsgOverridePcieParameters = 0x20;
// smu13_driver_if_v13_0_0.h
constexpr uint32_t kTableComboPptable = 1;   // TABLE_COMBO_PPTABLE (the only table the setup transfers)
constexpr uint32_t kTableSmuMetrics = 5;     // TABLE_SMU_METRICS (R-f, SMU -> DRAM read)
constexpr uint32_t kClkUclk = 2, kClkFclk = 3;   // PPCLK_UCLK, PPCLK_FCLK
constexpr uint32_t kNumLinkLevels = 3;           // NUM_LINK_LEVELS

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
// The approved Phase 2.3 setup set, including parameter rules: queries/GfxOff/BTC/EnableAll take param 0,
// TransferTableSmu2Dram only TABLE_COMBO_PPTABLE (SMU -> DRAM read), the address messages any value.
// Never: SetAllowedFeaturesMask*, TransferTableDram2Smu, OverridePcieParameters, Set*ByFreq, PPT, fan, BACO, resets,
// DisableAllSmuFeatures, PrepareMp1ForUnload.
bool isSetupAllowed(uint32_t msg, uint32_t param);
int sendSetupMsg(const RegIo &io, const Mailbox &mb, uint32_t msg, uint32_t param, uint32_t timeoutUs, MsgResult *r);
// Stage R set, with parameter rules: GetDpmFreqByIndex / SetHardMinByFreq of PPCLK_UCLK / PPCLK_FCLK only (level 0..15
// or 0xff; a frequency 1..0xffff MHz), OverridePcieParameters (level < 3, gen 0..3, lanes 1..6, nothing else set),
// TransferTableSmu2Dram(TABLE_SMU_METRICS). Never anything else (no DAL mailbox: this is the MP1 main mailbox).
bool isPinAllowed(uint32_t msg, uint32_t param);
int sendPinMsg(const RegIo &io, const Mailbox &mb, uint32_t msg, uint32_t param, uint32_t timeoutUs, MsgResult *r);
// task 030 (b15 low power): SetHardMinByFreq(UCLK or FCLK, 0) = the PMFW default (Vermilion uclk.sh unpin, Linux
// dcn32_update_clocks when the display can take a p-state switch). Only these two parameters.
bool isUnpinAllowed(uint32_t msg, uint32_t param);
int sendUnpin(const RegIo &io, const Mailbox &mb, uint32_t clk, uint32_t timeoutUs, MsgResult *r);
// task 031 (VCN 4.0 instance 0): PowerUpVcn / PowerDownVcn with argument 0 only (instance 0; smu_v13_0_set_vcn_enable
// sends inst << 16, Vermilion vcn_up.sh sends 0). VCN1, the JPEG messages and any other argument are refused.
bool isVcnAllowed(uint32_t msg, uint32_t param);
int sendVcnPower(const RegIo &io, const Mailbox &mb, bool up, uint32_t timeoutUs, MsgResult *r);
// the re-pin: SetHardMinByFreq(UCLK or FCLK, MHz != 0) through the Stage R rule (isPinAllowed)
inline int sendRepin(const RegIo &io, const Mailbox &mb, uint32_t clk, uint32_t mhz, uint32_t timeoutUs, MsgResult *r)
{
	return sendPinMsg(io, mb, kMsgSetHardMinByFreq, (clk << 16) | (mhz & 0xffffu), timeoutUs, r);
}
// skipPrePoll: only for the first message after the PSP loaded the PMFW (SMU_FW_INIT).
int sendMsg(const RegIo &io, const Mailbox &mb, uint32_t msg, uint32_t param, uint32_t timeoutUs, MsgResult *r,
            bool skipPrePoll = false);

// smu_v13_0_check_fw_status(): RREG32_PCIE(MP1_Public | smnMP1_FIRMWARE_FLAGS) bit 0 (INTERRUPTS_ENABLED).
// Linux reads once; this polls up to timeoutUs (the PMFW has just been loaded). Read only.
constexpr uint32_t kFwFlagsInterruptsEnabled = 0x1;
struct FwStatus {
	bool ok;          // bit 0 seen set
	bool readable;    // io.rsmn present and succeeded
	uint32_t flags;   // last value read
	uint32_t waitUs;
};
FwStatus checkFwStatus(const RegIo &io, uint32_t smnAddr, uint32_t timeoutUs);

// smu_cmn_get_smc_version(): GetDriverIfVersion, then GetSmuVersion (each only if the previous succeeded).
struct VersionResult {
	int status;               // kOk only if both succeeded
	MsgResult ifv, ver;
	uint32_t driverIfVersion, smuVersion;
};
int queryVersions(const RegIo &io, const Mailbox &mb, bool firstSkipPrePoll, uint32_t timeoutUs, VersionResult *r);
const char *statusName(int s);
const char *respName(uint32_t resp);

}  // namespace smu13
}  // namespace rdna3
