// SPDX-License-Identifier: MIT
// RDNA3Graphics — task 026 Stage R (answer 026-3): SMU 13.0.0 clock pins and PCIe freeze for a lit display, and the
// SmuMetrics_t decode, freestanding C++17 (the kext and tools/test_smu share it).
//
// R-a  UCLK and FCLK hard minimum = their top DPM level, so PMFW never switches memory / fabric clocks under the live
//      scanout (Linux dcn32_clk_mgr.c dcn32_update_clocks: "p-state not supported -> SetHardMinByFreq(UCLK, max)";
//      Vermilion uclk.sh pin). Main MP1 mailbox, Linux smu_v13_0.c encodings:
//        level count  GetDpmFreqByIndex((clk << 16) | 0xff)              smu_v13_0_get_dpm_level_count
//        top level    GetDpmFreqByIndex((clk << 16) | (count - 1)) & 0x7fffffff   smu_v13_0_get_dpm_freq_by_index
//        pin          SetHardMinByFreq((clk << 16) | (MHz & 0xffff))     smu_v13_0_set_hard_freq_limited_range
// R-b  every LCLK level overridden to one (gen, lanes) = min(top PPTable level, cap): Linux smu_v13_0_0_ppt.c
//      smu_v13_0_0_update_pcie_parameters, the !PP_PCIE_DPM_MASK branch ("Force all levels to use the same settings"),
//      OverridePcieParameters((level << 16) | (gen << 8) | lanes). The levels come from the COMBO_PPTABLE the setup
//      already copied to the driver table: struct smu_13_0_0_powerplay_table (smu_v13_0_0_pptable.h) -> smc_pptable
//      (PPTable_t) -> SkuTable.PcieGenSpeed / PcieLaneCount / LclkFreq[NUM_LINK_LEVELS]; a level with all three 0 is
//      absent (Linux skips it). Task 046: sent by freezePcie() right after the SMU setup, before any engine starts, and
//      never undone (-rdna3-lowpower unpins UCLK / FCLK only).
// Every message is checked by smu13::isPinAllowed. Fail closed: the first failed message stops the sequence and the
// result is not ok (the kext then skips Stage E).
#pragma once

#include "smu13.hpp"

