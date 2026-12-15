// SPDX-License-Identifier: MIT
// RDNA3Graphics — task 031 (phase 8): VCN 4.0 instance 0 kernel bring-up + unified ring, MMHUB 3.0 user VM (VMIDs
// 1..7 mirrored from GFXHUB) and N48N VCN submission, opt-in with -rdna3-vcn. Default boot: RDNA3Vcn4 state
// "disabled", not one VCN or MMHUB register read or written.
//
// Order (Director answer 031 Q2): runUserVm -> runGfxCg -> runSmuPin -> runVcn (MMHUB enable, then VCN) -> runDcn32.
// Shutdown (dcnScanoutOff): vcnStop (drain, stop_dpg, PowerDownVcn(0)) -> low-power stop -> DP watch stop -> Stage E
// teardown -> DAL release -> mmhubRestore (last).
// VCN / MMHUB register writes go through their own allowlist (vcnAllow_), never the boot / DCN one, so the DCN write
// budget and the default boot's allowlist are unchanged.
// After Vermilion tools/phxctl/vcn_up.sh / vcn_m1_gen.py / mmhub.c (MIT) and Linux amdgpu vcn_v4_0.c, amdgpu_vcn.c,
// mmhub_v3_0.c, gmc_v11_0.c (MIT).
#include "RDNA3Graphics.hpp"

#include <IOKit/IOLib.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <string.h>

#include "amd/cp_layout.hpp"
#include "amd/gpuvm.hpp"
#include "amd/mmhub3.hpp"
#include "amd/navi31_regs.hpp"
#include "amd/psp13.hpp"
#include "amd/psp_ucode.hpp"
#include "amd/reg_base.hpp"
#include "amd/smu13.hpp"
#include "amd/vcn4.hpp"

#define LOG(fmt, ...) IOLog("[RDNA3] " fmt "\n", ##__VA_ARGS__)

extern "C" {
extern const unsigned char rdna3_fw_vcn_4_0_0[];
extern const unsigned int rdna3_fw_vcn_4_0_0_len;
extern const unsigned int rdna3_fw_vcn_4_0_0_crc32;
extern const char rdna3_fw_vcn_4_0_0_sha256[];
extern const unsigned int rdna3_fw_dcn_3_2_0_dmcub_len;
}

using namespace rdna3;

namespace {
void vNum(OSDictionary *d, const char *k, uint64_t v, unsigned bits = 32)
{
	if (OSNumber *n = OSNumber::withNumber(v, bits)) {
		d->setObject(k, n);
		n->release();
	}
}
void vBool(OSDictionary *d, const char *k, bool v) { d->setObject(k, v ? kOSBooleanTrue : kOSBooleanFalse); }
void vStr(OSDictionary *d, const char *k, const char *v)
{
	if (OSString *s = OSString::withCString(v ? v : "")) {
		d->setObject(k, s);
		s->release();
	}
}
bool vcnBootArg(const char *name)
{
	char v[64];
	return PE_parse_boot_argn(name, v, sizeof(v));
}
constexpr uint64_t pageUp(uint64_t x) { return (x + 0xFFFull) & ~0xFFFull; }
constexpr uint32_t kGoldenVcnSeg1 = vcn4::kGoldenSeg1, kGoldenMmhub0 = mmhub3::kGoldenBase0;
constexpr uint32_t kMmhubAckUs = 2000;            // answer 031 Q1(a): 2 ms, one retry, then VCN stuck
constexpr uint32_t kRingTestUs = 100000, kIbTestUs = 1000000, kDrainUs = 200000;
}  // namespace

