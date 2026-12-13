// SPDX-License-Identifier: MIT
// RDNA3Graphics — Phase 2.3: SMU 13.0.0 minimal GFX bring-up (subset of smu_smc_hw_setup), freestanding C++17.
// Reference: torvalds/linux 368c8aaaef5e
//   amdgpu_psp.c psp_get_runtime_db_entry()/psp_get_runtime_db_header_pos(), amdgpu_psp.h runtime DB structs
//   amdgpu_smu.c smu_hw_init() -> smu_smc_hw_setup(); smu_v13_0.c; smu_v13_0_0_ppt.c; smu_cmn.c
// Approved by Director answer 014 (Q1(a) Q2(a) Q3(a) Q4(a) Q5(a)):
//   gate (task 015): PSP runtime DB PPTABLE_ERR_STATUS entry says scpm_status in {SCPM_ENABLE (1), 0x40000000 (retail
//         Navi 31)} -> PSP owns the signed PPTable,
//         the driver writes no PPTable and no allowed-feature mask (smu_init_driver_allowed_feature_mask: all allowed)
//   1-2  GetRunningSmuFeaturesLow/High            baseline (smu_cmn_get_enabled_mask)
//   3-4  SetDriverDramAddrHigh/Low                smu_v13_0_set_driver_table_location
//   5-6  SetToolsDramAddrHigh/Low                 smu_v13_0_set_tool_table_location
//   7    TransferTableSmu2Dram(COMBO_PPTABLE)     smu_v13_0_0_setup_pptable -> smu_cmn_get_combo_pptable (read)
//   8    RunDcBtc                                 smu_v13_0_run_btc
//   9    EnableAllSmuFeatures                     smu_system_features_control(true)
//   10-11 GetRunningSmuFeaturesLow/High           smu_feature_get_enabled_mask
//   12   DisallowGfxOff                           smu_v13_0_gfx_off_control(false) (Q3(a))
//   Not sent: SetAllowedFeaturesMask*, TransferTableDram2Smu (SCPM), OverridePcieParameters (Q4(a)), DramLog* (pool 0),
//   DALNotPresent (Linux has DC), thermal alert, DPM table queries. stop(): nothing (smu_disable_dpms returns 0 for 13.0.0).
#pragma once

#include "smu13.hpp"

