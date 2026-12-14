// SPDX-License-Identifier: MIT
// RDNA3Graphics — task 026 / Phase 5.2b Stage E: DCN 3.2 pipe 0 live physical scanout of the framebuffer slice.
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

// ---- mode ---------------------------------------------------------------------------------------------------------
struct Mode {
	uint32_t pclkKhz;
	uint16_t hTotal, hActive, hFront, hSync, vTotal, vActive, vFront, vSync;
	bool hNeg, vNeg;
	uint8_t vic;        // CTA VIC the timing came from (0 = an EDID detailed timing)
	uint8_t source;     // kSrc*
};
enum : uint8_t { kSrcNone = 0, kSrcVic = 1, kSrcDtd = 2 };
const char *sourceName(uint8_t s);
bool vicMode(uint8_t vic, Mode *m);   // the CTA-861 timings this file knows (progressive, RGB)
bool dtdMode(const uint8_t d[18], Mode *m);
// The sink's mode that matches the slice (kSurfW x kSurfH progressive), in order: a CTA SVD of such a VIC, then the
// base-block / CTA detailed timings. false: none (why says which part failed).
bool pickMode(const uint8_t *edid, unsigned len, Mode *m, const char **why);
bool modeSane(const Mode &m);

// ---- DLG / TTU (HUBP0 request / deadline) --------------------------------------------------------------------------
// Closed-form, from the mode and the DCHUB reference clock (DCHUBBUB_GLOBAL_TIMER refclk):
struct Dlg {
	uint32_t vstartup;        // OTG_VSTARTUP_PARAM: vblank - 1
	uint32_t vupdateOffset;   // OTG_VUPDATE_PARAM offset: htotal / 4
	uint32_t vtg;             // VTG0_CONTROL (without ENABLE): VCOUNT_INIT = vblank start, FP2
	uint32_t blankOffset0, blankOffset1, dstDimensions, refFreqToPix, perLineDelivery, ttuQosWm;
};
bool computeDlg(const Mode &m, uint32_t refKhz, Dlg *d);
// The policy-only fields (DML's prefetch / TTU decisions): a table keyed by (pclk, htotal, vtotal, refclk). A mode not
// in it is refused (answer 026 #3).
struct Policy {
	uint32_t pclkKhz, hTotal, vTotal, refKhz;
	uint32_t vupdateWidth, vready;
	uint32_t dstAfterScaler, perLineDeliveryPre, prefetch, prefetchC, vblank[5], nom[8], globalTtu, surf0Ttu0,
	    surf0Ttu1;
	const char *name;
};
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
const char *wmSkipReason(uint32_t globalTimer, uint32_t dramState);   // nullptr = the watermarks may be written

// ---- link / stream -------------------------------------------------------------------------------------------------
// answer 026 #2: the lowest sink-supported 8b/10b rate whose bandwidth at the sink's maximum lane count is >= 1.5x the
// stream's (24 bpp).
bool pickScanLink(const dplink::Sink &s, uint32_t pclkKhz, dplink::Link *out);
constexpr uint32_t kVidN = 0x8000u;
uint32_t vidM(uint32_t pclkKhz, uint8_t rate);   // one pixel per clock: N * pclk / symclk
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
};
enum Rc : int { kOk = 0, kErrPre, kErrMode, kErrPolicy, kErrLink, kErrClock, kErrOtg, kErrTrain, kErrStream, kErrPlane,
                kErrVerify, kErrRefused, kErrDmubDead, kErrArg, kErrBudget };
const char *rcName(int rc);
// E-a: the reads Stage E's preconditions are judged on.
struct Pre {
	uint32_t pg0, globalTimer, det0, compbuf, fbBase, fbTop, apLo, apHi, vmFault, otgCtl[4], beEn, vidStream, dramState;
	uint32_t pixDiv, feCntl, beCntl, fifo;   // OTG_PIXEL_RATE_DIV; the DIG's FE / BE / FIFO before Stage E
	uint32_t dig;
	uint32_t refKhz;
	uint64_t surfMc;
};
void readPre(const dplink::Io &io, const dcn32::Regs &r, unsigned dig, uint64_t surfOffset, Pre *p);
const char *judgePre(const Pre &p);   // nullptr = ok
struct Metrics {
	uint32_t elapsedUs;   // the measured window (Opts.nowUs)
	uint32_t otgCtl, frames, hzX100, odmGlobal, hubpCntl, underflowSamples, samples, vidStream, digFifo, pixRate,
	    vmFault, inuseLo, inuseHi, earliestLo, earliestHi, addrLo, addrHi, dpgCtl;
	uint8_t dpcd[3];   // 0x202..0x204 with the stream on
	bool dpcdOk;
	uint32_t bad;      // kBad* (0 = every E1 metric passed)
};
enum : uint32_t {
	kBadMaster = 1u << 0, kBadRate = 1u << 1, kBadUnderflow = 1u << 2, kBadStream = 1u << 3, kBadDigFifo = 1u << 4,
	kBadDioFifo = 1u << 5, kBadLock = 1u << 6, kBadInuse = 1u << 7, kBadVmFault = 1u << 8, kBadDpcdRead = 1u << 9,
};
struct Wr {
	uint16_t reg;
	uint32_t v;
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
};
enum : uint32_t {
	kStageArb = 1u << 0, kStageClk = 1u << 1, kStageOtg = 1u << 2, kStageDig = 1u << 3, kStageLink = 1u << 4,
	kStageStream = 1u << 5, kStagePlane = 1u << 6,
};
// Stage E: E-b .. E-g on a plan already judged (pre, mode, policy, link). On any failure the pipe is torn down to dark
// (teardown) before returning. st: the dplink state (dmub_dead latch, counters) shared with the kext.
int enable(const dplink::Io &io, const dcn32::Regs &r, const dplink::Conn &k, const dplink::Sink &s, const Mode &m,
           const Pre &pre, const Opts &o, const uint32_t d0[dplink::kTrainRegs], dplink::State *st, Report *rep);
// The teardown (answer 026 #7): DPG black -> stream off -> steer FIFO -> HUBP blank -> MPCC disconnect -> OTG off ->
// DTO off -> DPCD 0x600 = 2 -> TRANSMITTER DISABLE; only the stages rep->stage says were applied.
int teardown(const dplink::Io &io, const dcn32::Regs &r, const dplink::Conn &k, const Pre &pre,
             const uint32_t d0[dplink::kTrainRegs], dplink::State *st, Report *rep);

}  // namespace scanout
}  // namespace rdna3
