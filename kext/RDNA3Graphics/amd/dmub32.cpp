// SPDX-License-Identifier: MIT
// RDNA3Graphics — DCN 3.2 DMCUB bring-up. See amd/dmub32.hpp for the upstream sources and the differences.
#include "amd/dmub32.hpp"

namespace rdna3 {
namespace dmub32 {

using namespace dcn32;

namespace {
uint32_t rd32(const uint8_t *p)
{
	return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
	       (static_cast<uint32_t>(p[3]) << 24);
}

struct W {   // counted register access
	const RegIo &io;
	const Regs &r;
	uint32_t n = 0;
	uint32_t get(Reg x) const { return io.rreg(io.ctx, r.dw[x]); }
	void set(Reg x, uint32_t v)
	{
		io.wreg(io.ctx, r.dw[x], v);
		n++;
	}
	void update(Reg x, uint32_t mask, uint32_t v) { set(x, (get(x) & ~mask) | (v & mask)); }
};

constexpr uint32_t kGpintStatus = 1u << 28;   // dmub_gpint_data_register: param [15:0], command [27:16], status [31:28]
constexpr uint32_t gpint(uint32_t code) { return kGpintStatus | (code << 16); }
constexpr uint32_t kGpintGetFwVersion = 1, kGpintStopFw = 2;
constexpr uint32_t kStopFwResponse = 0xDEADDEAD;
constexpr uint32_t kBootDalFw = 1u << 0, kBootMailboxRdy = 1u << 1;   // union dmub_fw_boot_status
constexpr uint32_t kDmuifSoftReset = 1u << 8;                          // MMHUBBUB_SOFT_RESET__DMUIF_SOFT_RESET
constexpr uint32_t kCmdQueryFeatureCaps = 6;                           // DMUB_CMD__QUERY_FEATURE_CAPS
constexpr uint32_t kHdrRetStatus = 1u << 16;
constexpr uint32_t hdr(uint32_t type, uint32_t sub, uint32_t ret, uint32_t payload)
{
	return type | (sub << 8) | (ret ? kHdrRetStatus : 0) | (payload << 24);
}
static_assert(hdr(kCmdQueryFeatureCaps, 0, 1, sizeof(FeatureCaps)) == 0x0E010006, "QUERY_FEATURE_CAPS header");

bool zero(const MemIo &m, uint64_t off, uint32_t len)
{
	static const uint8_t z[256] = {};
	for (uint32_t done = 0; done < len;) {
		const uint32_t n = len - done < sizeof(z) ? len - done : sizeof(z);
		if (!m.write(m.ctx, off + done, z, n))
			return false;
		done += n;
	}
	return true;
}

void programWindow(W &w, Reg off, Reg offHi, Reg base, Reg top, const Window &win)
{
	w.set(off, static_cast<uint32_t>(win.mc));
	w.set(offHi, static_cast<uint32_t>(win.mc >> 32));
	w.set(base, win.base);
	w.set(top, (win.top() & kTopMask) | kTopEnable);   // REG_SET_2(.., 0, TOP_ADDRESS, top, ENABLE, 1)
}

void resetImpl(W &w, bool *halted, const RegIo &io)
{
	const uint32_t cntl = w.get(DMCUB_CNTL), cntl2 = w.get(DMCUB_CNTL2);
	const bool enabled = cntl & kDmcubEnable, inReset = cntl2 & kDmcubSoftReset;
	if (halted)
		*halted = false;
	if (enabled && !inReset) {
		w.set(DMCUB_GPINT_DATAIN1, gpint(kGpintStopFw));
		uint32_t i = 0;
		for (; i < kStopTimeoutUs && w.get(DMCUB_SCRATCH7) != kStopFwResponse; i++)
			io.udelay(io.ctx, 1);
		for (; i < kStopTimeoutUs && !(w.get(DMCUB_CNTL) & kDmcubPwaitStatus); i++)
			io.udelay(io.ctx, 1);
		if (halted)
			*halted = i < kStopTimeoutUs;
	}
	if (enabled) {
		w.update(DMCUB_CNTL2, kDmcubSoftReset, kDmcubSoftReset);
		io.udelay(io.ctx, 1);
		w.update(DMCUB_CNTL, kDmcubEnable, 0);
	}
	static const Reg tops[] = {DMCUB_REGION3_CW2_TOP_ADDRESS, DMCUB_REGION3_CW3_TOP_ADDRESS,
	                           DMCUB_REGION3_CW4_TOP_ADDRESS, DMCUB_REGION3_CW5_TOP_ADDRESS,
	                           DMCUB_REGION3_CW6_TOP_ADDRESS, DMCUB_REGION3_CW7_TOP_ADDRESS};
	for (Reg t : tops)
		w.update(t, kTopEnable, 0);
	w.set(DMCUB_INBOX1_RPTR, 0);
	w.set(DMCUB_INBOX1_WPTR, 0);
	w.set(DMCUB_OUTBOX1_RPTR, 0);
	w.set(DMCUB_OUTBOX1_WPTR, 0);
	w.set(DMCUB_OUTBOX0_RPTR, 0);
	w.set(DMCUB_OUTBOX0_WPTR, 0);
	w.set(DMCUB_SCRATCH0, 0);
	w.set(DMCUB_GPINT_DATAIN1, 0);   // "Clear the GPINT command manually so we don't reset again."
}
}  // namespace

const Reg kWriteSet[] = {
	DMCUB_CNTL, DMCUB_CNTL2, DMCUB_GPINT_DATAIN1, DMCUB_SCRATCH0, DMCUB_SCRATCH14, DMCUB_SCRATCH15,
	DMCUB_REGION3_CW2_TOP_ADDRESS, DMCUB_REGION3_CW3_TOP_ADDRESS, DMCUB_REGION3_CW4_TOP_ADDRESS,
	DMCUB_REGION3_CW5_TOP_ADDRESS, DMCUB_REGION3_CW6_TOP_ADDRESS, DMCUB_REGION3_CW7_TOP_ADDRESS,
	DMCUB_REGION3_CW3_OFFSET, DMCUB_REGION3_CW3_OFFSET_HIGH, DMCUB_REGION3_CW3_BASE_ADDRESS,
	DMCUB_REGION3_CW4_OFFSET, DMCUB_REGION3_CW4_OFFSET_HIGH, DMCUB_REGION3_CW4_BASE_ADDRESS,
	DMCUB_REGION3_CW5_OFFSET, DMCUB_REGION3_CW5_OFFSET_HIGH, DMCUB_REGION3_CW5_BASE_ADDRESS,
	DMCUB_REGION3_CW6_OFFSET, DMCUB_REGION3_CW6_OFFSET_HIGH, DMCUB_REGION3_CW6_BASE_ADDRESS,
	DMCUB_REGION5_OFFSET, DMCUB_REGION5_OFFSET_HIGH, DMCUB_REGION5_TOP_ADDRESS,
	DMCUB_INBOX1_BASE_ADDRESS, DMCUB_INBOX1_SIZE, DMCUB_INBOX1_WPTR, DMCUB_INBOX1_RPTR,
	DMCUB_OUTBOX0_BASE_ADDRESS, DMCUB_OUTBOX0_SIZE, DMCUB_OUTBOX0_WPTR, DMCUB_OUTBOX0_RPTR,
	DMCUB_OUTBOX1_BASE_ADDRESS, DMCUB_OUTBOX1_SIZE, DMCUB_OUTBOX1_WPTR, DMCUB_OUTBOX1_RPTR,
	MMHUBBUB_SOFT_RESET,
};
const unsigned kWriteSetCount = sizeof(kWriteSet) / sizeof(kWriteSet[0]);

int parseFw(const uint8_t *f, uint32_t len, FwInfo *o)
{
	if (!o)
		return kErrArgs;
	*o = FwInfo{};
	if (!f || len < 40)
		return kErrShort;
	// common_firmware_header: size_bytes, header_size_bytes, header_version major/minor (u16), ip_version (u16 x2),
	// ucode_version, ucode_size_bytes, ucode_array_offset_bytes, crc32; then inst_const_bytes, bss_data_bytes
	const uint32_t size = rd32(f), hdrSize = rd32(f + 4), verMajor = static_cast<uint32_t>(f[8]) | (static_cast<uint32_t>(f[9]) << 8);
	const uint32_t arrayOff = rd32(f + 24), inst = rd32(f + 32), bss = rd32(f + 36);
	o->ucodeVersion = rd32(f + 16);
	o->instConst = inst;
	o->bss = bss;
	if (size != len || hdrSize < 40 || verMajor != 1 || arrayOff < hdrSize || arrayOff > len)
		return kErrHeader;
	if (inst <= kPspHeaderBytes + kPspFooterBytes + kMetaBytes || inst > len - arrayOff || bss > len - arrayOff - inst)
		return kErrInst;
	o->psp = f + arrayOff;
	o->pspSize = inst;
	// dmub_get_fw_meta_info: no bss -> combined metadata at the end of inst_const (minus PSP header / footer), on one
	// of 16 byte alignments
	const uint8_t *ic = f + arrayOff + kPspHeaderBytes;
	const uint32_t icLen = inst - kPspHeaderBytes - kPspFooterBytes;
	const uint8_t *blob = bss ? f + arrayOff + inst : ic;
	const uint32_t blobLen = bss ? bss : icLen;
	for (uint32_t i = 0; i < 16; i++) {
		if (bss && i)
			break;
		const uint32_t metaOff = bss ? 0x24 : i;   // DMUB_FW_META_OFFSET for the legacy (bss) region
		if (blobLen < kMetaBytes + metaOff)
			break;
		const uint8_t *m = blob + blobLen - metaOff - kMetaBytes;
		if (rd32(m) != kMetaMagic)
			continue;
		o->fwRegion = rd32(m + 4);
		o->trace = rd32(m + 8);
		o->metaVersion = rd32(m + 12);
		o->dalFw = m[16];
		o->metaSlot = static_cast<uint8_t>(i);
		if (!o->fwRegion || !o->trace || o->fwRegion > kCw6Max || align64(o->trace) > kCw5Max)
			return kErrMeta;
		return kOk;
	}
	return kErrMeta;
}

Layout makeLayout(uint64_t fbStart, uint32_t vbiosLen, const FwInfo &fw)
{
	Layout l{};
	auto mk = [&](uint64_t off, uint32_t base, uint32_t size) { return Window{off, fbStart + off, base, align64(size)}; };
	l.cw3 = mk(kCw3Off, kCw3Base, vbiosLen);
	l.cw4 = mk(kCw4Off, kCw4Base, kMailboxSize);
	l.cw5 = mk(kCw5Off, kCw5Base, fw.trace);
	l.cw6 = mk(kCw6Off, kCw6Base, fw.fwRegion);
	l.ok = fw.trace && fw.fwRegion && l.cw3.size <= kCw3Max && l.cw4.size <= kCw4Max && l.cw5.size <= kCw5Max &&
	       l.cw6.size <= kCw6Max && l.cw5.size > kTraceEntryOffset;
	return l;
}

void reset(const RegIo &io, const Regs &r, uint32_t *writes, bool *halted)
{
	W w{io, r};
	resetImpl(w, halted, io);
	if (writes)
		*writes += w.n;
}

int bringUp(const RegIo &io, const Regs &r, const MemIo &mem, const Layout &lay, const uint8_t *vbios,
            uint32_t vbiosLen, uint32_t expectVersion, Result *res)
{
	if (!res)
		return kErrArgs;
	*res = Result{};
	W w{io, r};
	auto done = [&](int st, const char *step) {
		res->status = st;
		res->step = step;
		res->intStatus = w.get(DMCUB_INTERRUPT_STATUS);
		res->faultUndef = w.get(DMCUB_UNDEFINED_ADDRESS_FAULT_ADDR);
		res->faultIfetch = w.get(DMCUB_INST_FETCH_FAULT_ADDR);
		res->faultDwrite = w.get(DMCUB_DATA_WRITE_FAULT_ADDR);
		if (st == kOk && (res->intStatus & kFaultBits)) {
			res->status = st = kErrFault;
			res->step = "fault";
		}
		if (st != kOk && res->released) {
			resetImpl(w, nullptr, io);
			res->resetAfter = true;
		}
		res->writes = w.n;
		return st;
	};
	if (!io.valid() || !mem.valid() || !r.ok || !lay.ok || (vbiosLen && !vbios) || vbiosLen > lay.cw3.size)
		return done(kErrArgs, "args");
	if (!(w.get(CC_DC_PIPE_DIS) & kDcDmcubEnable))
		return done(kErrUnsupported, "is_supported");

	// dm_dmub_hw_init: dmub_srv_hw_reset before the windows are overwritten
	resetImpl(w, &res->resetBefore, io);
	// copy the VBIOS into CW3; zero mailbox / trace / fw state
	if ((vbiosLen && !mem.write(mem.ctx, lay.cw3.off, vbios, vbiosLen)) || !zero(mem, lay.cw4.off, lay.cw4.size) ||
	    !zero(mem, lay.cw5.off, lay.cw5.size) || !zero(mem, lay.cw6.off, lay.cw6.size))
		return done(kErrMem, "windows");

	// dmub_srv_hw_init (PSP path: load_inst_const false, CW0 / CW1 untouched). Its own reset: same as above.
	resetImpl(w, nullptr, io);
	programWindow(w, DMCUB_REGION3_CW3_OFFSET, DMCUB_REGION3_CW3_OFFSET_HIGH, DMCUB_REGION3_CW3_BASE_ADDRESS,
	              DMCUB_REGION3_CW3_TOP_ADDRESS, lay.cw3);
	programWindow(w, DMCUB_REGION3_CW4_OFFSET, DMCUB_REGION3_CW4_OFFSET_HIGH, DMCUB_REGION3_CW4_BASE_ADDRESS,
	              DMCUB_REGION3_CW4_TOP_ADDRESS, lay.cw4);
	programWindow(w, DMCUB_REGION3_CW5_OFFSET, DMCUB_REGION3_CW5_OFFSET_HIGH, DMCUB_REGION3_CW5_BASE_ADDRESS,
	              DMCUB_REGION3_CW5_TOP_ADDRESS, lay.cw5);
	w.set(DMCUB_REGION5_OFFSET, static_cast<uint32_t>(lay.cw5.mc));
	w.set(DMCUB_REGION5_OFFSET_HIGH, static_cast<uint32_t>(lay.cw5.mc >> 32));
	w.set(DMCUB_REGION5_TOP_ADDRESS, ((lay.cw5.size - 1) & kTopMask) | kTopEnable);
	programWindow(w, DMCUB_REGION3_CW6_OFFSET, DMCUB_REGION3_CW6_OFFSET_HIGH, DMCUB_REGION3_CW6_BASE_ADDRESS,
	              DMCUB_REGION3_CW6_TOP_ADDRESS, lay.cw6);
	// setup_outbox0 / setup_mailbox / setup_out_mailbox
	w.set(DMCUB_OUTBOX0_BASE_ADDRESS, kRegion5Base + kTraceEntryOffset);
	w.set(DMCUB_OUTBOX0_SIZE, lay.cw5.size - kTraceEntryOffset);
	w.set(DMCUB_INBOX1_BASE_ADDRESS, kCw4Base);
	w.set(DMCUB_INBOX1_SIZE, kRbSize);
	w.set(DMCUB_OUTBOX1_BASE_ADDRESS, kCw4Base + kRbSize);
	w.set(DMCUB_OUTBOX1_SIZE, kRbSize);
	// enable_dmub_boot_options (z10_disable = 0) and skip_dmub_panel_power_sequence(false)
	w.set(DMCUB_SCRATCH14, 0);
	// reset_release
	w.update(MMHUBBUB_SOFT_RESET, kDmuifSoftReset, 0);
	w.set(DMCUB_SCRATCH15, 0);   // psp_version & 0x001100FF: no DMCU on DCN 3.2 -> 0
	w.update(DMCUB_CNTL, kDmcubEnable | kDmcubTraceportEn, kDmcubEnable | kDmcubTraceportEn);
	w.update(DMCUB_CNTL2, kDmcubSoftReset, 0);
	res->released = true;

	// dmub_srv_wait_for_auto_load
	for (uint32_t us = 0;; us += 100) {
		res->bootStatus = w.get(DMCUB_SCRATCH0);
		res->bootUs = us;
		if ((res->bootStatus & (kBootDalFw | kBootMailboxRdy)) == (kBootDalFw | kBootMailboxRdy))
			break;
		if ((w.get(DMCUB_INTERRUPT_STATUS) & kFaultBits))
			return done(kErrFault, "auto_load");
		if (us >= kBootTimeoutUs)
			return done(kErrBootTimeout, "auto_load");
		io.udelay(io.ctx, 100);
	}
	res->booted = true;

	// GPINT GET_FW_VERSION: ack = DATAIN1 equals the command with status cleared; response in SCRATCH7
	const uint32_t cmd = gpint(kGpintGetFwVersion);
	w.set(DMCUB_GPINT_DATAIN1, cmd);
	for (uint32_t us = 0;; us++) {
		if (w.get(DMCUB_GPINT_DATAIN1) == (cmd & ~(0xFu << 28)))
			break;
		if (us >= kGpintTimeoutUs)
			return done(kErrGpintTimeout, "gpint");
		io.udelay(io.ctx, 1);
		res->gpintUs = us + 1;
	}
	res->version = w.get(DMCUB_SCRATCH7);
	if (res->version != expectVersion)
		return done(kErrVersion, "version");
	res->versionOk = true;

	// INBOX1: QUERY_FEATURE_CAPS (dmub_srv_cmd_queue + execute + wait_for_idle + get_response)
	uint32_t wptr = w.get(DMCUB_INBOX1_WPTR);
	if (wptr >= kRbSize || wptr % kRbCmdSize)
		return done(kErrRingDead, "inbox1");
	uint8_t slot[kRbCmdSize] = {};
	const uint32_t h = hdr(kCmdQueryFeatureCaps, 0, 1, sizeof(FeatureCaps));
	for (unsigned b = 0; b < 4; b++)
		slot[b] = static_cast<uint8_t>(h >> (8 * b));
	uint8_t back[kRbCmdSize];
	if (!mem.write(mem.ctx, lay.cw4.off + wptr, slot, kRbCmdSize) ||
	    !mem.read(mem.ctx, lay.cw4.off + wptr, back, kRbCmdSize))   // dmub_rb_flush_pending: read back
		return done(kErrMem, "inbox1");
	for (unsigned b = 0; b < kRbCmdSize; b++)
		if (back[b] != slot[b])
			return done(kErrReadback, "inbox1");
	wptr = (wptr + kRbCmdSize) % kRbSize;
	w.set(DMCUB_INBOX1_WPTR, wptr);
	res->wptr = wptr;
	for (uint32_t us = 0;; us++) {
		res->rptr = w.get(DMCUB_INBOX1_RPTR);
		if (res->rptr > kRbSize)
			return done(kErrRingDead, "inbox1");
		if (res->rptr == wptr)
			break;
		if (us >= kRingTimeoutUs)
			return done(kErrRingTimeout, "inbox1");
		io.udelay(io.ctx, 1);
		res->ringUs = us + 1;
	}
	const uint32_t at = (res->rptr == 0 ? kRbSize : res->rptr) - kRbCmdSize;   // dmub_rb_get_return_data
	if (!mem.read(mem.ctx, lay.cw4.off + at, back, kRbCmdSize))
		return done(kErrMem, "reply");
	res->capsHeader = rd32(back);
	for (unsigned b = 0; b < sizeof(FeatureCaps); b++)
		reinterpret_cast<uint8_t *>(&res->caps)[b] = back[4 + b];
	if (res->capsHeader & kHdrRetStatus)   // dc_dmub_srv: success iff ret_status == 0
		return done(kErrRetStatus, "caps");
	res->capsOk = true;
	return done(kOk, "done");
}

int submit(const RegIo &io, const Regs &r, const MemIo &mem, const uint32_t cmd[kCmdDw], uint32_t timeoutUs,
           uint32_t pollUs, Submit *out)
{
	Submit tmp{};
	Submit &o = out ? *out : tmp;
	o = Submit{};
	if (!io.valid() || !mem.valid() || !r.ok || !cmd || !pollUs)
		return kErrArgs;
	W w{io, r};
	uint32_t wptr = w.get(DMCUB_INBOX1_WPTR);
	const uint32_t rptr0 = w.get(DMCUB_INBOX1_RPTR);
	if (wptr >= kRbSize || wptr % kRbCmdSize || rptr0 != wptr)   // not idle, or a corrupt pointer: never queue
		return kErrRingDead;
	uint8_t slot[kRbCmdSize], back[kRbCmdSize];
	for (unsigned i = 0; i < kCmdDw; i++)
		for (unsigned b = 0; b < 4; b++)
			slot[4 * i + b] = static_cast<uint8_t>(cmd[i] >> (8 * b));
	if (!mem.write(mem.ctx, kCw4Off + wptr, slot, kRbCmdSize) || !mem.read(mem.ctx, kCw4Off + wptr, back, kRbCmdSize))
		return kErrMem;
	for (unsigned b = 0; b < kRbCmdSize; b++)
		if (back[b] != slot[b])
			return kErrReadback;
	wptr = (wptr + kRbCmdSize) % kRbSize;
	w.set(DMCUB_INBOX1_WPTR, wptr);
	o.writes = w.n;
	o.wptr = wptr;
	for (uint32_t us = 0;; us += pollUs) {
		o.rptr = w.get(DMCUB_INBOX1_RPTR);
		o.us = us;
		if (o.rptr >= kRbSize)
			return kErrRingDead;
		if (o.rptr == wptr)
			break;
		if (us >= timeoutUs)
			return kErrRingTimeout;
		io.udelay(io.ctx, pollUs);
	}
	o.intStatus = w.get(DMCUB_INTERRUPT_STATUS);
	return (o.intStatus & kFaultBits) ? kErrFault : kOk;
}

const char *statusName(int s)
{
	switch (s) {
	case kOk: return "ok";
	case kErrShort: return "short-file";
	case kErrHeader: return "bad-header";
	case kErrInst: return "bad-inst-const";
	case kErrMeta: return "no-metadata";
	case kErrArgs: return "bad-args";
	case kErrMem: return "vram-access";
	case kErrUnsupported: return "dmcub-fused-off";
	case kErrBootTimeout: return "auto-load-timeout";
	case kErrGpintTimeout: return "gpint-timeout";
	case kErrVersion: return "version-mismatch";
	case kErrFault: return "dmcub-fault";
	case kErrRingTimeout: return "inbox1-timeout";
	case kErrRingDead: return "inbox1-dead";
	case kErrRetStatus: return "ret-status";
	case kErrReadback: return "mailbox-readback";
	default: return "?";
	}
}

}  // namespace dmub32
}  // namespace rdna3