// ---- private register I/O (own allowlist) ----------------------------------------------------------------------
bool RDNA3Graphics::vcnAllow(uint32_t dw)
{
	if (!regInRange(dw))
		return false;
	for (unsigned i = 0; i < vcnAllowN_; i++)
		if (vcnAllow_[i] == dw)
			return true;
	if (vcnAllowN_ >= kVcnMaxAllow)
		return false;
	vcnAllow_[vcnAllowN_++] = dw;
	return true;
}
uint32_t RDNA3Graphics::vcnIoRead(void *ctx, uint32_t dw) { return static_cast<RDNA3Graphics *>(ctx)->rreg32(dw); }
void RDNA3Graphics::vcnIoWrite(void *ctx, uint32_t dw, uint32_t v)
{
	RDNA3Graphics *g = static_cast<RDNA3Graphics *>(ctx);
	bool ok = false;
	for (unsigned i = 0; i < g->vcnAllowN_ && !ok; i++)
		ok = g->vcnAllow_[i] == dw;
	if (!ok || (dw >= mmhub3::kSemLo && dw <= mmhub3::kSemHi)) {
		g->vcnRefused_++;
		LOG("vcn: WRITE REFUSED: dword 0x%x <- 0x%08x (not in the VCN / MMHUB allowlist)", dw, v);
		return;
	}
	g->vcnRegWrites_++;
	g->wreg32(dw, v);
}
rdna3::RegIo RDNA3Graphics::vcnIo() { return rdna3::RegIo{this, vcnIoRead, vcnIoWrite, ioUdelay, ioMdelay, nullptr}; }

// ---- hooks --------------------------------------------------------------------------------------------------------
int RDNA3Graphics::vcnHookPsp(void *ctx, uint32_t fwType, const uint8_t *data, uint32_t len)
{
	RDNA3Graphics *g = static_cast<RDNA3Graphics *>(ctx);
	const unsigned k = fwType == vcn4::kFwTypeVcn ? 0 : 1;
	const uint64_t stage = k == 0 ? g->vcnStageOff_ : g->vcnStageOff_ + pageUp(g->vcn_.fwInfo.ucodeSize);
	const uint64_t bufEnd = regs::kNpFwBufVramOffset + regs::kNpFwBufMax;
	if (stage + len > bufEnd || stage < regs::kNpFwBufVramOffset) {
		LOG("vcn: PSP staging 0x%llx + %u outside the fw buffer (end 0x%llx)", stage, len, bufEnd);
		return g->vcnPspRc_[k] = -100;
	}
	psp13::NpRecord rec{};
	const psp13::NpPiece piece{data, len, fwType, 0, k == 0 ? "VCN" : "VCN0_RAM"};
	const int st = psp13::loadIpFw(g->km_, piece, stage, (uint32_t)(bufEnd - stage), &rec);
	g->vcnPspResp_[k] = rec.cmd.respStatus;
	g->vcnPspWaitUs_[k] = rec.cmd.waitUs;
	LOG("vcn: PSP LOAD_IP_FW %s type %u %u B @0x%llx (stage 0x%llx) %s resp.status 0x%08x fence %u/%u wait %u us",
	    piece.name, rec.fwType, rec.size, rec.mc, stage, psp13::kmStatusName(st), rec.cmd.respStatus, rec.cmd.fenceSeen,
	    rec.cmd.fenceExpected, rec.cmd.waitUs);
	g->vcnPspRc_[k] = (st == psp13::kKmOk && rec.cmd.respStatus == 0) ? 0 : (st != psp13::kKmOk ? st : -101);
	return g->vcnPspRc_[k];
}

int RDNA3Graphics::vcnHookSmu(void *ctx, bool up)
{
	RDNA3Graphics *g = static_cast<RDNA3Graphics *>(ctx);
	if (!g->smuLock_ || !g->smuMbOk_)
		return -1;
	smu13::MsgResult r{};
	const RegIo io = g->makeIo();
	IOLockLock(g->smuLock_);
	const int rc = smu13::sendVcnPower(io, g->smuMb_, up, smu13::kDefaultTimeoutUs, &r);
	IOLockUnlock(g->smuLock_);
	g->vcnSmuRc_[up ? 0 : 1] = rc;
	g->vcnSmuUs_[up ? 0 : 1] = r.pollUs;
	LOG("vcn: SMU %s(0) -> %s RESP 0x%x (%u us)", up ? "PowerUpVcn" : "PowerDownVcn", smu13::statusName(rc), r.resp, r.pollUs);
	return rc == smu13::kOk ? 0 : -1;
}

