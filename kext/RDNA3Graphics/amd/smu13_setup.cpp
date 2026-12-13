// SPDX-License-Identifier: MIT
// RDNA3Graphics — SMU 13.0.0 minimal GFX bring-up. See smu13_setup.hpp.
#include "smu13_setup.hpp"

namespace rdna3 {
namespace smu13 {

int probeRuntimeDb(const VramRead &rd, uint64_t pos, RuntimeDb *out)
{
	if (!out)
		return kDbErrArgs;
	*out = RuntimeDb{};
	out->pos = pos;
	if (!rd.read || (pos & 3)) {
		out->status = kDbErrArgs;
		return out->status;
	}
	out->rawOk = rd.read(rd.ctx, pos, out->raw, sizeof(out->raw));
	if (!out->rawOk) {
		out->status = kDbErrRead;
		return out->status;
	}
	out->cookie = (uint16_t)(out->raw[0] & 0xffff);
	out->version = (uint16_t)(out->raw[0] >> 16);
	if (out->cookie != kRuntimeDbCookie) {
		out->status = kDbErrCookie;
		return out->status;
	}
	out->entryCount = (uint16_t)(out->raw[1] & 0xffff);   // directory at pos + sizeof(header) = pos + 4
	if (out->entryCount >= kRuntimeDbMaxEntries) {
		out->status = kDbErrEntryCount;
		return out->status;
	}
	bool found = false;
	for (uint16_t i = 0; i < out->entryCount; i++) {
		uint32_t e[2];
		if (!rd.read(rd.ctx, pos + 4 + kRuntimeDirEntriesOff + (uint64_t)i * kRuntimeEntrySize, e, sizeof(e))) {
			out->status = kDbErrRead;
			return out->status;
		}
		out->types[i] = e[0];
		if (!found && e[0] == kRuntimeEntryPptableErrStatus) {   // Linux takes the first match
			found = true;
			out->entryOff = (uint16_t)(e[1] & 0xffff);
			out->entrySize = (uint16_t)(e[1] >> 16);
		}
	}
	if (!found) {
		out->status = kDbErrNoEntry;
		return out->status;
	}
	if (out->entrySize < 4) {   // sizeof(struct psp_runtime_scpm_entry) == sizeof(enum)
		out->status = kDbErrEntrySize;
		return out->status;
	}
	uint32_t v = 0;
	if ((out->entryOff & 3) || !rd.read(rd.ctx, pos + out->entryOff, &v, 4)) {
		out->status = kDbErrRead;
		return out->status;
	}
	out->scpmStatus = v;
	out->entryRawOk = rd.read(rd.ctx, pos + out->entryOff, out->entryRaw, sizeof(out->entryRaw));
	out->status = kDbOk;
	return kDbOk;
}

const char *dbStatusName(int s)
{
	switch (s) {
	case kDbOk: return "ok";
	case kDbErrArgs: return "bad-args";
	case kDbErrRead: return "vram-read-failed";
	case kDbErrCookie: return "no-cookie";
	case kDbErrEntryCount: return "bad-entry-count";
	case kDbErrNoEntry: return "no-pptable-err-status-entry";
	case kDbErrEntrySize: return "bad-entry-size";
	default: return "?";
	}
}

const char *scpmName(uint32_t s)
{
	switch (s) {
	case kScpmDisable: return "SCPM_DISABLE";
	case kScpmEnable: return "SCPM_ENABLE";
	case kScpmEnableWithErr: return "SCPM_ENABLE_WITH_SCPM_ERR";
	default: return "SCPM_?";
	}
}

namespace {
inline uint32_t hi32(uint64_t v) { return (uint32_t)(v >> 32); }
inline uint32_t lo32(uint64_t v) { return (uint32_t)v; }

bool step(const RegIo &io, const Mailbox &mb, uint32_t timeoutUs, SetupResult *res, const char *name, uint32_t msg,
          uint32_t param)
{
	SetupStep &s = res->steps[res->count];
	s.name = name;
	s.msg = msg;
	s.param = param;
	res->count++;
	if (sendSetupMsg(io, mb, msg, param, timeoutUs, &s.r) != kOk) {
		res->failedStep = (int)res->count - 1;
		res->status = kSetupErrMsg;
		return false;
	}
	return true;
}
}  // namespace

int runSetup(const RegIo &io, const Mailbox &mb, const SetupPlan &plan, SetupResult *res)
{
	if (!res)
		return kSetupErrArgs;
	*res = SetupResult{};
	res->failedStep = -1;
	if (!io.valid() || !mb.msgDw || !mb.argDw || !mb.respDw || !plan.driverTableMc || !plan.toolTableMc ||
	    (plan.driverTableMc & 0xfff) || (plan.toolTableMc & 0xfff) || plan.driverTableMc == plan.toolTableMc) {
		res->status = kSetupErrArgs;
		return res->status;
	}
	const uint32_t t = plan.timeoutUs ? plan.timeoutUs : kDefaultTimeoutUs;
	uint32_t lo = 0;

	if (!step(io, mb, t, res, "GetRunningSmuFeaturesLow", kMsgGetRunningSmuFeaturesLow, 0)) return res->status;
	lo = res->steps[res->count - 1].r.out;
	if (!step(io, mb, t, res, "GetRunningSmuFeaturesHigh", kMsgGetRunningSmuFeaturesHigh, 0)) return res->status;
	res->featuresBefore = ((uint64_t)res->steps[res->count - 1].r.out << 32) | lo;
	res->before = true;

	if (!step(io, mb, t, res, "SetDriverDramAddrHigh", kMsgSetDriverDramAddrHigh, hi32(plan.driverTableMc)) ||
	    !step(io, mb, t, res, "SetDriverDramAddrLow", kMsgSetDriverDramAddrLow, lo32(plan.driverTableMc)) ||
	    !step(io, mb, t, res, "SetToolsDramAddrHigh", kMsgSetToolsDramAddrHigh, hi32(plan.toolTableMc)) ||
	    !step(io, mb, t, res, "SetToolsDramAddrLow", kMsgSetToolsDramAddrLow, lo32(plan.toolTableMc)))
		return res->status;

	if (!step(io, mb, t, res, "TransferTableSmu2Dram(COMBO_PPTABLE)", kMsgTransferTableSmu2Dram, kTableComboPptable))
		return res->status;
	res->comboTransferred = true;

	if (!step(io, mb, t, res, "RunDcBtc", kMsgRunDcBtc, 0)) return res->status;
	if (!step(io, mb, t, res, "EnableAllSmuFeatures", kMsgEnableAllSmuFeatures, 0)) return res->status;
	res->featuresEnabled = true;

	if (!step(io, mb, t, res, "GetRunningSmuFeaturesLow", kMsgGetRunningSmuFeaturesLow, 0)) return res->status;
	lo = res->steps[res->count - 1].r.out;
	if (!step(io, mb, t, res, "GetRunningSmuFeaturesHigh", kMsgGetRunningSmuFeaturesHigh, 0)) return res->status;
	res->featuresAfter = ((uint64_t)res->steps[res->count - 1].r.out << 32) | lo;
	res->after = true;

	if (!step(io, mb, t, res, "DisallowGfxOff", kMsgDisallowGfxOff, 0)) return res->status;
	res->gfxOffDisallowed = true;

	res->status = kSetupOk;
	return kSetupOk;
}

int runGatedSetup(const RegIo &io, const Mailbox &mb, const SetupPlan &plan, const RuntimeDb &db, SetupResult *res)
{
	if (!res)
		return kSetupErrArgs;
	if (!scpmGateOk(db)) {
		*res = SetupResult{};
		res->failedStep = -1;
		res->status = kSetupErrGate;
		return res->status;
	}
	return runSetup(io, mb, plan, res);
}

const char *setupStatusName(int s)
{
	switch (s) {
	case kSetupOk: return "ok";
	case kSetupErrArgs: return "bad-args";
	case kSetupErrMsg: return "message-failed";
	case kSetupErrGate: return "scpm-gate-refused";
	default: return "?";
	}
}

}  // namespace smu13
}  // namespace rdna3
