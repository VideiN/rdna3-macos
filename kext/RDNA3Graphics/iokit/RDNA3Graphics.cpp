// SPDX-License-Identifier: MIT
// RDNA3Graphics — Phases 1.0-3.1. See RDNA3Graphics.hpp.
#include "RDNA3Graphics.hpp"

#include <IOKit/IOLib.h>
#include <libkern/OSAtomic.h>
#include <libkern/libkern.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <kern/clock.h>
#include <IOKit/IOMessage.h>
#include <IOKit/pwr_mgt/RootDomain.h>

namespace {
// task 026: off / on, for power-plane membership only (systemWillShutdown)
IOPMPowerState kPowerStates[2] = {
	{kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
	{kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0},
};
}  // namespace
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <string.h>

#include "amd/cp_layout.hpp"
#include "amd/discovery.hpp"
#include "amd/gfx_ucode.hpp"
#include "amd/ih6.hpp"
#include "amd/navi31_ids.hpp"
#include "amd/navi31_regs.hpp"
#include "amd/nbio43_db.hpp"
#include "amd/psp13.hpp"
#include "amd/psp_ucode.hpp"
#include "amd/smu13.hpp"
#include "amd/vram_write.hpp"
#include "amd/smu_ucode.hpp"

// build/gen/psp_13_0_0_sos_fw.c (tools/bin2c.py, generated at build time from third_party/firmware/navi31)
extern "C" {
extern const unsigned char rdna3_psp_13_0_0_sos[];
extern const unsigned int rdna3_psp_13_0_0_sos_len;
extern const unsigned int rdna3_psp_13_0_0_sos_crc32;
extern const char rdna3_psp_13_0_0_sos_sha256[];
// build/gen/smu_13_0_0_fw.c (same generator)
extern const unsigned char rdna3_smu_13_0_0[];
extern const unsigned int rdna3_smu_13_0_0_len;
extern const unsigned int rdna3_smu_13_0_0_crc32;
extern const char rdna3_smu_13_0_0_sha256[];

// Phase 2.2 autoload set (Makefile GFX_FW, tools/bin2c.py), gfx_ucode::FileId order
#define RDNA3_FW_DECL(n)                                \
	extern const unsigned char rdna3_fw_##n[];          \
	extern const unsigned int rdna3_fw_##n##_len;       \
	extern const unsigned int rdna3_fw_##n##_crc32;     \
	extern const char rdna3_fw_##n##_sha256[];
RDNA3_FW_DECL(sdma_6_0_0)
RDNA3_FW_DECL(gc_11_0_0_pfp)
RDNA3_FW_DECL(gc_11_0_0_me)
RDNA3_FW_DECL(gc_11_0_0_mec)
RDNA3_FW_DECL(gc_11_0_0_mes_2)
RDNA3_FW_DECL(gc_11_0_0_mes1)
RDNA3_FW_DECL(gc_11_0_0_imu)
RDNA3_FW_DECL(gc_11_0_0_rlc)
RDNA3_FW_DECL(dcn_3_2_0_dmcub)   // task 023: DMUB, loaded by runDcn32 (LOAD_IP_FW 51), not in the autoload list
#undef RDNA3_FW_DECL
}

#define LOG(fmt, ...) IOLog("[RDNA3] " fmt "\n", ##__VA_ARGS__)

OSDefineMetaClassAndStructors(RDNA3Graphics, IOService)

using namespace rdna3;
using rdna3::IpRegTable;

namespace {
// RX 7900 XTX: RCC_CONFIG_MEMSIZE reports 24560 MiB (24 GiB minus 16 MiB), identical to Linux amdgpu
// ("VRAM: 24560M", golden-dump/dmesg_amdgpu.txt). The discovery binary sits at (24560 << 20) - 64 KiB.
constexpr uint32_t kExpectedVramMiB = 24560;

void putNumber(IOService *s, const char *key, uint64_t v, unsigned bits)
{
	s->setProperty(key, v, bits);
}
}  // namespace

// ---------------------------------------------------------------------------------------------------------------
// start / stop
// ---------------------------------------------------------------------------------------------------------------

bool RDNA3Graphics::start(IOService *provider)
{
	pci_ = OSDynamicCast(IOPCIDevice, provider);
	if (!pci_) {
		LOG("provider is not an IOPCIDevice");
		return false;
	}
	if (!IOService::start(provider)) {
		LOG("IOService::start failed");
		pci_ = nullptr;
		return false;
	}
	pci_->retain();

	const uint16_t vendor = pci_->configRead16(kIOPCIConfigVendorID);
	const uint16_t device = pci_->configRead16(kIOPCIConfigDeviceID);
	const uint16_t subVendor = pci_->configRead16(kIOPCIConfigSubSystemVendorID);
	const uint16_t subDevice = pci_->configRead16(kIOPCIConfigSubSystemID);
	const uint8_t revision = pci_->configRead8(kIOPCIConfigRevisionID);
	LOG("start: %04x:%04x subsys %04x:%04x rev %02x (RDNA3Graphics %s)", vendor, device, subVendor, subDevice,
	    revision, BUNDLE_VERSION);
	putNumber(this, "RDNA3PciRevision", revision, 8);
	if (vendor != regs::kPciVendorAmd || device != regs::kPciDeviceNavi31)
		LOG("warning: unexpected PCI id, continuing read-only");
	// task 027: About This Mac names the GPU from the PCI device's "model" (known revisions only, NUL-terminated)
	if (const char *model = ids::navi31Model(vendor, device, revision)) {
		if (OSObject *old = pci_->getProperty("model")) {
			modelPrev_ = old;
			modelPrev_->retain();
		}
		if (OSData *md = OSData::withBytes(model, static_cast<unsigned>(strlen(model) + 1))) {
			pci_->setProperty("model", md);
			md->release();
			modelSet_ = true;
		}
		LOG("start: PCI model \"%s\"%s", model, modelPrev_ ? " (replaced an existing model)" : "");
	}

	mmioIdxLock_ = IOLockAlloc();
	smuLock_ = IOLockAlloc();

	opened_ = pci_->open(this);
	LOG("provider->open(this) = %s", opened_ ? "true" : "false (shared with other clients; continuing)");
	setProperty("RDNA3ProviderOpened", opened_);

	const bool memWas = pci_->setMemoryEnable(true);
	const bool bmWas = pci_->setBusMasterEnable(true);
	LOG("command: memory enable (was %d), bus master enable (was %d), cmd=0x%04x", memWas, bmWas,
	    pci_->configRead16(kIOPCIConfigCommand));

	mapBar(kIOPCIConfigBaseAddress0, kIOMapWriteCombineCache, &bar0_, "BAR0");
	mapBar(kIOPCIConfigBaseAddress2, kIOMapWriteCombineCache, &bar2_, "BAR2");
	if (mapBar(kIOPCIConfigBaseAddress5, kIOMapInhibitCache, &bar5_, "BAR5")) {
		mmio_ = reinterpret_cast<volatile uint32_t *>(bar5_.map->getVirtualAddress());
		mmioSize_ = bar5_.size;
	}
	putNumber(this, "RDNA3Bar0Phys", bar0_.phys, 64);
	putNumber(this, "RDNA3Bar0Size", bar0_.size, 64);
	putNumber(this, "RDNA3Bar2Phys", bar2_.phys, 64);
	putNumber(this, "RDNA3Bar2Size", bar2_.size, 64);
	putNumber(this, "RDNA3Bar5Phys", bar5_.phys, 64);
	putNumber(this, "RDNA3Bar5Size", bar5_.size, 64);

	if (mmio_ && mmioIdxLock_) {
		setProperty("RDNA3LinkDead", false);
		// task 046: every stage starts with a link check; a dead link skips all that is left, with no further write
		runDiscovery();
		runHwProbe();   // read-only snapshot before the first GPU write
		if (linkGate("Psp13")) runPsp13();                  // sOS (bootloader), or detect an already-alive sOS
		if (linkGate("PspKm")) runPspKm();                  // KM ring -> LOAD_TOC -> LOAD_IP_FW(SMC) -> SETUP_TMR (skipped / read-only if already alive)
		if (linkGate("Smu13")) runSmu13();                  // check_fw_status -> GetDriverIfVersion -> GetSmuVersion
		if (linkGate("Ih6")) runIh6();                      // MSI event source + IH 6.0 ring 0 (VRAM, MC_SPACE 4) if the MMHUB aperture covers it
		if (linkGate("PspAutoload")) runPspAutoload();      // non-PSP FW -> AUTOLOAD_RLC -> wait for RLC bootload -> RDNA3PostProbe
		if (linkGate("Sdma6")) runSdma6();                  // GFXHUB VMID0 aperture check -> SDMA0 queue 0 -> NOP+FENCE, COPY+FENCE+TRAP self-test
		if (linkGate("Sdma1Idle")) runSdma1Idle();          // task 026 answer 5 R-CG1: SDMA1 resumed empty, RLC_RLCS_SDMA_INT_STAT == 0x3
		if (linkGate("Cp11")) runCp11();                    // RS64 CP + doorbells + MES 11 + KIQ / KCQ / KGQ ring tests
		if (linkGate("UserVm")) runUserVm();                // GFXHUB VMIDs 1..7, PT / BO pools, KCQ0 / KGQ0 handed to the N48N user client
		if (linkGate("GfxCg")) runGfxCg();                  // task 026 answer 5 R-CG2: GFX clock gating (GC idle after CP / MES / user VM init)
		if (linkGate("HiVram")) runHiVram();                // task 044: VRAM above BAR0, after the clock gating SDMA0 will live with (-rdna3-nohivram: off)
		if (linkGate("SmuPin")) runSmuPin();                // task 026 Stage R: UCLK / FCLK hard min = max (Stage E needs it)
		if (linkGate("Vcn")) runVcn();                      // task 031: opt-in -rdna3-vcn: MMHUB user VM + VCN0 (default: RDNA3Vcn4 "disabled", 0 access)
		if (linkGate("Dcn32")) runDcn32();                  // task 023: DCN 3.2 survey (read-only) -> VBIOS -> DMUB -> HPD / AUX / DDC
	} else {
		LOG("BAR5 not mapped (or no lock); skipping register access");
	}
	publishFbActive();   // task 028: right after runDcn32 (or without it: the fallback), before the slice and the claim

	// task 026 (answer #7): join the power plane so systemWillShutdown reaches us (the live scanout's teardown); one
	// always-on power state, setPowerState acks without touching the GPU
	PMinit();
	provider->joinPMtree(this);
	pmJoined_ = registerPowerDriver(this, kPowerStates, 2) == kIOReturnSuccess;
	// answer 026-3 #6: our desire is explicitly the on state (never lets the PCI parent drop to D3 on our behalf)
	if (pmJoined_) {
		const IOReturn pr = changePowerStateTo(1);
		LOG("pm: registered (2 states), changePowerStateTo(1) = 0x%x, current %u", pr, (unsigned)getPowerState());
	}
	registerService();
	if (!linkGate("FbSlice / AccelClaim")) {   // task 046: no framebuffer, no accelerator on a dead GPU
		LOG("start done: PCIe link lost");
		return true;
	}
	runFbSlice();      // before the claim: PhxAMDFB (NMX_FB) reads rdna3-fb-* when NMXAccel publishes its nub
	runAccelClaim();   // after our own registration: NMXAccel attaches only to a fully initialized GPU
	LOG("start done");
	return true;
}

IOReturn RDNA3Graphics::setPowerState(unsigned long state, IOService *)
{
	LOG("pm: setPowerState(%lu) (PCI parent state %lu)", state, pci_ ? pci_->getPowerState() : 0ul);
	return kIOPMAckImplied;
}

void RDNA3Graphics::systemWillShutdown(IOOptionBits specifier)
{
	LOG("systemWillShutdown 0x%x", (unsigned)specifier);
	pciLinkAlive();   // task 046: dead -> the teardown below only drains timers, every register access is refused
	dcnScanoutOff(specifier == kIOMessageSystemWillRestart ? "restart" : "shutdown");
	IOService::systemWillShutdown(specifier);
}

void RDNA3Graphics::stop(IOService *provider)
{
	LOG("stop");
	if (mmio_)
		pciLinkAlive();   // task 046: as in systemWillShutdown
	dcnStop();
	if (accelClaimed_ && pci_) {
		pci_->removeProperty("nmxgpu-claimed");
		accelClaimed_ = false;
	}
	if (fbNativeProps_ && pci_) {   // task 027
		fbNativeProps_ = false;
		static const char *const kFbNative[] = {"rdna3-fb-edid", "rdna3-fb-native-width", "rdna3-fb-native-height",
		                                        "rdna3-fb-native-refresh-mhz", "rdna3-fb-native-pitch",
		                                        "rdna3-fb-native-htotal", "rdna3-fb-native-vtotal",
		                                        "rdna3-fb-native-pclk-khz"};
		for (const char *k : kFbNative) {
			pci_->removeProperty(k);
			removeProperty(k);
		}
	}
	lpStop("stop");   // task 030: no-op when dcnScanoutOff already ran it
	if (lpProps_) {
		lpProps_ = false;
		removeProperty("RDNA3LowPower");
	}
	if (vcnProps_) {   // task 031: VCN stopped and MMHUB restored by dcnStop() -> dcnScanoutOff() above
		vcnProps_ = false;
		removeProperty("RDNA3Vcn4");
	}
	if (flipLock_) {   // task 032: flipStop() ran first in dcnStop() -> dcnScanoutOff(); no flip can follow
		removeProperty("RDNA3DcnFlip");
		IOLock *l = flipLock_;
		IOLockLock(l);
		flipLive_ = false;
		IOLockUnlock(l);
	}
	if (dpwProps_) {   // task 029 (D2): the watch was stopped by dcnStop() above
		dpwProps_ = false;
		removeProperty("RDNA3DcnWatch");
	}
	if (fbActiveProps_ && pci_) {   // task 028
		fbActiveProps_ = false;
		static const char *const kFbActive[] = {"rdna3-fb-active-width", "rdna3-fb-active-height",
		                                        "rdna3-fb-active-refresh-mhz", "rdna3-fb-active-pitch"};
		for (const char *k : kFbActive) {
			pci_->removeProperty(k);
			removeProperty(k);
		}
	}
	if (modelSet_ && pci_) {   // the PCI device's own "model" (if it had one) comes back
		modelSet_ = false;
		if (modelPrev_)
			pci_->setProperty("model", modelPrev_);
		else
			pci_->removeProperty("model");
	}
	if (modelPrev_) {
		modelPrev_->release();
		modelPrev_ = nullptr;
	}
	if (fbOk_ && pci_) {
		fbOk_ = false;
		pci_->removeProperty("rdna3-fb-phys");
		pci_->removeProperty("rdna3-fb-offset");
		pci_->removeProperty("rdna3-fb-size");
	}
	if (gpuLock_) {   // no new user-VM work from here on (user clients are terminated before stop())
		IOLockLock(gpuLock_);
		uvmOk_ = false;
		fenceBar0Ok_ = false;
		IOLockUnlock(gpuLock_);
		// task 039: a lock-free uvmRetired() may be inside its BAR0 read; it re-checks fenceBar0Ok_ after counting itself
		__asm__ volatile("mfence" ::: "memory");
		uint32_t ms = 0;
		for (; fenceReaders_ && ms < 2000; ms++)
			IOSleep(1);
		if (fenceReaders_ && bar0_.map) {
			LOG("stop: %d fence readers still active after %u ms: the BAR0 mapping is kept", (int)fenceReaders_, ms);
			bar0_.map->retain();
		}
	}
	cpTeardown("stop");   // legacy queues unmapped through MES, CP / MES halted, KIQ cleared, doorbell aperture off
	if (faultPage_) {     // answer 018-2: the GCVM fault default page goes with the CP
		faultPage_->complete();
		faultPage_->release();
		faultPage_ = nullptr;
	}
	gfxCgStop();          // task 026 answer 5: CG off + SDMA1 halted before SDMA0 and the IH
	hiOk_ = false;        // task 044: no fill after this; one in flight finishes under sdmaLock_
	if (sdmaLock_)
		IOLockLock(sdmaLock_);
	if (sdmaQ_.running && mmio_) {
		// sdma_v6_0_hw_fini(): trap / ctxempty off, RB_ENABLE 0, IB_ENABLE 0, F32 HALT 1 (before the IH goes away)
		const uint32_t w = rdna3::sdma6::stop(sdmaQ_);
		LOG("stop: SDMA0 halted (%u writes) F32_CNTL 0x%08x RB_CNTL 0x%08x", w, rreg32(sdmaQ_.r.f32Cntl),
		    rreg32(sdmaQ_.r.rbCntl));
	}
	if (sdmaLock_)
		IOLockUnlock(sdmaLock_);
	ihTeardown("stop");   // ih_v6_0_irq_disable() before the interrupt source goes away
	detachMsi();
	if (km_.created && mmio_) {
		// psp_v13_0_ring_destroy(): ring_stop (GFX_CTRL_CMD_ID_DESTROY_RINGS); buffers are ours, nothing to free
		rdna3::psp13::RingOpResult r{};
		const int st = rdna3::psp13::ringStop(km_, &r);
		LOG("stop: PSP KM ring destroy -> %s C2PMSG_64 0x%08x -> 0x%08x", rdna3::psp13::kmStatusName(st),
		    r.c2p64Before, r.c2p64After);
	}
	unmapBars();
	if (opened_ && pci_) {
		pci_->close(this);
		opened_ = false;
	}
	if (pmJoined_) {
		PMstop();
		pmJoined_ = false;
	}
	IOService::stop(provider);
}

void RDNA3Graphics::free()
{
	uvmOk_ = false;
	if (dcnRegs_) {
		IOFree(dcnRegs_, sizeof(*dcnRegs_));
		dcnRegs_ = nullptr;
	}
	if (vmCtx_) {
		IOFree(vmCtx_, sizeof(*vmCtx_) * kMaxVmCtx);
		vmCtx_ = nullptr;
	}
	if (ptShadowMem_) {
		IOFree(ptShadowMem_, vmt::Shadow::bytes(gpuvm::kPtTables));
		ptShadowMem_ = nullptr;
	}
	if (gran_) {
		IOFree(gran_, sizeof(*gran_));
		gran_ = nullptr;
	}
	if (hiGran_) {   // task 044
		IOFree(hiGran_, sizeof(*hiGran_));
		hiGran_ = nullptr;
	}
	if (ptPool_) {
		IOFree(ptPool_, sizeof(*ptPool_));
		ptPool_ = nullptr;
	}
	if (sdmaLock_) {
		IOLockFree(sdmaLock_);
		sdmaLock_ = nullptr;
	}
	if (flipLock_) {   // task 032
		IOLockFree(flipLock_);
		flipLock_ = nullptr;
	}
	if (gpuLock_) {
		IOLockFree(gpuLock_);
		gpuLock_ = nullptr;
	}
	detachMsi();
	unmapBars();
	if (regs_) {
		IOFree(regs_, sizeof(*regs_));
		regs_ = nullptr;
		regsOk_ = false;
	}
	if (smuLock_) {
		IOLockFree(smuLock_);
		smuLock_ = nullptr;
	}
	if (mmioIdxLock_) {
		IOLockFree(mmioIdxLock_);
		mmioIdxLock_ = nullptr;
	}
	if (pci_) {
		pci_->release();
		pci_ = nullptr;
	}
	if (cgDict_) {
		cgDict_->release();
		cgDict_ = nullptr;
	}
	IOService::free();
}

// ---------------------------------------------------------------------------------------------------------------
// BARs and registers
// ---------------------------------------------------------------------------------------------------------------

bool RDNA3Graphics::mapBar(uint8_t cfgReg, IOOptionBits cache, Bar *out, const char *name)
{
	IODeviceMemory *dm = pci_->getDeviceMemoryWithRegister(cfgReg);
	if (!dm) {
		LOG("%s (cfg 0x%02x): no device memory assigned", name, cfgReg);
		return false;
	}
	out->phys = dm->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
	out->size = dm->getLength();
	out->map = pci_->mapDeviceMemoryWithRegister(cfgReg, cache);
	if (!out->map) {
		LOG("%s (cfg 0x%02x): phys 0x%llx size 0x%llx MAP FAILED", name, cfgReg, out->phys, out->size);
		return false;
	}
	LOG("%s (cfg 0x%02x): phys 0x%llx size 0x%llx (%llu MiB) mapped at 0x%llx", name, cfgReg, out->phys, out->size,
	    out->size >> 20, (unsigned long long)out->map->getVirtualAddress());
	return true;
}

void RDNA3Graphics::unmapBars()
{
	mmio_ = nullptr;
	mmioSize_ = 0;
	Bar *bars[] = {&bar0_, &bar2_, &bar5_};
	for (Bar *b : bars) {
		if (b->map) {
			b->map->release();
			b->map = nullptr;
		}
	}
}

namespace {
struct MmioBus {
	volatile uint32_t *p;
	uint32_t rd(uint32_t dw)
	{
		const uint32_t v = p[dw];
		OSSynchronizeIO();
		return v;
	}
	void wr(uint32_t dw, uint32_t v)
	{
		p[dw] = v;
		OSSynchronizeIO();
	}
};
// BAR0 bursts are posted writes: one register read per this many bytes bounds what a dying link still gets
constexpr uint32_t kLinkCheckBytes = 64 * 1024;
}  // namespace

uint32_t RDNA3Graphics::rreg32(uint32_t dw) const
{
	if (!regInRange(dw)) {
		LOG("rreg32: dword 0x%x out of BAR5 range (0x%llx bytes)", dw, mmioSize_);
		return 0xFFFFFFFFu;
	}
	MmioBus bus{mmio_};
	bool first = false;
	const uint32_t v = linkRead(link_, bus, dw, regs::kRccConfigMemsize, &first);
	if (first)
		const_cast<RDNA3Graphics *>(this)->linkLost(dw);
	return v;
}

void RDNA3Graphics::wreg32(uint32_t dw, uint32_t v)
{
	if (!regInRange(dw)) {
		LOG("wreg32: dword 0x%x out of BAR5 range (0x%llx bytes)", dw, mmioSize_);
		return;
	}
	MmioBus bus{mmio_};
	linkWrite(link_, bus, dw, v);
}

// Thread context only (PCI config access). False from the first sign of a lost link on, for good.
bool RDNA3Graphics::pciLinkAlive()
{
	if (pciLinkDead() || !pci_ || !regInRange(regs::kRccConfigMemsize))
		return false;
	MmioBus bus{mmio_};
	bool first = false;
	const bool alive = linkProbe(link_, bus, pci_->configRead16(kIOPCIConfigVendorID), regs::kPciVendorAmd,
	                             regs::kRccConfigMemsize, &first);
	if (first)
		linkLost(regs::kRccConfigMemsize);
	return alive;
}

bool RDNA3Graphics::linkGate(const char *stage)
{
	if (pciLinkAlive())
		return true;
	LOG("PCIe link lost: %s skipped", stage);
	return false;
}

// Once per boot, from the access that saw it (thread context: no register is read in the interrupt filter).
void RDNA3Graphics::linkLost(uint32_t dw)
{
	// user clients get NotReady, no submission, map or fill starts; a fence read of all ones is never taken as retired
	uvmOk_ = false;
	fenceBar0Ok_ = false;
	hiOk_ = false;
	LOG("FATAL: PCIe link lost (vid=0x%04x reg=0x%x reads 0xffffffff) - aborting GPU access",
	    pci_ ? pci_->configRead16(kIOPCIConfigVendorID) : 0, dw);
	setProperty("RDNA3LinkDead", true);
	putNumber(this, "RDNA3LinkDeadReg", dw, 32);
}

bool RDNA3Graphics::readVramIndirect(uint64_t pos, uint32_t *buf, uint32_t bytes)
{
	if ((pos & 3) || (bytes & 3) || !buf || !regInRange(regs::kMmIndexHi))
		return false;
	IOLockLock(mmioIdxLock_);
	uint32_t hi = ~0u;
	for (uint64_t last = pos + bytes; pos < last; pos += 4) {
		const uint32_t tmp = (uint32_t)(pos >> regs::kMmIndexHiShift);
		wreg32(regs::kMmIndex, (uint32_t)pos | regs::kMmIndexVramFlag);
		if (tmp != hi) {
			wreg32(regs::kMmIndexHi, tmp);
			hi = tmp;
		}
		*buf++ = rreg32(regs::kMmData);
	}
	IOLockUnlock(mmioIdxLock_);
	return !pciLinkDead();
}

// ---------------------------------------------------------------------------------------------------------------
// VRAM size + IP Discovery
// ---------------------------------------------------------------------------------------------------------------

void RDNA3Graphics::runDiscovery()
{
	bool ok = false;
	uint32_t sig = 0;
	uint32_t count = 0;

	const uint32_t c2p33 = rreg32(regs::kMp0SmnC2pmsg33);
	LOG("MP0_SMN_C2PMSG_33 = 0x%08x (IFWI init %s)", c2p33, (c2p33 & 0x80000000u) ? "complete" : "NOT complete");

	const uint32_t memsize = rreg32(regs::kRccConfigMemsize);
	LOG("RCC_CONFIG_MEMSIZE (dword 0x%x) = %u MiB (expected %u)%s", regs::kRccConfigMemsize, memsize,
	    kExpectedVramMiB, memsize == kExpectedVramMiB ? "" : "  <-- UNEXPECTED");
	putNumber(this, "RDNA3VramMiB", memsize, 32);

	const uint32_t len = discovery::kMaxRead;  // 64 KiB: [vram - 64 KiB, vram)
	uint8_t *bin = nullptr;
	discovery::Result *res = nullptr;
	OSArray *entries = nullptr;

	if (memsize == 0 || memsize == 0xFFFFFFFFu) {
		LOG("discovery: VRAM size unusable, giving up");
		goto out;
	}

	bin = static_cast<uint8_t *>(IOMalloc(len));
	res = static_cast<discovery::Result *>(IOMalloc(sizeof(discovery::Result)));
	if (!bin || !res) {
		LOG("discovery: allocation failed");
		goto out;
	}

	{
		uint64_t offset = ((uint64_t)memsize << 20) - discovery::kTmrOffset;
		readVramIndirect(offset, reinterpret_cast<uint32_t *>(bin), 4);
		sig = (uint32_t)bin[0] | ((uint32_t)bin[1] << 8) | ((uint32_t)bin[2] << 16) | ((uint32_t)bin[3] << 24);
		LOG("discovery: signature at vram 0x%llx = 0x%08x (expected 0x%08x)", offset, sig,
		    discovery::kBinarySignature);
		if (sig != discovery::kBinarySignature) {
			// Linux fallback (amdgpu_discovery_get_tmr_info): PSP publishes the TMR location in DRIVER_SCRATCH_0..2
			const uint32_t tsize = rreg32(regs::kDriverScratch2);
			const uint64_t toff = ((uint64_t)rreg32(regs::kDriverScratch1) << 32) | rreg32(regs::kDriverScratch0);
			LOG("discovery: DRIVER_SCRATCH offset 0x%llx size 0x%x", toff, tsize);
			if (tsize && toff && toff + len <= ((uint64_t)memsize << 20))
				offset = toff;
		}
		if (!readVramIndirect(offset, reinterpret_cast<uint32_t *>(bin), len)) {
			LOG("discovery: indirect VRAM read failed");
			goto out;
		}
		putNumber(this, "RDNA3DiscoveryOffset", offset, 64);
	}

	discovery::parse(bin, len, res);
	sig = res->signature;
	LOG("discovery: %s; header v%u.%u size %u checksum 0x%04x/0x%04x; ip table @0x%x v%u size %u checksum "
	    "0x%04x/0x%04x; dies %u base64 %d tables 0x%x",
	    discovery::statusName(res->status), res->versionMajor, res->versionMinor, res->binarySize,
	    res->binaryChecksum, res->binaryChecksumCalc, res->ipTableOffset, res->ipHeaderVersion, res->ipTableSize,
	    res->ipTableChecksum, res->ipTableChecksumCalc, res->numDies, res->base64, res->tablesChecked);
	if (res->status != discovery::kOk) {
		LOG("discovery: head %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x", bin[0],
		    bin[1], bin[2], bin[3], bin[4], bin[5], bin[6], bin[7], bin[8], bin[9], bin[10], bin[11], bin[12],
		    bin[13], bin[14], bin[15]);
		goto out;
	}

	entries = OSArray::withCapacity(res->ipCount);
	for (uint32_t i = 0; i < res->ipCount; i++) {
		const discovery::IpEntry &e = res->ips[i];
		// One IOLog per IP; base list built into a fixed buffer (16 x "0x%08X," = 176 bytes max).
		char bases[discovery::kMaxBases * 11 + 1];
		size_t at = 0;
		bases[0] = 0;
		for (uint8_t k = 0; k < e.basesStored && at < sizeof(bases) - 1; k++) {
			const int w = snprintf(bases + at, sizeof(bases) - at, "%s0x%08X", k ? "," : "", e.base[k]);
			if (w <= 0) break;
			at += (size_t)w;
			if (at >= sizeof(bases)) at = sizeof(bases) - 1;  // truncated: snprintf already NUL-terminated
		}
		LOG("IP die=%u hw_id=%u inst=%u ver=%u.%u.%u harvest=0x%X nbase=%u base=%s", e.die, e.hwId, e.instance,
		    e.major, e.minor, e.revision, e.harvest, e.numBases, bases);

		if (!entries)
			continue;
		OSDictionary *d = OSDictionary::withCapacity(8);
		OSArray *ba = OSArray::withCapacity(e.basesStored ? e.basesStored : 1);
		if (d && ba) {
			const struct { const char *k; uint64_t v; } kv[] = {
				{"die", e.die}, {"hw_id", e.hwId}, {"inst", e.instance}, {"major", e.major},
				{"minor", e.minor}, {"rev", e.revision}, {"harvest", e.harvest},
			};
			for (const auto &p : kv) {
				OSNumber *n = OSNumber::withNumber(p.v, 32);
				if (n) {
					d->setObject(p.k, n);
					n->release();
				}
			}
			for (uint8_t k = 0; k < e.basesStored; k++) {
				OSNumber *n = OSNumber::withNumber(e.base[k], 32);
				if (n) {
					ba->setObject(n);
					n->release();
				}
			}
			d->setObject("base", ba);
			entries->setObject(d);
		}
		if (ba) ba->release();
		if (d) d->release();
	}
	count = res->ipCount;
	ok = true;
	LOG("IP discovery done: count=%u", count);

	if (!regs_) regs_ = static_cast<IpRegTable *>(IOMalloc(sizeof(IpRegTable)));
	if (regs_) {
		const uint32_t keys = regs_->build(*res);
		regsOk_ = keys > 0;
		LOG("IpRegTable: %u (hw_id, instance) keys, %u replaced duplicates", keys, regs_->replaced());
	} else {
		LOG("IpRegTable: allocation failed");
	}

out:
	setProperty("RDNA3DiscoveryOk", ok);
	putNumber(this, "RDNA3DiscoverySig", sig, 32);
	putNumber(this, "RDNA3IpCount", count, 32);
	if (entries) {
		setProperty("RDNA3IpEntries", entries);
		entries->release();
	}
	if (res) IOFree(res, sizeof(discovery::Result));
	if (bin) IOFree(bin, len);
}

// ---------------------------------------------------------------------------------------------------------------
// Phase 1.1: indirect register access + read-only hardware probe
// ---------------------------------------------------------------------------------------------------------------

bool RDNA3Graphics::rreg32Smn(uint32_t smnByteAddr, uint32_t *out)
{
	if (!out || !rsmuIndexDw_ || !regInRange(rsmuIndexDw_) || !regInRange(rsmuDataDw_))
		return false;
	IOLockLock(mmioIdxLock_);
	wreg32(rsmuIndexDw_, smnByteAddr);  // index register only (the sole write besides MM_INDEX/_HI)
	(void)rreg32(rsmuIndexDw_);         // posting read, as amdgpu_device_indirect_rreg()
	*out = rreg32(rsmuDataDw_);
	IOLockUnlock(mmioIdxLock_);
	return !pciLinkDead();
}

uint32_t RDNA3Graphics::rreg32Any(uint32_t dw, Path *path)
{
	if (regInRange(dw)) {
		if (path) *path = Path::Direct;
		return rreg32(dw);
	}
	uint32_t v = 0xFFFFFFFFu;
	if (dw <= 0x3FFFFFFFu && rreg32Smn(dw * 4u, &v)) {
		if (path) *path = Path::Indirect;
		return v;
	}
	if (path) *path = Path::Failed;
	return 0xFFFFFFFFu;
}

namespace {
const char *pathName(int p) { return p == 0 ? "direct" : p == 1 ? "indirect" : "failed"; }

void dictNum(OSDictionary *d, const char *k, uint64_t v, unsigned bits = 32)
{
	OSNumber *n = OSNumber::withNumber(v, bits);
	if (n) {
		d->setObject(k, n);
		n->release();
	}
}

void dictStr(OSDictionary *d, const char *k, const char *v)
{
	OSString *s = OSString::withCString(v);
	if (s) {
		d->setObject(k, s);
		s->release();
	}
}
}  // namespace

void RDNA3Graphics::runHwProbe()
{
	if (!regsOk_ || !regs_) {
		LOG("hwprobe: no IpRegTable (discovery failed); skipping");
		return;
	}
	const IpRegTable &t = *regs_;
	OSDictionary *probe = OSDictionary::withCapacity(48);
	OSDictionary *self = OSDictionary::withCapacity(8);
	if (!probe || !self) {
		if (probe) probe->release();
		if (self) self->release();
		return;
	}
	uint32_t selfFail = 0;
	auto check = [&](const char *key, bool ok, uint32_t got, uint32_t exp) {
		OSDictionary *c = OSDictionary::withCapacity(3);
		if (c) {
			c->setObject("ok", ok ? kOSBooleanTrue : kOSBooleanFalse);
			dictNum(c, "got", got);
			dictNum(c, "expected", exp);
			self->setObject(key, c);
			c->release();
		}
		if (!ok) selfFail++;
		LOG("hwprobe self-check %s: got 0x%x expected 0x%x %s", key, got, exp, ok ? "PASS" : "FAIL");
	};

	// 1. dynamic offsets vs. the hardcoded pre-discovery constants
	uint32_t dw = 0;
	bool okr = t.regOffset(hwid::kNbif, 0, 2, 0x00c3, &dw);
	check("NBIF_RCC_CONFIG_MEMSIZE_eq_0xDE3", okr && dw == regs::kRccConfigMemsize, okr ? dw : 0xFFFFFFFFu, regs::kRccConfigMemsize);
	okr = t.regOffset(hwid::kMp0, 0, 0, 0x0061, &dw);
	check("MP0_C2PMSG_33_eq_0x16061", okr && dw == regs::kMp0SmnC2pmsg33, okr ? dw : 0xFFFFFFFFu, regs::kMp0SmnC2pmsg33);
	okr = t.regOffset(hwid::kNbif, 0, regs::kNbifRsmuSeg, regs::kRsmuIndexLocal, &rsmuIndexDw_);
	check("NBIF_RSMU_INDEX_eq_0x14", okr && rsmuIndexDw_ == regs::kRsmuIndexExpected, okr ? rsmuIndexDw_ : 0xFFFFFFFFu, regs::kRsmuIndexExpected);
	okr = okr && t.regOffset(hwid::kNbif, 0, regs::kNbifRsmuSeg, regs::kRsmuDataLocal, &rsmuDataDw_);
	check("NBIF_RSMU_DATA_eq_0x15", okr && rsmuDataDw_ == regs::kRsmuDataExpected, okr ? rsmuDataDw_ : 0xFFFFFFFFu, regs::kRsmuDataExpected);
	if (rsmuIndexDw_ != regs::kRsmuIndexExpected || rsmuDataDw_ != regs::kRsmuDataExpected)
		rsmuIndexDw_ = rsmuDataDw_ = 0;  // never drive an unverified index register
	{
		bool same = true;
		for (uint8_t sg = 0; sg < 4; sg++) {
			uint32_t gc = 0, s0 = 1, s1 = 2;
			same = same && t.base(hwid::kGc, 0, sg, &gc) && t.base(hwid::kSdma0, 0, sg, &s0) &&
			       t.base(hwid::kSdma1, 0, sg, &s1) && gc == s0 && gc == s1;
		}
		check("SDMA0_SDMA1_bases_eq_GC", same, same, 1);
	}

	// 2. probe registers (all reads)
	uint32_t n = 0, nFail = 0;
	for (const auto &p : regs::kProbeRegs) {
		uint32_t off = 0;
		const bool okOff = t.regOffset(p.hwId, p.instance, p.seg, p.local, &off);
		Path path = Path::Failed;
		uint32_t v = 0xFFFFFFFFu;
		if (okOff && off == p.expectDword) v = rreg32Any(off, &path);
		else nFail++;
		char key[80];
		snprintf(key, sizeof(key), "%s.%s", p.ip, p.name);
		OSDictionary *e = OSDictionary::withCapacity(8);
		if (e) {
			dictNum(e, "hw_id", p.hwId);
			dictNum(e, "inst", p.instance);
			dictNum(e, "base_idx", p.seg);
			dictNum(e, "local", p.local);
			dictNum(e, "dword", okOff ? off : 0xFFFFFFFFu);
			dictStr(e, "path", okOff && off == p.expectDword ? pathName((int)path) : "offset-mismatch");
			dictNum(e, "value", v);
			probe->setObject(key, e);
			e->release();
		}
		LOG("hwprobe %-6s %-45s hw_id=%u inst=%u idx=%u dword=0x%05x %-8s = 0x%08x", p.ip, p.name, p.hwId, p.instance,
		    p.seg, okOff ? off : 0xFFFFFFFFu, okOff && off == p.expectDword ? pathName((int)path) : "BADOFF", v);
		n++;
	}

	// 3. documented SMN read: smu_v13_0_check_fw_status() RREG32_PCIE(MP1_Public | smnMP1_FIRMWARE_FLAGS)
	{
		uint32_t v = 0xFFFFFFFFu;
		const bool okS = rreg32Smn(regs::kSmnMp1FirmwareFlags, &v);
		OSDictionary *e = OSDictionary::withCapacity(4);
		if (e) {
			dictNum(e, "smn_addr", regs::kSmnMp1FirmwareFlags);
			dictStr(e, "path", okS ? "smn" : "failed");
			dictNum(e, "value", v);
			probe->setObject("MP1.SMN_MP1_FIRMWARE_FLAGS(MP1_Public)", e);
			e->release();
		}
		LOG("hwprobe MP1    SMN MP1_Public|smnMP1_FIRMWARE_FLAGS smn=0x%08x %-8s = 0x%08x (INTERRUPTS_ENABLED=%u)",
		    regs::kSmnMp1FirmwareFlags, okS ? "smn" : "failed", v, v & 1u);
	}

	setProperty("RDNA3HwProbe", probe);
	setProperty("RDNA3HwProbeSelfTest", self);
	putNumber(this, "RDNA3HwProbeCount", n, 32);
	setProperty("RDNA3HwProbeSelfTestOk", selfFail == 0 && nFail == 0);
	LOG("hwprobe done: %u registers, %u offset failures, %u self-check failures", n, nFail, selfFail);
	probe->release();
	self->release();
}

// ---------------------------------------------------------------------------------------------------------------
// Phase 2.0: write path (allowlist), SMU 13.0.0 queries, PSP 13.0.0 SOS load
// ---------------------------------------------------------------------------------------------------------------

namespace {
bool bootArgFlag(const char *name)
{
	uint32_t v = 0;
	return PE_parse_boot_argn(name, &v, sizeof(v));
}

// Resolve (hw_id, inst, seg, local) and require the hand-computed golden dword.
bool resolveExact(const IpRegTable &t, uint16_t hw, uint8_t seg, uint32_t local, uint32_t expect, uint32_t *out)
{
	uint32_t dw = 0;
	if (!t.regOffset(hw, 0, seg, local, &dw) || dw != expect) {
		LOG("offset check FAILED: hw_id %u seg %u local 0x%x -> 0x%x (expected 0x%x)", hw, seg, local, dw, expect);
		return false;
	}
	*out = dw;
	return true;
}

void dictBool(OSDictionary *d, const char *k, bool v) { d->setObject(k, v ? kOSBooleanTrue : kOSBooleanFalse); }

inline void wcFence() { __asm__ volatile("sfence; mfence" ::: "memory"); }
}  // namespace

bool RDNA3Graphics::allowWrite(uint32_t dw)
{
	if (!regInRange(dw) || wrAllowN_ >= kMaxWriteAllow)
		return false;
	if (!writeAllowed(dw))
		wrAllow_[wrAllowN_++] = dw;
	return true;
}

bool RDNA3Graphics::writeAllowed(uint32_t dw) const
{
	for (unsigned i = 0; i < wrAllowN_; i++)
		if (wrAllow_[i] == dw)
			return true;
	return false;
}

void RDNA3Graphics::wreg32Checked(uint32_t dw, uint32_t v)
{
	if (!writeAllowed(dw) || !regInRange(dw)) {
		refusedWrites_++;
		LOG("WRITE REFUSED: dword 0x%x <- 0x%08x (not in allowlist)", dw, v);
		return;
	}
	wreg32(dw, v);
}

uint32_t RDNA3Graphics::ioRead(void *ctx, uint32_t dw) { return static_cast<RDNA3Graphics *>(ctx)->rreg32Any(dw, nullptr); }
void RDNA3Graphics::ioWrite(void *ctx, uint32_t dw, uint32_t v) { static_cast<RDNA3Graphics *>(ctx)->wreg32Checked(dw, v); }
void RDNA3Graphics::ioUdelay(void *, uint32_t us) { IODelay(us); }
void RDNA3Graphics::ioMdelay(void *, uint32_t ms) { IOSleep(ms); }
bool RDNA3Graphics::ioStage(void *ctx, const uint8_t *d, uint32_t len) { return static_cast<RDNA3Graphics *>(ctx)->stageFw(d, len); }

rdna3::RegIo RDNA3Graphics::makeIo() { return rdna3::RegIo{this, ioRead, ioWrite, ioUdelay, ioMdelay, ioSmn}; }
bool RDNA3Graphics::ioSmn(void *ctx, uint32_t a, uint32_t *out) { return static_cast<RDNA3Graphics *>(ctx)->rreg32Smn(a, out); }
bool RDNA3Graphics::ioVramWrite(void *ctx, uint64_t off, const void *src, uint32_t len)
{
	return static_cast<RDNA3Graphics *>(ctx)->vramWrite(off, src, len);
}
bool RDNA3Graphics::ioVramRead(void *ctx, uint64_t off, void *dst, uint32_t len)
{
	if ((off & 3) || (len & 3) || !dst)
		return false;
	return static_cast<RDNA3Graphics *>(ctx)->readVramIndirect(off, static_cast<uint32_t *>(dst), len);
}

// amdgpu_hdp_generic_flush(): WREG32(flush reg, 0) then nbio get_memsize() as the posting read.
void RDNA3Graphics::hdpFlush()
{
	wcFence();
	wreg32Checked(hdpFlushDw_, 0);
	(void)rreg32(regs::kRccConfigMemsize);
}

// Write a pattern through BAR0 (WC) at vramOff, flush HDP, read it back through MM_INDEX/MM_DATA (VRAM offset).
// Proves that BAR0 offset X is VRAM offset X before the PSP is pointed at fb_base + X.
bool RDNA3Graphics::bar0VramCoherent(uint64_t vramOff, uint32_t *firstBad)
{
	constexpr uint32_t kDw = 64;
	if (!pciLinkCheck())
		return false;
	volatile uint32_t *p = reinterpret_cast<volatile uint32_t *>(bar0_.map->getVirtualAddress() + vramOff);
	for (uint32_t i = 0; i < kDw; i++)
		p[i] = 0x5A000000u ^ (i * 0x01010101u) ^ (uint32_t)vramOff;
	hdpFlush();
	uint32_t back[kDw];
	if (!readVramIndirect(vramOff, back, sizeof(back)))
		return false;
	for (uint32_t i = 0; i < kDw; i++) {
		if (back[i] != (0x5A000000u ^ (i * 0x01010101u) ^ (uint32_t)vramOff)) {
			if (firstBad) *firstBad = i;
			LOG("psp13: BAR0/VRAM coherence mismatch at dword %u: wrote 0x%08x read 0x%08x", i,
			    0x5A000000u ^ (i * 0x01010101u) ^ (uint32_t)vramOff, back[i]);
			return false;
		}
	}
	return true;
}

// psp_copy_fw(): memset(fw_pri_buf, 0, PSP_1_MEG); memcpy(fw_pri_buf, bin, size) -- through BAR0, then fence + HDP
// flush, then read the head and tail back through MM_INDEX/MM_DATA.
bool RDNA3Graphics::stageFw(const uint8_t *data, uint32_t len)
{
	if (!data || !len || len > regs::kPspFwBufSize || !bar0_.map ||
	    regs::kPspFwBufVramOffset + regs::kPspFwBufSize > bar0_.size) {
		stageFailures_++;
		return false;
	}
	volatile uint32_t *p = reinterpret_cast<volatile uint32_t *>(bar0_.map->getVirtualAddress() + regs::kPspFwBufVramOffset);
	for (uint32_t i = 0; i < regs::kPspFwBufSize / 4; i++) {
		if (i % (kLinkCheckBytes / 4) == 0 && !pciLinkCheck()) {
			stageFailures_++;
			return false;
		}
		p[i] = 0;
	}
	const uint32_t full = len / 4;
	for (uint32_t i = 0; i < full; i++) {
		if (i % (kLinkCheckBytes / 4) == 0 && !pciLinkCheck()) {
			stageFailures_++;
			return false;
		}
		uint32_t w;
		memcpy(&w, data + 4 * i, 4);
		p[i] = w;
	}
	if (len & 3) {
		uint32_t w = 0;
		memcpy(&w, data + 4 * full, len & 3);
		p[full] = w;
	}
	hdpFlush();

	// read-back check: first and last (up to) 256 bytes of the zero-padded image
	uint32_t back[64];
	const uint32_t padded = (len + 3) & ~3u;
	const uint32_t win = (uint32_t)sizeof(back);
	const uint32_t spans[2][2] = {{0, padded < win ? padded : win},
	                              {padded > win ? padded - win : 0, padded < win ? padded : win}};
	for (const auto &sp : spans) {
		if (!readVramIndirect(regs::kPspFwBufVramOffset + sp[0], back, sp[1])) {
			stageFailures_++;
			return false;
		}
		for (uint32_t i = 0; i < sp[1] / 4; i++) {
			const uint32_t off = sp[0] + 4 * i;
			uint32_t want = 0;
			memcpy(&want, data + off, off + 4 <= len ? 4 : len - off);
			if (back[i] != want) {
				LOG("psp13: staged firmware read-back mismatch at byte 0x%x: 0x%08x != 0x%08x", off, back[i], want);
				stageFailures_++;
				return false;
			}
		}
	}
	return true;
}

// Phase 2.1 VRAM writes (KM ring / cmd_resp / fence / SMC payload): BAR0 (WC) dword copy, write barrier, HDP flush,
// then read the head and tail (up to 256 B each) back through MM_INDEX/MM_DATA. Refused unless
// cplayout::checkCpuWrite() accepts the range: [2 MiB, 16 MiB) or the CP arena [64 MiB, 80 MiB); [0, 2 MiB) and the
// TMR span [16 MiB, 64 MiB) are refused first, independently (answer 017 Q5).
bool RDNA3Graphics::vramWrite(uint64_t off, const void *src, uint32_t len, bool verify)
{
	if (pciLinkDead()) {   // task 046; silent: the loss was logged once
		vramWriteRefused_++;
		return false;
	}
	const int wst = cplayout::checkCpuWrite(off, len, bar0_.map ? bar0_.size : 0);
	if (!src || wst != cplayout::kWinOk || !bar0_.map || !hdpFlushDw_) {
		vramWriteRefused_++;
		LOG("VRAM WRITE REFUSED: off 0x%llx len 0x%x (%s)", off, len, cplayout::winStatusName(wst));
		return false;
	}
	struct Io {
		RDNA3Graphics *g;
		uint64_t base;
		void store32(uint64_t o, uint32_t v) { *reinterpret_cast<volatile uint32_t *>(base + o) = v; }
		void flush() { g->hdpFlush(); }
		bool read(uint64_t o, uint32_t *dst, uint32_t bytes) { return g->readVramIndirect(o, dst, bytes); }
	} io{this, bar0_.map->getVirtualAddress()};
	vramwr::Bad bad{};
	const vramwr::Rc rc = vramwr::write(io, off, src, len, verify, &bad);
	if (rc == vramwr::kOk)
		return true;
	if (rc == vramwr::kMismatch)
		LOG("VRAM write read-back mismatch at VRAM 0x%llx: 0x%08x != 0x%08x", bad.off, bad.got, bad.want);
	vramWriteRefused_++;
	return false;
}

void RDNA3Graphics::runSmu13()
{
	OSDictionary *d = OSDictionary::withCapacity(24);
	if (!d)
		return;
	const char *err = "none";
	const char *mode = "none";
	bool ok = false, golden = false, skipFirst = false;
	smu13::VersionResult vr{};
	vr.status = smu13::kErrArgs;
	smu13::FwStatus fs{};
	smu13::Mailbox mb{};
	uint32_t respBefore = 0;

	if (bootArgFlag("-rdna3-nosmu")) {
		err = "skipped (boot-arg -rdna3-nosmu)";
		LOG("smu13: %s", err);
		goto publish;
	}
	if (!regsOk_ || !regs_) {
		err = "no IpRegTable";
		goto publish;
	}
	// Linux talks to the SMU only after the PSP loaded the PMFW (psp_load_smu_fw). Boot #2 (sOS already alive):
	// the PMFW loaded by boot #1 is still running -> query with the normal pre-poll (Director answer 012 Q2).
	if (smcLoadedNow_) {
		mode = "after LOAD_IP_FW(SMC) (SMU_FW_INIT: first message skips pre-poll)";
		skipFirst = true;
	} else if (pspAlreadyAlive_) {
		mode = "sOS already alive (boot #2): PMFW from the previous load, normal pre-poll";
	} else {
		err = "skipped: PSP SMC load did not succeed";
		LOG("smu13: %s", err);
		goto publish;
	}
	if (!resolveExact(*regs_, hwid::kMp1, 0, regs::kMp1C2pmsg66Local, regs::kMp1C2pmsg66Expected, &mb.msgDw) ||
	    !resolveExact(*regs_, hwid::kMp1, 0, regs::kMp1C2pmsg82Local, regs::kMp1C2pmsg82Expected, &mb.argDw) ||
	    !resolveExact(*regs_, hwid::kMp1, 0, regs::kMp1C2pmsg90Local, regs::kMp1C2pmsg90Expected, &mb.respDw) ||
	    !allowWrite(mb.msgDw) || !allowWrite(mb.argDw) || !allowWrite(mb.respDw)) {
		err = "mailbox offset check failed";
		goto publish;
	}
	{
		const rdna3::RegIo io = makeIo();
		respBefore = rreg32(mb.respDw);
		LOG("smu13: mode: %s; mailbox MSG 0x%x ARG 0x%x RESP 0x%x; RESP before = 0x%x", mode, mb.msgDw, mb.argDw,
		    mb.respDw, respBefore);
		// smu_v13_0_check_fw_status(): MP1_FIRMWARE_FLAGS.INTERRUPTS_ENABLED (read only, polled up to 2 s)
		fs = smu13::checkFwStatus(io, regs::kSmnMp1FirmwareFlags, smu13::kDefaultTimeoutUs);
		LOG("smu13: check_fw_status: SMN 0x%08x = 0x%08x -> %s (waited %u us)", regs::kSmnMp1FirmwareFlags, fs.flags,
		    fs.ok ? "ready" : (fs.readable ? "NOT READY" : "unreadable"), fs.waitUs);
		if (!fs.ok) {
			err = "SMC is not ready (MP1_FIRMWARE_FLAGS bit 0 clear)";
			goto publish;
		}
		smu13::queryVersions(io, mb, skipFirst, 0, &vr);
		LOG("smu13: GetDriverIfVersion -> %s resp 0x%x (%s) out 0x%08x pre 0x%x%s poll %u us",
		    smu13::statusName(vr.ifv.status), vr.ifv.resp, smu13::respName(vr.ifv.resp), vr.ifv.out, vr.ifv.preResp,
		    skipFirst ? " (pre-poll skipped)" : "", vr.ifv.pollUs);
		LOG("smu13: GetSmuVersion -> %s resp 0x%x (%s) out 0x%08x (%u.%u.%u) pre 0x%x poll %u us",
		    smu13::statusName(vr.ver.status), vr.ver.resp, smu13::respName(vr.ver.resp), vr.ver.out,
		    (vr.ver.out >> 16) & 0xFF, (vr.ver.out >> 8) & 0xFF, vr.ver.out & 0xFF, vr.ver.preResp, vr.ver.pollUs);
		ok = vr.status == smu13::kOk;
		golden = ok && vr.smuVersion == regs::kGoldenSmuVersion && vr.driverIfVersion == regs::kGoldenSmuIfVersion;
		if (ok) {
			smuMb_ = mb;
			smuMbOk_ = true;
		}
		if (!ok) err = smu13::statusName(vr.status);
	}

publish:
	dictStr(d, "mode", mode);
	dictBool(d, "skip_pre_poll_first", skipFirst);
	dictNum(d, "resp_before", respBefore);
	dictBool(d, "fw_status_ok", fs.ok);
	dictNum(d, "fw_flags", fs.flags);
	dictNum(d, "fw_status_wait_us", fs.waitUs);
	dictNum(d, "driver_if_version", vr.ifv.out);
	dictNum(d, "driver_if_resp", vr.ifv.resp);
	dictNum(d, "driver_if_pre_resp", vr.ifv.preResp);
	dictNum(d, "smu_version", vr.ver.out);
	{
		char v[24];
		snprintf(v, sizeof(v), "%u.%u.%u", (vr.ver.out >> 16) & 0xFF, (vr.ver.out >> 8) & 0xFF, vr.ver.out & 0xFF);
		dictStr(d, "smu_version_str", v);
	}
	dictNum(d, "smu_version_resp", vr.ver.resp);
	dictNum(d, "smu_version_pre_resp", vr.ver.preResp);
	dictBool(d, "ok", ok);
	dictBool(d, "golden_match", golden);
	dictStr(d, "error", err);
	dictNum(d, "writes", vr.ifv.writes + vr.ver.writes);
	setProperty("RDNA3Smu13", d);
	d->release();
	LOG("smu13 done: ok=%d golden_match=%d (%s)", ok, golden, err);
}

// Phase 2.1: KM ring -> LOAD_TOC -> LOAD_IP_FW(SMC) -> SETUP_TMR (psp_hw_start order for MP0 13.0.0).
void RDNA3Graphics::runPspKm()
{
	OSDictionary *dRing = OSDictionary::withCapacity(16), *dTmr = OSDictionary::withCapacity(24),
	             *dSmu = OSDictionary::withCapacity(20);
	if (!dRing || !dTmr || !dSmu) {
		if (dRing) dRing->release();
		if (dTmr) dTmr->release();
		if (dSmu) dSmu->release();
		return;
	}
	using namespace rdna3::psp13;
	const char *err = "none";
	KmResult r{};
	r.status = kKmErrArgs;
	r.failedStage = kStageNone;
	psp::SosImage *img = nullptr;
	smuucode::SmcImage *smc = nullptr;
	const psp::Component *toc = nullptr;
	uint32_t smcCrc = 0, sosCrc = 0, c2p64Now = 0, c2p67Now = 0, c2p81Now = 0;
	bool smcCrcOk = false, skipped = false;
	uint64_t fbOffset = 0;
	RingRegs rr{};
	uint32_t fbOffDw = 0;

	const uint8_t *sosFw = rdna3_psp_13_0_0_sos;
	const uint32_t sosLen = rdna3_psp_13_0_0_sos_len;
	const uint8_t *smcFw = rdna3_smu_13_0_0;
	const uint32_t smcLen = rdna3_smu_13_0_0_len;

	if (!regsOk_ || !regs_) {
		err = "no IpRegTable";
		goto publish;
	}
	if (!resolveExact(*regs_, hwid::kMp0, 0, regs::kMp0C2pmsg64Local, regs::kMp0C2pmsg64Expected, &rr.c2p64) ||
	    !resolveExact(*regs_, hwid::kMp0, 0, regs::kMp0C2pmsg67Local, regs::kMp0C2pmsg67Expected, &rr.c2p67) ||
	    !resolveExact(*regs_, hwid::kMp0, 0, regs::kMp0C2pmsg69Local, regs::kMp0C2pmsg69Expected, &rr.c2p69) ||
	    !resolveExact(*regs_, hwid::kMp0, 0, regs::kMp0C2pmsg70Local, regs::kMp0C2pmsg70Expected, &rr.c2p70) ||
	    !resolveExact(*regs_, hwid::kMp0, 0, regs::kMp0C2pmsg71Local, regs::kMp0C2pmsg71Expected, &rr.c2p71) ||
	    !resolveExact(*regs_, hwid::kMp0, 0, regs::kMp0C2pmsg81Local, regs::kMp0C2pmsg81Expected, &rr.c2p81) ||
	    !resolveExact(*regs_, hwid::kMmhub, 0, regs::kMmhubFbOffsetLocal, regs::kMmhubFbOffsetExpected, &fbOffDw)) {
		err = "MP0 ring / MMHUB offset check failed";
		goto publish;
	}
	c2p64Now = rreg32(rr.c2p64);
	c2p67Now = rreg32(rr.c2p67);
	c2p81Now = rreg32(rr.c2p81);
	fbOffset = (uint64_t)rreg32(fbOffDw) << 24;
	LOG("pspkm: before: C2PMSG_64 0x%08x C2PMSG_67 0x%08x C2PMSG_81 0x%08x MMMC_VM_FB_OFFSET<<24 0x%llx", c2p64Now,
	    c2p67Now, c2p81Now, fbOffset);
	if (bootArgFlag("-rdna3-nopsp")) {
		err = "skipped (boot-arg -rdna3-nopsp)";
		skipped = true;
		goto publish;
	}
	if (pspAlreadyAlive_) {
		err = "skipped: sOS already alive at start (read-only path, 0 PSP writes)";
		skipped = true;
		LOG("pspkm: %s", err);
		goto publish;
	}
	if (!pspSosOk_ || !fbBase_ || !hdpFlushDw_) {
		err = "skipped: sOS load did not succeed";
		skipped = true;
		goto publish;
	}

	// embedded firmware: build-time CRC, containers
	sosCrc = psp::crc32(sosFw, sosLen);
	smcCrc = psp::crc32(smcFw, smcLen);
	smcCrcOk = smcCrc == rdna3_smu_13_0_0_crc32;
	LOG("pspkm: embedded smu_13_0_0.bin %u bytes crc32 0x%08x (build 0x%08x) %s sha256 %s", smcLen, smcCrc,
	    rdna3_smu_13_0_0_crc32, smcCrcOk ? "OK" : "MISMATCH", rdna3_smu_13_0_0_sha256);
	if (!smcCrcOk || sosCrc != rdna3_psp_13_0_0_sos_crc32) {
		err = "embedded firmware CRC mismatch";
		goto publish;
	}
	img = static_cast<psp::SosImage *>(IOMalloc(sizeof(psp::SosImage)));
	smc = static_cast<smuucode::SmcImage *>(IOMalloc(sizeof(smuucode::SmcImage)));
	if (!img || !smc || psp::parseSos(sosFw, sosLen, img) != psp::kOk || !(toc = img->find(psp::kTypeToc)) ||
	    smuucode::parseSmc(smcFw, smcLen, smc) != smuucode::kOk) {
		err = "firmware container parse failed";
		if (smc) LOG("pspkm: smc parse: %s", smuucode::statusName(smc->status));
		goto publish;
	}
	LOG("pspkm: TOC %u B (fw 0x%x); SMC header v%u.%u ucode_version 0x%08x payload %u B @%u", toc->sizeBytes,
	    toc->version, smc->hdrMajor, smc->hdrMinor, smc->ucodeVersion, smc->payloadSize(), smc->payloadOffset());

	// write allowlist: only the upstream ring registers (dynamic offsets checked above)
	if (!allowWrite(rr.c2p64) || !allowWrite(rr.c2p67) || !allowWrite(rr.c2p69) || !allowWrite(rr.c2p70) ||
	    !allowWrite(rr.c2p71)) {
		err = "write allowlist full";
		goto publish;
	}
	if (regs::kTmrVramOffset + regs::kTmrMax > bar0_.size) {
		err = "BAR0 too small for the layout";
		goto publish;
	}
	km_ = KmRing{};
	km_.io = makeIo();
	km_.mem = VramIo{this, ioVramWrite, ioVramRead};
	km_.regs = rr;
	km_.lay = KmLayout{fbBase_, fbOffset, regs::kPspRingVramOffset, regs::kPspCmdVramOffset, regs::kPspFenceVramOffset,
	                   regs::kSmcFwVramOffset, regs::kSmcFwMax, regs::kTmrVramOffset, regs::kTmrMax};
	{
		const psp13::FwSink tocSink{this, ioStage};  // psp_copy_fw() into fw_pri (VRAM+2 MiB)
		runKm(km_, sosFw + toc->fileOffset, toc->sizeBytes, tocSink, fbBase_ + regs::kPspFwBufVramOffset,
		      smcFw + smc->payloadOffset(), smc->payloadSize(), kOrderUpstream, &r);
	}
	smcLoadedNow_ = r.smcOk;
	kmTmrOk_ = r.ringOk && r.tocOk && r.smcOk && r.tmrOk;
	if (r.status != kKmOk) err = kmStatusName(r.status);
	LOG("pspkm: ring %s (C2PMSG_64 0x%08x -> 0x%08x, %u us) ring MC 0x%llx", r.ringOk ? "OK" : "FAILED",
	    r.ring.c2p64Before, r.ring.c2p64After, r.ring.waitUs, fbBase_ + regs::kPspRingVramOffset);
	{
		const CmdRecord *recs[3] = {&r.toc, &r.smc, &r.tmr};
		for (const CmdRecord *c : recs)
			if (c->sent || c->status)
				LOG("pspkm: %-10s %s fence %u/%u resp.status 0x%08x wptr %u->%u frame %u wait %u us "
				    "(resp fw_addr 0x%08x%08x tmr_size 0x%x)",
				    gfxCmdName(c->cmdId), kmStatusName(c->status), c->fenceSeen, c->fenceExpected, c->respStatus,
				    c->wptrBefore, c->wptrAfter, c->frame, c->waitUs, c->respFwAddrHi, c->respFwAddrLo,
				    c->respTmrSize);
	}
	LOG("pspkm: result %s failed_stage %s tmr_size 0x%x tmr_mc 0x%llx tmr_pa 0x%llx writes %u vram_refused %u",
	    kmStatusName(r.status), stageName(r.failedStage), r.tmrSize, r.tmrMc, r.tmrPa, km_.writes, vramWriteRefused_);

publish:
	{
		const uint32_t c2p64End = rr.c2p64 ? rreg32(rr.c2p64) : 0, c2p67End = rr.c2p67 ? rreg32(rr.c2p67) : 0;
		// RDNA3PspRing
		dictBool(dRing, "ok", r.ringOk);
		dictBool(dRing, "skipped", skipped);
		dictBool(dRing, "already_alive", pspAlreadyAlive_);
		dictStr(dRing, "status", skipped ? "skipped" : kmStatusName(r.ring.status));
		dictStr(dRing, "error", err);
		dictNum(dRing, "c2p64_initial", c2p64Now);
		dictNum(dRing, "c2p67_initial", c2p67Now);
		dictNum(dRing, "c2p81", c2p81Now);
		dictNum(dRing, "c2p64_before_create", r.ring.c2p64Before);
		dictNum(dRing, "c2p64_after_create", r.ring.c2p64After);
		dictNum(dRing, "c2p64_final", c2p64End);
		dictNum(dRing, "c2p67_final", c2p67End);
		dictNum(dRing, "create_wait_us", r.ring.waitUs);
		dictNum(dRing, "ring_mc_addr", fbBase_ + regs::kPspRingVramOffset, 64);
		dictNum(dRing, "ring_size", kRingSize);
		dictNum(dRing, "cmd_mc_addr", fbBase_ + regs::kPspCmdVramOffset, 64);
		dictNum(dRing, "fence_mc_addr", fbBase_ + regs::kPspFenceVramOffset, 64);
		dictNum(dRing, "fence_value", km_.fenceValue);
		dictNum(dRing, "reg_writes", km_.writes);
		dictNum(dRing, "vram_write_refused", vramWriteRefused_);
		dictNum(dRing, "refused_writes", refusedWrites_);
		dictStr(dRing, "failed_stage", stageName(r.failedStage));
		// RDNA3PspTmr (LOAD_TOC + SETUP_TMR)
		dictBool(dTmr, "ok", r.tmrOk);
		dictBool(dTmr, "skipped", skipped);
		dictBool(dTmr, "toc_ok", r.tocOk);
		dictStr(dTmr, "toc_status", kmStatusName(r.toc.status));
		dictNum(dTmr, "toc_size", r.tocSize);
		dictNum(dTmr, "toc_mc_addr", r.tocMc, 64);
		dictNum(dTmr, "toc_resp_status", r.toc.respStatus);
		dictNum(dTmr, "toc_fence", r.toc.fenceSeen);
		dictNum(dTmr, "toc_wait_us", r.toc.waitUs);
		dictNum(dTmr, "tmr_size", r.tmrSize);
		dictBool(dTmr, "tmr_size_golden_match", r.tmrSize == regs::kGoldenTmrSize);
		dictNum(dTmr, "tmr_mc_addr", r.tmrMc, 64);
		dictNum(dTmr, "tmr_system_phy_addr", r.tmrPa, 64);
		dictNum(dTmr, "fb_offset", fbOffset, 64);
		dictStr(dTmr, "setup_status", kmStatusName(r.tmr.status));
		dictBool(dTmr, "setup_sent", r.tmr.sent);
		dictNum(dTmr, "setup_resp_status", r.tmr.respStatus);
		dictNum(dTmr, "setup_fence", r.tmr.fenceSeen);
		dictNum(dTmr, "setup_wait_us", r.tmr.waitUs);
		dictStr(dTmr, "order", "ring,LOAD_TOC,LOAD_IP_FW(SMC),SETUP_TMR");
		// RDNA3PspLoadSmu (LOAD_IP_FW, GFX_FW_TYPE_SMU)
		dictBool(dSmu, "ok", r.smcOk);
		dictBool(dSmu, "skipped", skipped);
		dictStr(dSmu, "status", kmStatusName(r.smc.status));
		dictBool(dSmu, "sent", r.smc.sent);
		dictNum(dSmu, "resp_status", r.smc.respStatus);
		dictNum(dSmu, "fence", r.smc.fenceSeen);
		dictNum(dSmu, "fence_expected", r.smc.fenceExpected);
		dictNum(dSmu, "wait_us", r.smc.waitUs);
		dictNum(dSmu, "fw_type", kGfxFwTypeSmu);
		dictNum(dSmu, "fw_mc_addr", r.smcMc, 64);
		dictNum(dSmu, "fw_size", r.smcSize);
		dictNum(dSmu, "resp_fw_addr_lo", r.smc.respFwAddrLo);
		dictNum(dSmu, "resp_fw_addr_hi", r.smc.respFwAddrHi);
		dictNum(dSmu, "ucode_version", smc ? smc->ucodeVersion : 0);
		dictNum(dSmu, "file_crc32", smcCrc);
		dictBool(dSmu, "file_crc_ok", smcCrcOk);
	}
	setProperty("RDNA3PspRing", dRing);
	setProperty("RDNA3PspTmr", dTmr);
	setProperty("RDNA3PspLoadSmu", dSmu);
	dRing->release();
	dTmr->release();
	dSmu->release();
	if (img) IOFree(img, sizeof(psp::SosImage));
	if (smc) IOFree(smc, sizeof(smuucode::SmcImage));
	LOG("pspkm done: ring=%d toc=%d smc=%d tmr=%d (%s)", r.ringOk, r.tocOk, r.smcOk, r.tmrOk, err);
}

void RDNA3Graphics::runPsp13()
{
	OSDictionary *d = OSDictionary::withCapacity(32);
	OSArray *steps = OSArray::withCapacity(psp13::kMaxSteps);
	if (!d || !steps) {
		if (d) d->release();
		if (steps) steps->release();
		return;
	}
	const char *err = "none";
	psp::SosImage *img = nullptr;
	psp13::LoadResult res{};
	res.errorStep = -1;
	bool ok = false, coherent = false, crcOk = false, coherenceSkipped = false;
	uint32_t crc = 0, coherenceBad = 0xFFFFFFFFu;
	uint64_t fbBase = 0, fbTop = 0, mc = 0;
	psp13::Regs pr{};

	const uint8_t *fw = rdna3_psp_13_0_0_sos;
	const uint32_t fwLen = rdna3_psp_13_0_0_sos_len;

	if (bootArgFlag("-rdna3-nopsp")) {
		err = "skipped (boot-arg -rdna3-nopsp)";
		LOG("psp13: %s", err);
		goto publish;
	}
	if (!regsOk_ || !regs_ || !bar0_.map) {
		err = "no IpRegTable / BAR0";
		goto publish;
	}
	if (regs::kPspFwBufVramOffset + regs::kPspFwBufSize > bar0_.size) {
		err = "BAR0 too small for the firmware buffer";
		goto publish;
	}

	// 1. embedded firmware: build-time CRC, container parse
	crc = psp::crc32(fw, fwLen);
	crcOk = crc == rdna3_psp_13_0_0_sos_crc32;
	LOG("psp13: embedded psp_13_0_0_sos.bin %u bytes crc32 0x%08x (build 0x%08x) %s sha256 %s", fwLen, crc,
	    rdna3_psp_13_0_0_sos_crc32, crcOk ? "OK" : "MISMATCH", rdna3_psp_13_0_0_sos_sha256);
	if (!crcOk) {
		err = "embedded firmware CRC mismatch";
		goto publish;
	}
	img = static_cast<psp::SosImage *>(IOMalloc(sizeof(psp::SosImage)));
	if (!img || psp::parseSos(fw, fwLen, img) != psp::kOk) {
		err = "firmware container parse failed";
		if (img) LOG("psp13: parse: %s", psp::statusName(img->status));
		goto publish;
	}
	for (uint32_t i = 0; i < img->used; i++)
		LOG("psp13: fw component [%u] %-8s ver 0x%08x size %u file@%u", i, psp::typeName(img->comp[i].type),
		    img->comp[i].version, img->comp[i].sizeBytes, img->comp[i].fileOffset);

	// 2. registers (dynamic offsets == golden) and the write allowlist
	if (!resolveExact(*regs_, hwid::kMp0, 0, regs::kMp0C2pmsg33Local, regs::kMp0C2pmsg33Expected, &pr.c2p33) ||
	    !resolveExact(*regs_, hwid::kMp0, 0, regs::kMp0C2pmsg35Local, regs::kMp0C2pmsg35Expected, &pr.c2p35) ||
	    !resolveExact(*regs_, hwid::kMp0, 0, regs::kMp0C2pmsg36Local, regs::kMp0C2pmsg36Expected, &pr.c2p36) ||
	    !resolveExact(*regs_, hwid::kMp0, 0, regs::kMp0C2pmsg58Local, regs::kMp0C2pmsg58Expected, &pr.c2p58) ||
	    !resolveExact(*regs_, hwid::kMp0, 0, regs::kMp0C2pmsg81Local, regs::kMp0C2pmsg81Expected, &pr.c2p81) ||
	    !resolveExact(*regs_, hwid::kNbif, regs::kNbifHdpSeg, regs::kHdpMemCoherencyFlushCntlLocal,
	                  regs::kHdpMemCoherencyFlushCntlExpected, &hdpFlushDw_) ||
	    !allowWrite(pr.c2p35) || !allowWrite(pr.c2p36) || !allowWrite(hdpFlushDw_)) {
		err = "MP0/HDP offset check failed";
		goto publish;
	}

	// 3. MC address of the buffer: mmhub_v3_0_get_fb_location() -> gmc.vram_start
	fbBase = (uint64_t)(rreg32(regs::kMmhubFbLocationBaseDw) & regs::kFbLocationMask) << 24;
	fbTop = ((uint64_t)(rreg32(regs::kMmhubFbLocationTopDw) & regs::kFbLocationMask) << 24) | 0xFFFFFFull;
	mc = fbBase + regs::kPspFwBufVramOffset;
	LOG("psp13: MMHUB FB 0x%llx-0x%llx, fw buffer VRAM+0x%llx -> MC 0x%llx (C2PMSG_36 = 0x%llx)", fbBase, fbTop,
	    regs::kPspFwBufVramOffset, mc, mc >> 20);
	if (fbBase != regs::kExpectedVramStart || mc + regs::kPspFwBufSize - 1 > fbTop) {
		err = "unexpected MMHUB FB location";
		goto publish;
	}
	fbBase_ = fbBase;

	// 4. BAR0 -> VRAM coherence (pattern through BAR0 + HDP flush, read back through MM_INDEX).
	//    Skipped when the sOS is already alive (boot #2 without a GPU reset): that path writes nothing at all.
	if (rreg32(pr.c2p81) != 0) {
		coherenceSkipped = true;
		LOG("psp13: sOS already alive (C2PMSG_81 0x%08x): read-only path, no VRAM / HDP / PSP writes", rreg32(pr.c2p81));
	} else {
		coherent = bar0VramCoherent(regs::kPspFwBufVramOffset, &coherenceBad);
		LOG("psp13: BAR0/VRAM coherence at VRAM+0x%llx: %s", regs::kPspFwBufVramOffset, coherent ? "OK" : "FAILED");
		if (!coherent) {
			err = "BAR0/VRAM coherence check failed";
			goto publish;
		}
	}

	// 5. bootloader sequence
	{
		const rdna3::RegIo io = makeIo();
		const psp13::FwSink sink{this, ioStage};
		LOG("psp13: before: C2PMSG_33 0x%08x C2PMSG_35 0x%08x C2PMSG_58 0x%08x C2PMSG_81 0x%08x", rreg32(pr.c2p33),
		    rreg32(pr.c2p35), rreg32(pr.c2p58), rreg32(pr.c2p81));
		psp13::load(io, pr, *img, fw, fwLen, sink, mc, psp13::kDefaultTimeoutUs, &res);
		psp13::Step plan[psp13::kMaxSteps];
		const uint32_t n = psp13::buildPlan(*img, plan, psp13::kMaxSteps);
		for (uint32_t i = 0; i < n && i < psp13::kMaxSteps; i++) {
			const psp13::StepRecord &s = res.steps[i];
			const bool ran = (int)i < (int)res.stepsDone || (int)i == res.errorStep;
			LOG("psp13: step %u %-14s %-27s blob %-8s %s c2p35 before 0x%08x after 0x%08x wait %u us", i, plan[i].name,
			    psp13::cmdName(plan[i].cmd), psp::typeName(plan[i].blobType),
			    (int)i < (int)res.stepsDone ? "DONE" : ((int)i == res.errorStep ? "FAILED" : "not-run"),
			    s.c2p35Before, s.c2p35After, s.waitUs);
			OSDictionary *e = OSDictionary::withCapacity(8);
			if (e) {
				dictStr(e, "name", plan[i].name);
				dictNum(e, "cmd", plan[i].cmd);
				dictStr(e, "blob", psp::typeName(plan[i].blobType));
				dictNum(e, "size", img->find(plan[i].blobType) ? img->find(plan[i].blobType)->sizeBytes : 0);
				dictStr(e, "state", (int)i < (int)res.stepsDone ? "done" : (ran ? "failed" : "not-run"));
				dictNum(e, "c2p35_before", s.c2p35Before);
				dictNum(e, "c2p35_after", s.c2p35After);
				dictNum(e, "wait_us", s.waitUs);
				steps->setObject(e);
				e->release();
			}
		}
		ok = res.status == psp13::kOk && res.sosAlive != 0;
		pspSosOk_ = ok;
		pspAlreadyAlive_ = res.alreadyAlive;
		if (res.status != psp13::kOk) err = psp13::statusName(res.status);
		else if (!res.sosAlive) err = "sOS not alive";
		LOG("psp13: result %s error_step %d steps %u/%u already_alive %d C2PMSG_81 0x%08x C2PMSG_58 0x%08x "
		    "C2PMSG_35 0x%08x refused_writes %u",
		    psp13::statusName(res.status), res.errorStep, res.stepsDone, res.planSteps, res.alreadyAlive,
		    res.sosAlive, res.sosFwVersion, res.c2p35Last, refusedWrites_);
	}

publish:
	dictNum(d, "components_loaded", res.stepsDone);
	dictNum(d, "plan_steps", res.planSteps);
	dictNum(d, "c2p35_last", res.c2p35Last);
	dictNum(d, "c2p35_initial", res.c2p35Initial);
	dictNum(d, "c2p33", res.c2p33);
	dictNum(d, "c2p81_initial", res.c2p81Initial);
	dictNum(d, "c2p36_written", res.c2p36Written);
	dictNum(d, "sos_fw_version", res.sosFwVersion);
	dictNum(d, "sos_alive", res.sosAlive);
	dictBool(d, "already_alive", res.alreadyAlive);
	dictBool(d, "ok", ok);
	dictBool(d, "golden_match", ok && res.sosFwVersion == 0x00310035u);
	dictNum(d, "error_step", (uint32_t)res.errorStep);  // 0xFFFFFFFF (-1) = none
	dictStr(d, "error", err);
	dictStr(d, "status", psp13::statusName(res.status));
	dictNum(d, "fw_mc_addr", mc, 64);
	dictNum(d, "fb_base", fbBase, 64);
	dictNum(d, "fw_buf_vram_offset", regs::kPspFwBufVramOffset, 64);
	dictBool(d, "bar0_vram_coherent", coherent);
	dictBool(d, "coherence_skipped_already_alive", coherenceSkipped);
	dictNum(d, "fw_crc32", crc);
	dictBool(d, "fw_crc_ok", crcOk);
	dictNum(d, "fw_len", fwLen);
	dictNum(d, "stage_failures", stageFailures_);
	dictNum(d, "refused_writes", refusedWrites_);
	dictNum(d, "mailbox_writes", res.writes);
	d->setObject("steps", steps);
	setProperty("RDNA3Psp13", d);
	d->release();
	steps->release();
	if (img) IOFree(img, sizeof(psp::SosImage));
	LOG("psp13 done: ok=%d (%s)", ok, err);
}

// =================================================================================================================
// Phase 2.2: 64-bit MSI + IH 6.0, non-PSP firmware + AUTOLOAD_RLC, post-bringup probe
// =================================================================================================================

namespace {
const uint8_t kZero4k[4096] = {};

struct EmbeddedFw {
	const unsigned char *data;
	unsigned int len, crc;
	const char *sha;
};

void dictHex(OSDictionary *d, const char *k, uint32_t v) { dictNum(d, k, v, 32); }

uint64_t nowNs()
{
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns;
}
}  // namespace

bool RDNA3Graphics::vramZero(uint64_t off, uint32_t len)
{
	while (len) {
		const uint32_t n = len < sizeof(kZero4k) ? len : (uint32_t)sizeof(kZero4k);
		if (!vramWrite(off, kZero4k, n))
			return false;
		off += n;
		len -= n;
	}
	return true;
}

bool RDNA3Graphics::ioVramZero(void *ctx, uint64_t off, uint32_t len)
{
	return static_cast<RDNA3Graphics *>(ctx)->vramZero(off, len);
}

// Primary interrupt context: count, storm guard, then let the work loop run the action.
bool RDNA3Graphics::irqFilter(IOFilterInterruptEventSource *)
{
	OSIncrementAtomic(&irqCount_);
	if (storm_.tripped)
		return !stormHandled_;
	storm_.onIrq(nowNs());
	return true;
}

// Work loop: on a storm mask everything (IH off + event source disabled); otherwise acknowledge the ring
// (amdgpu_ih_process: rptr <- wptr). No interrupt source is enabled by this driver in Phase 2.2.
void RDNA3Graphics::irqAction(IOInterruptEventSource *, int)
{
	OSIncrementAtomic(&irqActions_);
	if (storm_.tripped) {
		if (!stormHandled_) {
			stormHandled_ = true;
			LOG("ih6: INTERRUPT STORM (> %u/s, %d total) -> IH disabled, MSI source disabled", storm_.limit, irqCount_);
			ihTeardown("storm");
			if (irqSrc_) irqSrc_->disable();
		}
		return;
	}
	if (ihEnabled_ && ihRegsOk_ && mmio_) {
		serviceRing();
		if ((irqActions_ & 1023) == 0)
			publishIhStats("periodic");
	}
}

// work loop only: classify, then acknowledge everything up to wptr
void RDNA3Graphics::serviceRing()
{
	if (!pciLinkCheck())   // task 046: a dead link reads wptr as all ones
		return;
	decodeIvs();
	const RegIo io = makeIo();
	const uint32_t n = ih6::ackAll(io, ihRegs_, regs::kIhRingSize, nullptr);
	OSAddAtomic((SInt32)n, &ivConsumed_);
}

// amdgpu_ih_decode_iv_helper(): dw0 client_id[7:0] src_id[15:8] ring_id[23:16] vmid[27:24] vmid_src[31];
// dw1/dw2 timestamp; dw3 pasid[15:0] node_id[23:16]; dw4..7 src_data. Read through MM_INDEX/MM_DATA (VRAM).
void RDNA3Graphics::decodeIvs()
{
	const uint32_t mask = regs::kIhRingSize - 1;
	const uint32_t w = rreg32(ihRegs_.rbWptr) & ih6::kRbOffsetMask & mask;
	uint32_t r = rreg32(ihRegs_.rbRptr) & ih6::kRbOffsetMask & mask;
	for (unsigned n = 0; r != w && n < 256; n++, r = (r + ih6::kIvEntrySize) & mask) {
		uint32_t dw[8];
		if (!readVramIndirect(regs::kIhRingVramOffset + r, dw, sizeof(dw))) {
			ivReadFail_++;
			return;
		}
		ivDecoded_++;
		const uint8_t client = (uint8_t)(dw[0] & 0xff), src = (uint8_t)((dw[0] >> 8) & 0xff);
		if (client == rdna3::sdma6::kIvClientGfx && src == rdna3::sdma6::kIvSrcSdmaTrap) {
			if (sdmaTrapCount_ == 0)
				memcpy(sdmaTrapIv_, dw, sizeof(dw));
			OSIncrementAtomic(&sdmaTrapCount_);
		}
		if (src == rdna3::gfx11cp::kIvSrcCpEop) {
			if (cpEopCount_ == 0)
				memcpy(cpEopIv_, dw, sizeof(dw));
			OSIncrementAtomic(&cpEopCount_);
		}
		unsigned i = 0;
		while (i < ivClassN_ && !(ivClass_[i].client == client && ivClass_[i].src == src)) i++;
		if (i == ivClassN_) {
			if (ivClassN_ >= kMaxIvClasses) {
				ivOther_++;
				continue;
			}
			ivClass_[i].client = client;
			ivClass_[i].src = src;
			memcpy(ivClass_[i].first, dw, sizeof(dw));
			ivClassN_++;
			LOG("ih6: new IV class client_id 0x%02x src_id 0x%02x: %08x %08x %08x %08x %08x %08x %08x %08x", client,
			    src, dw[0], dw[1], dw[2], dw[3], dw[4], dw[5], dw[6], dw[7]);
		}
		ivClass_[i].count++;
	}
}

IOReturn RDNA3Graphics::ihStatsAction(void *, void *, void *, void *)
{
	if (ihEnabled_ && ihRegsOk_ && mmio_)
		serviceRing();   // whatever arrived since the last interrupt action
	publishIhStats("after autoload");
	return kIOReturnSuccess;
}

void RDNA3Graphics::publishIhStats(const char *when)
{
	OSDictionary *d = OSDictionary::withCapacity(16);
	OSArray *a = OSArray::withCapacity(kMaxIvClasses);
	if (!d || !a) {
		if (d) d->release();
		if (a) a->release();
		return;
	}
	const uint64_t ns = nowNs(), dt = ihEnableNs_ && ns > ihEnableNs_ ? ns - ihEnableNs_ : 0;
	dictStr(d, "when", when);
	dictNum(d, "ms_since_ih_enable", dt / 1000000ull, 64);
	dictNum(d, "irq_count", (uint32_t)irqCount_);
	dictNum(d, "irq_actions", (uint32_t)irqActions_);
	dictNum(d, "iv_consumed", (uint32_t)ivConsumed_);
	dictNum(d, "iv_decoded", ivDecoded_);
	dictNum(d, "iv_other_classes", ivOther_);
	dictNum(d, "iv_read_fail", ivReadFail_);
	dictNum(d, "irq_per_sec_avg", dt ? (uint64_t)(uint32_t)irqCount_ * 1000000000ull / dt : 0, 64);
	dictBool(d, "storm_tripped", storm_.tripped);
	dictNum(d, "storm_max_per_sec", storm_.maxPerWindow);
	dictBool(d, "ih_enabled", ihEnabled_);
	if (mmio_ && ihRegsOk_) {
		dictNum(d, "ih_rb_rptr", rreg32(ihRegs_.rbRptr));
		dictNum(d, "ih_rb_wptr", rreg32(ihRegs_.rbWptr));
		uint32_t wb = 0;
		if (readVramIndirect(regs::kIhWptrVramOffset, &wb, 4))
			dictNum(d, "wptr_writeback", wb);
	}
	for (unsigned i = 0; i < ivClassN_; i++) {
		OSDictionary *e = OSDictionary::withCapacity(4);
		if (!e) continue;
		dictNum(e, "client_id", ivClass_[i].client);
		dictNum(e, "src_id", ivClass_[i].src);
		dictNum(e, "count", ivClass_[i].count);
		OSArray *raw = OSArray::withCapacity(8);
		if (raw) {
			for (int k = 0; k < 8; k++) {
				OSNumber *n = OSNumber::withNumber(ivClass_[i].first[k], 32);
				if (n) { raw->setObject(n); n->release(); }
			}
			e->setObject("first_iv", raw);
			raw->release();
		}
		a->setObject(e);
		e->release();
	}
	d->setObject("classes", a);
	a->release();
	setProperty("RDNA3IhIv", d);
	d->release();
}

bool RDNA3Graphics::attachMsi()
{
	if (irqSrc_)
		return true;
	// IOPCIDevice exposes INTx at index 0 and MSI at the following indices when the function is MSI capable
	for (int i = 0; i < 8; i++) {
		int type = 0;
		if (pci_->getInterruptType(i, &type) != kIOReturnSuccess)
			break;
		LOG("ih6: interrupt index %d type 0x%x%s", i, type, (type & kIOInterruptTypePCIMessaged) ? " (MSI)" : "");
		if ((type & kIOInterruptTypePCIMessaged) && msiIndex_ < 0) {
			msiIndex_ = i;
			msiType_ = type;
		}
	}
	if (msiIndex_ < 0) {
		LOG("ih6: no kIOInterruptTypePCIMessaged source");
		return false;
	}
	workLoop_ = IOWorkLoop::workLoop();
	if (!workLoop_)
		return false;
	irqSrc_ = IOFilterInterruptEventSource::filterInterruptEventSource(
	    this, OSMemberFunctionCast(IOInterruptEventAction, this, &RDNA3Graphics::irqAction),
	    OSMemberFunctionCast(IOFilterInterruptAction, this, &RDNA3Graphics::irqFilter), pci_, msiIndex_);
	if (!irqSrc_ || workLoop_->addEventSource(irqSrc_) != kIOReturnSuccess) {
		LOG("ih6: MSI event source creation/attach failed");
		if (irqSrc_) {
			irqSrc_->release();
			irqSrc_ = nullptr;
		}
		workLoop_->release();
		workLoop_ = nullptr;
		return false;
	}
	irqSrc_->enable();
	LOG("ih6: MSI attached (index %d, type 0x%x)", msiIndex_, msiType_);
	return true;
}

void RDNA3Graphics::cancelLateProbe()
{
	if (!lateTimer_)
		return;
	lateTimer_->cancelTimeout();
	if (workLoop_)
		workLoop_->removeEventSource(lateTimer_);
	lateTimer_->release();
	lateTimer_ = nullptr;
}

void RDNA3Graphics::detachMsi()
{
	cancelLateProbe();
	if (irqSrc_) {
		irqSrc_->disable();
		if (workLoop_)
			workLoop_->removeEventSource(irqSrc_);
		irqSrc_->release();
		irqSrc_ = nullptr;
	}
	if (workLoop_) {
		workLoop_->release();
		workLoop_ = nullptr;
	}
}

void RDNA3Graphics::ihTeardown(const char *why)
{
	if (!ihEnabled_ || !ihRegsOk_ || !mmio_)
		return;
	ihEnabled_ = false;
	const RegIo io = makeIo();
	ihTeardownWrites_ += ih6::disable(io, ihRegs_);
	LOG("ih6: disabled (%s): IH_RB_CNTL 0x%08x, %u writes", why, rreg32(ihRegs_.rbCntl), ihTeardownWrites_);
}

void RDNA3Graphics::snapshotPostProbe(uint32_t *out)
{
	if (!postDwOk_ && regsOk_ && regs_) {
		bool ok = true;
		for (unsigned i = 0; i < regs::kPostProbeCount; i++) {
			const regs::RegDef &d = regs::kPostProbeDefs[i];
			ok &= resolveExact(*regs_, d.hwId, d.seg, d.local, d.expectDword, &postDw_[i]);
		}
		postDwOk_ = ok;
	}
	for (unsigned i = 0; i < regs::kPostProbeCount; i++)
		out[i] = postDwOk_ ? rreg32(postDw_[i]) : 0xFFFFFFFFu;
}

void RDNA3Graphics::runIh6()
{
	OSDictionary *d = OSDictionary::withCapacity(64);
	if (!d)
		return;
	const char *err = "none";
	bool skipped = false, msi = false;
	ih6::ApertureRegs ar{};
	ih6::Aperture ap{};
	ih6::InitResult res{};
	res.status = ih6::kErrArgs;
	uint32_t chickenDw = 0, nbio1 = 0, nbio2 = 0, chicken = 0, nbioCntl = 0, nbioCntl2 = 0;
	const uint64_t ringMc = fbBase_ + regs::kIhRingVramOffset, wptrMc = fbBase_ + regs::kIhWptrVramOffset;
	const uint32_t refusedBefore = refusedWrites_;

	snapshotPostProbe(postBefore_);   // before any Phase 2.2 write
	if (bootArgFlag("-rdna3-noih")) {
		err = "skipped (boot-arg -rdna3-noih)";
		skipped = true;
		goto publish;
	}
	if (!regsOk_ || !regs_ || !fbBase_ || !hdpFlushDw_) {
		err = "skipped: no IpRegTable / fb_base / HDP flush";
		skipped = true;
		goto publish;
	}
	{
		uint32_t *f = &ihRegs_.rbCntl;   // ih6::Regs is 14 consecutive uint32_t in kIhRegDefs order
		static_assert(sizeof(ih6::Regs) == regs::kIhRegCount * sizeof(uint32_t), "ih6::Regs layout");
		bool ok = true;
		for (unsigned i = 0; i < regs::kIhRegCount; i++) {
			const regs::RegDef &rd = regs::kIhRegDefs[i];
			ok &= resolveExact(*regs_, rd.hwId, rd.seg, rd.local, rd.expectDword, &f[i]);
		}
		uint32_t *a = &ar.fbLocationBase;
		static_assert(sizeof(ih6::ApertureRegs) == regs::kMmhubApertureCount * sizeof(uint32_t), "ApertureRegs layout");
		for (unsigned i = 0; i < regs::kMmhubApertureCount; i++) {
			const regs::RegDef &rd = regs::kMmhubApertureDefs[i];
			ok &= resolveExact(*regs_, rd.hwId, rd.seg, rd.local, rd.expectDword, &a[i]);
		}
		ok &= resolveExact(*regs_, regs::kIhChicken.hwId, regs::kIhChicken.seg, regs::kIhChicken.local,
		                   regs::kIhChicken.expectDword, &chickenDw);
		ok &= resolveExact(*regs_, regs::kNbioInterruptCntl.hwId, regs::kNbioInterruptCntl.seg,
		                   regs::kNbioInterruptCntl.local, regs::kNbioInterruptCntl.expectDword, &nbio1);
		ok &= resolveExact(*regs_, regs::kNbioInterruptCntl2.hwId, regs::kNbioInterruptCntl2.seg,
		                   regs::kNbioInterruptCntl2.local, regs::kNbioInterruptCntl2.expectDword, &nbio2);
		if (!ok) {
			err = "OSSSYS / MMHUB / NBIO offset check failed";
			goto publish;
		}
		ihRegsOk_ = true;
	}
	chicken = rreg32(chickenDw);
	nbioCntl = rreg32(nbio1);
	nbioCntl2 = rreg32(nbio2);

	// amdgpu_irq_init() (request_irq) precedes ih hw_init: attach + enable the MSI source first
	msi = attachMsi();

	{
		const RegIo io = makeIo();
		ih6::readAperture(io, ar, ringMc, wptrMc + 4, &ap);
		LOG("ih6: MMHUB FB 0x%llx..0x%llx system aperture 0x%llx..0x%llx -> ring 0x%llx..0x%llx %s", ap.fbStart,
		    ap.fbEnd, ap.sysLow, ap.sysHigh, ringMc, wptrMc + 3, ap.covered ? "covered" : "NOT covered");
		if (!ap.covered) {
			err = "skipped: aperture_not_programmed";
			skipped = true;
			res.status = ih6::kErrAperture;
			goto publish;
		}
		bool ok = true;
		const uint32_t *f = &ihRegs_.rbCntl;
		for (unsigned i = 0; i < regs::kIhRegCount; i++)
			if (f[i] != ihRegs_.ihCntl)   // IH_CNTL is read only
				ok &= allowWrite(f[i]);
		if (!ok) {
			err = "write allowlist full";
			goto publish;
		}
		const ih6::Layout lay{fbBase_, regs::kIhRingVramOffset, regs::kIhRingSize, regs::kIhWptrVramOffset};
		const ih6::MemZero mz{this, ioVramZero};
		ih6::init(io, ihRegs_, lay, ap, mz, msi, &res);
		ihEnabled_ = res.status == ih6::kOk || res.status == ih6::kErrReadback;   // registers were written
		ihEnableNs_ = nowNs();
		if (res.status != ih6::kOk) {
			err = ih6::statusName(res.status);
			if (res.status == ih6::kErrReadback)
				ihTeardown("readback mismatch");
		}
		LOG("ih6: init %s: IH_RB_CNTL 0x%08x -> 0x%08x (wrote 0x%08x) RB_BASE 0x%08x/0x%x WPTR_ADDR 0x%x:%08x "
		    "DOORBELL_RPTR 0x%x IH_CNTL 0x%08x IH_CNTL2 0x%08x, %u writes, MSI %d",
		    ih6::statusName(res.status), res.rbCntlBefore, res.rbCntlAfter, res.rbCntlWritten, res.rbBaseAfter,
		    res.rbBaseHiAfter, res.wptrAddrHiAfter, res.wptrAddrLoAfter, res.doorbellRptrAfter, res.ihCntlAfter,
		    res.ihCntl2After, res.writes, msi);
	}

publish:
	dictBool(d, "ok", res.status == ih6::kOk && msi);
	dictBool(d, "skipped", skipped);
	dictStr(d, "status", ih6::statusName(res.status));
	dictStr(d, "error", err);
	dictBool(d, "msi_attached", msi);
	dictNum(d, "msi_index", (uint64_t)(int64_t)msiIndex_, 32);
	dictHex(d, "interrupt_type", (uint32_t)msiType_);
	dictBool(d, "interrupt_type_pci_messaged", (msiType_ & kIOInterruptTypePCIMessaged) != 0);
	dictBool(d, "ih_enabled", ihEnabled_);
	dictNum(d, "ring_mc_addr", ringMc, 64);
	dictNum(d, "ring_size", regs::kIhRingSize);
	dictNum(d, "wptr_mc_addr", wptrMc, 64);
	dictNum(d, "mc_space", ih6::kMcSpaceVmid0);
	dictBool(d, "aperture_covered", ap.covered);
	dictNum(d, "aperture_fb_start", ap.fbStart, 64);
	dictNum(d, "aperture_fb_end", ap.fbEnd, 64);
	dictNum(d, "aperture_sys_low", ap.sysLow, 64);
	dictNum(d, "aperture_sys_high", ap.sysHigh, 64);
	for (unsigned i = 0; i < regs::kMmhubApertureCount; i++)
		dictHex(d, regs::kMmhubApertureDefs[i].name, ap.raw[i]);
	dictHex(d, "IH_CHICKEN", chicken);
	dictHex(d, "BIF_BX0_INTERRUPT_CNTL", nbioCntl);
	dictHex(d, "BIF_BX0_INTERRUPT_CNTL2", nbioCntl2);
	dictHex(d, "ih_rb_cntl_before", res.rbCntlBefore);
	dictHex(d, "ih_rb_cntl_written", res.rbCntlWritten);
	dictHex(d, "ih_rb_cntl", res.rbCntlAfter);
	dictBool(d, "rb_enable", (res.rbCntlAfter & ih6::kRbCntlRbEnable) != 0);
	dictBool(d, "enable_intr", (res.rbCntlAfter & ih6::kRbCntlEnableIntr) != 0);
	dictBool(d, "rptr_rearm", (res.rbCntlAfter & ih6::kRbCntlRptrRearm) != 0);
	dictHex(d, "ih_rb_base", res.rbBaseAfter);
	dictHex(d, "ih_rb_base_hi", res.rbBaseHiAfter);
	dictHex(d, "ih_rb_wptr_addr_lo", res.wptrAddrLoAfter);
	dictHex(d, "ih_rb_wptr_addr_hi", res.wptrAddrHiAfter);
	dictHex(d, "ih_doorbell_rptr", res.doorbellRptrAfter);
	dictHex(d, "ih_rb_rptr", res.rptrAfter);
	dictHex(d, "ih_rb_wptr", res.wptrAfter);
	dictHex(d, "ih_cntl", res.ihCntlAfter);
	dictHex(d, "ih_cntl2", res.ihCntl2After);
	dictHex(d, "ih_storm_client_list_cntl", res.stormAfter);
	dictHex(d, "ih_int_flood_cntl", res.floodAfter);
	dictHex(d, "ih_msi_storm_ctrl", res.msiStormAfter);
	dictNum(d, "reg_writes", res.writes);
	dictNum(d, "refused_writes", refusedWrites_ - refusedBefore);
	dictNum(d, "irq_count", (uint32_t)irqCount_);
	dictBool(d, "storm_tripped", storm_.tripped);
	dictNum(d, "storm_limit_per_sec", storm_.limit);
	dictStr(d, "doorbell", "disabled (IH_DOORBELL_RPTR.ENABLE 0; NBIO doorbell untouched, answer 013 Q4)");
	setProperty("RDNA3Ih6", d);
	d->release();
	LOG("ih6 done: %s (MSI %d, enabled %d, writes %u, refused %u)", err, msi, ihEnabled_, res.writes,
	    refusedWrites_ - refusedBefore);
}

void RDNA3Graphics::runPspAutoload()
{
	OSDictionary *d = OSDictionary::withCapacity(48), *pp = OSDictionary::withCapacity(16);
	OSArray *list = OSArray::withCapacity(gfxucode::kMaxPieces);
	if (!d || !pp || !list) {
		if (d) d->release();
		if (pp) pp->release();
		if (list) list->release();
		return;
	}
	using namespace rdna3::psp13;
	const char *err = "none";
	bool skipped = false, crcOk = true, verMatch = false, bootloadDone = false;
	uint32_t pollMs = 0, cpStat = 0xFFFFFFFFu, bootload = 0xFFFFFFFFu;
	uint32_t after[32] = {};
	const uint32_t refusedBefore = refusedWrites_, vramRefusedBefore = vramWriteRefused_;
	gfxucode::AutoloadList *L = static_cast<gfxucode::AutoloadList *>(IOMalloc(sizeof(gfxucode::AutoloadList)));
	NpResult *np = static_cast<NpResult *>(IOMalloc(sizeof(NpResult)));
	NpPiece *pieces = static_cast<NpPiece *>(IOMalloc(sizeof(NpPiece) * kMaxNpPieces));
	if (L) *L = gfxucode::AutoloadList{};
	if (np) {
		*np = NpResult{};
		np->status = kKmErrArgs;
		np->failedIndex = -1;
	}
	const EmbeddedFw fw[gfxucode::kFileCount] = {
		{rdna3_fw_sdma_6_0_0, rdna3_fw_sdma_6_0_0_len, rdna3_fw_sdma_6_0_0_crc32, rdna3_fw_sdma_6_0_0_sha256},
		{rdna3_fw_gc_11_0_0_pfp, rdna3_fw_gc_11_0_0_pfp_len, rdna3_fw_gc_11_0_0_pfp_crc32, rdna3_fw_gc_11_0_0_pfp_sha256},
		{rdna3_fw_gc_11_0_0_me, rdna3_fw_gc_11_0_0_me_len, rdna3_fw_gc_11_0_0_me_crc32, rdna3_fw_gc_11_0_0_me_sha256},
		{rdna3_fw_gc_11_0_0_mec, rdna3_fw_gc_11_0_0_mec_len, rdna3_fw_gc_11_0_0_mec_crc32, rdna3_fw_gc_11_0_0_mec_sha256},
		{rdna3_fw_gc_11_0_0_mes_2, rdna3_fw_gc_11_0_0_mes_2_len, rdna3_fw_gc_11_0_0_mes_2_crc32, rdna3_fw_gc_11_0_0_mes_2_sha256},
		{rdna3_fw_gc_11_0_0_mes1, rdna3_fw_gc_11_0_0_mes1_len, rdna3_fw_gc_11_0_0_mes1_crc32, rdna3_fw_gc_11_0_0_mes1_sha256},
		{rdna3_fw_gc_11_0_0_imu, rdna3_fw_gc_11_0_0_imu_len, rdna3_fw_gc_11_0_0_imu_crc32, rdna3_fw_gc_11_0_0_imu_sha256},
		{rdna3_fw_gc_11_0_0_rlc, rdna3_fw_gc_11_0_0_rlc_len, rdna3_fw_gc_11_0_0_rlc_crc32, rdna3_fw_gc_11_0_0_rlc_sha256},
	};
	gfxucode::FileBlob blobs[gfxucode::kFileCount];

	if (!L || !np || !pieces) {
		err = "out of memory";
		goto publish;
	}
	if (bootArgFlag("-rdna3-noautoload")) {
		err = "skipped (boot-arg -rdna3-noautoload)";
		skipped = true;
		goto publish;
	}
	if (!kmTmrOk_ || !km_.created) {
		err = "skipped: PSP KM ring / TMR not set up in this boot";
		skipped = true;
		goto publish;
	}
	for (int i = 0; i < gfxucode::kFileCount; i++) {
		const uint32_t c = psp::crc32(fw[i].data, fw[i].len);
		const bool ok = c == fw[i].crc;
		crcOk &= ok;
		LOG("autoload: embedded %-20s %6u B crc32 0x%08x (build 0x%08x) %s sha256 %.16s...", gfxucode::fileName(i),
		    fw[i].len, c, fw[i].crc, ok ? "OK" : "MISMATCH", fw[i].sha);
		blobs[i] = gfxucode::FileBlob{fw[i].data, fw[i].len};
	}
	if (!crcOk) {
		err = "embedded firmware CRC mismatch";
		goto publish;
	}
	if (gfxucode::buildAutoloadList(blobs, L) != gfxucode::kOk) {
		err = "firmware parse failed";
		LOG("autoload: parse %s (%s)", gfxucode::statusName(L->status), gfxucode::fileName(L->badFile));
		goto publish;
	}
	verMatch = L->ver.sdma == regs::kGoldenSdma && L->ver.pfp == regs::kGoldenPfp && L->ver.me == regs::kGoldenMe &&
	           L->ver.mec == regs::kGoldenMec && L->ver.mes == regs::kGoldenMes && L->ver.mesKiq == regs::kGoldenMesKiq &&
	           L->ver.imu == regs::kGoldenImu && L->ver.rlc == regs::kGoldenRlc && L->ver.rlcp == regs::kGoldenRlcp &&
	           L->ver.rlcv == regs::kGoldenRlcv;
	LOG("autoload: %u pieces %u B; SDMA 0x%x PFP 0x%x ME 0x%x MEC 0x%x MES 0x%x KIQ 0x%x IMU 0x%08x RLC 0x%x P 0x%x V 0x%x "
	    "(golden %s)", L->count, L->totalBytes, L->ver.sdma, L->ver.pfp, L->ver.me, L->ver.mec, L->ver.mes,
	    L->ver.mesKiq, L->ver.imu, L->ver.rlc, L->ver.rlcp, L->ver.rlcv, verMatch ? "match" : "MISMATCH");
	for (uint32_t i = 0; i < L->count; i++) {
		const gfxucode::Piece &p = L->pieces[i];
		pieces[i] = NpPiece{fw[p.file].data + p.offset, p.size, p.fwType, p.ucodeId, p.name};
	}

	loadNonPspFw(km_, pieces, L->count, gfxucode::kIdRlcG, regs::kNpFwBufVramOffset, regs::kNpFwBufMax, np);
	npFwBufUsed_ = np->status == kKmOk ? np->fwBufUsed : 0;
	for (uint32_t i = 0; i < np->count; i++) {
		const NpRecord &r = np->rec[i];
		LOG("autoload: LOAD_IP_FW %-26s type %2u %6u B @0x%llx %s resp.status 0x%08x fence %u/%u wait %u us",
		    L->pieces[i].name, r.fwType, r.size, r.mc, kmStatusName(r.cmd.status), r.cmd.respStatus,
		    r.cmd.fenceSeen, r.cmd.fenceExpected, r.cmd.waitUs);
	}
	if (np->autoloadSent)
		LOG("autoload: AUTOLOAD_RLC %s resp.status 0x%08x fence %u/%u wait %u us", kmStatusName(np->autoload.status),
		    np->autoload.respStatus, np->autoload.fenceSeen, np->autoload.fenceExpected, np->autoload.waitUs);
	if (np->status != kKmOk) {
		err = kmStatusName(np->status);
		goto publish;
	}

	// Linux order: PSP hw_init (AUTOLOAD_RLC) -> SMU hw_init (smu_smc_hw_setup) -> GFX hw_init (wait for autoload).
	smuSetupOk_ = linkGate("SmuSetup") && runSmuSetup();
	if (linkGate("PcieFreeze"))
		runPcieFreeze();   // task 046: before anything else lets PMFW move LCLK

	// gfx_v11_0_wait_for_rlc_autoload_complete(): CP_STAT == 0 && BOOTLOAD_COMPLETE (read only, Director Q2(a))
	if (postDwOk_) {
		const uint32_t cpDw = postDw_[regs::kPpCpStat], blDw = postDw_[regs::kPpBootloadStatus];
		for (;;) {
			cpStat = rreg32(cpDw);
			bootload = rreg32(blDw);
			if (cpStat == 0 && (bootload & regs::kBootloadComplete)) {
				bootloadDone = true;
				break;
			}
			if (pollMs >= regs::kAutoloadPollMs)
				break;
			IOSleep(1);
			pollMs++;
		}
	}
	rlcBootloadDone_ = bootloadDone;
	LOG("autoload: RLC bootload %s after %u ms: CP_STAT 0x%08x RLC_RLCS_BOOTLOAD_STATUS 0x%08x",
	    bootloadDone ? "COMPLETE" : "NOT complete", pollMs, cpStat, bootload);
	if (!bootloadDone)
		err = smuSetupOk_ ? "SMU setup ok but RLC bootload not complete within 2 s"
		                  : "RLC bootload not complete within 2 s (SMU setup not done, see RDNA3SmuSetup)";

publish:
	snapshotPostProbe(after);
	{
		dictBool(d, "ok", np && np->status == kKmOk && np->autoloadOk);
		dictBool(d, "skipped", skipped);
		dictStr(d, "status", np ? kmStatusName(np->status) : "?");
		dictStr(d, "error", err);
		dictBool(d, "file_crc_ok", crcOk);
		dictBool(d, "versions_golden_match", verMatch);
		if (L) {
			dictNum(d, "piece_count", L->count);
			dictNum(d, "payload_bytes", L->totalBytes);
			dictHex(d, "ver_sdma", L->ver.sdma);
			dictHex(d, "ver_pfp", L->ver.pfp);
			dictHex(d, "ver_me", L->ver.me);
			dictHex(d, "ver_mec", L->ver.mec);
			dictHex(d, "ver_mes", L->ver.mes);
			dictHex(d, "ver_mes_kiq", L->ver.mesKiq);
			dictHex(d, "ver_imu", L->ver.imu);
			dictHex(d, "ver_rlc", L->ver.rlc);
			dictHex(d, "ver_rlcp", L->ver.rlcp);
			dictHex(d, "ver_rlcv", L->ver.rlcv);
		}
		if (np && L) {
			dictNum(d, "loaded", np->loaded);
			dictNum(d, "failed_index", (uint64_t)(int64_t)np->failedIndex, 32);
			dictStr(d, "failed_piece", np->failedIndex >= 0 && (uint32_t)np->failedIndex < L->count
			                               ? L->pieces[np->failedIndex].name : "none");
			dictNum(d, "fw_buf_mc_addr", np->fwBufMc, 64);
			dictNum(d, "fw_buf_used", np->fwBufUsed);
			for (uint32_t i = 0; i < np->count; i++) {
				const NpRecord &r = np->rec[i];
				OSDictionary *e = OSDictionary::withCapacity(10);
				if (!e) continue;
				dictStr(e, "name", L->pieces[i].name);
				dictNum(e, "ucode_id", r.ucodeId);
				dictNum(e, "fw_type", r.fwType);
				dictNum(e, "size", r.size);
				dictNum(e, "mc_addr", r.mc, 64);
				dictStr(e, "status", kmStatusName(r.cmd.status));
				dictHex(e, "resp_status", r.cmd.respStatus);
				dictNum(e, "fence", r.cmd.fenceSeen);
				dictNum(e, "wait_us", r.cmd.waitUs);
				list->setObject(e);
				e->release();
			}
			d->setObject("load_ip_fw", list);
			dictBool(d, "autoload_rlc_sent", np->autoloadSent);
			dictBool(d, "autoload_rlc_ok", np->autoloadOk);
			dictStr(d, "autoload_rlc_status", kmStatusName(np->autoload.status));
			dictHex(d, "autoload_rlc_resp_status", np->autoload.respStatus);
			dictNum(d, "autoload_rlc_fence", np->autoload.fenceSeen);
			dictNum(d, "autoload_rlc_wait_us", np->autoload.waitUs);
		}
		dictBool(d, "smu_setup_ok", smuSetupOk_);
		dictBool(d, "rlc_bootload_complete", bootloadDone);
		dictNum(d, "rlc_bootload_poll_ms", pollMs);
		dictHex(d, "cp_stat_final", cpStat);
		dictHex(d, "rlc_bootload_status_final", bootload);
		dictNum(d, "reg_writes", km_.writes);
		dictNum(d, "refused_writes", refusedWrites_ - refusedBefore);
		dictNum(d, "vram_write_refused", vramWriteRefused_ - vramRefusedBefore);

		// RDNA3PostProbe: before (start of runIh6, after Phase 2.1) vs after (end of autoload)
		OSDictionary *b = OSDictionary::withCapacity(regs::kPostProbeCount),
		             *a = OSDictionary::withCapacity(regs::kPostProbeCount);
		unsigned changed = 0, nonzeroAfter = 0;
		for (unsigned i = 0; i < regs::kPostProbeCount; i++) {
			if (b) dictHex(b, regs::kPostProbeDefs[i].name, postBefore_[i]);
			if (a) dictHex(a, regs::kPostProbeDefs[i].name, after[i]);
			changed += postBefore_[i] != after[i];
			nonzeroAfter += after[i] != 0 && after[i] != 0xFFFFFFFFu;
			LOG("postprobe: %-26s 0x%05x before 0x%08x after 0x%08x%s", regs::kPostProbeDefs[i].name,
			    postDwOk_ ? postDw_[i] : 0, postBefore_[i], after[i], postBefore_[i] != after[i] ? "  *" : "");
		}
		if (b) { pp->setObject("before", b); b->release(); }
		if (a) { pp->setObject("after", a); a->release(); }
		dictBool(pp, "offsets_ok", postDwOk_);
		dictNum(pp, "changed", changed);
		dictNum(pp, "nonzero_after", nonzeroAfter);
		dictBool(pp, "rlc_bootload_complete", bootloadDone);
		dictBool(pp, "cp_stat_idle", cpStat == 0);
		dictNum(pp, "irq_count", (uint32_t)irqCount_);
		dictNum(pp, "irq_actions", (uint32_t)irqActions_);
		dictNum(pp, "iv_consumed", (uint32_t)ivConsumed_);
		dictBool(pp, "storm_tripped", storm_.tripped);
		dictNum(pp, "storm_max_per_sec", storm_.maxPerWindow);
		dictBool(pp, "ih_enabled", ihEnabled_);
	}
	setProperty("RDNA3PspAutoload", d);
	setProperty("RDNA3PostProbe", pp);
	if (workLoop_)
		workLoop_->runAction(OSMemberFunctionCast(IOWorkLoop::Action, this, &RDNA3Graphics::ihStatsAction), this);
	// RDNA3PostProbeLate: the same registers again 10 s later (proves GC/SDMA do not power-gate back to 0)
	if (workLoop_ && !lateTimer_ && postDwOk_ && !skipped) {
		lateTimer_ = IOTimerEventSource::timerEventSource(
		    this, OSMemberFunctionCast(IOTimerEventSource::Action, this, &RDNA3Graphics::lateProbe));
		if (lateTimer_ && workLoop_->addEventSource(lateTimer_) == kIOReturnSuccess) {
			lateTimer_->setTimeoutMS(regs::kLateProbeMs);
		} else if (lateTimer_) {
			lateTimer_->release();
			lateTimer_ = nullptr;
		}
	}
	d->release();
	pp->release();
	list->release();
	LOG("autoload done: %s (loaded %u, AUTOLOAD_RLC %d, bootload %d, irq %d)", err, np ? np->loaded : 0,
	    np ? np->autoloadOk : 0, bootloadDone, irqCount_);
	if (L) IOFree(L, sizeof(gfxucode::AutoloadList));
	if (np) IOFree(np, sizeof(NpResult));
	if (pieces) IOFree(pieces, sizeof(NpPiece) * kMaxNpPieces);
}

// ---------------------------------------------------------------------------------------------------------------
// Phase 2.3: SMU 13.0.0 minimal GFX bring-up (Director answer 014: Q1(a) Q2(a) Q3(a) Q4(a) Q5(a))
// ---------------------------------------------------------------------------------------------------------------
bool RDNA3Graphics::runSmuSetup()
{
	OSDictionary *d = OSDictionary::withCapacity(40);
	OSArray *steps = OSArray::withCapacity(smu13::kMaxSetupSteps);
	if (!d || !steps) {
		if (d) d->release();
		if (steps) steps->release();
		return false;
	}
	const char *err = "none";
	bool ok = false, skipped = true, comboRead = false, gate = false;
	smu13::RuntimeDb db{}, alt{};
	db.status = alt.status = smu13::kDbErrArgs;
	smu13::SetupResult *sr = static_cast<smu13::SetupResult *>(IOMalloc(sizeof(smu13::SetupResult)));
	uint32_t combo[16] = {};
	uint64_t memMiB = 0, dbPos = 0, altPos = 0;
	const uint32_t refusedBefore = refusedWrites_, vramRefusedBefore = vramWriteRefused_;
	const uint64_t t0 = nowNs();
	if (sr) {
		*sr = smu13::SetupResult{};
		sr->status = smu13::kSetupErrArgs;
		sr->failedStep = -1;
	}

	if (!sr) {
		err = "out of memory";
		goto publish;
	}
	if (bootArgFlag("-rdna3-nosmuinit")) {
		err = "skipped (boot-arg -rdna3-nosmuinit)";
		goto publish;
	}
	if (!smuMbOk_ || !fbBase_) {
		err = "skipped: SMU version queries / FB base not ok in this boot";
		goto publish;
	}
	{
		// psp_get_runtime_db_header_pos(): adev->gmc.mc_vram_size - PSP_RUNTIME_DB_OFFSET, where gmc_v11_0_mc_init()
		// sets mc_vram_size = real_vram_size = nbio get_memsize() (RCC_CONFIG_MEMSIZE, MiB) * 1 MiB.
		memMiB = rreg32(regs::kRccConfigMemsize);
		dbPos = (memMiB << 20) - smu13::kRuntimeDbOffsetFromTop;
		const smu13::VramRead rd{this, ioVramRead};
		smu13::probeRuntimeDb(rd, dbPos, &db);
		LOG("smusetup: PSP runtime DB @VRAM 0x%llx (MEMSIZE %llu MiB - 1 MiB): %s raw %08x %08x %08x %08x cookie 0x%04x "
		    "ver 0x%04x entries %u scpm entry off 0x%x size %u -> scpm_status %u (%s)",
		    dbPos, memMiB, smu13::dbStatusName(db.status), db.raw[0], db.raw[1], db.raw[2], db.raw[3], db.cookie,
		    db.version, db.entryCount, db.entryOff, db.entrySize, db.scpmStatus, smu13::scpmName(db.scpmStatus));
		for (unsigned i = 0; i < db.entryCount && i < smu13::kRuntimeDbMaxEntries; i++)
			LOG("smusetup: runtime DB entry %u type %u", i, db.types[i]);
		if (db.status == smu13::kDbOk)
			LOG("smusetup: SCPM entry @VRAM 0x%llx: %08x %08x %08x %08x (%s); Linux psp_sw_init -> scpm_enabled = %d",
			    dbPos + db.entryOff, db.entryRaw[0], db.entryRaw[1], db.entryRaw[2], db.entryRaw[3],
			    db.entryRawOk ? "read" : "unread", smu13::linuxScpmEnabled(db));
		if (db.status != smu13::kDbOk) {
			// diagnostics only (answer 014 Q1 note): the 24 GiB - 1 MiB candidate, never used for a decision
			altPos = (24576ull << 20) - smu13::kRuntimeDbOffsetFromTop;
			smu13::probeRuntimeDb(rd, altPos, &alt);
			LOG("smusetup: diag: VRAM 0x%llx raw %08x %08x %08x %08x (%s)", altPos, alt.raw[0], alt.raw[1], alt.raw[2],
			    alt.raw[3], smu13::dbStatusName(alt.status));
			err = "skipped: PSP runtime DB / SCPM entry not found (no SMU setup message sent)";
			goto publish;
		}
		if (!smu13::scpmGateOk(db)) {
			err = "skipped: scpm_status not in {1, 0x40000000} (no SMU setup message sent, task 015 gate)";
			goto publish;
		}
		gate = true;
		if (!vramZero(regs::kSmuDriverTableVramOffset, regs::kSmuDriverTableSize) ||
		    !vramZero(regs::kSmuToolTableVramOffset, regs::kSmuToolTableSize)) {
			err = "VRAM zero-fill of the SMU tables failed (no SMU setup message sent)";
			goto publish;
		}
		skipped = false;
		const smu13::SetupPlan plan{fbBase_ + regs::kSmuDriverTableVramOffset, fbBase_ + regs::kSmuToolTableVramOffset,
		                            smu13::kDefaultTimeoutUs};
		const rdna3::RegIo io = makeIo();
		smu13::runGatedSetup(io, smuMb_, plan, db, sr);   // re-checks the gate; refused -> 0 writes
		for (unsigned i = 0; i < sr->count; i++) {
			const smu13::SetupStep &st = sr->steps[i];
			LOG("smusetup: [%2u] %-38s msg 0x%02x param 0x%08x -> %s resp 0x%x (%s) out 0x%08x pre 0x%x poll %u us", i,
			    st.name, st.msg, st.param, smu13::statusName(st.r.status), st.r.resp, smu13::respName(st.r.resp),
			    st.r.out, st.r.preResp, st.r.pollUs);
		}
		if (sr->comboTransferred)
			comboRead = readVramIndirect(regs::kSmuDriverTableVramOffset, combo, sizeof(combo));
		LOG("smusetup: COMBO_PPTABLE head %s: %08x %08x %08x %08x %08x %08x %08x %08x", comboRead ? "read" : "n/a",
		    combo[0], combo[1], combo[2], combo[3], combo[4], combo[5], combo[6], combo[7]);
		LOG("smusetup: features before 0x%016llx after 0x%016llx (golden idle 0x%016llx)", sr->featuresBefore,
		    sr->featuresAfter, regs::kGoldenSmuFeatureMask);
		ok = sr->status == smu13::kSetupOk;
		if (!ok)
			err = sr->status == smu13::kSetupErrMsg ? "SMU message failed (fail-fast, later steps not sent)"
			                                        : smu13::setupStatusName(sr->status);
	}

publish:
	dictBool(d, "ok", ok);
	dictBool(d, "skipped", skipped);
	dictStr(d, "error", err);
	dictNum(d, "memsize_mib", memMiB);
	dictNum(d, "runtime_db_vram_offset", dbPos, 64);
	dictStr(d, "runtime_db_status", smu13::dbStatusName(db.status));
	dictHex(d, "runtime_db_cookie", db.cookie);
	dictHex(d, "runtime_db_version", db.version);
	dictNum(d, "runtime_db_entries", db.entryCount);
	dictNum(d, "scpm_status", db.scpmStatus);
	dictStr(d, "scpm", db.status == smu13::kDbOk ? smu13::scpmName(db.scpmStatus) : "unknown");
	dictBool(d, "scpm_gate_passed", gate);
	dictBool(d, "linux_scpm_enabled", smu13::linuxScpmEnabled(db));
	if (db.status == smu13::kDbOk && db.entryRawOk) {
		OSArray *er = OSArray::withCapacity(4);
		if (er) {
			for (int i = 0; i < 4; i++) {
				OSNumber *n = OSNumber::withNumber(db.entryRaw[i], 32);
				if (n) { er->setObject(n); n->release(); }
			}
			d->setObject("scpm_entry_raw16", er);
			er->release();
		}
		dictNum(d, "scpm_entry_offset", db.entryOff);
		dictNum(d, "scpm_entry_size", db.entrySize);
	}
	{
		OSArray *raw = OSArray::withCapacity(4);
		if (raw) {
			for (int i = 0; i < 4; i++) {
				OSNumber *n = OSNumber::withNumber(db.raw[i], 32);
				if (n) { raw->setObject(n); n->release(); }
			}
			d->setObject("runtime_db_raw16", raw);
			raw->release();
		}
	}
	if (altPos) {
		dictNum(d, "diag_alt_vram_offset", altPos, 64);
		dictStr(d, "diag_alt_status", smu13::dbStatusName(alt.status));
		dictHex(d, "diag_alt_raw0", alt.raw[0]);
		dictHex(d, "diag_alt_raw1", alt.raw[1]);
	}
	if (sr) {
		dictStr(d, "status", smu13::setupStatusName(sr->status));
		dictNum(d, "failed_step", (uint64_t)(int64_t)sr->failedStep, 32);
		dictNum(d, "driver_table_mc_addr", fbBase_ + regs::kSmuDriverTableVramOffset, 64);
		dictNum(d, "tool_table_mc_addr", fbBase_ + regs::kSmuToolTableVramOffset, 64);
		dictNum(d, "features_before", sr->featuresBefore, 64);
		dictNum(d, "features_after", sr->featuresAfter, 64);
		dictNum(d, "golden_feature_mask", regs::kGoldenSmuFeatureMask, 64);
		dictBool(d, "features_after_eq_golden", sr->after && sr->featuresAfter == regs::kGoldenSmuFeatureMask);
		dictBool(d, "combo_pptable_transferred", sr->comboTransferred);
		dictBool(d, "features_enabled", sr->featuresEnabled);
		dictBool(d, "gfxoff_disallowed", sr->gfxOffDisallowed);
		for (unsigned i = 0; i < sr->count; i++) {
			const smu13::SetupStep &st = sr->steps[i];
			OSDictionary *e = OSDictionary::withCapacity(9);
			if (!e) continue;
			dictStr(e, "name", st.name);
			dictHex(e, "msg", st.msg);
			dictHex(e, "param", st.param);
			dictStr(e, "status", smu13::statusName(st.r.status));
			dictHex(e, "resp", st.r.resp);
			dictStr(e, "resp_name", smu13::respName(st.r.resp));
			dictHex(e, "out", st.r.out);
			dictHex(e, "pre_resp", st.r.preResp);
			dictNum(e, "elapsed_us", st.r.pollUs);
			steps->setObject(e);
			e->release();
		}
		uint32_t w = 0;
		for (unsigned i = 0; i < sr->count; i++) w += sr->steps[i].r.writes;
		dictNum(d, "mailbox_writes", w);
	}
	d->setObject("messages", steps);
	if (comboRead) {
		OSArray *h = OSArray::withCapacity(16);
		if (h) {
			for (int i = 0; i < 16; i++) {
				OSNumber *n = OSNumber::withNumber(combo[i], 32);
				if (n) { h->setObject(n); n->release(); }
			}
			d->setObject("combo_pptable_head64", h);
			h->release();
		}
	}
	dictNum(d, "refused_writes", refusedWrites_ - refusedBefore);
	dictNum(d, "vram_write_refused", vramWriteRefused_ - vramRefusedBefore);
	dictNum(d, "elapsed_us", (nowNs() - t0) / 1000, 64);
	setProperty("RDNA3SmuSetup", d);
	steps->release();
	d->release();
	LOG("smusetup done: ok=%d skipped=%d (%s), %u messages", ok, skipped, err, sr ? sr->count : 0);
	if (sr) IOFree(sr, sizeof(smu13::SetupResult));
	return ok;
}

// ---------------------------------------------------------------------------------------------------------------
// Phase 2.4: GFXHUB 3.0 VMID0 aperture + SDMA 6.0 SDMA0 queue 0 self-test (Director answer 016: Q1-Q5 (a))
//   RDNA3Gfxhub: always dumped; written only if the system aperture does not already cover the FB (subset).
//   RDNA3Sdma6: resume -> Step A NOP + FENCE(0xCAFE0001) -> Step B COPY 64 KiB + FENCE(0xCAFE0002) + TRAP(0x0EEF0002).
//   GCVM_L2_PROTECTION_FAULT_STATUS must be 0 before and after each submission. On a Step A failure the queue is
//   halted (Director 016 Q3 note) and RPTR / WPTR / STATUS_REG / fault status are captured.
void RDNA3Graphics::runSdma6()
{
	OSDictionary *d = OSDictionary::withCapacity(64), *g = OSDictionary::withCapacity(48);
	if (!d || !g) {
		if (d) d->release();
		if (g) g->release();
		return;
	}
	const char *err = "none";
	bool skipped = false, ok = false;
	const uint32_t refusedBefore = refusedWrites_, vramRefusedBefore = vramWriteRefused_;
	gfxhub3::Regs hr{};
	gfxhub3::ProgramResult hp{};
	hp.status = gfxhub3::kErrArgs;
	bool hubOk = false, regionCovered = false;
	sdma6::ResumeResult rr{};
	rr.status = sdma6::kErrArgs;
	uint32_t faultDw = 0, faultBefore = 0, faultAfterA = 0, faultAfterB = 0;
	bool nopOk = false, copyOk = false, trapOk = false, dstZeroOk = false, srcReadOk = false, haltedOnFail = false;
	uint32_t nopVal = 0, nopWait = 0, copyVal = 0, copyWait = 0, crcSrc = 0, crcDst = 0, crcSrcVram = 0;
	uint32_t mismatch = 0, firstBad = 0xFFFFFFFFu, dstNonZero = 0, trapWaitMs = 0;
	SInt32 trapBefore = 0, trapAfter = 0;
	uint64_t rptrBefore = 0, rptrAfterA = 0, rptrAfter = 0, wptrAfter = 0, rptrWbA = 0, rptrWbB = 0;
	uint32_t wbPollsA = 0, wbPollsB = 0;   // task 032: extra RPTR write-back polls after each fence
	uint32_t statusAfter = 0, statusFinal = 0;
	int stA = sdma6::kErrArgs, stB = sdma6::kErrArgs;
	uint32_t *buf = nullptr;
	const uint32_t bufDw = regs::kSdmaBufSize / 4;
	const uint64_t t0 = nowNs();

	if (bootArgFlag("-rdna3-nosdma")) {
		err = "skipped (boot-arg -rdna3-nosdma)";
		skipped = true;
		goto publish;
	}
	if (!regsOk_ || !regs_ || !fbBase_ || !hdpFlushDw_ || !mmio_) {
		err = "skipped: no IpRegTable / fb_base / HDP flush";
		skipped = true;
		goto publish;
	}
	if (!rlcBootloadDone_) {
		err = "skipped: RLC bootload not complete";
		skipped = true;
		goto publish;
	}
	{
		bool rok = true;
		uint32_t *f = &hr.fbLocationBase;
		static_assert(sizeof(gfxhub3::Regs) == regs::kGfxhubRegCount * sizeof(uint32_t), "gfxhub3::Regs layout");
		for (unsigned i = 0; i < regs::kGfxhubRegCount; i++) {
			const regs::RegDef &rd = regs::kGfxhubRegDefs[i];
			rok &= resolveExact(*regs_, rd.hwId, rd.seg, rd.local, rd.expectDword, &f[i]);
		}
		uint32_t *q = &sdmaQ_.r.rbCntl;
		static_assert(sizeof(sdma6::Regs) == regs::kSdma0RegCount * sizeof(uint32_t), "sdma6::Regs layout");
		for (unsigned i = 0; i < regs::kSdma0RegCount; i++) {
			const regs::RegDef &rd = regs::kSdma0RegDefs[i];
			rok &= resolveExact(*regs_, rd.hwId, rd.seg, rd.local, rd.expectDword, &q[i]);
		}
		if (!rok) {
			err = "GC / SDMA0 offset check failed";
			goto publish;
		}
		faultDw = hr.faultStatus;
	}
	{
		const RegIo io = makeIo();
		gfxhub3::State st{};
		gfxhub3::dump(io, hr, &st);
		LOG("gfxhub3: FB 0x%llx..0x%llx (offset 0x%llx) sys aperture 0x%llx..0x%llx L1_TLB 0x%08x CONTEXT0 0x%08x -> %s",
		    st.fbStart, st.fbEnd, st.fbOffset, st.sysLow, st.sysHigh, st.raw[gfxhub3::kIdxTlb],
		    st.raw[gfxhub3::kIdxCtx0Cntl], st.covered ? "covered" : "NOT covered");
		if (!st.fbValid || st.fbStart != fbBase_) {
			err = "GC FB location != MMHUB fb_base";
			hp.before = st;
			hp.after = st;
			goto publish;
		}
		if (!st.covered)
			for (unsigned i : regs::kGfxhubWritable)
				allowWrite(regs::kGfxhubRegDefs[i].expectDword);
		gfxhub3::ensureAperture(io, hr, fbBase_ + regs::kSdmaScratchVramOffset, &hp);
		hubOk = hp.status == gfxhub3::kOk || hp.status == gfxhub3::kProgrammed;
		regionCovered = hubOk && gfxhub3::rangeCovered(hp.after, fbBase_ + regs::kSdmaRegionVramOffset,
		                                               fbBase_ + regs::kSdmaRegionEnd);
		LOG("gfxhub3: %s (%u writes), SDMA region %s", gfxhub3::statusName(hp.status), hp.writes,
		    regionCovered ? "covered" : "NOT covered");
		if (!regionCovered) {
			err = "GFXHUB aperture does not cover the SDMA region";
			goto publish;
		}
	}
	faultBefore = rreg32(faultDw);
	if (faultBefore) {
		err = "GCVM_L2_PROTECTION_FAULT_STATUS != 0 before any submission";
		goto publish;
	}

	// ---- queue bring-up ----
	for (unsigned i = 0; i < regs::kSdma0RegCount; i++)
		if (i != regs::kSdma0ReadOnlyIdx)
			allowWrite(regs::kSdma0RegDefs[i].expectDword);
	sdmaQ_.io = makeIo();
	sdmaQ_.l.fbBase = fbBase_;
	sdmaQ_.l.ringOff = regs::kSdmaRingVramOffset;
	sdmaQ_.l.ringSize = regs::kSdmaRingSize;
	sdmaQ_.l.rptrWbOff = regs::kSdmaRptrWbVramOffset;
	sdmaQ_.l.wptrShadowOff = regs::kSdmaWptrShadowVramOffset;
	sdmaQ_.l.winLo = regs::kSdmaRegionVramOffset;
	sdmaQ_.l.winHi = regs::kSdmaRegionEnd;
	sdmaQ_.l.tmrLo = regs::kTmrVramOffset;
	sdmaQ_.l.tmrHi = regs::kTmrVramOffset + regs::kTmrMax;
	sdmaQ_.m = sdma6::Mem{this, ioVramWrite, ioVramRead, ioVramZero};
	sdmaQ_.ctxEmpty = true;   // task 026 answer 5 R-CG1: sdma_v6_0_ctxempty_int_enable(true) on both engines
	if (!vramZero(regs::kSdmaFenceVramOffset, 0x1000) || !vramZero(regs::kSdmaScratchVramOffset, 0x1000)) {
		err = "fence / scratch zero-fill failed";
		goto publish;
	}
	sdma6::resume(sdmaQ_, &rr);
	LOG("sdma6: resume %s (%u writes) F32_CNTL 0x%08x -> 0x%08x RB_CNTL 0x%08x -> 0x%08x CNTL 0x%08x STATUS 0x%08x",
	    sdma6::statusName(rr.status), rr.writes, rr.f32Before, rr.f32After, rr.rbCntlBefore, rr.rbCntlAfter,
	    rr.cntlAfter, rr.statusAfter);
	if (rr.status != sdma6::kOk) {
		err = "SDMA0 queue resume failed";
		sdma6::stop(sdmaQ_);
		haltedOnFail = true;
		goto publish;
	}

	// ---- Step A: NOP + FENCE ----
	{
		uint32_t pk[16], n = 0;
		int bst = sdma6::kOk;
		pk[n++] = sdma6::nopHeader(0);
		n += sdma6::buildFence(sdmaQ_.l, pk + n, fbBase_ + regs::kSdmaFenceVramOffset, regs::kSdmaFenceNop, &bst);
		rptrBefore = sdma6::readRptrReg(sdmaQ_);
		sdma6::SubmitInfo si{};
		stA = bst != sdma6::kOk ? bst : sdma6::submit(sdmaQ_, pk, n, &si);
		if (stA == sdma6::kOk)
			stA = sdma6::pollDword(sdmaQ_, regs::kSdmaFenceVramOffset, regs::kSdmaFenceNop, regs::kSdmaFenceTimeoutUs,
			                       &nopVal, &nopWait);
		// task 032: the fence can land one write-back tick before the RPTR write-back (live: wb 0x28 vs WPTR 0x40)
		if (stA == sdma6::kOk && nopVal == regs::kSdmaFenceNop)
			sdma6::waitRptrWb(sdmaQ_, sdmaQ_.wptr, &rptrWbA, &wbPollsA);
		else
			sdma6::readRptrWb(sdmaQ_, &rptrWbA);
		rptrAfterA = sdma6::readRptrReg(sdmaQ_);
		faultAfterA = rreg32(faultDw);
		if (wbPollsA)
			LOG("sdma6: step A RPTR write-back reached WPTR 0x%llx after %u extra polls (%u us)", sdmaQ_.wptr,
			    wbPollsA, wbPollsA * sdma6::kRptrWbPollUs);
		// sdma_v6_0_ring_get_rptr(): the u64 write-back (bytes >> 2) must reach the committed wptr
		nopOk = stA == sdma6::kOk && nopVal == regs::kSdmaFenceNop && rptrWbA == sdmaQ_.wptr &&
		        rptrAfterA > rptrBefore && faultAfterA == 0;
		LOG("sdma6: step A %s fence 0x%08x after %u us, RPTR 0x%llx -> 0x%llx (wb dw %llu) WPTR 0x%llx STATUS 0x%08x "
		    "fault 0x%08x", sdma6::statusName(stA), nopVal, nopWait, rptrBefore, rptrAfterA, rptrWbA,
		    sdma6::readWptrReg(sdmaQ_), rreg32(sdmaQ_.r.statusReg), faultAfterA);
		if (!nopOk) {
			err = stA != sdma6::kOk ? "step A: NOP+FENCE not completed (MMIO WPTR not consumed?)"
			                        : "step A: RPTR not advanced or VM fault";
			statusAfter = rreg32(sdmaQ_.r.statusReg);
			wptrAfter = sdma6::readWptrReg(sdmaQ_);
			sdma6::stop(sdmaQ_);
			haltedOnFail = true;
			goto publish;
		}
	}

	// ---- Step B: COPY 64 KiB + FENCE + TRAP ----
	buf = static_cast<uint32_t *>(IOMalloc(regs::kSdmaBufSize));
	if (!buf) {
		err = "IOMalloc(64 KiB) failed";
		goto publish;
	}
	for (uint32_t i = 0; i < bufDw; i++) buf[i] = sdma6::testPattern(i);
	crcSrc = psp::crc32(reinterpret_cast<const uint8_t *>(buf), regs::kSdmaBufSize);
	if (!vramWrite(regs::kSdmaSrcVramOffset, buf, regs::kSdmaBufSize) ||
	    !vramZero(regs::kSdmaDstVramOffset, regs::kSdmaBufSize)) {
		err = "src fill / dst zero failed";
		goto publish;
	}
	// verify through MM_INDEX/MM_DATA: src == pattern, dst all zero (both after the HDP flush)
	if (readVramIndirect(regs::kSdmaSrcVramOffset, buf, regs::kSdmaBufSize)) {
		crcSrcVram = psp::crc32(reinterpret_cast<const uint8_t *>(buf), regs::kSdmaBufSize);
		srcReadOk = crcSrcVram == crcSrc;
	}
	if (readVramIndirect(regs::kSdmaDstVramOffset, buf, regs::kSdmaBufSize)) {
		for (uint32_t i = 0; i < bufDw; i++) dstNonZero += buf[i] != 0;
		dstZeroOk = dstNonZero == 0;
	}
	if (!srcReadOk || !dstZeroOk) {
		err = "src / dst VRAM pre-check failed";
		goto publish;
	}
	{
		uint32_t pk[16], n = 0;
		int bst = sdma6::kOk, b2 = sdma6::kOk;
		n += sdma6::buildCopyLinear(sdmaQ_.l, pk + n, fbBase_ + regs::kSdmaSrcVramOffset,
		                            fbBase_ + regs::kSdmaDstVramOffset, regs::kSdmaBufSize, &bst);
		n += sdma6::buildFence(sdmaQ_.l, pk + n, fbBase_ + regs::kSdmaFenceVramOffset, regs::kSdmaFenceCopy, &b2);
		n += sdma6::buildTrap(pk + n, regs::kSdmaTrapCtx);
		trapBefore = sdmaTrapCount_;
		sdma6::SubmitInfo si{};
		stB = bst != sdma6::kOk ? bst : b2 != sdma6::kOk ? b2 : sdma6::submit(sdmaQ_, pk, n, &si);
		if (stB == sdma6::kOk)
			stB = sdma6::pollDword(sdmaQ_, regs::kSdmaFenceVramOffset, regs::kSdmaFenceCopy, regs::kSdmaFenceTimeoutUs,
			                       &copyVal, &copyWait);
		copyOk = stB == sdma6::kOk && copyVal == regs::kSdmaFenceCopy;
		// MSI -> work loop -> decodeIvs(): wait up to 100 ms for the trap IV
		while (copyOk && sdmaTrapCount_ == trapBefore && trapWaitMs < regs::kSdmaTrapWaitMs) {
			IOSleep(1);
			trapWaitMs++;
		}
		trapAfter = sdmaTrapCount_;
		trapOk = trapAfter > trapBefore;
		faultAfterB = rreg32(faultDw);
	}
	if (readVramIndirect(regs::kSdmaDstVramOffset, buf, regs::kSdmaBufSize)) {
		for (uint32_t i = 0; i < bufDw; i++) {
			if (buf[i] != sdma6::testPattern(i)) {
				if (!mismatch) firstBad = i;
				mismatch++;
			}
		}
		crcDst = psp::crc32(reinterpret_cast<const uint8_t *>(buf), regs::kSdmaBufSize);
	} else {
		mismatch = bufDw;
	}
	if (copyOk)
		sdma6::waitRptrWb(sdmaQ_, sdmaQ_.wptr, &rptrWbB, &wbPollsB);   // task 032: the same race as step A
	else
		sdma6::readRptrWb(sdmaQ_, &rptrWbB);
	if (wbPollsB)
		LOG("sdma6: step B RPTR write-back reached WPTR 0x%llx after %u extra polls (%u us)", sdmaQ_.wptr, wbPollsB,
		    wbPollsB * sdma6::kRptrWbPollUs);
	rptrAfter = sdma6::readRptrReg(sdmaQ_);
	wptrAfter = sdma6::readWptrReg(sdmaQ_);
	statusAfter = rreg32(sdmaQ_.r.statusReg);
	LOG("sdma6: step B %s fence 0x%08x after %u us, %u mismatched dwords (first %u), crc src 0x%08x dst 0x%08x, trap "
	    "%d -> %d after %u ms, RPTR 0x%llx WPTR 0x%llx STATUS 0x%08x fault 0x%08x",
	    sdma6::statusName(stB), copyVal, copyWait, mismatch, firstBad, crcSrc, crcDst, (int)trapBefore,
	    (int)trapAfter, trapWaitMs, rptrAfter, wptrAfter, statusAfter, faultAfterB);
	ok = nopOk && copyOk && mismatch == 0 && crcDst == crcSrc && trapOk && faultAfterB == 0 && rptrWbB == sdmaQ_.wptr;
	if (!ok)
		err = !copyOk ? "step B: COPY fence not seen" : mismatch ? "step B: dst != src"
		      : !trapOk ? "step B: no SDMA trap IV within 100 ms" : faultAfterB ? "step B: VM protection fault"
		                                                                       : "step B: rptr write-back != wptr";

publish:
	if (buf) IOFree(buf, regs::kSdmaBufSize);
	statusFinal = sdmaQ_.r.statusReg && mmio_ ? rreg32(sdmaQ_.r.statusReg) : 0;
	// RDNA3Gfxhub
	dictBool(g, "ok", hubOk && regionCovered);
	dictStr(g, "status", gfxhub3::statusName(hp.status));
	dictBool(g, "already_covered", hp.status == gfxhub3::kOk);
	dictBool(g, "programmed", hp.status == gfxhub3::kProgrammed);
	dictBool(g, "sdma_region_covered", regionCovered);
	dictNum(g, "writes", hp.writes);
	dictNum(g, "fb_start", hp.before.fbStart, 64);
	dictNum(g, "fb_end", hp.before.fbEnd, 64);
	dictNum(g, "fb_offset", hp.before.fbOffset, 64);
	dictNum(g, "sys_aperture_low", hp.before.sysLow, 64);
	dictNum(g, "sys_aperture_high", hp.before.sysHigh, 64);
	dictNum(g, "default_page_pa", hp.before.defaultPa, 64);
	dictBool(g, "l1_tlb_enabled", hp.before.l1TlbEnabled);
	dictNum(g, "system_access_mode", hp.before.systemAccessMode);
	dictBool(g, "context0_enabled", hp.before.ctx0Enabled);
	{
		OSDictionary *b = OSDictionary::withCapacity(regs::kGfxhubRegCount),
		             *a = OSDictionary::withCapacity(regs::kGfxhubRegCount);
		for (unsigned i = 0; i < regs::kGfxhubRegCount; i++) {
			if (b) dictHex(b, regs::kGfxhubRegDefs[i].name, hp.before.raw[i]);
			if (a) dictHex(a, regs::kGfxhubRegDefs[i].name, hp.after.raw[i]);
		}
		if (b) { g->setObject("before", b); b->release(); }
		if (a) { g->setObject("after", a); a->release(); }
	}
	// RDNA3Sdma6
	dictBool(d, "ok", ok);
	dictBool(d, "skipped", skipped);
	dictStr(d, "error", err);
	dictStr(d, "resume_status", sdma6::statusName(rr.status));
	dictNum(d, "resume_writes", rr.writes);
	dictHex(d, "f32_cntl_before", rr.f32Before);
	dictHex(d, "f32_cntl_after", rr.f32After);
	dictHex(d, "rb_cntl_before", rr.rbCntlBefore);
	dictHex(d, "rb_cntl_after", rr.rbCntlAfter);
	dictHex(d, "rb_base_after", rr.rbBaseAfter);
	dictHex(d, "ib_cntl_after", rr.ibCntlAfter);
	dictHex(d, "doorbell_after", rr.doorbellAfter);
	dictHex(d, "cntl_after", rr.cntlAfter);
	dictHex(d, "utcl1_cntl_after", rr.utcl1CntlAfter);
	dictHex(d, "utcl1_page_after", rr.utcl1PageAfter);
	dictHex(d, "status_before", rr.statusBefore);
	dictHex(d, "status_after_resume", rr.statusAfter);
	dictBool(d, "nop_fence_ok", nopOk);
	dictStr(d, "nop_status", sdma6::statusName(stA));
	dictHex(d, "nop_fence_val", nopVal);
	dictNum(d, "nop_wait_us", nopWait);
	dictNum(d, "copy_bytes", regs::kSdmaBufSize);
	dictBool(d, "copy_fence_ok", copyOk);
	dictStr(d, "copy_status", sdma6::statusName(stB));
	dictHex(d, "copy_fence_val", copyVal);
	dictNum(d, "copy_wait_us", copyWait);
	dictHex(d, "copy_crc_src", crcSrc);
	dictHex(d, "copy_crc_src_vram", crcSrcVram);
	dictHex(d, "copy_crc_dst", crcDst);
	dictNum(d, "copy_mismatch_dwords", mismatch);
	dictNum(d, "copy_first_mismatch", firstBad);
	dictBool(d, "dst_zero_before", dstZeroOk);
	dictBool(d, "trap_irq_received", trapOk);
	dictNum(d, "trap_irq_count", (uint32_t)(trapAfter - trapBefore));
	dictNum(d, "trap_wait_ms", trapWaitMs);
	dictHex(d, "trap_iv_client_id", sdmaTrapIv_[0] & 0xff);
	dictHex(d, "trap_iv_src_id", (sdmaTrapIv_[0] >> 8) & 0xff);
	dictHex(d, "trap_iv_ring_id", (sdmaTrapIv_[0] >> 16) & 0xff);
	dictHex(d, "trap_iv_src_data0", sdmaTrapIv_[4]);
	dictHex(d, "trap_int_ctx_sent", regs::kSdmaTrapCtx);
	dictNum(d, "rptr_before", rptrBefore, 64);
	dictNum(d, "rptr_after_nop", rptrAfterA, 64);
	dictNum(d, "rptr_after", rptrAfter, 64);
	dictNum(d, "wptr_after", wptrAfter, 64);
	dictNum(d, "rptr_wb_dw_after_nop", rptrWbA, 64);
	dictNum(d, "rptr_wb_dw_after", rptrWbB, 64);
	dictNum(d, "rptr_wb_polls_nop", wbPollsA, 32);   // task 032: extra 10 us polls before the write-back reached WPTR
	dictNum(d, "rptr_wb_polls_copy", wbPollsB, 32);
	dictNum(d, "wptr_dw", sdmaQ_.wptr, 64);
	dictHex(d, "status_after", statusAfter);
	dictHex(d, "status_final", statusFinal);
	dictHex(d, "vm_fault_status_before", faultBefore);
	dictHex(d, "vm_fault_status_after_nop", faultAfterA);
	dictHex(d, "vm_fault_status_after_copy", faultAfterB);
	dictBool(d, "doorbell_used", false);
	dictBool(d, "queue_running", sdmaQ_.running);
	dictBool(d, "halted_on_failure", haltedOnFail);
	dictNum(d, "reg_writes", sdmaQ_.writes);
	dictNum(d, "refused_writes", refusedWrites_ - refusedBefore);
	dictNum(d, "vram_write_refused", vramWriteRefused_ - vramRefusedBefore);
	dictNum(d, "elapsed_us", (nowNs() - t0) / 1000, 64);
	setProperty("RDNA3Gfxhub", g);
	setProperty("RDNA3Sdma6", d);
	g->release();
	d->release();
	LOG("sdma6 done: ok=%d skipped=%d (%s)", ok, skipped, err);
}

void RDNA3Graphics::lateProbe(IOTimerEventSource *)
{
	if (!linkGate("postprobe+10s"))
		return;
	OSDictionary *d = OSDictionary::withCapacity(24), *v = OSDictionary::withCapacity(regs::kPostProbeCount);
	if (!d || !v) {
		if (d) d->release();
		if (v) v->release();
		return;
	}
	uint32_t now[32] = {};
	snapshotPostProbe(now);
	unsigned nonzero = 0;
	for (unsigned i = 0; i < regs::kPostProbeCount; i++) {
		dictHex(v, regs::kPostProbeDefs[i].name, now[i]);
		nonzero += now[i] != 0 && now[i] != 0xFFFFFFFFu;
		LOG("postprobe+%us: %-26s 0x%08x", regs::kLateProbeMs / 1000, regs::kPostProbeDefs[i].name, now[i]);
	}
	const uint32_t cp = now[regs::kPpCpStat], bl = now[regs::kPpBootloadStatus];
	d->setObject("regs", v);
	v->release();
	dictNum(d, "ms_after_autoload", regs::kLateProbeMs);
	dictNum(d, "nonzero", nonzero);
	dictBool(d, "rlc_bootload_complete", cp != 0xFFFFFFFFu && (bl & regs::kBootloadComplete));
	dictBool(d, "cp_stat_idle", cp == 0);
	dictBool(d, "smu_setup_ok", smuSetupOk_);
	if (cpRegsOk_) {
		// Phase 2.5: CP / MES still alive 10 s after bring-up (read only)
		OSDictionary *c = OSDictionary::withCapacity(12);
		if (c) {
			const rdna3::gfx11cp::Regs &r = cp_.r;
			const uint32_t me = rreg32(r.cpMeCntl), mec = rreg32(r.cpMecRs64Cntl), mes = rreg32(r.cpMesCntl);
			dictHex(c, "CP_STAT", rreg32(r.cpStat));
			dictHex(c, "CP_ME_CNTL", me);
			dictHex(c, "CP_MEC_RS64_CNTL", mec);
			dictHex(c, "CP_MES_CNTL", mes);
			dictHex(c, "GRBM_STATUS", rreg32(r.grbmStatus));
			dictHex(c, "CP_CPC_STATUS", rreg32(r.cpcStatus));
			dictHex(c, "CP_CPF_STATUS", rreg32(r.cpfStatus));
			dictHex(c, "RLC_STAT", rreg32(r.rlcStat));
			dictHex(c, "SCRATCH_REG0", rreg32(r.scratch0));
			dictHex(c, "SCRATCH_REG1", rreg32(r.scratch1));
			dictHex(c, "GCVM_L2_PROTECTION_FAULT_STATUS", rreg32(r.vmFaultStatus));
			dictBool(c, "unhalted_as_left", cpGfxOn_ == ((me & rdna3::gfx11cp::kMeCntlMeHalt) == 0) &&
			                                    cpComputeOn_ == ((mec & rdna3::gfx11cp::kMecPipeActive) != 0));
			d->setObject("cp", c);
			c->release();
			LOG("postprobe+%us: CP_STAT 0x%08x ME 0x%08x MEC 0x%08x MES 0x%08x fault 0x%08x", regs::kLateProbeMs / 1000,
			    rreg32(r.cpStat), me, mec, mes, rreg32(r.vmFaultStatus));
		}
	}
	setProperty("RDNA3PostProbeLate", d);
	d->release();
	uvmPublish("late +10 s");
	if (ihEnabled_ && ihRegsOk_ && mmio_)
		serviceRing();
	publishIhStats("late +10 s");
}

// ---------------------------------------------------------------------------------------------------------------
// Phase 2.5 (answer 017): RS64 CP + doorbells + MES 11 + legacy KIQ / KCQ / KGQ
// ---------------------------------------------------------------------------------------------------------------

// amdgpu_device_indirect_wreg(): index <- addr, read back index, data <- value, read back data (under the lock).
// Only the two S2A doorbell entries of nbio_v4_3_gc_doorbell_init() are accepted (answer 017 Q2).
bool RDNA3Graphics::wreg32Smn(uint32_t smnByteAddr, uint32_t v)
{
	if (!nbio43db::smnWriteAllowed(smnByteAddr) || !rsmuIndexDw_ || !regInRange(rsmuIndexDw_) ||
	    !regInRange(rsmuDataDw_)) {
		smnRefused_++;
		LOG("SMN WRITE REFUSED: 0x%08x <- 0x%08x", smnByteAddr, v);
		return false;
	}
	IOLockLock(mmioIdxLock_);
	wreg32(rsmuIndexDw_, smnByteAddr);
	(void)rreg32(rsmuIndexDw_);
	wreg32(rsmuDataDw_, v);
	(void)rreg32(rsmuDataDw_);
	IOLockUnlock(mmioIdxLock_);
	smnWrites_++;
	return !pciLinkDead();
}

// WDOORBELL64(): WC barrier + HDP flush (ring / shadow already written through BAR0), 64-bit BAR2 store, sfence.
bool RDNA3Graphics::doorbellWrite(uint32_t byteOff, uint64_t v)
{
	const int st = nbio43db::checkDoorbell(byteOff, bar2_.map ? bar2_.size : 0);
	if (st != nbio43db::kDbOk || !bar2_.map || !cpDbAperOn_) {
		dbRefused_++;
		LOG("DOORBELL REFUSED: 0x%x <- 0x%llx (%s, aperture %d)", byteOff, v, nbio43db::dbStatusName(st), cpDbAperOn_);
		return false;
	}
	wcFence();
	hdpFlush();   // ends with a register read: a lost link is latched here, before the store
	if (pciLinkDead())
		return false;
	volatile uint64_t *p = reinterpret_cast<volatile uint64_t *>(bar2_.map->getVirtualAddress() + byteOff);
	*p = v;
	__asm__ volatile("sfence" ::: "memory");
	dbWrites_++;
	return true;
}

bool RDNA3Graphics::ioDoorbell(void *ctx, uint32_t byteOff, uint64_t v)
{
	return static_cast<RDNA3Graphics *>(ctx)->doorbellWrite(byteOff, v);
}

bool RDNA3Graphics::ioCpVramWrite(void *ctx, uint64_t off, const void *src, uint32_t len)
{
	RDNA3Graphics *self = static_cast<RDNA3Graphics *>(ctx);
	if (!cplayout::inArena(off, len)) {
		self->cpVramRefused_++;
		LOG("CP VRAM WRITE REFUSED (outside the arena): off 0x%llx len 0x%x", off, len);
		return false;
	}
	return self->vramWrite(off, src, len);
}

// task 039: the same checks, no HDP flush and no read-back; commit() flushes (Mem::flush), then the doorbell does
bool RDNA3Graphics::ioCpVramWriteFast(void *ctx, uint64_t off, const void *src, uint32_t len)
{
	RDNA3Graphics *self = static_cast<RDNA3Graphics *>(ctx);
	if (!cplayout::inArena(off, len)) {
		self->cpVramRefused_++;
		LOG("CP VRAM WRITE REFUSED (outside the arena): off 0x%llx len 0x%x", off, len);
		return false;
	}
	return self->vramWrite(off, src, len, false);
}

void RDNA3Graphics::ioHdpFlush(void *ctx) { static_cast<RDNA3Graphics *>(ctx)->hdpFlush(); }

bool RDNA3Graphics::ioCpVramZero(void *ctx, uint64_t off, uint32_t len)
{
	RDNA3Graphics *self = static_cast<RDNA3Graphics *>(ctx);
	if (!cplayout::inArena(off, len)) {
		self->cpVramRefused_++;
		return false;
	}
	return self->vramZero(off, len);
}

rdna3::gfx11cp::Mem RDNA3Graphics::cpMem() { return gfx11cp::Mem{this, ioCpVramWrite, ioVramRead, ioCpVramZero, ioDoorbell}; }
rdna3::gfx11cp::Mem RDNA3Graphics::uvmMem()
{
	return ringVerify_ ? cpMem()
	                   : gfx11cp::Mem{this, ioCpVramWriteFast, ioVramRead, ioCpVramZero, ioDoorbell, ioHdpFlush};
}

uint32_t RDNA3Graphics::cpRlcSample(OSDictionary *d, const char *checkpoint)
{
	const uint32_t v = cp_.r.rlcStat ? rreg32(cp_.r.rlcStat) : 0xFFFFFFFFu;
	if (cpRlcSamples_ < 8) {
		char k[48];
		snprintf(k, sizeof(k), "rlc_stat_%s", checkpoint);
		dictHex(d, k, v);
		cpRlcSamples_++;
	}
	return v;
}

namespace {
struct Poll {
	int status;
	uint32_t val, waitedUs;
};
constexpr uint32_t kRingTestUs = 100000;   // adev->usec_timeout
constexpr uint32_t kEopWaitMs = 100;
constexpr uint32_t kScratchPreset = 0xCAFEDEADu;
constexpr uint32_t kKiqScratch = 0xDEADBEEFu, kMapScratch = 0xDEADBEE2u, kKcqScratch = 0xCAFE1100u,
                   kKgqScratch = 0xCAFE1101u, kKcqMem = 0x4B1D0002u, kKgqMem = 0x6F7A6F7Au;
constexpr uint64_t kKcqFence = 0x11000001ull, kKgqFence = 0x11000002ull;
static_assert(cplayout::kCsbBytes <= 0x1000, "CSB fits in its page");

void dictPoll(OSDictionary *d, const char *prefix, const Poll &p)
{
	char k[64];
	snprintf(k, sizeof(k), "%s_status", prefix);
	dictStr(d, k, gfx11cp::statusName(p.status));
	snprintf(k, sizeof(k), "%s_val", prefix);
	dictHex(d, k, p.val);
	snprintf(k, sizeof(k), "%s_wait_us", prefix);
	dictNum(d, k, p.waitedUs);
}

void dictSubmit(OSDictionary *d, const char *prefix, const mes11::SubmitResult &r)
{
	char k[64];
	snprintf(k, sizeof(k), "%s_status", prefix);
	dictStr(d, k, gfx11cp::statusName(r.status));
	snprintf(k, sizeof(k), "%s_api_status", prefix);
	dictNum(d, k, r.apiStatus, 64);
	snprintf(k, sizeof(k), "%s_fence", prefix);
	dictHex(d, k, r.fence);
	snprintf(k, sizeof(k), "%s_seq", prefix);
	dictNum(d, k, r.seq, 64);
	snprintf(k, sizeof(k), "%s_wait_us", prefix);
	dictNum(d, k, r.waitedUs);
}

gfx11cp::Ring makeRing(const char *name, const cplayout::Block &b, uint32_t dbByte, bool mes)
{
	gfx11cp::Ring r{};
	r.name = name;
	r.ringOff = b.ring;
	r.sizeBytes = cplayout::kRingSize;
	r.wbOff = b.wb;
	r.doorbellByte = dbByte;
	r.alignMask = mes ? 1 : 0xff;
	r.mesPad = mes;
	return r;
}

gfx11cp::MqdParams mqdParams(uint64_t fb, const cplayout::Block &b, uint32_t dbIdx)
{
	gfx11cp::MqdParams p{};
	p.mqdMc = fb + b.mqd;
	p.ringMc = fb + b.ring;
	p.rptrMc = fb + b.wb + cplayout::kWbRptr;
	p.wptrMc = fb + b.wb + cplayout::kWbWptr;
	p.eopMc = b.eop ? fb + b.eop : 0;
	p.ringSizeBytes = cplayout::kRingSize;
	p.doorbellIndex = dbIdx;
	return p;
}
}  // namespace

// Returns nullptr on success, otherwise the reason (all telemetry goes into the five dictionaries as it is produced).
const char *RDNA3Graphics::cpBringup(OSDictionary *cp, OSDictionary *db, OSDictionary *mesD, OSDictionary *kcq,
                                     OSDictionary *kgq)
{
	using namespace gfx11cp;
	Ctx &c = cp_;
	const Regs &r = c.r;
	const uint64_t fb = fbBase_;
	const Mem m = cpMem();

	// ---- registers (IpRegTable, expected-dword checked) ----
	{
		bool rok = true;
		uint32_t *f = &cp_.r.grbmGfxCntl;
		static_assert(sizeof(Regs) == regs::kCpRegCount * sizeof(uint32_t), "gfx11cp::Regs / kCpRegDefs");
		static_assert(kWritableCount == regs::kCpWritableCount, "writable prefix");
		for (unsigned i = 0; i < regs::kCpRegCount; i++) {
			const regs::RegDef &rd = regs::kCpRegDefs[i];
			rok &= resolveExact(*regs_, rd.hwId, rd.seg, rd.local, rd.expectDword, &f[i]);
		}
		uint32_t ts = 0;
		rok &= resolveExact(*regs_, regs::kCpTileSteering.hwId, regs::kCpTileSteering.seg, regs::kCpTileSteering.local,
		                    regs::kCpTileSteering.expectDword, &ts);
		rok &= ts - kSetContextRegStart == kPaScTileSteeringOverrideLocal;
		rok &= resolveExact(*regs_, regs::kNbioDoorbellAperEn.hwId, regs::kNbioDoorbellAperEn.seg,
		                    regs::kNbioDoorbellAperEn.local, regs::kNbioDoorbellAperEn.expectDword, &cpDbAperDw_);
		uint32_t s0 = 0, s3 = 0;
		rok &= resolveExact(*regs_, hwid::kNbif, nbio43db::kS2aSeg, nbio43db::kS2aEntry0Local,
		                    nbio43db::kS2aEntry0Dword, &s0);
		rok &= resolveExact(*regs_, hwid::kNbif, nbio43db::kS2aSeg, nbio43db::kS2aEntry3Local,
		                    nbio43db::kS2aEntry3Dword, &s3);
		if (!rok)
			return "GC / NBIF offset check failed";
		cp_.io = makeIo();
		cpRegsOk_ = true;
	}
	// dynamic IP bases (MES SET_HW_RESOURCES + log, answer 017 Q7)
	mes11::HwResParams hw{};
	{
		OSArray *ag = OSArray::withCapacity(5), *am = OSArray::withCapacity(5), *ao = OSArray::withCapacity(5);
		for (uint8_t i = 0; i < 5; i++) {
			regs_->base(hwid::kGc, 0, i, &hw.gcBase[i]);
			regs_->base(hwid::kMmhub, 0, i, &hw.mmhubBase[i]);
			regs_->base(hwid::kOsssys, 0, i, &hw.osssysBase[i]);
			OSNumber *n;
			if (ag && (n = OSNumber::withNumber(hw.gcBase[i], 32))) { ag->setObject(n); n->release(); }
			if (am && (n = OSNumber::withNumber(hw.mmhubBase[i], 32))) { am->setObject(n); n->release(); }
			if (ao && (n = OSNumber::withNumber(hw.osssysBase[i], 32))) { ao->setObject(n); n->release(); }
		}
		if (ag) { mesD->setObject("gc_base", ag); ag->release(); }
		if (am) { mesD->setObject("mmhub_base", am); am->release(); }
		if (ao) { mesD->setObject("osssys_base", ao); ao->release(); }
		LOG("cp11: gc_base %x %x %x %x %x mmhub_base %x %x osssys_base %x %x", hw.gcBase[0], hw.gcBase[1],
		    hw.gcBase[2], hw.gcBase[3], hw.gcBase[4], hw.mmhubBase[0], hw.mmhubBase[1], hw.osssysBase[0],
		    hw.osssysBase[1]);
	}

	// ---- read-only gates (0 writes on any mismatch) ----
	PreState ps{};
	const int pre = precheck(c, &ps);
	dictHex(cp, "pre_cp_stat", ps.cpStat);
	dictHex(cp, "pre_cp_me_cntl", ps.meCntl);
	dictHex(cp, "pre_cp_mec_rs64_cntl", ps.mecCntl);
	dictHex(cp, "pre_cp_mes_cntl", ps.mesCntl);
	dictHex(cp, "pre_grbm_gfx_cntl", ps.grbmGfxCntl);
	dictBool(cp, "pre_rlc_bootload_done", rlcBootloadDone_);
	cpRlcSample(cp, "pre");
	LOG("cp11: pre CP_STAT 0x%08x ME_CNTL 0x%08x MEC_RS64_CNTL 0x%08x MES_CNTL 0x%08x", ps.cpStat, ps.meCntl,
	    ps.mecCntl, ps.mesCntl);
	if (pre != kOk)
		return "CP pre-check: not in the post-autoload default state (0 writes)";
	uint32_t fault = rd(c, r.vmFaultStatus);
	dictHex(cp, "vm_fault_pre", fault);
	if (fault)
		return "GCVM_L2_PROTECTION_FAULT_STATUS != 0 before any CP write";
	{
		gfxhub3::Regs hr{};
		bool rok = true;
		uint32_t *f = &hr.fbLocationBase;
		for (unsigned i = 0; i < regs::kGfxhubRegCount; i++) {
			const regs::RegDef &rd = regs::kGfxhubRegDefs[i];
			rok &= resolveExact(*regs_, rd.hwId, rd.seg, rd.local, rd.expectDword, &f[i]);
		}
		if (!rok)
			return "GFXHUB offset check failed";
		gfxhub3::State st{};
		gfxhub3::dump(c.io, hr, &st);
		const bool cov = gfxhub3::rangeCovered(st, fb + cplayout::kArenaLo, fb + cplayout::kArenaHi);
		dictBool(cp, "arena_mc_covered", cov);
		dictBool(cp, "context0_enabled", st.ctx0Enabled);
		if (!cov || st.ctx0Enabled)
			return "GFXHUB VMID0: arena not covered by the system aperture (or CONTEXT0 enabled)";
	}
	{
		// HUBPREQ0..3 primary surfaces must not point into the arena (answer 017 Q5)
		bool conflict = false;
		OSArray *a = OSArray::withCapacity(4);
		for (unsigned i = 0; i < regs::kHubpSurfaceCount; i += 2) {
			uint32_t lo = 0, hi = 0;
			const regs::RegDef &dl = regs::kHubpSurfaceDefs[i], &dh = regs::kHubpSurfaceDefs[i + 1];
			uint32_t dwl = 0, dwh = 0;
			if (!resolveExact(*regs_, dl.hwId, dl.seg, dl.local, dl.expectDword, &dwl) ||
			    !resolveExact(*regs_, dh.hwId, dh.seg, dh.local, dh.expectDword, &dwh)) {
				if (a) a->release();
				return "DCN HUBP offset check failed";
			}
			lo = rreg32Any(dwl, nullptr);
			hi = rreg32Any(dwh, nullptr);
			const uint64_t addr = (uint64_t)(hi & 0xFFFFu) << 32 | lo;
			conflict |= addr && (cplayout::mcInArena(fb, addr, 1) || cplayout::inArena(addr, 1));
			OSNumber *n = OSNumber::withNumber(addr, 64);
			if (a && n) a->setObject(n);
			if (n) n->release();
		}
		if (a) { cp->setObject("hubp_surface_addr", a); a->release(); }
		dictBool(cp, "hubp_arena_conflict", conflict);
		if (conflict)
			return "a display surface points into the CP arena";
	}

	// ---- firmware start addresses (gfx v2.0 / MES v1.0 headers) ----
	Rs64Start pfp{}, me{}, mec{};
	MesStart ms{}, mk{};
	if (parseRs64Start(rdna3_fw_gc_11_0_0_pfp, rdna3_fw_gc_11_0_0_pfp_len, &pfp) != kOk ||
	    parseRs64Start(rdna3_fw_gc_11_0_0_me, rdna3_fw_gc_11_0_0_me_len, &me) != kOk ||
	    parseRs64Start(rdna3_fw_gc_11_0_0_mec, rdna3_fw_gc_11_0_0_mec_len, &mec) != kOk ||
	    parseMesStart(rdna3_fw_gc_11_0_0_mes_2, rdna3_fw_gc_11_0_0_mes_2_len, &ms) != kOk ||
	    parseMesStart(rdna3_fw_gc_11_0_0_mes1, rdna3_fw_gc_11_0_0_mes1_len, &mk) != kOk)
		return "firmware header parse failed";
	dictHex(cp, "pfp_pc", pfp.pc);
	dictHex(cp, "pfp_pc_hi", pfp.pcHi);
	dictHex(cp, "me_pc", me.pc);
	dictHex(cp, "me_pc_hi", me.pcHi);
	dictHex(cp, "mec_pc", mec.pc);
	dictHex(cp, "mec_pc_hi", mec.pcHi);
	dictHex(cp, "mes_pc", ms.pc);
	dictHex(cp, "mes_pc_hi", ms.pcHi);
	dictHex(cp, "mes_kiq_pc", mk.pc);
	dictHex(cp, "mes_kiq_pc_hi", mk.pcHi);

	// ---- arena: zero everything that is used, then build the CSB ----
	if (!vramZero(cplayout::kArenaLo, (uint32_t)(cplayout::kUsedHi - cplayout::kArenaLo)))
		return "arena zero-fill failed";
	{
		static uint32_t csb[cplayout::kCsbDwords];
		const uint32_t n = buildCsb(csb, cplayout::kCsbDwords, kPaScTileSteeringOverrideLocal, 0);
		dictNum(cp, "csb_dwords", n);
		if (n != cplayout::kCsbDwords || !m.write(m.ctx, cplayout::kCsbOff, csb, n * 4))
			return "CSB build / write failed";
	}

	// ---- allowlist (41 CP dwords + doorbell aperture) ----
	for (unsigned i = 0; i < kWritableCount; i++)
		if (!allowWrite((&cp_.r.grbmGfxCntl)[i]))
			return "write allowlist full";
	if (!allowWrite(cpDbAperDw_))
		return "write allowlist full";
	dictNum(cp, "allowlist_used", wrAllowN_);

	auto budget = [&c](uint32_t n) {
		c.budget = c.writes + n;
		c.overBudget = false;
	};
	auto faultCheck = [&](OSDictionary *d, const char *k) -> bool {
		fault = rd(c, r.vmFaultStatus);
		dictHex(d, k, fault);
		return fault == 0;
	};

	// ---- 1. RS64 start addresses (gfx_v11_0_config_gfx_rs64) ----
	cpTouched_ = true;
	budget(33);
	if (configRs64(c, pfp, me, mec) != kOk || c.overBudget)
		return "config_gfx_rs64 failed / over budget";
	dictNum(cp, "rs64_writes", c.writes);
	cpRlcSample(cp, "after_rs64");

	// ---- 2. doorbells: NBIO aperture (bit 0 RMW only) + S2A entries + CP doorbell ranges ----
	{
		const uint32_t before = rreg32(cpDbAperDw_);
		wreg32Checked(cpDbAperDw_, before | nbio43db::kDoorbellAperEnBit);
		const uint32_t after = rreg32(cpDbAperDw_);
		cpDbAperOn_ = (after & nbio43db::kDoorbellAperEnBit) != 0;
		dictHex(db, "aper_en_before", before);
		dictHex(db, "aper_en_after", after);
		uint32_t b0 = 0, b3 = 0, a0 = 0, a3 = 0;
		rreg32Smn(nbio43db::kS2aEntry0Smn, &b0);
		rreg32Smn(nbio43db::kS2aEntry3Smn, &b3);
		const bool w0 = wreg32Smn(nbio43db::kS2aEntry0Smn, nbio43db::kS2aEntry0Value);
		const bool w3 = wreg32Smn(nbio43db::kS2aEntry3Smn, nbio43db::kS2aEntry3Value);
		rreg32Smn(nbio43db::kS2aEntry0Smn, &a0);
		rreg32Smn(nbio43db::kS2aEntry3Smn, &a3);
		dictHex(db, "s2a_entry0_before", b0);
		dictHex(db, "s2a_entry0_after", a0);
		dictHex(db, "s2a_entry3_before", b3);
		dictHex(db, "s2a_entry3_after", a3);
		budget(4);
		setDoorbellRanges(c);
		dictHex(db, "rb_range_lower", rd(c, r.rbDbLower));
		dictHex(db, "rb_range_upper", rd(c, r.rbDbUpper));
		dictHex(db, "mec_range_lower", rd(c, r.mecDbLower));
		dictHex(db, "mec_range_upper", rd(c, r.mecDbUpper));
		dictNum(db, "bar2_size", bar2_.size, 64);
		LOG("cp11: doorbell aperture 0x%08x -> 0x%08x, S2A0 0x%08x -> 0x%08x, S2A3 0x%08x -> 0x%08x", before, after, b0,
		    a0, b3, a3);
		if (!cpDbAperOn_ || !w0 || !w3 || a0 != nbio43db::kS2aEntry0Value || a3 != nbio43db::kS2aEntry3Value ||
		    c.overBudget)
			return "doorbell aperture / S2A / range setup failed";
		dictBool(db, "ok", true);
	}

	// ---- 3. VMID0 SH_MEM_CONFIG, clear-state buffer, SRM ----
	budget(1);
	initShMemVmid0(c);
	dictHex(cp, "sh_mem_config", rd(c, r.shMemConfig));
	budget(3);
	initCsb(c, fb + cplayout::kCsbOff, cplayout::kCsbDwords);
	dictHex(cp, "rlc_csib_addr_lo", rd(c, r.rlcCsibLo));
	dictHex(cp, "rlc_csib_addr_hi", rd(c, r.rlcCsibHi));
	dictHex(cp, "rlc_csib_length", rd(c, r.rlcCsibLen));
	{
		budget(1);
		SrmResult srm{};
		enableSrm(c, &srm);
		dictHex(cp, "rlc_srm_cntl_before", srm.before);
		dictHex(cp, "rlc_srm_cntl_after", srm.after);
		dictBool(cp, "rlc_srm_cntl_written", srm.written);
	}
	if (c.overBudget || !faultCheck(cp, "vm_fault_after_setup"))
		return "SH_MEM / CSB / SRM over budget or VM fault";

	// ---- 4. unhalt (gfx_v11_0_cp_resume) ----
	budget(1);
	disableGuiIdleInterrupt(c);
	budget(1);
	computeEnable(c, true);
	cpComputeOn_ = true;
	{
		budget(1);
		uint32_t waited = 0;
		const int ge = gfxEnable(c, true, kRingTestUs, &waited);
		cpGfxOn_ = true;
		dictNum(cp, "gfx_enable_wait_us", waited);
		if (ge != kOk || c.overBudget)
			return "CP_ME_CNTL unhalt: CP_STAT not idle";
	}
	dictHex(cp, "cp_me_cntl_after", rd(c, r.cpMeCntl));
	dictHex(cp, "cp_mec_rs64_cntl_after", rd(c, r.cpMecRs64Cntl));
	dictHex(cp, "cp_me_instr_pntr", rd(c, r.meInstrPntr));
	dictHex(cp, "cp_mec_instr_pntr", rd(c, r.mecInstrPntr));
	cpRlcSample(cp, "after_unhalt");
	if (!faultCheck(cp, "vm_fault_after_unhalt"))
		return "VM fault after CP unhalt";
	dictBool(cp, "ok", true);

	if (bootArgFlag("-rdna3-nomes")) {
		dictBool(mesD, "skipped", true);   // CP left unhalted without MES / rings (answer 017 Q13)
		return nullptr;
	}

	// ---- 5. MES enable (both pipes), versions, KIQ setting + KIQ queue registers ----
	budget(9);
	mesEnable(c, ms, mk);
	cpMesOn_ = true;
	IODelay(50);   // mes_v11_0_enable(): udelay(50) after unhalting
	budget(3);
	uint32_t schedV = 0, kiqV = 0;
	mesVersions(c, &schedV, &kiqV);
	dictHex(mesD, "sched_version", schedV);
	dictHex(mesD, "kiq_version", kiqV);
	dictBool(mesD, "sched_version_golden", (schedV & 0xFFF) == regs::kGoldenMes);
	dictBool(mesD, "kiq_version_golden", (kiqV & 0xFFF) == regs::kGoldenMesKiq);
	dictHex(mesD, "cp_mes_cntl_after", rd(c, r.cpMesCntl));
	dictHex(mesD, "cp_mes_instr_pntr", rd(c, r.mesInstrPntr));
	LOG("cp11: MES sched_version 0x%x kiq_version 0x%x CP_MES_CNTL 0x%08x", schedV, kiqV, rd(c, r.cpMesCntl));
	if (c.overBudget || (schedV & 0xFFF) < 0x52)
		return "MES enable over budget or sched_version < 0x52";
	budget(1);
	kiqSetting(c, 3, 1, 0);
	cpKiqSet_ = true;
	dictHex(mesD, "rlc_cp_schedulers", rd(c, r.rlcCpSchedulers));

	Ring kiq = makeRing("kiq", cplayout::kKiq, nbio43db::kDbByteKiq, false);
	{
		static uint32_t mqd[kMqdDwords];
		buildMesMqd(mqd, mqdParams(fb, cplayout::kKiq, nbio43db::kDbIdxKiq));
		if (!m.write(m.ctx, cplayout::kKiq.mqd, mqd, sizeof(mqd)))
			return "KIQ MQD write failed";
		budget(17);
		queueInitRegister(c, 3, 1, mqd);
		if (c.overBudget)
			return "KIQ queue_init_register over budget";
	}
	cpRlcSample(cp, "after_mes_enable");

	// ---- 6. KIQ: SET_RESOURCES + WRITE_DATA(SCRATCH_REG0) ----
	{
		budget(1);
		wr(c, r.scratch0, kScratchPreset);
		uint32_t pk[16], n = 0;
		n += buildSetResources(pk + n, ~0ull);
		n += buildWriteDataReg(pk + n, kKiqWreg, r.scratch0, kKiqScratch);
		Poll p{};
		p.status = commit(kiq, m, pk, n);
		if (p.status == kOk)
			p.status = pollReg(c, r.scratch0, kKiqScratch, kRingTestUs, &p.val, &p.waitedUs);
		dictPoll(mesD, "kiq_test", p);
		uint32_t rp = 0;
		readRptr(kiq, m, &rp);
		dictNum(mesD, "kiq_rptr", rp);
		dictNum(mesD, "kiq_wptr", kiq.wptr, 64);
		LOG("cp11: KIQ SET_RESOURCES + WRITE_DATA -> %s SCRATCH_REG0 0x%08x after %u us, rptr %u wptr %llu",
		    statusName(p.status), p.val, p.waitedUs, rp, kiq.wptr);
		if (p.status != kOk)
			return "KIQ ring test failed";
		if (!faultCheck(mesD, "vm_fault_after_kiq"))
			return "VM fault after the KIQ test";
	}

	// ---- 7. MES scheduler queue: MQD + KIQ MAP_QUEUES + WRITE_DATA ----
	mesSched_ = mes11::Sched{};
	mesSched_.ring = makeRing("mes", cplayout::kMes, nbio43db::kDbByteMes, true);
	mesSched_.fbStart = fb;
	{
		static uint32_t mqd[kMqdDwords];
		buildMesMqd(mqd, mqdParams(fb, cplayout::kMes, nbio43db::kDbIdxMes));
		if (!m.write(m.ctx, cplayout::kMes.mqd, mqd, sizeof(mqd)))
			return "MES MQD write failed";
		budget(1);
		wr(c, r.scratch0, kScratchPreset);
		uint32_t pk[16], n = 0;
		n += buildMapQueues(pk + n, 2, 0, 0, 5, nbio43db::kDbIdxMes, fb + cplayout::kMes.mqd,
		                    fb + cplayout::kMes.wb + cplayout::kWbWptr);
		n += buildWriteDataReg(pk + n, kKiqWreg, r.scratch0, kMapScratch);
		Poll p{};
		p.status = commit(kiq, m, pk, n);
		if (p.status == kOk)
			p.status = pollReg(c, r.scratch0, kMapScratch, kRingTestUs, &p.val, &p.waitedUs);
		dictPoll(mesD, "map_queues", p);
		LOG("cp11: KIQ MAP_QUEUES(MES 3/0/0) + WRITE_DATA -> %s 0x%08x after %u us", statusName(p.status), p.val,
		    p.waitedUs);
		if (p.status != kOk)
			return "KIQ MAP_QUEUES (MES scheduler) failed";
	}

	// ---- 8. SET_HW_RESOURCES -> SET_HW_RESOURCES_1 -> QUERY_SCHEDULER_STATUS ----
	{
		const uint64_t st = cplayout::kMes.wb + cplayout::kWbApiStatus, fe = cplayout::kMes.wb + cplayout::kWbFence;
		const RegIo io = c.io;
		hw.vmidMaskMmhub = hw.vmidMaskGfxhub = mes11::kVmidMaskUq;
		for (unsigned i = 0; i < 4; i++) hw.computeHqdMask[i] = mes11::kComputeHqdMask;
		hw.gfxHqdMask[0] = mes11::kGfxHqdMask;
		hw.sdmaHqdMask[0] = hw.sdmaHqdMask[1] = mes11::kSdmaHqdMask;
		hw.schCtxMc = fb + cplayout::kMes.wb + cplayout::kWbSchCtx;
		hw.queryFenceMc = fb + cplayout::kMes.wb + cplayout::kWbQueryFence;
		mes11::Frame f{};
		mes11::SubmitResult sr{};
		mes11::buildSetHwResources(f, hw);
		mes11::submit(mesSched_, m, io, f, st, fe, mes11::kTimeoutUs, &sr);
		dictSubmit(mesD, "set_hw_resources", sr);
		dictNum(mesD, "aggregated_doorbells", 0);
		LOG("cp11: MES SET_HW_RESOURCES -> %s api 0x%llx fence 0x%x after %u us", statusName(sr.status), sr.apiStatus,
		    sr.fence, sr.waitedUs);
		if (sr.status != kOk)
			return "MES SET_HW_RESOURCES failed";
		mes11::buildSetHwResources1(f, fb + cplayout::kHwRes1Off);
		mes11::submit(mesSched_, m, io, f, st, fe, mes11::kTimeoutUs, &sr);
		dictSubmit(mesD, "set_hw_resources_1", sr);
		if (sr.status != kOk)
			return "MES SET_HW_RESOURCES_1 failed";
		mes11::buildQueryStatus(f);
		mes11::submit(mesSched_, m, io, f, st, fe, mes11::kTimeoutUs, &sr);
		dictSubmit(mesD, "query_status", sr);
		if (sr.status != kOk)
			return "MES QUERY_SCHEDULER_STATUS failed";
		cpMesHwResOk_ = true;
		uint64_t schCtx = 0;
		m.read(m.ctx, cplayout::kMes.wb + cplayout::kWbSchCtx, &schCtx, 8);
		dictNum(mesD, "sch_ctx_ptr", schCtx, 64);
		dictNum(mesD, "submits", mesSched_.submits);
		dictNum(mesD, "failures", mesSched_.failures);
		cpRlcSample(cp, "after_hw_resources");
		if (!faultCheck(mesD, "vm_fault_after_mes"))
			return "VM fault after MES init";
		dictBool(mesD, "ok", true);
	}

	// ---- 9. KCQ (compute ring 0: mec 1 pipe 0 queue 0) through MES ADD_QUEUE(map_legacy_kq) ----
	{
		Ring &q = kcqRing_;
		q = makeRing("kcq", cplayout::kKcq, nbio43db::kDbByteKcq0, false);
		static uint32_t mqd[kMqdDwords];
		buildComputeMqd(mqd, mqdParams(fb, cplayout::kKcq, nbio43db::kDbIdxKcq0));
		if (!m.write(m.ctx, cplayout::kKcq.mqd, mqd, sizeof(mqd)))
			return "KCQ MQD write failed";
		mes11::Frame f{};
		mes11::SubmitResult sr{};
		mes11::buildAddLegacyQueue(f, 0, 0, nbio43db::kDbIdxKcq0, fb + cplayout::kKcq.mqd,
		                           fb + cplayout::kKcq.wb + cplayout::kWbWptr, mes11::kQueueTypeCompute);
		mes11::submit(mesSched_, m, c.io, f, cplayout::kMes.wb + cplayout::kWbApiStatus,
		              cplayout::kMes.wb + cplayout::kWbFence, mes11::kTimeoutUs, &sr);
		dictSubmit(kcq, "add_queue", sr);
		if (sr.status != kOk)
			return "MES ADD_QUEUE (KCQ) failed";
		cpKcqMapped_ = true;
		// ring test: SET_UCONFIG_REG SCRATCH_REG0
		budget(1);
		wr(c, r.scratch0, kScratchPreset);
		uint32_t pk[16];
		uint32_t n = buildSetUconfigReg(pk, r.scratch0, kKcqScratch);
		Poll p{};
		p.status = commit(q, m, pk, n);
		if (p.status == kOk)
			p.status = pollReg(c, r.scratch0, kKcqScratch, kRingTestUs, &p.val, &p.waitedUs);
		dictPoll(kcq, "ring_test", p);
		if (p.status != kOk)
			return "KCQ ring test failed";
		// WRITE_DATA to VRAM, then RELEASE_MEM 64-bit fence with INT_SEL 2
		n = buildWriteDataMem(pk, fb + cplayout::kTestKcq, kKcqMem);
		p = Poll{};
		p.status = commit(q, m, pk, n);
		if (p.status == kOk)
			p.status = pollVram32(c.io, m, cplayout::kTestKcq, kKcqMem, kRingTestUs, &p.val, &p.waitedUs);
		dictPoll(kcq, "write_data", p);
		if (p.status != kOk)
			return "KCQ WRITE_DATA not seen in VRAM";
		const uint32_t wdVal = p.val;
		const SInt32 eop0 = cpEopCount_;
		n = buildReleaseMem64(pk, fb + cplayout::kKcq.wb + cplayout::kWbFence, kKcqFence, true);
		p = Poll{};
		p.status = commit(q, m, pk, n);
		if (p.status == kOk)
			p.status = pollVram32(c.io, m, cplayout::kKcq.wb + cplayout::kWbFence, (uint32_t)kKcqFence, kRingTestUs,
			                      &p.val, &p.waitedUs);
		dictPoll(kcq, "fence", p);
		uint32_t fenceHi = 0xFFFFFFFFu;
		m.read(m.ctx, cplayout::kKcq.wb + cplayout::kWbFence + 4, &fenceHi, 4);
		dictHex(kcq, "fence_hi", fenceHi);
		uint32_t eopMs = 0;
		while (p.status == kOk && cpEopCount_ == eop0 && eopMs < kEopWaitMs) {
			IOSleep(1);
			eopMs++;
		}
		dictBool(kcq, "eop_irq_received", cpEopCount_ != eop0);
		dictNum(kcq, "eop_irq_count", (uint32_t)(cpEopCount_ - eop0));
		dictNum(kcq, "eop_wait_ms", eopMs);
		dictHex(kcq, "eop_iv_client_id", cpEopIv_[0] & 0xff);
		dictHex(kcq, "eop_iv_ring_id", (cpEopIv_[0] >> 16) & 0xff);
		uint32_t rp = 0;
		readRptr(q, m, &rp);
		dictNum(kcq, "rptr", rp);
		dictNum(kcq, "wptr", q.wptr, 64);
		dictNum(kcq, "doorbells", q.doorbells);
		LOG("cp11: KCQ scratch 0x%08x, WRITE_DATA 0x%08x, fence 0x%08x:%08x (%s), EOP IV %d, rptr %u wptr %llu",
		    rd(c, r.scratch0), wdVal, fenceHi, p.val, statusName(p.status), (int)(cpEopCount_ - eop0), rp, q.wptr);
		if (p.status != kOk || fenceHi != (uint32_t)(kKcqFence >> 32))
			return "KCQ RELEASE_MEM fence not seen";
		if (!faultCheck(kcq, "vm_fault_after"))
			return "VM fault after the KCQ tests";
		dictBool(kcq, "ok", true);
		cpKcqOk_ = true;
	}

	// ---- 10. KGQ (gfx ring 0: me 0 pipe 0 queue 0) ----
	if (bootArgFlag("-rdna3-nogfx")) {
		dictBool(kgq, "skipped", true);
		cpRlcSample(cp, "after_rings");
		return nullptr;
	}
	{
		Ring &q = kgqRing_;
		q = makeRing("kgq", cplayout::kKgq, nbio43db::kDbByteKgq0, false);
		static uint32_t mqd[kMqdDwords];
		buildGfxMqd(mqd, mqdParams(fb, cplayout::kKgq, nbio43db::kDbIdxKgq0));
		if (!m.write(m.ctx, cplayout::kKgq.mqd, mqd, sizeof(mqd)))
			return "KGQ MQD write failed";
		mes11::Frame f{};
		mes11::SubmitResult sr{};
		mes11::buildAddLegacyQueue(f, 0, 0, nbio43db::kDbIdxKgq0, fb + cplayout::kKgq.mqd,
		                           fb + cplayout::kKgq.wb + cplayout::kWbWptr, mes11::kQueueTypeGfx);
		mes11::submit(mesSched_, m, c.io, f, cplayout::kMes.wb + cplayout::kWbApiStatus,
		              cplayout::kMes.wb + cplayout::kWbFence, mes11::kTimeoutUs, &sr);
		dictSubmit(kgq, "add_queue", sr);
		if (sr.status != kOk)
			return "MES ADD_QUEUE (KGQ) failed";
		cpKgqMapped_ = true;
		// gfx_v11_0_cp_gfx_start(): CP_MAX_CONTEXT, CP_DEVICE_ID, then the clear-state stream on the ring
		budget(2);
		gfxStartRegs(c);
		static uint32_t csb[cplayout::kCsbDwords];
		uint32_t n = buildCsb(csb, cplayout::kCsbDwords, kPaScTileSteeringOverrideLocal, 0);
		Poll p{};
		p.status = commit(q, m, csb, n);
		dictStr(kgq, "clear_state_status", statusName(p.status));
		if (p.status != kOk)
			return "KGQ clear-state stream commit failed";
		budget(1);
		wr(c, r.scratch1, kScratchPreset);
		uint32_t pk[16];
		n = buildSetUconfigReg(pk, r.scratch1, kKgqScratch);
		p.status = commit(q, m, pk, n);
		if (p.status == kOk)
			p.status = pollReg(c, r.scratch1, kKgqScratch, kRingTestUs, &p.val, &p.waitedUs);
		dictPoll(kgq, "ring_test", p);
		if (p.status != kOk)
			return "KGQ ring test failed";
		n = buildWriteDataMem(pk, fb + cplayout::kTestKgq, kKgqMem);
		p = Poll{};
		p.status = commit(q, m, pk, n);
		if (p.status == kOk)
			p.status = pollVram32(c.io, m, cplayout::kTestKgq, kKgqMem, kRingTestUs, &p.val, &p.waitedUs);
		dictPoll(kgq, "write_data", p);
		if (p.status != kOk)
			return "KGQ WRITE_DATA not seen in VRAM";
		n = buildReleaseMem64(pk, fb + cplayout::kKgq.wb + cplayout::kWbFence, kKgqFence, false);
		p = Poll{};
		p.status = commit(q, m, pk, n);
		if (p.status == kOk)
			p.status = pollVram32(c.io, m, cplayout::kKgq.wb + cplayout::kWbFence, (uint32_t)kKgqFence, kRingTestUs,
			                      &p.val, &p.waitedUs);
		dictPoll(kgq, "fence", p);
		uint32_t fenceHi = 0xFFFFFFFFu, rp = 0;
		m.read(m.ctx, cplayout::kKgq.wb + cplayout::kWbFence + 4, &fenceHi, 4);
		readRptr(q, m, &rp);
		dictHex(kgq, "fence_hi", fenceHi);
		dictNum(kgq, "rptr", rp);
		dictNum(kgq, "wptr", q.wptr, 64);
		dictNum(kgq, "doorbells", q.doorbells);
		dictHex(kgq, "cp_gfx_hqd_active", rd(c, r.gfxHqdActive));
		dictHex(kgq, "cp_gfx_hqd_rptr", rd(c, r.gfxHqdRptr));
		dictHex(kgq, "cp_gfx_hqd_wptr", rd(c, r.gfxHqdWptr));
		LOG("cp11: KGQ scratch1 0x%08x, fence 0x%08x:%08x (%s), rptr %u wptr %llu", rd(c, r.scratch1), fenceHi, p.val,
		    statusName(p.status), rp, q.wptr);
		if (p.status != kOk || fenceHi != (uint32_t)(kKgqFence >> 32))
			return "KGQ RELEASE_MEM fence not seen";
		if (!faultCheck(kgq, "vm_fault_after"))
			return "VM fault after the KGQ tests";
		dictBool(kgq, "ok", true);
		cpKgqOk_ = true;
	}
	cpRlcSample(cp, "after_rings");
	return nullptr;
}

void RDNA3Graphics::runCp11()
{
	OSDictionary *cp = OSDictionary::withCapacity(64), *db = OSDictionary::withCapacity(16),
	             *mesD = OSDictionary::withCapacity(48), *kcq = OSDictionary::withCapacity(32),
	             *kgq = OSDictionary::withCapacity(32);
	OSDictionary *const all[5] = {cp, db, mesD, kcq, kgq};
	if (!cp || !db || !mesD || !kcq || !kgq) {
		for (OSDictionary *d : all)
			if (d) d->release();
		return;
	}
	for (OSDictionary *d : all) dictBool(d, "ok", false);
	const uint64_t t0 = nowNs();
	const uint32_t refusedBefore = refusedWrites_, vramRefusedBefore = vramWriteRefused_;
	const char *err = nullptr;
	bool skipped = false, halted = false;
	if (bootArgFlag("-rdna3-nocp")) {
		err = "skipped (boot-arg -rdna3-nocp)";
		skipped = true;
	} else if (!regsOk_ || !regs_ || !fbBase_ || !hdpFlushDw_ || !mmio_ || !bar0_.map || !bar2_.map) {
		err = "skipped: no IpRegTable / fb_base / HDP flush / BAR0 / BAR2";
		skipped = true;
	} else if (!rlcBootloadDone_) {
		err = "skipped: RLC bootload not complete";
		skipped = true;
	} else {
		err = cpBringup(cp, db, mesD, kcq, kgq);
	}
	if (err && !skipped && cpTouched_) {
		// any failure after the first write: unmap / halt / clear, leaving the pre-017 state
		cpTeardown("failure");
		halted = true;
		cpKcqOk_ = cpKgqOk_ = false;
	}
	const uint32_t cpWrites = cp_.writes;
	dictBool(cp, "skipped", skipped);
	dictStr(cp, "error", err ? err : "none");
	dictNum(cp, "reg_writes", cpWrites);
	dictNum(cp, "refused_writes", refusedWrites_ - refusedBefore);
	dictNum(cp, "vram_write_refused", vramWriteRefused_ - vramRefusedBefore);
	dictNum(cp, "cp_vram_refused", cpVramRefused_);
	dictBool(cp, "halted_on_failure", halted);
	dictNum(cp, "elapsed_us", (nowNs() - t0) / 1000, 64);
	dictNum(db, "smn_writes", smnWrites_);
	dictNum(db, "smn_refused", smnRefused_);
	dictNum(db, "doorbell_writes", dbWrites_);
	dictNum(db, "doorbell_refused", dbRefused_);
	setProperty("RDNA3CpInit", cp);
	setProperty("RDNA3Doorbell", db);
	setProperty("RDNA3Mes11", mesD);
	setProperty("RDNA3ComputeRing", kcq);
	setProperty("RDNA3GfxRing", kgq);
	for (OSDictionary *d : all) d->release();
	LOG("cp11 done: %s (%u CP writes, %u SMN writes, %u doorbells)", err ? err : "ok", cpWrites, smnWrites_, dbWrites_);
}

// gfx_v11_0_hw_fini / mes_v11_0_kiq_hw_fini order: unmap the legacy queues (MES REMOVE_QUEUE unmap_legacy_queue),
// halt CP gfx + compute, halt MES, clear the KIQ selection, doorbell aperture off. Each step only if we did it.
void RDNA3Graphics::cpTeardown(const char *why)
{
	if (!cpTouched_ || !mmio_ || !cpRegsOk_)
		return;
	using namespace gfx11cp;
	Ctx &c = cp_;
	const uint32_t w0 = c.writes;
	c.budget = 0;
	const Mem m = cpMem();
	int rk = -1, rc = -1;
	if (cpMesHwResOk_) {
		mes11::Frame f{};
		mes11::SubmitResult sr{};
		if (cpKgqMapped_) {
			mes11::buildRemoveLegacyQueue(f, 0, 0, nbio43db::kDbIdxKgq0, mes11::kQueueTypeGfx);
			rk = mes11::submit(mesSched_, m, c.io, f, cplayout::kMes.wb + cplayout::kWbApiStatus,
			                   cplayout::kMes.wb + cplayout::kWbFence, mes11::kTimeoutUs, &sr);
			cpKgqMapped_ = false;
		}
		if (cpKcqMapped_) {
			mes11::buildRemoveLegacyQueue(f, 0, 0, nbio43db::kDbIdxKcq0, mes11::kQueueTypeCompute);
			rc = mes11::submit(mesSched_, m, c.io, f, cplayout::kMes.wb + cplayout::kWbApiStatus,
			                   cplayout::kMes.wb + cplayout::kWbFence, mes11::kTimeoutUs, &sr);
			cpKcqMapped_ = false;
		}
		cpMesHwResOk_ = false;
	}
	if (cpGfxOn_) {
		uint32_t waited = 0;
		gfxEnable(c, false, kRingTestUs, &waited);
		cpGfxOn_ = false;
	}
	if (cpComputeOn_) {
		computeEnable(c, false);
		cpComputeOn_ = false;
	}
	if (cpMesOn_) {
		mesDisable(c);
		cpMesOn_ = false;
	}
	if (cpKiqSet_) {
		kiqClear(c);
		cpKiqSet_ = false;
	}
	if (cpDbAperOn_) {
		wreg32Checked(cpDbAperDw_, rreg32(cpDbAperDw_) & ~nbio43db::kDoorbellAperEnBit);
		cpDbAperOn_ = false;
	}
	LOG("%s: CP teardown (%u writes) REMOVE_QUEUE kgq %s kcq %s, ME_CNTL 0x%08x MEC 0x%08x MES 0x%08x", why,
	    c.writes - w0, rk < 0 ? "-" : statusName(rk), rc < 0 ? "-" : statusName(rc), rreg32(c.r.cpMeCntl),
	    rreg32(c.r.cpMecRs64Cntl), rreg32(c.r.cpMesCntl));
}
