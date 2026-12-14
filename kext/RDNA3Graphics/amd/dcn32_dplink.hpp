// SPDX-License-Identifier: MIT
// RDNA3Graphics — task 024 / Phase 5.2a: DCN 3.2 DisplayPort 8b/10b train-only link check (Stage D).
//
// What it does, per run, on one DP connector derived from the VBIOS + Stage C (never hard-coded):
//   DPCD 0x600 = D3, DP_CONFIG / DP_DPHY_SCRAM_CNTL, [REG_WAIT probe x2], DMUB DIG1_TRANSMITTER_CONTROL(ENABLE),
//   [REG_WAIT probe x2], SET_POWER D0, link config (0x107 / 0x108 / 0x101 / 0x100), clock recovery on TPS1,
//   channel equalisation on TPS4 / TPS3 / TPS2 (sink caps), pattern off + the DP block to video idle, a 5 ms re-check of
//   DPCD 0x200..0x205; then, whatever happened, the teardown: D3, TRANSMITTER_CONTROL(DISABLE) (not when the ring is
//   dead), the eight DP training registers back to their pre-Stage-D (D0) values, and the post checks.
//
// Upstream: Linux 368c8aaaef5e (MIT, Copyright Advanced Micro Devices, Inc.): dp_verify_link_cap / enable_link_dp /
// dcn10_link_encoder_enable_dp_output + enc1_configure_encoder, dcn10_link_encoder_dp_set_lane_settings,
// dcn10_link_encoder_dp_set_phy_pattern, link_encoder_disable / dp_disable_link_phy, link_dp_training_8b_10b.c,
// command_table2.c transmitter_control_v1_7 (+ the _fallback that takes it when the VBIOS has no table), dmub_cmd.h.
// Order, command bytes and register values follow Vermilion src/vermilion-boot/PhxDpLink.h (MIT, Copyright (c) 2026
// Vermilion contributors), which cut them from Linux traces on this card; this file is new code (no copy), with
// our register table, a VBIOS-derived connector and the task 024 gates.
// Deliberate differences from Linux (answer 024): no TRANSMITTER_CONTROL INIT / QUERY_DP_ALT / ENABLE_DISP_POWER_GATING /
// SET_PIXEL_CLOCK / ENCODER_CONTROL; no OUI / MSA-ignore / MST DPCD writes; one attempt per rate; the teardown also
// restores DP_CONFIG / DP_LINK_FRAMING_CNTL / DP_DPHY_SCRAM_CNTL (and the other training registers) to D0.
//
// Freestanding C++17: everything through Io; every MMIO write, DMUB command and DPCD write passes the allow-lists below
// first (a refused one is counted and stops the run with kErrRefused; nothing is sent).
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "amd/dcn32.hpp"
#include "amd/vbios_obj.hpp"