// ---- runVcn ---------------------------------------------------------------------------------------------------------
void RDNA3Graphics::runVcn()
{
	vcnWanted_ = vcnBootArg("-rdna3-vcn");
	if (!vcnWanted_) {   // default boot: nothing read, nothing written
		vcnState_ = "disabled";
		vcnPublish("boot");
		return;
	}
	const char *skip = nullptr;
	if (!regsOk_ || !regs_) skip = "skipped:no-discovery";
	else if (!uvmOk_ || !gpuLock_ || !vmCtx_) skip = "skipped:user-vm-not-ready";
	else if (!km_.created || !kmTmrOk_ || !npFwBufUsed_) skip = "skipped:psp-km-not-ready";
	else if (!smuMbOk_ || !smuLock_) skip = "skipped:smu-not-ready";
	else if (!fbBase_ || !faultPagePa_) skip = "skipped:no-fb-base";   // vram_base_offset may be 0
	else if (!uvmGbAddrConfig_) skip = "skipped:no-gb-addr-config";
	if (skip) {
		vcnState_ = skip;
		LOG("vcn: -rdna3-vcn: %s", skip);
		vcnPublish("boot");
		return;
	}
	// discovery: VCN0 segment 1 and MMHUB segment 0, against the golden dump
	uint32_t seg1 = 0, mm0 = 0;
	if (!regs_->regOffset(hwid::kVcn, 0, 1, 0, &seg1) || seg1 != kGoldenVcnSeg1 ||
	    !regs_->regOffset(hwid::kMmhub, 0, 0, 0, &mm0) || mm0 != kGoldenMmhub0 || !vcn4::regsFrom(seg1, &vcn_.r) ||
	    !mmhub3::regsFrom(mm0, &mmRegs_)) {
		vcnState_ = "refused:offset-check";
		LOG("vcn: discovery offsets VCN0 seg1 0x%x (want 0x%x) MMHUB base0 0x%x (want 0x%x): refused", seg1, kGoldenVcnSeg1,
		    mm0, kGoldenMmhub0);
		vcnPublish("boot");
		return;
	}
	// answer 031 Q3: someone already powered VCN0 -> refuse with 0 writes
	vcn_.io = vcnIo();
	vcn_.powerStatus0 = vcn4::readPowerStatus(vcn_);
	if (vcn_.powerStatus0 != vcn4::kPowerStatusOff) {
		vcnState_ = "refused:vcn-already-powered";
		LOG("vcn: UVD_POWER_STATUS 0x%08x != 0xffffffff at boot: VCN0 is already powered, refused (0 writes)",
		    vcn_.powerStatus0);
		vcnPublish("boot");
		return;
	}
	// firmware (embedded via build/gen, bin2c CRC + common header)
	const uint32_t crc = psp::crc32(rdna3_fw_vcn_4_0_0, rdna3_fw_vcn_4_0_0_len);
	const int fst = vcn4::parseFw(rdna3_fw_vcn_4_0_0, rdna3_fw_vcn_4_0_0_len, &vcn_.fwInfo);
	LOG("vcn: vcn_4_0_0.bin %u B crc32 0x%08x (build 0x%08x) sha256 %.16s... hdr %u.%u ip %u.%u ucode_version 0x%08x "
	    "size %u @0x%x crc32 0x%08x: %s",
	    rdna3_fw_vcn_4_0_0_len, crc, rdna3_fw_vcn_4_0_0_crc32, rdna3_fw_vcn_4_0_0_sha256, vcn_.fwInfo.hdrMajor,
	    vcn_.fwInfo.hdrMinor, vcn_.fwInfo.ipMajor, vcn_.fwInfo.ipMinor, vcn_.fwInfo.ucodeVersion, vcn_.fwInfo.ucodeSize,
	    vcn_.fwInfo.ucodeOffset, vcn_.fwInfo.crc32, vcn4::fwErrName(fst));
	if (crc != rdna3_fw_vcn_4_0_0_crc32 || fst != vcn4::kFwOk) {
		vcnState_ = "refused:firmware";
		vcnPublish("boot");
		return;
	}
	// answer 031 Q4: PSP staging appended in the [8, 16) MiB non-PSP fw buffer after the autoload set and DMUB
	vcnStageOff_ = regs::kNpFwBufVramOffset + pageUp(npFwBufUsed_) + pageUp(rdna3_fw_dcn_3_2_0_dmcub_len);
	const uint64_t stageEnd = vcnStageOff_ + pageUp(vcn_.fwInfo.ucodeSize) + vcn4::kSramBytes;
	if (stageEnd > regs::kNpFwBufVramOffset + regs::kNpFwBufMax) {
		vcnState_ = "refused:staging-bounds";
		LOG("vcn: PSP staging [0x%llx, 0x%llx) does not fit the fw buffer", vcnStageOff_, stageEnd);
		vcnPublish("boot");
		return;
	}
	// allowlist: MMHUB hub + ranges + contexts 1..7 + engine 17 REQ + CID2, VCN ring / power registers
	bool al = true;
	const mmhub3::Regs &M = mmRegs_;
	const uint32_t hubDw[] = {M.faultDefLo, M.faultDefHi, M.sysDefLsb, M.sysDefMsb, M.tlbCntl, M.l2Cntl, M.l2Cntl2,
	                          M.l2Cntl3, M.l2Cntl4, M.l2Cntl5, M.identity[0], M.identity[1], M.identity[2],
	                          M.identity[3], M.identity[4], M.identity[5], M.eng17Req, M.cid2};
	for (uint32_t dw : hubDw) al &= vcnAllow(dw);
	for (uint32_t e = 0; e < mmhub3::kEngines; e++) al &= vcnAllow(mmhub3::engRangeLo(M, e)) && vcnAllow(mmhub3::engRangeLo(M, e) + 1);
	for (uint32_t v = mmhub3::kFirstVmid; v <= mmhub3::kLastVmid; v++) {
		al &= vcnAllow(mmhub3::ctxCntl(M, v));
		for (uint32_t k = 0; k < 2; k++)
			al &= vcnAllow(mmhub3::ctxBaseLo(M, v) + k) && vcnAllow(mmhub3::ctxStartLo(M, v) + k) &&
			      vcnAllow(mmhub3::ctxEndLo(M, v) + k);
	}
	const vcn4::Regs &R = vcn_.r;
	const uint32_t vcnDw[] = {R.powerStatus, R.rbBaseLo, R.rbBaseHi, R.rbSize, R.rbEnable, R.rbRptr, R.rbWptr};
	for (uint32_t dw : vcnDw) al &= vcnAllow(dw);
	for (unsigned i = 0; i < vcnAllowN_; i++)
		al &= !(vcnAllow_[i] >= mmhub3::kSemLo && vcnAllow_[i] <= mmhub3::kSemHi);   // never a SEM
	if (!al) {
		vcnState_ = "refused:allowlist";
		vcnPublish("boot");
		return;
	}
	LOG("vcn: VCN0 seg1 0x%x, MMHUB base0 0x%x, area VRAM 0x%llx MC 0x%llx (0x%x B), GB_ADDR_CONFIG 0x%08x, stage 0x%llx, "
	    "allowlist %u",
	    seg1, mm0, (unsigned long long)cplayout::kVcnLo, fbBase_ + cplayout::kVcnLo, vcn4::kAreaSize, uvmGbAddrConfig_,
	    vcnStageOff_, vcnAllowN_);

	// 1. MMHUB user VM (before runDcn32)
	IOLockLock(gpuLock_);
	const mmhub3::EnableCfg cfg{faultPagePa_, uvmVramPhysBase_ + cplayout::kSysDefaultPage};
	const int mrc = mmhub3::enable(vcnIo(), mmRegs_, cfg, &mmSaved_, &mmRep_);
	static const char *const kHubNames[mmhub3::kHubRegs] = {
		"FAULT_DEFAULT_ADDR_LO32", "FAULT_DEFAULT_ADDR_HI32", "SYSTEM_APERTURE_DEFAULT_LSB", "SYSTEM_APERTURE_DEFAULT_MSB",
		"MX_L1_TLB_CNTL", "L2_CNTL", "L2_CNTL3", "L2_CNTL4", "L2_CNTL5", "IDENTITY_LOW_LO32", "IDENTITY_LOW_HI32",
		"IDENTITY_HIGH_LO32", "IDENTITY_HIGH_HI32", "IDENTITY_PHYS_LO32", "IDENTITY_PHYS_HI32"};
	const uint32_t hubRegDw[mmhub3::kHubRegs] = {M.faultDefLo, M.faultDefHi, M.sysDefLsb, M.sysDefMsb, M.tlbCntl, M.l2Cntl,
	                                             M.l2Cntl3, M.l2Cntl4, M.l2Cntl5, M.identity[0], M.identity[1],
	                                             M.identity[2], M.identity[3], M.identity[4], M.identity[5]};
	for (uint32_t i = 0; i < mmhub3::kHubRegs; i++)
		LOG("vcn: mmhub %-28s 0x%08x -> 0x%08x", kHubNames[i], mmSaved_.hub[i], rreg32(hubRegDw[i]));
	if (mrc == mmhub3::kOk) {
		mmhubOn_ = true;
		for (uint32_t i = 0; i < gpuvm::kNumVmids; i++)   // contexts already bound (none at boot)
			if (hwv_[i].ctx) {
				mmhubBind(gpuvm::kFirstVmid + i, gpuvm::pdeLocal(vmCtx_[hwv_[i].ctx - 1].phys));
				mmhubFlush(gpuvm::kFirstVmid + i);
			}
	}
	const mmhub3::Fault f0 = mmhub3::readFault(vcnIo(), mmRegs_, &mmRep_);
	mmhubFaultStatus_ = f0.status;
	IOLockUnlock(gpuLock_);
	LOG("vcn: MMHUB enable %s (%u writes, why %s), L2_CNTL 0x%08x MX_L1_TLB 0x%08x, fault status 0x%08x",
	    mmhub3::rcName(mrc), mmRep_.enableWrites, mmRep_.why ? mmRep_.why : "-", rreg32(M.l2Cntl), rreg32(M.tlbCntl),
	    f0.status);
	if (mrc != mmhub3::kOk) {
		vcnState_ = "failed:mmhub-enable";
		vcnPublish("boot");
		return;
	}

	// 2. VCN0: PSP LOAD_IP_FW(13) -> PowerUpVcn(0) -> DPG -> LOAD_IP_FW(49) -> ring -> ring test -> IB test
	vcn_.mem = cpMem();
	vcn_.hooks = vcn4::Hooks{this, vcnHookPsp, vcnHookSmu};
	vcn_.areaVram = cplayout::kVcnLo;
	vcn_.areaMc = fbBase_ + cplayout::kVcnLo;
	vcn_.gbAddrConfig = uvmGbAddrConfig_;
	vcn_.fw = rdna3_fw_vcn_4_0_0;
	vcn_.fwLen = rdna3_fw_vcn_4_0_0_len;
	vcn_.state = vcn4::State::kOff;
	IOLockLock(gpuLock_);
	int rc = vcn4::start(vcn_);
	LOG("vcn: start %s (step %u, %s): POWER_STATUS 0x%08x -> up 0x%08x -> PG 0x%08x, PGFSM 0x%08x, VERSION 0x%08x, "
	    "STATUS 0x%08x, wptr %llu, %u writes",
	    vcn4::errName(rc), vcn_.step, vcn_.why ? vcn_.why : "-", vcn_.powerStatus0, vcn_.powerStatusUp, vcn_.powerStatusPg,
	    vcn_.pgfsm, vcn_.version, vcn_.statusAfter, vcn_.wptr, vcn_.writes);
	if (rc == vcn4::kOk) {
		rc = vcn4::ringTest(vcn_, kRingTestUs);
		LOG("vcn: ring test %s: RPTR -> 0x%x after %u us", vcn4::errName(rc), vcn_.rptrAfterTest, vcn_.ringTestUs);
		if (rc == vcn4::kOk)
			vcnRingTestsOk_++;
	}
	if (rc == vcn4::kOk) {
		rc = vcn4::ibTest(vcn_, kIbTestUs);
		LOG("vcn: IB test (decode create + destroy, handle 1) %s after %u us, RPTR 0x%x WPTR 0x%llx", vcn4::errName(rc),
		    vcn_.ibTestUs, vcn4::rptr(vcn_), vcn_.wptr % vcn4::kRingDw);
		if (rc == vcn4::kOk)
			vcnIbTestsOk_++;
	}
	const mmhub3::Fault f1 = mmhub3::readFault(vcnIo(), mmRegs_, &mmRep_);
	mmhubFaultStatus_ = f1.status;
	mmhubFaultAddrLo_ = f1.addrLo;
	mmhubFaultAddrHi_ = f1.addrHi;
	if (rc == vcn4::kOk && f1.any) {
		rc = vcn4::kErrState;
		vcn_.why = "MMHUB fault after the IB test";
	}
	if (rc == vcn4::kOk) {
		gpuvm::trackWriteBegin(&trackVer_);
		gpuvm::trackInit(vcnTr_, vcn_.wptr);
		gpuvm::trackWriteEnd(&trackVer_);
		vcnRunning_ = true;
		vcnState_ = "running";
	} else {
		vcnWhy_ = vcn_.why ? vcn_.why : vcn4::errName(rc);
		vcnState_ = "failed";
		if (vcn_.state == vcn4::State::kRunning || vcn_.state == vcn4::State::kStuck) {
			vcnStopRc_ = (uint32_t)-vcn4::stop(vcn_, kDrainUs);
			LOG("vcn: bring-up failed (%s): stopped and powered down (%s)", vcnWhy_, vcn4::errName(-(int)vcnStopRc_));
		}
	}
	IOLockUnlock(gpuLock_);
	LOG("vcn: %s%s%s; MMHUB fault status 0x%08x (addr 0x%llx, vmid %u, cid 0x%x)", vcnState_, *vcnWhy_ ? ": " : "",
	    vcnWhy_, f1.status, f1.addr, f1.vmid, f1.cid);
	vcnPublish("boot");
}

