// SPDX-License-Identifier: MIT
// RDNA3Graphics — VCN 4.0.0 instance 0 kernel bring-up and unified ring (task 031). See vcn4.hpp.
#include "vcn4.hpp"

namespace rdna3 {
namespace vcn4 {

bool regsFrom(uint32_t seg1, Regs *out)
{
	if (!out || !seg1 || seg1 > 0xFFFFFFFFu - 0x1000u || ((seg1 + 0x1000u) << 2) >> 2 != seg1 + 0x1000u)
		return false;
	Regs &r = *out;
	r = Regs{};
	r.seg1 = seg1;
	r.powerStatus = seg1 + kLocPowerStatus;
	r.pgfsmStatus = seg1 + kLocPgfsmStatus;
	r.version = seg1 + kLocVersion;
	r.status = seg1 + kLocStatus;
	r.rbEnable = seg1 + kLocRbEnable;
	r.rbRptr = seg1 + kLocRbRptr;
	r.rbWptr = seg1 + kLocRbWptr;
	r.rbBaseLo = seg1 + kLocRbBaseLo;
	r.rbBaseHi = seg1 + kLocRbBaseHi;
	r.rbSize = seg1 + kLocRbSize;
	r.rb1DbCtrl = seg1 + kLocRb1DbCtrl;
	return true;
}

// ---- firmware ----
uint32_t crc32(uint32_t crc, const uint8_t *p, uint32_t n)
{
	crc = ~crc;
	for (uint32_t i = 0; i < n; i++) {
		crc ^= p[i];
		for (int k = 0; k < 8; k++)
			crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
	}
	return ~crc;
}

static uint32_t le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint16_t le16(const uint8_t *p) { return (uint16_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8)); }

int parseFw(const uint8_t *d, uint32_t len, FwInfo *o)
{
	if (!o)
		return kFwShort;
	*o = FwInfo{};
	if (!d || len < 32)
		return kFwShort;
	o->sizeBytes = le32(d + 0);
	o->headerSize = le32(d + 4);
	o->hdrMajor = le16(d + 8);
	o->hdrMinor = le16(d + 10);
	o->ipMajor = le16(d + 12);
	o->ipMinor = le16(d + 14);
	o->ucodeVersion = le32(d + 16);
	o->ucodeSize = le32(d + 20);
	o->ucodeOffset = le32(d + 24);
	o->crc32 = le32(d + 28);
	if (o->sizeBytes != len)
		return kFwSize;
	if (o->hdrMajor != 1 || o->headerSize < 32 || o->headerSize > o->ucodeOffset)
		return kFwHeader;
	if (o->ipMajor != 4 || o->ipMinor != 0)
		return kFwIp;
	if (!o->ucodeSize)
		return kFwEmpty;
	if (o->ucodeOffset > len || o->ucodeSize > len - o->ucodeOffset)
		return kFwBounds;
	if ((o->ucodeOffset & 0xFF) || (o->ucodeSize & 3))
		return kFwAlign;
	o->crcComputed = crc32(0, d + o->ucodeOffset, o->ucodeSize);
	if (o->crcComputed != o->crc32)
		return kFwCrc;
	return kFwOk;
}

const char *fwErrName(int e)
{
	switch (e) {
	case kFwOk: return "ok";
	case kFwShort: return "short";
	case kFwSize: return "size_bytes != file length";
	case kFwHeader: return "header version/size";
	case kFwIp: return "ip version != 4.0";
	case kFwBounds: return "ucode out of bounds";
	case kFwAlign: return "ucode alignment";
	case kFwCrc: return "crc32 mismatch";
	case kFwEmpty: return "empty ucode";
	default: return "?";
	}
}

// ---- SRAM ----
uint32_t buildSram(uint32_t *out, uint32_t seg1, uint64_t areaMc, uint32_t gbAddrConfig)
{
	if (!out || !seg1 || !areaMc || (areaMc & 0xFFF) || !gbAddrConfig)
		return 0;
	const uint64_t cache2 = areaMc + kOffVcpu + kStackSize, nc0 = areaMc + kOffFwShared;
	const uint32_t pairs[kSramPairs][2] = {
		{kLocVcpuCntl, kVcpuCntlRst},
		{kLocMastintEn, 0},
		{kLocLmiCtrl, kLmiCtrl},
		{kLocMpcCntl, kMpcCntl},
		{kLocMpcMuxA0, kMpcMuxAB},
		{kLocMpcMuxB0, kMpcMuxAB},
		{kLocMpcMux, kMpcMux},
		// mc_resume_dpg_mode, PSP-loaded, indirect: cache window 0 (fw, in the TMR) BAR 0, offset 0, size 0
		{kLocCacheBarLo, 0},
		{kLocCacheBarHi, 0},
		{kLocCacheOffset0, 0},
		{kLocCacheSize0, 0},
		// window 1 (stack): BAR 0 in indirect mode, offset 0, size AMDGPU_VCN_STACK_SIZE
		{kLocCache1BarLo, 0},
		{kLocCache1BarHi, 0},
		{kLocCacheOffset1, 0},
		{kLocCacheSize1, kStackSize},
		// window 2 (context): VCPU BO + stack
		{kLocCache2BarLo, (uint32_t)cache2},
		{kLocCache2BarHi, (uint32_t)(cache2 >> 32)},
		{kLocCacheOffset2, 0},
		{kLocCacheSize2, kContextSize},
		// non-cache window: fw_shared
		{kLocNc0BarLo, (uint32_t)nc0},
		{kLocNc0BarHi, (uint32_t)(nc0 >> 32)},
		{kLocNonCacheOffset0, 0},
		{kLocNonCacheSize0, kFwSharedSize},
		{kLocGfx10AddrConfig, gbAddrConfig},
		{kLocVcpuCntl, kVcpuCntlRun},
		{kLocLmiCtrl2, kLmiCtrl2},
		{kLocMastintEn, kMastintVcpuEn},
	};
	for (uint32_t i = 0; i < kSramPairs; i++) {
		out[2 * i] = dpgOffset(seg1, pairs[i][0]);
		out[2 * i + 1] = pairs[i][1];
	}
	return kSramPairs;
}

// ---- packets ----
uint32_t emitIb(uint32_t *p, uint32_t vmid, uint64_t va, uint32_t dwords)
{
	p[0] = kCmdIb;
	p[1] = vmid;
	p[2] = (uint32_t)va & ~3u;
	p[3] = (uint32_t)(va >> 32) & 0xFFFFu;
	p[4] = dwords;
	return 5;
}
uint32_t emitFence(uint32_t *p, uint64_t addr, uint32_t seq)
{
	p[0] = kCmdFence;
	p[1] = (uint32_t)addr;
	p[2] = (uint32_t)(addr >> 32) & 0xFFFFu;
	p[3] = seq;
	return 4;
}
uint32_t emitTrap(uint32_t *p) { p[0] = kCmdTrap; return 1; }
uint32_t emitEnd(uint32_t *p) { p[0] = kCmdEnd; return 1; }

uint32_t buildFrame(uint32_t *p, uint32_t max, uint64_t wptr, uint32_t vmid, const FrameIb *ibs, uint32_t n,
                    uint64_t fenceAddr, uint32_t seq)
{
	if (!p || n > kMaxFrameIbs || (n && !ibs) || vmid > 15 || (fenceAddr & 3))
		return 0;
	uint32_t body = n * 5 + 6;
	const uint32_t pad = (kFrameAlign - (uint32_t)((wptr + body) & (kFrameAlign - 1))) & (kFrameAlign - 1);
	if (body + pad > max)
		return 0;
	uint32_t k = 0;
	for (uint32_t i = 0; i < n; i++) {
		if (!ibs[i].dwords || (ibs[i].va & 3))
			return 0;
		k += emitIb(p + k, vmid, ibs[i].va, ibs[i].dwords);
	}
	k += emitFence(p + k, fenceAddr, seq);
	k += emitTrap(p + k);
	k += emitEnd(p + k);
	for (uint32_t i = 0; i < pad; i++)
		p[k++] = kCmdNop;
	return k;
}

// ---- decode messages ----
void buildCreateMsg(uint32_t *m, uint32_t handle)
{
	for (uint32_t i = 0; i < kMsgDwords; i++)
		m[i] = 0;
	const uint32_t h[14] = {0x28, 0x38, 1, 0, handle, 0, 1, 0x28, 0x10, 0, 7, 0, 0x780, 0x440};
	for (uint32_t i = 0; i < 14; i++)
		m[i] = h[i];
}
void buildDestroyMsg(uint32_t *m, uint32_t handle)
{
	for (uint32_t i = 0; i < kMsgDwords; i++)
		m[i] = 0;
	const uint32_t h[6] = {0x28, 0x18, 0, 2, handle, 0};
	for (uint32_t i = 0; i < 6; i++)
		m[i] = h[i];
}
uint32_t ibChecksum(const uint32_t *ib)
{
	uint32_t s = 0;
	for (uint32_t i = 0; i < kIbPackDw; i++)
		s += ib[4 + i];
	return s;
}
void buildDecodeIb(uint32_t *ib, uint64_t msgAddr)
{
	for (uint32_t i = 0; i < kDecodeIbDw; i++)
		ib[i] = 0;
	ib[0] = 0x10;                // single queue checksum
	ib[1] = 0x30000002;
	ib[3] = kIbPackDw;
	ib[4] = 0x10;                // engine info
	ib[5] = 0x30000001;
	ib[6] = 3;                   // decode
	ib[7] = kIbPackDw * 4;
	ib[8] = 33 * 4 + 8;          // sizeof(amdgpu_vcn_decode_buffer) + 8
	ib[9] = 1;                   // AMDGPU_VCN_IB_FLAG_DECODE_BUFFER
	ib[10] = 1;                  // valid_buf_flag: AMDGPU_VCN_CMD_FLAG_MSG_BUFFER
	ib[11] = (uint32_t)(msgAddr >> 32);
	ib[12] = (uint32_t)msgAddr;
	ib[2] = ibChecksum(ib);
}
static_assert(8 + 2 + 33 == kDecodeIbDw && 33 + 4 + 2 == kIbPackDw, "decode IB layout");

// ---- engine ----
const char *errName(int e)
{
	switch (e) {
	case kOk: return "ok";
	case kErrArgs: return "arguments";
	case kErrAlreadyPowered: return "vcn-already-powered";
	case kErrPsp: return "psp-load-ip-fw";
	case kErrSmu: return "smu-vcn-power";
	case kErrPowerStatus: return "power-status";
	case kErrMem: return "vram-access";
	case kErrReadback: return "readback";
	case kErrRingTimeout: return "ring-test-timeout";
	case kErrIbTimeout: return "ib-test-timeout";
	case kErrState: return "state";
	case kErrNoSpace: return "ring-full";
	case kErrStopTimeout: return "stop-timeout";
	case kErrFw: return "firmware";
	default: return "?";
	}
}

static uint32_t rd(const Engine &e, uint32_t dw) { return e.io.rreg(e.io.ctx, dw); }
static void wr(Engine &e, uint32_t dw, uint32_t v)
{
	e.writes++;
	e.io.wreg(e.io.ctx, dw, v);
}
static int fail(Engine &e, int err, const char *why)
{
	e.lastErr = err;
	e.why = why;
	return err;
}
// poll (rd(dw) & mask) == want, bounded
static bool waitReg(Engine &e, uint32_t dw, uint32_t want, uint32_t mask, uint32_t timeoutUs, uint32_t *last = nullptr)
{
	uint32_t us = 0, v = 0;
	for (;;) {
		v = rd(e, dw);
		if ((v & mask) == want)
			break;
		if (us >= timeoutUs) {
			if (last) *last = v;
			return false;
		}
		e.io.udelay(e.io.ctx, 10);
		us += 10;
	}
	if (last) *last = v;
	return true;
}
static bool setSq(Engine &e, uint32_t queueMode)
{
	const uint32_t w = sqWord(queueMode);
	return e.mem.write(e.mem.ctx, e.areaVram + kOffFwShared + kFwSharedSqOff, &w, 4);
}
static bool ringWrite(Engine &e, const uint32_t *p, uint32_t n)
{
	uint32_t idx = (uint32_t)(e.wptr % kRingDw), done = 0;
	while (done < n) {
		const uint32_t chunk = (kRingDw - idx) < (n - done) ? (kRingDw - idx) : (n - done);
		if (!e.mem.write(e.mem.ctx, e.areaVram + kOffRing + idx * 4ull, p + done, chunk * 4))
			return false;
		done += chunk;
		idx = (idx + chunk) % kRingDw;
	}
	return true;
}
static void commit(Engine &e, uint32_t n)
{
	e.wptr += n;
	wr(e, e.r.rbWptr, (uint32_t)(e.wptr % kRingDw));
}

uint32_t readPowerStatus(const Engine &e) { return rd(e, e.r.powerStatus); }
uint32_t rptr(const Engine &e) { return rd(e, e.r.rbRptr); }
bool idle(const Engine &e) { return rd(e, e.r.rbRptr) == (uint32_t)(e.wptr % kRingDw); }

int start(Engine &e)
{
	e.lastErr = kOk;
	e.why = nullptr;
	e.writes = 0;
	if (e.state != State::kOff || !e.io.valid() || !e.mem.write || !e.mem.read || !e.mem.zero || !e.hooks.pspLoad ||
	    !e.hooks.smuVcn || !e.r.seg1 || !e.areaMc || (e.areaMc & 0xFFF) || (e.areaVram & 0xFFF) || !e.gbAddrConfig)
		return fail(e, kErrArgs, "arguments");
	if (parseFw(e.fw, e.fwLen, &e.fwInfo) != kFwOk)
		return fail(e, kErrFw, "firmware header");
	e.step = 1;
	e.powerStatus0 = rd(e, e.r.powerStatus);
	if (e.powerStatus0 != kPowerStatusOff)
		return fail(e, kErrAlreadyPowered, "UVD_POWER_STATUS != 0xffffffff before PowerUpVcn");
	// 1. PSP LOAD_IP_FW(VCN): the ucode into the TMR
	e.step = 2;
	if (e.hooks.pspLoad(e.hooks.ctx, kFwTypeVcn, e.fw + e.fwInfo.ucodeOffset, e.fwInfo.ucodeSize))
		return fail(e, kErrPsp, "LOAD_IP_FW(VCN)");
	// 2. SMU PowerUpVcn(0)
	e.step = 3;
	if (e.hooks.smuVcn(e.hooks.ctx, true))
		return fail(e, kErrSmu, "PowerUpVcn(0)");
	e.state = State::kStuck;   // powered from here: stop() must run whatever happens next
	uint32_t ps = 0;
	if (!waitReg(e, e.r.powerStatus, 1, 0xFFFFFFFFu, 10000, &ps)) {
		e.powerStatusUp = ps;
		return fail(e, kErrPowerStatus, "UVD_POWER_STATUS != 1 after PowerUpVcn");
	}
	e.powerStatusUp = ps;
	e.version = rd(e, e.r.version);
	e.pgfsm = rd(e, e.r.pgfsmStatus);
	// 3. stage the area (zero everything, fw_shared header); mem.write flushes HDP
	e.step = 4;
	if (!e.mem.zero(e.mem.ctx, e.areaVram, kAreaSize))
		return fail(e, kErrMem, "area zero");
	const uint32_t present = kPresentFlag0;
	if (!e.mem.write(e.mem.ctx, e.areaVram + kOffFwShared, &present, 4) || !setSq(e, 0))
		return fail(e, kErrMem, "fw_shared");
	// 4. start_dpg_mode: anti-hang off, then PG_MODE | PG_EN
	e.step = 5;
	ps = rd(e, e.r.powerStatus);
	wr(e, e.r.powerStatus, (ps & ~kPowerStatusMask) | 1u);
	ps = rd(e, e.r.powerStatus) | kPgModeMask | kPgEnMask;
	wr(e, e.r.powerStatus, ps);
	e.powerStatusPg = rd(e, e.r.powerStatus);
	if ((e.powerStatusPg & (kPowerStatusMask | kPgModeMask | kPgEnMask)) != (1u | kPgModeMask | kPgEnMask))
		return fail(e, kErrReadback, "UVD_POWER_STATUS PG_MODE|PG_EN readback");
	// 5. PSP LOAD_IP_FW(VCN0_RAM): the indirect SRAM list
	e.step = 6;
	uint32_t sram[kSramDwords];
	if (buildSram(sram, e.r.seg1, e.areaMc, e.gbAddrConfig) != kSramPairs)
		return fail(e, kErrArgs, "SRAM list");
	if (e.hooks.pspLoad(e.hooks.ctx, kFwTypeVcn0Ram, (const uint8_t *)sram, kSramBytes))
		return fail(e, kErrPsp, "LOAD_IP_FW(VCN0_RAM)");
	// 6. ring
	e.step = 7;
	const uint64_t ringMc = e.areaMc + kOffRing;
	wr(e, e.r.rbBaseLo, (uint32_t)ringMc);
	wr(e, e.r.rbBaseHi, (uint32_t)(ringMc >> 32));
	wr(e, e.r.rbSize, kRbSizeReg);
	if (rd(e, e.r.rbBaseLo) != (uint32_t)ringMc || rd(e, e.r.rbBaseHi) != (uint32_t)(ringMc >> 32) ||
	    rd(e, e.r.rbSize) != kRbSizeReg)
		return fail(e, kErrReadback, "UVD_RB_BASE/SIZE readback");
	wr(e, e.r.rbEnable, rd(e, e.r.rbEnable) & ~kRb1EnMask);
	if (!setSq(e, kQueueRingReset))
		return fail(e, kErrMem, "fw_shared RING_RESET");
	wr(e, e.r.rbRptr, 0);
	wr(e, e.r.rbWptr, 0);
	wr(e, e.r.rbWptr, rd(e, e.r.rbRptr));
	e.wptr = rd(e, e.r.rbWptr);
	if (e.wptr >= kRingDw)
		return fail(e, kErrReadback, "UVD_RB_WPTR out of range");
	wr(e, e.r.rbEnable, rd(e, e.r.rbEnable) | kRb1EnMask);
	if (!setSq(e, 0))
		return fail(e, kErrMem, "fw_shared queue_mode clear");
	e.statusAfter = rd(e, e.r.status);
	e.step = 8;
	e.state = State::kRunning;
	return kOk;
}

int ringTest(Engine &e, uint32_t timeoutUs)
{
	if (e.state != State::kRunning)
		return fail(e, kErrState, "not running");
	uint32_t p[kFrameAlign];
	uint32_t n = 0;
	p[n++] = kCmdEnd;
	while ((e.wptr + n) % kFrameAlign)
		p[n++] = kCmdNop;
	const uint32_t r0 = rd(e, e.r.rbRptr);
	if (!ringWrite(e, p, n))
		return fail(e, kErrMem, "ring write");
	commit(e, n);
	uint32_t us = 0, r = r0;
	while ((r = rd(e, e.r.rbRptr)) == r0 && us < timeoutUs) {
		e.io.udelay(e.io.ctx, 10);
		us += 10;
	}
	e.ringTestUs = us;
	e.rptrAfterTest = r;
	if (r == r0) {
		e.state = State::kStuck;
		return fail(e, kErrRingTimeout, "UVD_RB_RPTR did not move");
	}
	return kOk;
}

int ibTest(Engine &e, uint32_t timeoutUs)
{
	if (e.state != State::kRunning)
		return fail(e, kErrState, "not running");
	static uint32_t msg[kMsgDwords];   // 4 KiB, not on the kernel stack (single caller under the kext's gpu lock)
	uint32_t ib[kDecodeIbDw];
	buildCreateMsg(msg, 1);
	if (!e.mem.write(e.mem.ctx, e.areaVram + kOffMsgCreate, msg, sizeof(msg)))
		return fail(e, kErrMem, "create msg");
	buildDestroyMsg(msg, 1);
	if (!e.mem.write(e.mem.ctx, e.areaVram + kOffMsgDestroy, msg, sizeof(msg)))
		return fail(e, kErrMem, "destroy msg");
	buildDecodeIb(ib, e.areaMc + kOffMsgCreate);
	if (!e.mem.write(e.mem.ctx, e.areaVram + kOffIbCreate, ib, sizeof(ib)))
		return fail(e, kErrMem, "create ib");
	buildDecodeIb(ib, e.areaMc + kOffMsgDestroy);
	if (!e.mem.write(e.mem.ctx, e.areaVram + kOffIbDestroy, ib, sizeof(ib)))
		return fail(e, kErrMem, "destroy ib");
	const uint32_t zero = 0;
	if (!e.mem.write(e.mem.ctx, e.areaVram + kOffFence, &zero, 4))
		return fail(e, kErrMem, "fence");
	const FrameIb c = {e.areaMc + kOffIbCreate, kDecodeIbDw}, d = {e.areaMc + kOffIbDestroy, kDecodeIbDw};
	const uint32_t s1 = ++e.kseq, s2 = ++e.kseq;
	int rc = submit(e, 0, &c, 1, e.areaMc + kOffFence, s1);
	if (rc == kOk)
		rc = submit(e, 0, &d, 1, e.areaMc + kOffFence, s2);
	if (rc != kOk)
		return rc;
	uint32_t us = 0, f = 0;
	for (;;) {
		if (!e.mem.read(e.mem.ctx, e.areaVram + kOffFence, &f, 4))
			return fail(e, kErrMem, "fence read");
		if (f == s2 || us >= timeoutUs)
			break;
		e.io.udelay(e.io.ctx, 10);
		us += 10;
	}
	e.ibTestUs = us;
	if (f != s2) {
		e.state = State::kStuck;
		return fail(e, kErrIbTimeout, "decode create/destroy fence not signalled");
	}
	return kOk;
}

int submit(Engine &e, uint32_t vmid, const FrameIb *ibs, uint32_t n, uint64_t fenceAddr, uint32_t seq)
{
	if (e.state != State::kRunning)
		return fail(e, kErrState, "not running");
	uint32_t p[kMaxFrameDw];
	const uint32_t len = buildFrame(p, kMaxFrameDw, e.wptr, vmid, ibs, n, fenceAddr, seq);
	if (!len)
		return fail(e, kErrArgs, "frame");
	const uint32_t r = rd(e, e.r.rbRptr) % kRingDw, w = (uint32_t)(e.wptr % kRingDw);
	const uint32_t used = (w + kRingDw - r) % kRingDw;
	if (used + len + kFrameAlign > kRingDw)   // never fill the ring: one frame alignment always stays free
		return kErrNoSpace;
	if (!ringWrite(e, p, len))
		return fail(e, kErrMem, "ring write");
	commit(e, len);
	return kOk;
}

int stop(Engine &e, uint32_t drainUs)
{
	if (e.state == State::kOff || e.state == State::kStopped)
		return kOk;
	int rc = kOk;
	// drain: RPTR == WPTR (bounded)
	if (!waitReg(e, e.r.rbRptr, (uint32_t)(e.wptr % kRingDw), 0xFFFFFFFFu, drainUs))
		rc = kErrStopTimeout;
	// vcn_v4_0_stop: DPG_HOLD_OFF, then stop_dpg_mode
	(void)setSq(e, kQueueDpgHoldOff);
	if (!waitReg(e, e.r.powerStatus, 1, kPowerStatusMask, 100000))
		rc = kErrStopTimeout;
	const uint32_t w = rd(e, e.r.rbWptr);
	if (!waitReg(e, e.r.rbRptr, w, 0xFFFFFFFFu, 100000))
		rc = kErrStopTimeout;
	if (!waitReg(e, e.r.powerStatus, 1, kPowerStatusMask, 100000))
		rc = kErrStopTimeout;
	wr(e, e.r.powerStatus, rd(e, e.r.powerStatus) & ~kPgModeMask);
	(void)rd(e, e.r.status);
	// SMU PowerDownVcn(0) (smu_v13_0_set_vcn_enable(false) from vcn_v4_0_set_powergating_state)
	if (e.hooks.smuVcn(e.hooks.ctx, false))
		rc = rc == kOk ? kErrSmu : rc;
	e.state = State::kStopped;
	if (rc != kOk)
		fail(e, rc, rc == kErrSmu ? "PowerDownVcn(0)" : "stop wait timed out");
	return rc;
}

}  // namespace vcn4
}  // namespace rdna3
