// SPDX-License-Identifier: MIT
// RDNA3Graphics — SMU 13.0.0 message mailbox. See smu13.hpp.
#include "smu13.hpp"

namespace rdna3 {
namespace smu13 {

namespace {
bool isDefinedResp(uint32_t r)
{
	return r == kRespOk || r == kRespCmdFail || r == kRespCmdUnknown || r == kRespCmdBadPrereq || r == kRespBusyOther;
}

// __smu_msg_v1_poll_stat(): wait for RESP != 0. Returns the last value read; *usedUs = time spent.
uint32_t pollResp(const RegIo &io, uint32_t respDw, uint32_t timeoutUs, uint32_t *usedUs)
{
	uint32_t v = io.rreg(io.ctx, respDw);
	uint32_t t = 0;
	while (v == kRespNone && t < timeoutUs) {
		io.udelay(io.ctx, kPollStepUs);
		t += kPollStepUs;
		v = io.rreg(io.ctx, respDw);
	}
	if (usedUs) *usedUs = t;
	return v;
}
}  // namespace

bool isAllowed(uint32_t msg)
{
	return msg == kMsgGetSmuVersion || msg == kMsgGetDriverIfVersion;
}

bool isSetupAllowed(uint32_t msg, uint32_t param)
{
	switch (msg) {
	case kMsgGetRunningSmuFeaturesLow:
	case kMsgGetRunningSmuFeaturesHigh:
	case kMsgRunDcBtc:
	case kMsgEnableAllSmuFeatures:
	case kMsgDisallowGfxOff:
		return param == 0;
	case kMsgSetDriverDramAddrHigh:
	case kMsgSetDriverDramAddrLow:
	case kMsgSetToolsDramAddrHigh:
	case kMsgSetToolsDramAddrLow:
		return true;
	case kMsgTransferTableSmu2Dram:
		return param == kTableComboPptable;   // ((argument 0) << 16) | table id
	default:
		return false;
	}
}

bool isPinAllowed(uint32_t msg, uint32_t param)
{
	const uint32_t clk = param >> 16, lo = param & 0xffffu;
	switch (msg) {
	case kMsgGetDpmFreqByIndex:
		return (clk == kClkUclk || clk == kClkFclk) && (lo < 16 || lo == 0xff);
	case kMsgSetHardMinByFreq:
		return (clk == kClkUclk || clk == kClkFclk) && lo != 0;
	case kMsgOverridePcieParameters: {
		const uint32_t level = param >> 16, gen = (param >> 8) & 0xffu, lanes = param & 0xffu;
		return level < kNumLinkLevels && gen <= 3 && lanes >= 1 && lanes <= 6;
	}
	case kMsgTransferTableSmu2Dram:
		return param == kTableSmuMetrics;
	default:
		return false;
	}
}

namespace {
int sendCore(const RegIo &io, const Mailbox &mb, uint32_t msg, uint32_t param, uint32_t timeoutUs, MsgResult *r,
             bool skipPrePoll, bool allowed)
{
	if (!r)
		return kErrArgs;
	*r = MsgResult{};
	if (!io.valid() || !mb.msgDw || !mb.argDw || !mb.respDw) {
		r->status = kErrArgs;
		return r->status;
	}
	if (!allowed) {
		r->status = kErrNotAllowed;
		return r->status;
	}
	if (!timeoutUs)
		timeoutUs = kDefaultTimeoutUs;

	if (skipPrePoll) {
		r->preResp = io.rreg(io.ctx, mb.respDw);  // recorded only
	} else {
		r->preResp = pollResp(io, mb.respDw, timeoutUs, nullptr);
		if (r->preResp == kRespNone) {
			r->status = kErrPreBusy;
			return r->status;
		}
		if (!isDefinedResp(r->preResp)) {
			r->status = kErrPreUndefined;
			return r->status;
		}
	}

	io.wreg(io.ctx, mb.respDw, 0);
	io.wreg(io.ctx, mb.argDw, param);
	io.wreg(io.ctx, mb.msgDw, msg);
	r->writes = 3;

	r->resp = pollResp(io, mb.respDw, timeoutUs, &r->pollUs);
	if (r->resp == kRespNone) {
		r->status = kErrTimeout;
		return r->status;
	}
	if (r->resp != kRespOk) {
		r->status = kErrResponse;
		return r->status;
	}
	r->out = io.rreg(io.ctx, mb.argDw);
	r->status = kOk;
	return kOk;
}
}  // namespace

int sendMsg(const RegIo &io, const Mailbox &mb, uint32_t msg, uint32_t param, uint32_t timeoutUs, MsgResult *r,
            bool skipPrePoll)
{
	return sendCore(io, mb, msg, param, timeoutUs, r, skipPrePoll, isAllowed(msg));
}

int sendSetupMsg(const RegIo &io, const Mailbox &mb, uint32_t msg, uint32_t param, uint32_t timeoutUs, MsgResult *r)
{
	return sendCore(io, mb, msg, param, timeoutUs, r, false, isSetupAllowed(msg, param));
}

int sendPinMsg(const RegIo &io, const Mailbox &mb, uint32_t msg, uint32_t param, uint32_t timeoutUs, MsgResult *r)
{
	return sendCore(io, mb, msg, param, timeoutUs, r, false, isPinAllowed(msg, param));
}

bool isUnpinAllowed(uint32_t msg, uint32_t param)
{
	return msg == kMsgSetHardMinByFreq && (param == (kClkUclk << 16) || param == (kClkFclk << 16));
}

int sendUnpin(const RegIo &io, const Mailbox &mb, uint32_t clk, uint32_t timeoutUs, MsgResult *r)
{
	const uint32_t param = clk << 16;
	return sendCore(io, mb, kMsgSetHardMinByFreq, param, timeoutUs, r, false, isUnpinAllowed(kMsgSetHardMinByFreq, param));
}

bool isVcnAllowed(uint32_t msg, uint32_t param)
{
	return (msg == kMsgPowerUpVcn || msg == kMsgPowerDownVcn) && param == 0;
}

int sendVcnPower(const RegIo &io, const Mailbox &mb, bool up, uint32_t timeoutUs, MsgResult *r)
{
	const uint32_t msg = up ? kMsgPowerUpVcn : kMsgPowerDownVcn;
	return sendCore(io, mb, msg, 0, timeoutUs, r, false, isVcnAllowed(msg, 0));
}

FwStatus checkFwStatus(const RegIo &io, uint32_t smnAddr, uint32_t timeoutUs)
{
	FwStatus f{};
	if (!io.rsmn || !io.udelay)
		return f;
	if (!timeoutUs)
		timeoutUs = kDefaultTimeoutUs;
	uint32_t t = 0;
	for (;;) {
		uint32_t v = 0;
		if (!io.rsmn(io.ctx, smnAddr, &v))
			return f;
		f.readable = true;
		f.flags = v;
		if (v != 0xFFFFFFFFu && (v & kFwFlagsInterruptsEnabled)) {
			f.ok = true;
			break;
		}
		if (t >= timeoutUs)
			break;
		io.udelay(io.ctx, 1000);
		t += 1000;
	}
	f.waitUs = t;
	return f;
}

int queryVersions(const RegIo &io, const Mailbox &mb, bool firstSkipPrePoll, uint32_t timeoutUs, VersionResult *r)
{
	if (!r)
		return kErrArgs;
	*r = VersionResult{};
	r->status = sendMsg(io, mb, kMsgGetDriverIfVersion, 0, timeoutUs, &r->ifv, firstSkipPrePoll);
	if (r->status != kOk)
		return r->status;
	r->driverIfVersion = r->ifv.out;
	r->status = sendMsg(io, mb, kMsgGetSmuVersion, 0, timeoutUs, &r->ver, false);
	if (r->status != kOk)
		return r->status;
	r->smuVersion = r->ver.out;
	return kOk;
}

const char *statusName(int s)
{
	switch (s) {
	case kOk: return "ok";
	case kErrArgs: return "bad-args";
	case kErrNotAllowed: return "not-allowed";
	case kErrPreBusy: return "pre-poll-busy";
	case kErrPreUndefined: return "pre-poll-undefined";
	case kErrTimeout: return "timeout";
	case kErrResponse: return "response";
	default: return "?";
	}
}

const char *respName(uint32_t r)
{
	switch (r) {
	case kRespNone: return "NONE";
	case kRespOk: return "OK";
	case kRespCmdFail: return "CMD_FAIL";
	case kRespCmdUnknown: return "CMD_UNKNOWN";
	case kRespCmdBadPrereq: return "CMD_BAD_PREREQ";
	case kRespBusyOther: return "BUSY_OTHER";
	default: return "UNDEFINED";
	}
}

}  // namespace smu13
}  // namespace rdna3