namespace rdna3 {
namespace smu13 {

// ---- COMBO_PPTABLE (byte offsets; tools/test_smu re-derives them from the Linux headers' layout) ----
constexpr uint32_t kPpFormatRevOff = 2;         // header.format_revision
constexpr uint32_t kPpTableRevOff = 4;          // table_revision
constexpr uint32_t kPpTableSizeOff = 6;         // table_size: the offset of smc_pptable
constexpr uint32_t kPpSmcPptableOff = 832;      // offsetof(smu_13_0_0_powerplay_table, smc_pptable)
constexpr uint32_t kPpPcieGenOff = 2064;        // smc_pptable.SkuTable.PcieGenSpeed[3]
constexpr uint32_t kPpPcieLaneOff = 2067;       // smc_pptable.SkuTable.PcieLaneCount[3]
constexpr uint32_t kPpLclkOff = 2070;           // smc_pptable.SkuTable.LclkFreq[3] (uint16_t)
constexpr uint32_t kPpReadBytes = 2080;         // what the kext reads from the driver table (dword multiple)
// The two layouts accepted. 15 / 2: the revision in the Linux header. 20 / 3: what the Sapphire NITRO+ RX 7900 XTX
// (1da2:e471) really answers. Its table is 5424 bytes (the Linux struct: 4804), but the fields used here sit at the same
// offsets: read from the live card (task 046, bridge/artifacts/046_combo_pptable_live.bin), gen {0,1,3}, lanes {1,3,6},
// LCLK {78,156,623} MHz, with FreqTableUclk {97,457,773,1250} and FreqTableFclk {600..2300} at 1596 / 1684 as in Linux.
constexpr uint8_t kPpFormatRev = 15, kPpTableRev = 2;
constexpr uint8_t kPpFormatRevB = 20, kPpTableRevB = 3;
constexpr uint16_t kLclkMaxMhz = 2000;          // sanity bound of a present level
constexpr uint8_t kGenCap = 3, kLaneCap = 6;   // the host link: PCIe 4.0 (gen index 3) x16 (lane code 6)

enum PcieStatus : int {
	kPcieOk = 0,
	kPcieErrArgs = 200,
	kPcieErrHeader,      // format / table revision or table_size not the SMU 13.0.0 layout
	kPcieErrNoLevels,    // every level all-zero
	kPcieErrValue,       // a present level with gen > 3, lanes outside 1..6 or LCLK outside 1..kLclkMaxMhz
};
struct PcieLevels {
	int status;
	uint8_t formatRev, tableRev;
	uint16_t tableSize;
	unsigned n;                                  // present levels (Linux lclk_levels)
	uint8_t gen[kNumLinkLevels], lanes[kNumLinkLevels];
	uint16_t lclk[kNumLinkLevels];
	uint8_t freezeGen, freezeLanes;              // min(top level, cap)
};
int parsePcie(const uint8_t *combo, uint32_t len, PcieLevels *out);
inline uint32_t pcieArg(unsigned level, uint8_t gen, uint8_t lanes)
{
	return (static_cast<uint32_t>(level) << 16) | (static_cast<uint32_t>(gen) << 8) | lanes;
}

// The DAL mailbox (Linux dcn32_clk_mgr_smu_msg.c: DALSMC on MP1 C2PMSG_71 / 83 / 84 = 0x1628A / 0x16273 / 0x16274) is
// never used by Stage R; runPin() refuses a mailbox that touches any of these dwords.
constexpr uint32_t kDalMsgDw = 0x1628A, kDalArgDw = 0x16273, kDalRespDw = 0x16274;
bool isDalDword(uint32_t dw);

// ---- R-a / R-b run ----
enum PinStatus : int {
	kPinOk = 0,
	kPinErrArgs = 300,
	kPinErrMsg,          // a message failed (see the step); later ones not sent
	kPinErrLevels,       // the level count is 0 or > 16
	kPinErrFreq,         // the top level answered 0 or > 0xffff MHz
};
struct ClkPin {
	uint32_t clk;
	uint32_t levels, maxMhz;
	MsgResult count, top, set;
	bool ok;
};
constexpr unsigned kMaxPcieMsgs = kNumLinkLevels;
struct PinPlan {
	uint32_t timeoutUs;      // per message; 0 = kDefaultTimeoutUs
};
// R-b: every present level -> (freezeGen, freezeLanes). levels must be a kPcieOk parse. The first failure stops it.
struct PcieFreeze {
	int status;               // PinStatus
	const char *why;
	bool sent;                // every level overridden OK
	unsigned n;               // messages sent
	uint32_t arg[kMaxPcieMsgs];
	MsgResult r[kMaxPcieMsgs];
	uint32_t writes;
};
int freezePcie(const RegIo &io, const Mailbox &mb, const PcieLevels &levels, uint32_t timeoutUs, PcieFreeze *res);
struct PinResult {
	int status;
	const char *why;          // failure / skip detail
	ClkPin uclk, fclk;
	uint32_t messages, writes;
};
int runPin(const RegIo &io, const Mailbox &mb, const PinPlan &plan, PinResult *res);
// Stage E runs only on a boot whose R-a pins both answered OK (answer 026-3 #1: fail closed). R-b may be "not sent"
// (PPTable PCIe fields did not parse, -rdna3-nopciefreeze) without blocking Stage E; a failed R-b message blocks it
// (the kext checks PcieFreeze.status).
inline bool pinAllowsScanout(const PinResult &r) { return r.status == kPinOk && r.uclk.ok && r.fclk.ok; }
const char *pinStatusName(int s);
const char *pcieStatusName(int s);

// ---- R-f: SmuMetrics_t decode (offsets: amd/n48n_abi.h RDNA3_SMU_M_*) ----
struct Metrics {
	uint32_t clk[13];
	uint16_t fclkPostDs, memclkPostDs, pcieBusy, gfxActivity, uclkActivity, socketPower;
	uint32_t counter;
	uint16_t temp[13];
	uint8_t pcieRate, pcieWidth;
	uint8_t throttling[22];
	uint32_t d3Entry[4], d3Exit[4];
};
bool decodeMetrics(const uint8_t *b, uint32_t len, Metrics *m);
// The stop-rule flags of one sample against the first sample of the run (base): a pinned clock below 95 % of its pin,
// the PCIe rate / width different from base, a D3hot entry counter above base.
enum : uint32_t { kAnomUclk = 1u << 0, kAnomFclk = 1u << 1, kAnomPcie = 1u << 2, kAnomD3 = 1u << 3 };
uint32_t anomalies(const Metrics &m, const Metrics &base, uint32_t uclkPinMhz, uint32_t fclkPinMhz);

}  // namespace smu13
}  // namespace rdna3