// ---- MMHUB hooks from the user VM (gpuLock_ held) ------------------------------------------------------------------
void RDNA3Graphics::mmhubBind(uint32_t vmid, uint64_t rootPde)
{
	if (!mmhubOn_)
		return;
	const int rc = mmhub3::programVmid(vcnIo(), mmRegs_, vmid, rootPde, &mmSaved_, &mmRep_);
	if (rc != mmhub3::kOk) {
		LOG("vcn: MMHUB VMID %u bind failed: %s", vmid, mmhub3::rcName(rc));
		vcnMarkStuck("mmhub-bind");
	}
}

bool RDNA3Graphics::mmhubFlush(uint32_t vmid)
{
	if (!mmhubOn_)
		return true;
	const int rc = mmhub3::flush(vcnIo(), mmRegs_, vmid, kMmhubAckUs, &mmRep_);
	if (rc != mmhub3::kOk) {
		LOG("vcn: MMHUB engine 17 invalidate VMID %u: %s (retries %u)", vmid, mmhub3::rcName(rc), mmRep_.flushRetries);
		vcnMarkStuck("mmhub-ack-timeout");
		return false;
	}
	return true;
}

void RDNA3Graphics::vcnMarkStuck(const char *why)
{
	if (!vcnStuck_)
		LOG("vcn: marked stuck (%s): VCN submissions refused for the rest of the boot", why);
	vcnStuck_ = true;
	if (vcnRunning_) {
		vcnState_ = "stuck";
		vcnWhy_ = why;
	}
}

