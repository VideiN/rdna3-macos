// SPDX-License-Identifier: MIT
// RDNA3Graphics — task 026 / Phase 5.2b Stage E: DCN 3.2 pipe 0 live physical scanout of the framebuffer slice.
// Task 027 / Phase 6.1a: the sink's native mode (rdna3-mode=native: 2560x1440 @ 119.998 Hz on the Odyssey G93SC) and
// qhd60 in Linux's two-pixels-per-clock DP convention (OTG_PIXEL_RATE_DIV K2 /2, DP_DTO0 = pclk / 2, DP_PIXEL_FORMAT
// 0x41000000, DIG FIFO OUTPUT_PIXEL_MODE 1, DP_VID_N_MUL 1), DET0 9 segments, the default 1080p60 path unchanged.
//
//   OTG0 (DP_DTO0 pixel clock, one pixel per clock) -> ODM0 -> OPP0 / DPG0 -> DIGn FE / BE -> DPn stream -> PHY,
//   HUBP0 -> DPP0 -> MPCC0 fetching the 1920x1080 BGRA8 slice (pitch 7680) at its MC address through the system aperture.
//
// Freestanding (no IOKit): the kext and tools/test_dcn drive it through dplink::Io. Every MMIO write is a kE register of
// dcn32_regs.inc, of pipe 0 or of the one DIG / DP instance chosen at run time (writeAllowed), and is counted; the link
// itself is trained by dplink::verifyLink in keep-live mode (DMUB DIG1_TRANSMITTER_CONTROL only, no new DMUB command).
//
// Sources (MIT): register sequences and field values after Linux amdgpu (dcn32 hwseq / optc / hubp / dpp / mpc / dio
// stream encoder, Copyright Advanced Micro Devices, Inc.); the closed-form DLG / TTU fields and the policy table are
// checked against Vermilion's Linux register captures phx_p0_plan_1080p60.inc (pipe 0, DP) and phx_s2_plan_1080p60.inc
// (pipe 1, the same CEA 1080p60 timing) — see THIRD_PARTY_NOTICES.md.
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "amd/dcn32.hpp"
#include "amd/dcn32_dplink.hpp"