namespace rdna3 {
namespace dplink {

// ---- connector (VBIOS) --------------------------------------------------------------------------------------------
// DCN 3.2: DIG FE = DIG BE = PHY = the VBIOS transmitter index (UNIPHY A..E); AUX engine = the I2C record line;
// hpdsel = the VBIOS HPD pin id (= HPD index + 1); connobj_id = the connector object id's low byte (0x13 = DP).
struct Conn {
	uint8_t path, dig, hpd, aux, hpdsel, connobj;
};
constexpr unsigned kNumDig = 5;
bool connFrom(const vbios::Connector &k, Conn *out);

// The registers of one DIG / DP / PHY instance (dcn32_regs.inc).
struct InstRegs {
	dcn32::Reg beCntl, beEn, feCntl, vidStream;
	dcn32::Reg config, scram, tpsSel, linkCntl, dphyCntl, prbs, internal, framing;   // the 8 kL training registers
	dcn32::Reg symclkEn, physymclk, res13;
};
bool instRegs(unsigned dig, InstRegs *out);
constexpr unsigned kTrainRegs = 8;
// The kL registers in teardown order: TRAINING_PATTERN_SEL, LINK_CNTL, DPHY_INTERNAL_CTRL (link_encoder_disable), then
// DP_CONFIG, DP_LINK_FRAMING_CNTL, DP_DPHY_SCRAM_CNTL, DP_DPHY_CNTL, DP_DPHY_PRBS_CNTL.
void trainRegs(const InstRegs &g, dcn32::Reg out[kTrainRegs]);

// ---- sink caps and link choice -------------------------------------------------------------------------------------
enum : uint8_t { kRbr = 0x06, kHbr = 0x0a, kHbr2 = 0x14 };
struct Sink {
	uint8_t rev;          // max(DPCD 0x000, 0x2200 when the extended field is present)
	uint8_t maxRate;      // 8b/10b rate code, capped at HBR2 (task 024 trains RBR / HBR / HBR2 only)
	uint8_t maxLanes;
	bool enhanced, tps3, tps4, downspread;
	uint8_t auxRdInterval;   // DPCD 0x00E
};
bool parseSink(const uint8_t caps[16], const uint8_t ext[16], bool extOk, Sink *s);
struct Link {
	uint8_t rate, lanes;
};
constexpr uint32_t symclk10k(uint8_t rate) { return rate * 2700u; }   // RBR 16200, HBR 27000, HBR2 54000 (10 kHz)
constexpr uint64_t linkKbps(Link l) { return static_cast<uint64_t>(l.rate) * 270000u * 8u / 10u * l.lanes; }
bool rateOk(uint8_t rate);
// Linux decide_dp_link_settings: the lowest rate, then the fewest lanes, that carries pclk x 24 bpp.
bool pickLink(const Sink &s, uint32_t pclkKhz, Link *out);
Link maxLink(const Sink &s);
// CR / EQ AUX read intervals, link_dp_training_8b_10b.c get_cr / get_eq_training_aux_rd_interval (no LTTPR).
uint32_t crIntervalUs(const Sink &s);
uint32_t eqIntervalUs(const Sink &s);

// ---- DMUB commands (dmub_cmd.h) -------------------------------------------------------------------------------------
constexpr unsigned kCmdDw = 16;
enum : uint8_t { kTxDisable = 0, kTxEnable = 1, kTxVsemph = 11 };
constexpr uint32_t kTxHdr = 0x3c000180u;     // type 128 VBIOS, sub 1 DIG1_TRANSMITTER_CONTROL, payload 60
constexpr uint32_t kWaitHdr = 0x10000004u;   // type 4 REG_REG_WAIT, payload 16
constexpr uint32_t kSramInitDone = 1u << 28, kSramExtLdDone = 1u << 29;   // UNIPHY RESERVED13 (Vermilion PhxC3Load.h)
constexpr uint32_t kWaitMaxUs = 20000;
// dmub_dig_transmitter_control_data_v1_7 (= v1_6 for these bytes). Byte 10 = connobj_id (0 on ENABLE, as Linux sent it),
// byte 11 = the HPO_instance byte Linux sent (0xf6 on SET_VOLTAGE_AND_PREEMPASIS, 0xf4 otherwise; unused for DIO).
void txCmd(uint32_t c[kCmdDw], const Conn &k, uint8_t action, Link l, uint8_t laneset);
bool txAllowed(const uint32_t c[kCmdDw], const Conn &k, const char **why);
void waitCmd(uint32_t c[kCmdDw], uint32_t dw, uint32_t mask, uint32_t timeoutUs);
// REG_WAIT on this connector's UNIPHY RESERVED13 dword, mask bit 28 or 29, condition = mask, 1..20000 us.
bool waitAllowed(const uint32_t c[kCmdDw], uint32_t res13Dw, const char **why);

// DPCD writes: 0x100..0x108 (1..5 bytes, inside the range) and 0x600 (1 byte). Nothing else.
bool dpcdWriteAllowed(uint32_t a, unsigned n);
// MMIO writes: the 8 kL registers of this connector's DP instance; never MMVM_INVALIDATE_ENG*_SEM.
bool mmioAllowed(const dcn32::Regs &r, const InstRegs &g, uint32_t dw);
constexpr uint32_t kMmvmSemLo = 0x1A751, kMmvmSemHi = 0x1A762;

// Register values (dcn_3_2_0_sh_mask.h; the values Linux wrote on this card, Vermilion PhxDpLink.h)
constexpr uint32_t kTrainPrbs = 0x7fffff00u;     // DP_DPHY_PRBS_CNTL
constexpr uint32_t kScram = 0x0101ff10u;         // DPHY_SCRAMBLER_BS_COUNT 0x1ff | ADVANCE | KCODE
constexpr uint32_t kFramingIdle = 0x00102000u;   // DP_IDLE_BS_INTERVAL 0x2000 | BACK_TO_BACK_BS_AVOIDANCE
constexpr uint32_t kFramingEnhanced = 0x10000000u;
constexpr uint32_t kLinkTrained = 0x10u;         // DP_LINK_CNTL.DP_LINK_TRAINING_COMPLETE
constexpr uint32_t kDigEnable = 0x1u;            // DIG_BE_EN_CNTL.DIG_ENABLE
constexpr uint32_t kSymclkEnable = 0x1u;         // SYMCLKx_CLOCK_ENABLE.SYMCLKx_CLOCK_ENABLE

// ---- engine -------------------------------------------------------------------------------------------------------
enum : int { kDmubOk = 0, kDmubDead = 1, kDmubErr = 2 };   // Io.dmub results (dead = ring timeout / fault: latch)
struct Io {
	void *ctx;
	uint32_t (*rd)(void *ctx, uint32_t dw);
	void (*wr)(void *ctx, uint32_t dw, uint32_t v);
	int (*dmub)(void *ctx, const uint32_t c[kCmdDw], uint32_t *us);
	int (*auxRd)(void *ctx, uint32_t addr, uint8_t *buf, unsigned n);         // 0 = ACK with n bytes
	int (*auxWr)(void *ctx, uint32_t addr, const uint8_t *buf, unsigned n);   // 0 = ACK
	void (*delayUs)(void *ctx, uint32_t us);
	bool valid() const { return rd && wr && dmub && auxRd && auxWr && delayUs; }
};
struct Opts {
	uint16_t crMaxLoops = 100, crSameVsMax = 5;   // link_dp_training_8b_10b.c
	uint8_t eqMaxLoops = 6;
	bool probe = false;                          // the REG_WAIT SRAM probe before / after ENABLE (answer 024 #2)
	uint32_t probeTimeoutUs = 1000;
	uint32_t probeSetBelowUs = 250;              // a wait shorter than this = the bit was already set
	uint32_t postDelayUs = 5000;                 // after the PHY goes to video idle, before the 0x200 re-read
	bool keepLive = false;                       // task 026 Stage E: a trained link stays up (no teardown on kOk)
};
// Across runs (one Stage D): the dead latch and the totals.
struct State {
	bool dmubDead;
	uint32_t dmubSent, dmubMaxUs, mmioWr, dpcdWr, dpcdRd, refused;
};
enum Rc : int { kOk = 0, kErrAux, kErrDmub, kErrDmubDead, kErrCr, kErrEq, kErrCrLost, kErrLinkLost, kErrArg,
                kErrRefused };
const char *rcName(int rc);
// The Stage D gate of the kext: why Stage D does not run (its dplink.state), or nullptr. -rdna3-nodcn wins over
// -rdna3-nodplink; then the DMUB must be up (Stage B ok) and Stage C must have found a DP sink with DPCD + EDID.
const char *skipReason(bool nodcn, bool nodplink, bool dmubUp, bool haveSink);
struct Probe {
	bool sent[2];
	uint32_t us[2];   // [0] bit 28 SRAM_INIT_DONE, [1] bit 29 EXT_LD_DONE
	bool set[2];
};
enum : uint32_t {   // Report.postBad bits
	kBadBeEnable = 1u << 0, kBadTrainingComplete = 1u << 1, kBadSymclk = 1u << 2, kBadPhysymclk = 1u << 3,
	kBadRestore = 1u << 4, kBadPower = 1u << 5, kBadPowerRead = 1u << 6,
};
struct Report {
	int rc;
	const char *why;
	Link link;
	uint8_t pattern;               // DPCD 0x102 value used for EQ (0x07 TPS4, 0x23 TPS3, 0x22 TPS2)
	uint8_t crLoops, eqLoops, vs, pe;
	uint8_t status[6];             // the last DPCD 0x202..0x207 read in training
	uint8_t after[6];              // DPCD 0x200..0x205 after the PHY went to video idle
	uint32_t crUs, eqUs;
	bool probed;
	Probe pre, post;
	uint32_t onBeCntl, onBeEn, onSymclk, onPhysymclk;   // read right after ENABLE (evidence)
	bool disableSent;
	uint8_t power;                 // DPCD 0x600 read back after the teardown
	uint32_t postBeEn, postLink, postSymclk, postPhysymclk;
	uint32_t postTrain[kTrainRegs];
	uint32_t postBad;              // kBad* (0 = clean)
	uint32_t dmubSent, dmubMaxUs, mmioWr, dpcdWr, dpcdRd, refused;   // this run
	bool kept;                     // Opts.keepLive and the link trained: the teardown did not run (linkOff later)
};
// Train-only check of link l (Linux dp_verify_link_cap shape). d0 = the 8 training registers' values before Stage D
// (trainRegs order); the teardown writes them back. Returns Report.rc; the teardown always runs.
int verifyLink(const Io &io, const dcn32::Regs &r, const Conn &k, const Sink &s, Link l, const Opts &o,
               const uint32_t d0[kTrainRegs], State *st, Report *rep);
// Task 026: the teardown of a link verifyLink kept live (D3, TRANSMITTER DISABLE unless the ring is dead, the training
// registers back to d0, then the post checks in rep).
int linkOff(const Io &io, const dcn32::Regs &r, const Conn &k, const uint32_t d0[kTrainRegs], State *st, Report *rep);

}  // namespace dplink
}  // namespace rdna3