uint64_t RDNA3Graphics::readVcnFence()
{
	uint32_t lo = 0;
	if (!readVramIndirect(cplayout::kVcnLo + vcn4::kOffUserFence, &lo, 4))   // task 046: lost link
		return 0;
	uint64_t f = (gSeq_ & ~0xFFFFFFFFull) | lo;
	if (f > gSeq_)
		f -= 1ull << 32;
	return f;
}

// ---- N48N submission (ip_type 7) -----------------------------------------------------------------------------------
IOReturn RDNA3Graphics::uvmSubmitVcn(uint32_t h, const gpuvm::Ib *ibs, uint32_t n, uint64_t *seqOut, uint32_t *vmidOut)
{
	if (!uvmOk_ || !gpuLock_ || !h || h > kMaxVmCtx || !ibs || !n || n > vcn4::kMaxFrameIbs)
		return kIOReturnBadArgument;
	IOLockLock(gpuLock_);
	if (!vcnReady() || !mmhubOn_ || !uvmOk_ || !vmCtx_[h - 1].busy) {
		IOLockUnlock(gpuLock_);
		return kIOReturnNotReady;
	}
	const uint32_t body = n * 5 + 6;
	for (int spin = 0;; spin++) {
		const uint64_t f = readVcnFence();
		gpuvm::trackWriteBegin(&trackVer_);   // task 039: uvmRetiredFast reads the tracks without gpuLock_
		gpuvm::trackRetire(vcnTr_, f);
		gpuvm::trackWriteEnd(&trackVer_);
		if (gpuvm::trackHasSpace(vcnTr_, vcn_.wptr, body, vcn4::kFrameAlign, vcn4::kRingDw))
			break;
		if (spin == 0)
			vcnSpaceWaits_++;
		if (spin > 40000) {   // ~2 s without the VCPU retiring anything
			vcnMarkStuck("ring-full");
			IOLockUnlock(gpuLock_);
			return kIOReturnNotReady;
		}
		IODelay(50);
	}
	const uint32_t vmid = vmBind(h);   // GFXHUB + MMHUB context and both TLB invalidations
	if (!vmid || vcnStuck_) {
		IOLockUnlock(gpuLock_);
		return vmid ? kIOReturnNotReady : kIOReturnBusy;
	}
	vcn4::FrameIb fib[vcn4::kMaxFrameIbs];
	for (uint32_t i = 0; i < n; i++)
		fib[i] = vcn4::FrameIb{ibs[i].va, ibs[i].dwords};
	__asm__ volatile("mfence" ::: "memory");
	hdpFlush();
	const uint64_t seq = gSeq_ + 1;
	const int rc = vcn4::submit(vcn_, vmid, fib, n, fbBase_ + cplayout::kVcnLo + vcn4::kOffUserFence, (uint32_t)seq);
	if (rc != vcn4::kOk) {
		LOG("vcn: submit seq %llu failed: %s", seq, vcn4::errName(rc));
		if (rc != vcn4::kErrNoSpace)
			vcnMarkStuck("submit");
		IOLockUnlock(gpuLock_);
		return rc == vcn4::kErrNoSpace ? kIOReturnBusy : kIOReturnIOError;
	}
	gpuvm::trackWriteBegin(&trackVer_);
	__atomic_store_n(&gSeq_, seq, __ATOMIC_RELAXED);
	gpuvm::trackPush(vcnTr_, seq, vcn_.wptr, vmid);
	gpuvm::trackWriteEnd(&trackVer_);
	hwv_[vmid - gpuvm::kFirstVmid].lastSeq = seq;
	vcnSubmits_++;
	IOLockUnlock(gpuLock_);
	*seqOut = seq;
	if (vmidOut) *vmidOut = vmid;
	return kIOReturnSuccess;
}