namespace rdna3 {
namespace scanout {

// The NMX_FB slice geometry (task 022 / 025: PhxAMDFB's 1920x1080 BGRA8 framebuffer, pitch 7680 bytes).
constexpr uint32_t kSurfW = 1920, kSurfH = 1080, kSurfPitchPx = 1920, kSurfBpp = 4;
constexpr uint64_t kSurfBytes = static_cast<uint64_t>(kSurfPitchPx) * kSurfBpp * kSurfH;   // 8,294,400
constexpr uint64_t kSliceBytes = 48ull << 20;   // the whole NMX_FB slice (gpuvm::kFbSize; the kext static_asserts it)

// ---- mode ---------------------------------------------------------------------------------------------------------
struct Mode {
	uint32_t pclkKhz;
	uint16_t hTotal, hActive, hFront, hSync, vTotal, vActive, vFront, vSync;
	bool hNeg, vNeg;
	uint8_t vic;        // CTA VIC the timing came from (0 = an EDID detailed timing)
	uint8_t source;     // kSrc*
	uint8_t ppc = 1;    // DIG / DP pixels per clock: 1 = the GOP convention (0.11.0, default boot), 2 = Linux's
};
// a mode scans out a surface of its own active size, BGRA8, pitch = width (256-byte aligned rows)
inline uint64_t surfBytes(const Mode &m) { return static_cast<uint64_t>(m.hActive) * kSurfBpp * m.vActive; }
inline uint32_t refreshMhz(const Mode &m)   // vertical refresh in mHz (119998 for the G93SC's CTA DTD)
{
	const uint64_t den = static_cast<uint64_t>(m.hTotal) * m.vTotal;   // rounded to the nearest mHz
	return den ? static_cast<uint32_t>((static_cast<uint64_t>(m.pclkKhz) * 1000000u + den / 2u) / den) : 0;
}
// Linux is_h_timing_divisible_by_2 (dcn32_hwseq.c): the condition for two pixels per clock on DP
inline bool evenH(const Mode &m) { return !((m.hActive | m.hFront | m.hSync | m.hTotal) & 1u); }
enum : uint8_t { kSrcNone = 0, kSrcVic = 1, kSrcDtd = 2 };
const char *sourceName(uint8_t s);
bool vicMode(uint8_t vic, Mode *m);   // the CTA-861 timings this file knows (progressive, RGB)
bool dtdMode(const uint8_t d[18], Mode *m);
// The sink's mode that matches the slice (kSurfW x kSurfH progressive), in order: a CTA SVD of such a VIC, then the
// base-block / CTA detailed timings. false: none (why says which part failed).
bool pickMode(const uint8_t *edid, unsigned len, Mode *m, const char **why);
bool modeSane(const Mode &m);
// task 027: every progressive, sane detailed timing of the EDID (base block DTD 0..3, then each CTA block's DTDs), in
// that order; returns how many were found (at most max stored)
unsigned listDtds(const uint8_t *edid, unsigned len, Mode *out, unsigned max);
// Mode selection (boot-arg rdna3-mode=native|qhd60|default, -rdna3-native = native):
enum Want : uint8_t { kWantDefault = 0, kWantNative = 1, kWantQhd60 = 2 };
const char *wantName(uint8_t w);
// native: the highest-refresh detailed timing (ties: the larger area) whose surface fits the slice, whose stream fits
// the sink's link under pickScanLink, and whose H timing is even (two pixels per clock); ppc = 2.
// qhd60: the 2560x1440 detailed timing at 59..61 Hz under the same rules; ppc = 2. default: pickMode (ppc = 1).
bool pickWant(uint8_t want, const uint8_t *edid, unsigned len, const dplink::Sink &s, Mode *m, const char **why);
// task 028: the surface the framebuffer client (PhxAMDFB) presents, published as rdna3-fb-active-*: the live Stage E
// mode (its active size, refresh in mHz, pitch = width x 4), else the 1920x1080@60 virtual panel the 0.10 / 0.11
// slice layout has always had. A live mode whose surface would not fit the slice also gets the fallback.
struct FbActive {
	uint32_t width, height, refreshMhz, pitch;
};
constexpr FbActive kFbActiveFallback{kSurfW, kSurfH, 60000u, kSurfPitchPx * kSurfBpp};
inline FbActive fbActive(bool live, const Mode &m)
{
	if (!live || !m.hActive || !m.vActive || static_cast<uint64_t>(m.hActive) * kSurfBpp * m.vActive > kSliceBytes)
		return kFbActiveFallback;
	return FbActive{m.hActive, m.vActive, refreshMhz(m), static_cast<uint32_t>(m.hActive) * kSurfBpp};
}

// ---- DLG / TTU (HUBP0 request / deadline) --------------------------------------------------------------------------
// Closed-form, from the mode and the DCHUB reference clock (DCHUBBUB_GLOBAL_TIMER refclk):
struct Dlg {
	uint32_t vstartup;        // OTG_VSTARTUP_PARAM: vblank - 1
	uint32_t vupdateOffset;   // OTG_VUPDATE_PARAM offset: htotal / 4
	uint32_t vtg;             // VTG0_CONTROL (without ENABLE): VCOUNT_INIT = vblank start, FP2
	uint32_t blankOffset0, blankOffset1, dstDimensions, refFreqToPix, perLineDelivery, ttuQosWm;
	uint32_t surf0Ttu0;       // DCN_SURF0_TTU_CNTL0: QoS fixed 8 | floor(ref x 65536 / pclk) (refcyc_per_req_delivery,
	                          // 10 fractional bits; Linux captures 1080p60 0x08005631, 1080p144 0x0800275f) — task 027
};
bool computeDlg(const Mode &m, uint32_t refKhz, Dlg *d);
// The policy-only fields (DML's prefetch / TTU decisions): a table keyed by (pclk, htotal, vtotal, refclk). A mode not
// in it is refused (answer 026 #3).
struct Policy {
	uint32_t pclkKhz, hTotal, vTotal, refKhz;
	uint32_t vupdateWidth, vready;
	uint32_t dstAfterScaler, perLineDeliveryPre, prefetch, prefetchC, vblank[5], nom[8], globalTtu, surf0Ttu1;
	uint8_t det0;           // DCHUBBUB DET0 segments (64 KB) the mode scans with (3 = the boot value, 9 for QHD)
	uint8_t ppc;            // the pixels-per-clock convention the entry was planned for
	uint32_t dppKhz;        // the DPPCLK = DISPCLK the DML32 fields assume (task 027 cross-check)
	const char *name;
};
constexpr unsigned kNumPolicies = 3;
extern const Policy kPolicies[kNumPolicies];
// DML32 (display_mode_vba_util_32.c, Linux) for one RGB surface, no scaling, no cursor, one DPP, refclk ref:
//   DCFClkDeepSleep = max(8 MHz, 1.15 x 4 B x pclk / 64 B, pclk / 16) (dml32_CalculateDCFCLKDeepSleep)
//   VUpdateWidthPix = ceil((14 / DCFClkDeepSleep + 12 / Dppclk) x PixelClock)
//   VReadyOffsetPix = ceil(max(150 / Dppclk, 20 / DCFClkDeepSleep + 10 / Dppclk) x PixelClock)
//   DSTXAfterScaler = (47 + 16 + 28) x PixelClock / Dppclk + 125 x PixelClock / Dispclk  (dcn3_2_ip delays; no SCL)
//   DST_AFTER_SCALER = floor(ceil(DSTXAfterScaler) x ref / pclk) refclk cycles (display_rq_dlg_calc_32)
uint32_t dmlDeepSleepKhz(uint32_t pclkKhz);
uint32_t dmlVupdateWidth(uint32_t pclkKhz, uint32_t dppKhz, uint32_t dsKhz);
uint32_t dmlVready(uint32_t pclkKhz, uint32_t dppKhz, uint32_t dsKhz);
uint32_t dmlXAfterScalerPx(uint32_t pclkKhz, uint32_t dppKhz, uint32_t dispKhz);
uint32_t dmlRefcycAfterScaler(uint32_t pclkKhz, uint32_t dppKhz, uint32_t dispKhz, uint32_t refKhz);
const Policy *findPolicy(const Mode &m, uint32_t refKhz);
// DCHUBBUB_GLOBAL_TIMER_CNTL -> the DCHUB reference clock in kHz (100 MHz / REFDIV), 0 when disabled / unknown
uint32_t dchubRefKhz(uint32_t globalTimerCntl);

// ---- DCHUBBUB watermarks (answer 026-3 R-c) ------------------------------------------------------------------------
// Sets B, C, D, then A: Linux DTN values for one display on this board at a 50 MHz DCHUB refclk, as Vermilion's
// tools/phxctl/wm144.sh `linux` writes them (MIT). Written only with stutter forced off (ARB_DRAM_STATE_CNTL low bits 2,
// Linux c82b8f96eb9) and DCHUBBUB_GLOBAL_TIMER_CNTL == kWmTimer; otherwise skipped (Report.wmSkip says why).
struct WmSet {
	uint32_t urgency, usrRetraining, refcycPerTrip, srEnter, srExit, uclkPstate, fclkPstate, fracUrgBwNom, fracUrgBwFlip;
};
constexpr uint32_t kWmTimer = 0x1002u;   // GLOBAL_TIMER enable, REFDIV 2 (50 MHz) — the values assume it
constexpr unsigned kWmSets = 4, kWmRegsPerSet = 9, kWmWrites = kWmSets * kWmRegsPerSet;
// kWmOrder[i]: set index (0 = A .. 3 = D) of the i-th set written; kWmValues[set]
extern const uint8_t kWmOrder[kWmSets];
extern const WmSet kWmValues[kWmSets];
// the nine registers of one set in write order (wm144.sh set_wm: URG, REFCYC, NOM, FLIP, SR enter, SR exit, UCLK, FCLK,
// USR) and their values
void wmRegs(unsigned set, dcn32::Reg out[kWmRegsPerSet], uint32_t v[kWmRegsPerSet]);
// task 027 (b2 / b3_ttu): DCN_GLOBAL_TTU_CNTL.MIN_TTU_VBLANK must be above every set's UCLK p-state watermark (else HUBP0
// never grants the p-state in vblank and the PMFW, which was never told the display config, wedges: RESP stays 0) and
// within the VSTARTUP window. nullptr = safe.
constexpr uint32_t kMinTtuVblankMask = 0x00ffffffu;
const char *ttuReason(uint32_t globalTtu, uint32_t vstartup, uint32_t htotal, uint32_t pclkKhz, uint32_t refKhz);
const char *wmSkipReason(uint32_t globalTimer, uint32_t dramState);   // nullptr = the watermarks may be written

// ---- link / stream -------------------------------------------------------------------------------------------------
// answer 027 Q2: the lowest sink-supported 8b/10b rate, never below HBR, whose bandwidth at the sink's maximum lane
// count is >= 1.25x the stream's (24 bpp): 1080p60 -> HBR (as 0.11.0's 1.5x rule), 1440p60 -> HBR, 1440p120 -> HBR2.
bool pickScanLink(const dplink::Sink &s, uint32_t pclkKhz, dplink::Link *out);
constexpr uint32_t kVidN = 0x8000u;
// N * (pclk / ppc) / symclk: one pixel per clock = N * pclk / symclk; two (Linux's trace: 148.5 MHz RBR -> 0x3aaa)
uint32_t vidM(uint32_t pclkKhz, uint8_t rate, uint8_t ppc = 1);
void msa(const Mode &m, uint32_t out[4]);        // DP_MSA_TIMING_PARAM1..4
constexpr uint32_t kDpRefClkHz = 716666000u;     // DPREFCLK: DP_DTO0_MODULO (Linux dcn32 dprefclk default)

// ---- register allow-list -------------------------------------------------------------------------------------------
// A kE register of pipe 0, or a kE DIGn_ / DPn_ register of instance `dig`.
bool regAllowed(dcn32::Reg x, unsigned dig);
bool writeAllowed(const dcn32::Regs &r, unsigned dig, uint32_t dw);
// The registers Stage E may write for `dig` (the kext allow-lists exactly these); returns the count.
unsigned planRegs(unsigned dig, dcn32::Reg *out, unsigned max);
constexpr unsigned kMaxWrites = 512;   // per Stage E run (enable + teardown), answer 026 #8

// The live-status registers (read-only; RDNA3_SEL_SCANOUT): OTG0 FRAME_COUNT, OTG0_CONTROL, ODM0 INPUT_GLOBAL_CONTROL,
// HUBP0 DCHUBP_CNTL, DPn VID_STREAM_CNTL, DIGn FIFO_CTRL0, OTG0_PIXEL_RATE_CNTL, DCN_VM_FAULT_STATUS,
// SURFACE_EARLIEST_INUSE(_HIGH) (the address HUBP0 fetches; SURFACE_INUSE stays 0 on Navi 31, s1a),
// PRIMARY_SURFACE_ADDRESS(_HIGH), DPG0_DPG_CONTROL.
constexpr unsigned kStatusRegs = 13;
bool statusRegs(unsigned dig, dcn32::Reg out[kStatusRegs]);

// ---- run -----------------------------------------------------------------------------------------------------------
struct Opts {
	bool bars = false;               // -rdna3-scanbars: the DPG colour squares stay on, the plane is not shown
	uint32_t measureUs = 1000000;    // E-g frame-count window
	uint32_t sampleUs = 10000;       // E-g underflow sampling period
	uint32_t latchUs = 50000;        // after the plane unlock (double-buffered registers latch at the next VUPDATE)
	dplink::Opts link{};
	// a monotonic clock (us) for the rate measurements: delays may oversleep (IOSleep), so the frame rate is frames over
	// the elapsed time, never over the requested window. nullptr: the requested window is taken as elapsed.
	uint64_t (*nowUs)(void *ctx) = nullptr;
	void *clockCtx = nullptr;
	// task 030: DET0 segments instead of the policy's (0 = the policy's; -rdna3-lowpower* asks 9 on 1080p60, the b15
	// recipe's det.sh set 9). Only 3..9; anything else is refused at E-b2.
	uint8_t det0Override = 0;
};
enum Rc : int { kOk = 0, kErrPre, kErrMode, kErrPolicy, kErrLink, kErrClock, kErrOtg, kErrTrain, kErrStream, kErrPlane,
                kErrVerify, kErrRefused, kErrDmubDead, kErrArg, kErrBudget,
                kSkipLocked };   // task 057: relink() found the sink still locked and wrote nothing
const char *rcName(int rc);
// E-a: the reads Stage E's preconditions are judged on.
struct Pre {
	uint32_t pg0, globalTimer, det0, det1, det2, det3, compbuf, fbBase, fbTop, apLo, apHi, vmFault, otgCtl[4], beEn, vidStream, dramState;
	uint32_t pixDiv, feCntl, beCntl, fifo;   // OTG_PIXEL_RATE_DIV; the DIG's FE / BE / FIFO before Stage E
	uint32_t dig;
	uint32_t refKhz;
	uint64_t surfMc;
};
void readPre(const dplink::Io &io, const dcn32::Regs &r, unsigned dig, uint64_t surfOffset, Pre *p);
// nullptr = ok; surf: the bytes the mode scans from the slice start (kSurfBytes = the 0.11.0 1080p slice)
const char *judgePre(const Pre &p, uint64_t surf = kSurfBytes);
// DET0 resize preconditions (Linux dcn32_program_det_size / _compbuf_size): nullptr = DET0 may become `seg`
constexpr uint32_t kCrbSegments = 20;   // config_return_buffer_size_in_kbytes 1280 (dcn32_fpu.c) / 64 KB
const char *detReason(const Pre &p, uint32_t seg);
struct Metrics {
	uint32_t elapsedUs;   // the measured window (Opts.nowUs)
	uint32_t hubpEnd;     // HUBP0_DCHUBP_CNTL after the window (SEG_ALLOC_ERR, task 027)
	uint32_t detEnd;      // DCHUBBUB_DET0_CTRL after the window (SIZE_CURRENT follows SIZE once HUBP0 fetches)
	uint32_t otgCtl, frames, hzX100, odmGlobal, hubpCntl, underflowSamples, samples, vidStream, digFifo, pixRate,
	    vmFault, inuseLo, inuseHi, earliestLo, earliestHi, addrLo, addrHi, dpgCtl;
	uint8_t dpcd[3];   // 0x202..0x204 with the stream on
	bool dpcdOk;
	uint32_t bad;      // kBad* (0 = every E1 metric passed)
};
enum : uint32_t {
	kBadMaster = 1u << 0, kBadRate = 1u << 1, kBadUnderflow = 1u << 2, kBadStream = 1u << 3, kBadDigFifo = 1u << 4,
	kBadDioFifo = 1u << 5, kBadLock = 1u << 6, kBadInuse = 1u << 7, kBadVmFault = 1u << 8, kBadDpcdRead = 1u << 9,
	kBadSegAlloc = 1u << 10,   // HUBP0 DCHUBP_CNTL.SEG_ALLOC_ERR (bit 11): DET / CRB misconfigured (task 027)
	kBadDetCurrent = 1u << 11, // DET0_SIZE_CURRENT != the policy's DET0 after the window (only when E-b2 resized it)
};
// OTG frame rate window: within 8 % of the mode's refresh (1080p60: 55.2 .. 64.8 Hz; 0.11.0 used 55 .. 65)
bool rateOk(const Mode &m, uint32_t hzX100);
struct Wr {
	uint16_t reg;
	uint32_t v;
};
struct RelinkInfo {   // task 057: what relink() read
	uint8_t pre[3], post[3];   // DPCD 0x202..0x204 before / after
	bool preOk, postOk;        // ... read without an AUX error
	uint8_t caps[16];          // DPCD 0x000..0x00F as read again
	dplink::Sink sink;         // ... parsed (the re-train uses these caps)
	uint32_t vidBefore, vidAfter;   // DP_VID_STREAM_CNTL
	bool offLate;              // STATUS still 1 after 50 ms with the stream disabled (not fatal)
	int offRc;                 // linkOff()'s result (dplink::Rc)
};
struct Report {
	int rc;
	const char *step;     // the E step that failed (or "live")
	const char *why;
	Mode mode;
	Dlg dlg;
	const Policy *policy;
	dplink::Link link;
	dplink::Report train;
	dplink::Report off;           // the link teardown (linkOff), when the teardown ran
	Metrics m;
	uint32_t vidM;
	uint32_t pixDivAfter;   // OTG_PIXEL_RATE_DIV after the two-pixels-per-clock write (0 = not written)
	uint32_t detAfter;      // DCHUBBUB_DET0_CTRL after the resize (0 = not resized)
	uint8_t det0Want;       // the DET0 segments E-b2 aimed at (the policy's or Opts.det0Override)
	uint32_t writes, refused, polls, pollTimeouts;
	uint32_t framesBeforeLink;   // E-c: OTG0 frame-count delta over 50 ms with the DTO running (before the stream)
	uint32_t framesBeforeLinkUs; // ... and the elapsed time it was counted over
	bool otgStartedBeforeLink;   // E-c: CURRENT_MASTER_EN_STATE rose within 20 ms (DP start point: may not)
	uint32_t stage;               // kStage* bits applied (the teardown undoes these)
	bool wmWritten;               // R-c: the four watermark sets were written (kept on teardown: never below these)
	const char *wmSkip;           // ... or why not
	uint32_t downStage, downWrites, downBad;   // the last teardown: stages undone, writes, bits (1 stream, 2 OTG busy, 4 link)
	Wr log[kMaxWrites];           // every MMIO write in order (reg = dcn32::Reg)
	uint32_t logN;
	RelinkInfo rl;                // task 057: relink() only
};
enum : uint32_t {
	kStageArb = 1u << 0, kStageClk = 1u << 1, kStageOtg = 1u << 2, kStageDig = 1u << 3, kStageLink = 1u << 4,
	kStageStream = 1u << 5, kStagePlane = 1u << 6, kStagePixDiv = 1u << 7, kStageDet = 1u << 8,
};
// Stage E: E-b .. E-g on a plan already judged (pre, mode, policy, link). On any failure the pipe is torn down to dark
// (teardown) before returning. st: the dplink state (dmub_dead latch, counters) shared with the kext.
int enable(const dplink::Io &io, const dcn32::Regs &r, const dplink::Conn &k, const dplink::Sink &s, const Mode &m,
           const Pre &pre, const Opts &o, const uint32_t d0[dplink::kTrainRegs], dplink::State *st, Report *rep);
// The teardown (answer 026 #7): DPG black -> stream off -> steer FIFO -> HUBP blank -> MPCC disconnect -> OTG off ->
// DTO off -> DPCD 0x600 = 2 -> TRANSMITTER DISABLE; only the stages rep->stage says were applied.
int teardown(const dplink::Io &io, const dcn32::Regs &r, const dplink::Conn &k, const Pre &pre,
             const uint32_t d0[dplink::kTrainRegs], dplink::State *st, Report *rep);
// Task 057: the link again on a live pipe, after the sink lost it (monitor power cycle / re-plug). OTG0, HUBP0, DPP,
// MPCC, the clocks and DET are not touched; only the boot's own link steps run again, in the boot's order:
//   r-a: DPCD 0x202..0x204: every lane locked + aligned and STATUS 1 -> kSkipLocked, nothing written;
//   r-b: DPCD caps 0x000..0x00F (+ 0x2200) again; the live link (rate, lanes) must still fit them;
//   r-c: the stream off as the teardown does it (DIS_DEFER 2, disable, STATUS 0, steer FIFO reset);
//   r-d: dplink::linkOff (0x600 = D3, TRANSMITTER DISABLE, the training registers back to D0);
//   r-e: E-d (stageDig), E-d-train (dplink::verifyLink keepLive: TRANSMITTER ENABLE, CR, EQ), E-e (stageStream);
//   r-f: DPCD 0x202..0x204 again: locked.
// The mode and link are the live ones (m, l from Stage E's report); a different sink (another monitor) is not handled:
// kErrLink when the link no longer fits its caps. On a failure the pipe stays as it is (the stream may stay off: it
// was dark anyway); nothing is torn down. rep: a Report of its own (not Stage E's: the write log starts empty).
int relink(const dplink::Io &io, const dcn32::Regs &r, const dplink::Conn &k, const Mode &m, dplink::Link l,
           const Opts &o, const uint32_t d0[dplink::kTrainRegs], dplink::State *st, Report *rep);

}  // namespace scanout
}  // namespace rdna3