namespace rdna3 {
namespace smu13 {

// ---- PSP runtime DB (read only) ----
constexpr uint64_t kRuntimeDbOffsetFromTop = 0x100000;   // PSP_RUNTIME_DB_OFFSET, pos = mc_vram_size - this
constexpr uint16_t kRuntimeDbCookie = 0x0ED5;           // PSP_RUNTIME_DB_COOKIE_ID
constexpr uint16_t kRuntimeDbMaxEntries = 0x40;         // PSP_RUNTIME_DB_DIAG_ENTRY_MAX_COUNT
constexpr uint32_t kRuntimeEntryPptableErrStatus = 6;   // PSP_RUNTIME_ENTRY_TYPE_PPTABLE_ERR_STATUS
constexpr uint32_t kScpmDisable = 0, kScpmEnable = 1, kScpmEnableWithErr = 2;
// struct psp_runtime_data_header { u16 cookie; u16 version; }                         -> 4 bytes
// struct psp_runtime_data_directory { u16 entry_count; [pad 2]; psp_runtime_entry[64] } -> entries at +4 (u32 align)
// struct psp_runtime_entry { u32 entry_type; u16 offset; u16 size; }                   -> 8 bytes, offset from header
constexpr uint32_t kRuntimeDirEntriesOff = 4;
constexpr uint32_t kRuntimeEntrySize = 8;

struct VramRead {
	void *ctx;
	bool (*read)(void *ctx, uint64_t off, void *dst, uint32_t len);   // len multiple of 4
};

enum DbStatus : int {
	kDbOk = 0,              // entry found, scpmStatus valid
	kDbErrArgs = 90,
	kDbErrRead,             // VRAM read failed
	kDbErrCookie,           // header cookie != 0x0ED5 ("runtime db doesn't exist")
	kDbErrEntryCount,       // entry_count >= 0x40
	kDbErrNoEntry,          // no PPTABLE_ERR_STATUS entry (Linux: scpm_enabled = false)
	kDbErrEntrySize,        // entry size < sizeof(psp_runtime_scpm_entry)
};

struct RuntimeDb {
	int status;
	uint64_t pos;           // VRAM offset of the header
	uint16_t cookie, version, entryCount;
	uint32_t types[kRuntimeDbMaxEntries];   // entry types as read (first entryCount)
	uint16_t entryOff, entrySize;          // of the PPTABLE_ERR_STATUS entry
	uint32_t scpmStatus;
	uint32_t entryRaw[4];   // 16 bytes at pos + entryOff (diagnostics; only entryRaw[0] is the scpm_status enum)
	bool entryRawOk;
	uint32_t raw[4];        // first 16 bytes at pos (diagnostics)
	bool rawOk;
};
int probeRuntimeDb(const VramRead &rd, uint64_t pos, RuntimeDb *out);
// psp_sw_init(): adev->scpm_enabled = entry found && scpm_status != SCPM_DISABLE (any non-zero value).
inline bool linuxScpmEnabled(const RuntimeDb &db) { return db.status == kDbOk && db.scpmStatus != kScpmDisable; }
// Gate approved by Director task 015 (option (b), conservative whitelist): SCPM_ENABLE (1) or the retail Navi 31
// encoding 0x40000000 observed on this board (task 014, 3 boots); refuses 0, 2 and every other value.
constexpr uint32_t kScpmRetailNavi31 = 0x40000000u;
inline bool scpmGateOk(const RuntimeDb &db)
{
	return db.status == kDbOk && db.cookie == kRuntimeDbCookie &&
	       (db.scpmStatus == kScpmEnable || db.scpmStatus == kScpmRetailNavi31);
}
const char *dbStatusName(int s);
const char *scpmName(uint32_t s);

// ---- setup sequence ----
enum SetupStatus : int {
	kSetupOk = 0,
	kSetupErrArgs = 100,     // bad addresses / mailbox (nothing sent)
	kSetupErrMsg,            // a message failed (see failedStep); later steps not sent
	kSetupErrGate,           // runtime DB / SCPM gate refused (nothing sent)
};

struct SetupPlan {
	uint64_t driverTableMc;   // SetDriverDramAddr, 4 KiB aligned, non-zero
	uint64_t toolTableMc;     // SetToolsDramAddr, 4 KiB aligned, non-zero
	uint32_t timeoutUs;       // per message; 0 = kDefaultTimeoutUs
};

struct SetupStep {
	const char *name;
	uint32_t msg, param;
	MsgResult r;
};

constexpr unsigned kMaxSetupSteps = 12;
struct SetupResult {
	int status;
	int failedStep;            // index into steps, -1 if none
	unsigned count;            // steps attempted (including the failed one)
	SetupStep steps[kMaxSetupSteps];
	uint64_t featuresBefore, featuresAfter;
	bool before, after;        // the respective queries succeeded
	bool comboTransferred;     // TransferTableSmu2Dram(COMBO) answered OK (caller reads the table)
	bool featuresEnabled;      // EnableAllSmuFeatures answered OK
	bool gfxOffDisallowed;     // DisallowGfxOff answered OK
};
int runSetup(const RegIo &io, const Mailbox &mb, const SetupPlan &plan, SetupResult *res);
// scpmGateOk(db) first; refused -> kSetupErrGate with zero register writes.
int runGatedSetup(const RegIo &io, const Mailbox &mb, const SetupPlan &plan, const RuntimeDb &db, SetupResult *res);
const char *setupStatusName(int s);

}  // namespace smu13
}  // namespace rdna3