// ---- shutdown ------------------------------------------------------------------------------------------------------
void RDNA3Graphics::vcnStop(const char *why)
{
	if (!vcnWanted_ || !gpuLock_)
		return;
	IOLockLock(gpuLock_);
	const bool live = vcn_.state == vcn4::State::kRunning || vcn_.state == vcn4::State::kStuck;
	if (live) {
		const int rc = vcn4::stop(vcn_, kDrainUs);
		vcnStopRc_ = (uint32_t)-rc;
		vcnRunning_ = false;
		vcnState_ = "stopped";
		LOG("vcn: stop (%s): %s; POWER_STATUS 0x%08x, RPTR 0x%x WPTR 0x%llx, %u submits, PowerDownVcn %s", why,
		    vcn4::errName(rc), rreg32(vcn_.r.powerStatus), vcn4::rptr(vcn_), vcn_.wptr % vcn4::kRingDw, vcnSubmits_,
		    vcnSmuRc_[1] == 0 ? "ok" : "FAILED");
	}
	IOLockUnlock(gpuLock_);
	if (live)
		vcnPublish(why);
}

void RDNA3Graphics::mmhubRestore(const char *why)
{
	if (!vcnWanted_ || !gpuLock_)
		return;
	IOLockLock(gpuLock_);
	const bool on = mmhubOn_ || mmSaved_.valid;
	if (on) {
		mmhubOn_ = false;
		const mmhub3::Fault f = mmhub3::readFault(vcnIo(), mmRegs_, &mmRep_);
		mmhubFaultStatus_ = f.status;
		const int rc = mmhub3::restore(vcnIo(), mmRegs_, &mmSaved_, &mmRep_);
		LOG("vcn: MMHUB restore (%s): %s, %u writes, L2_CNTL 0x%08x MX_L1_TLB 0x%08x, fault status 0x%08x, flushes %u "
		    "(retries %u, timeouts %u, max %u us), SEM refused %u",
		    why, mmhub3::rcName(rc), mmRep_.restoreWrites, rreg32(mmRegs_.l2Cntl), rreg32(mmRegs_.tlbCntl), f.status,
		    mmRep_.flushes, mmRep_.flushRetries, mmRep_.flushTimeouts, mmRep_.flushMaxUs, mmRep_.semRefused);
	}
	IOLockUnlock(gpuLock_);
	if (on)
		vcnPublish(why);
}

// ---- IORegistry ----------------------------------------------------------------------------------------------------
void RDNA3Graphics::vcnPublish(const char *when)
{
	OSDictionary *d = OSDictionary::withCapacity(48);
	if (!d)
		return;
	vStr(d, "state", vcnState_);
	vStr(d, "when", when);
	vBool(d, "requested", vcnWanted_);
	if (vcnWanted_ && mmRegs_.faultStatus)   // live (read only, never a SEM)
		mmhubFaultStatus_ = mmhub3::rd(vcnIo(), mmRegs_, mmRegs_.faultStatus, nullptr);
	if (vcnWanted_) {
		vStr(d, "why", vcnWhy_);
		vNum(d, "vcn_submits", vcnSubmits_);
		vNum(d, "vcn_ring_tests_ok", vcnRingTestsOk_);
		vNum(d, "vcn_ib_tests_ok", vcnIbTestsOk_);
		vNum(d, "vcn_space_waits", vcnSpaceWaits_);
		vNum(d, "mmhub_flushes", mmRep_.flushes);
		vNum(d, "mmhub_flush_retries", mmRep_.flushRetries);
		vNum(d, "mmhub_flush_timeouts", mmRep_.flushTimeouts);
		vNum(d, "mmhub_flush_max_us", mmRep_.flushMaxUs);
		vNum(d, "mmhub_fault_status", mmhubFaultStatus_);
		vNum(d, "mmhub_fault_addr_lo", mmhubFaultAddrLo_);
		vNum(d, "mmhub_fault_addr_hi", mmhubFaultAddrHi_);
		vNum(d, "mmhub_enable_writes", mmRep_.enableWrites);
		vNum(d, "mmhub_vmid_writes", mmRep_.vmidWrites);
		vNum(d, "mmhub_restore_writes", mmRep_.restoreWrites);
		vNum(d, "mmhub_sem_refused", mmRep_.semRefused);
		vBool(d, "mmhub_enabled", mmhubOn_);
		vNum(d, "register_writes", vcnRegWrites_);
		vNum(d, "writes_refused", vcnRefused_);
		vNum(d, "allowlist_used", vcnAllowN_);
		vNum(d, "power_status_boot", vcn_.powerStatus0);
		vNum(d, "power_status_up", vcn_.powerStatusUp);
		vNum(d, "power_status_pg", vcn_.powerStatusPg);
		vNum(d, "uvd_version", vcn_.version);
		vNum(d, "uvd_status", vcn_.statusAfter);
		vNum(d, "ring_test_us", vcn_.ringTestUs);
		vNum(d, "ib_test_us", vcn_.ibTestUs);
		vNum(d, "ring_wptr", vcn_.wptr, 64);
		vNum(d, "fw_ucode_version", vcn_.fwInfo.ucodeVersion);
		vNum(d, "fw_ucode_size", vcn_.fwInfo.ucodeSize);
		vNum(d, "fw_crc32", vcn_.fwInfo.crc32);
		vNum(d, "psp_vcn_resp", vcnPspResp_[0]);
		vNum(d, "psp_vcn0_ram_resp", vcnPspResp_[1]);
		vNum(d, "psp_vcn_rc", (uint32_t)vcnPspRc_[0]);
		vNum(d, "psp_vcn0_ram_rc", (uint32_t)vcnPspRc_[1]);
		vNum(d, "smu_power_up_rc", (uint32_t)vcnSmuRc_[0]);
		vNum(d, "smu_power_down_rc", (uint32_t)vcnSmuRc_[1]);
		vNum(d, "stop_rc", vcnStopRc_);
		vNum(d, "area_vram", cplayout::kVcnLo, 64);
		vNum(d, "area_mc", fbBase_ + cplayout::kVcnLo, 64);
		vNum(d, "stage_off", vcnStageOff_, 64);
		vNum(d, "gb_addr_config", vcn_.gbAddrConfig);
	}
	setProperty("RDNA3Vcn4", d);
	d->release();
	vcnProps_ = true;
}
