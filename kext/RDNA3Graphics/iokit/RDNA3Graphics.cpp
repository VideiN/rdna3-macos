// SPDX-License-Identifier: MIT
// RDNA3Graphics — Phases 1.0-2.0. See RDNA3Graphics.hpp.
#include "RDNA3Graphics.hpp"

#include <IOKit/IOLib.h>
#include <libkern/OSAtomic.h>
#include <libkern/libkern.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <string.h>

#include "amd/discovery.hpp"
#include "amd/navi31_regs.hpp"
#include "amd/psp13.hpp"
#include "amd/psp_ucode.hpp"
#include "amd/smu13.hpp"

// build/gen/psp_13_0_0_sos_fw.c (tools/bin2c.py, generated at build time from third_party/firmware/navi31)
extern "C" {
extern const unsigned char rdna3_psp_13_0_0_sos[];
extern const unsigned int rdna3_psp_13_0_0_sos_len;
extern const unsigned int rdna3_psp_13_0_0_sos_crc32;
extern const char rdna3_psp_13_0_0_sos_sha256[];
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

	mmioIdxLock_ = IOLockAlloc();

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
		runDiscovery();
		runHwProbe();   // read-only snapshot before the first GPU write
		runSmu13();
		runPsp13();
	} else {
		LOG("BAR5 not mapped (or no lock); skipping register access");
	}

	registerService();
	LOG("start done");
	return true;
}

void RDNA3Graphics::stop(IOService *provider)
{
	LOG("stop");
	unmapBars();
	if (opened_ && pci_) {
		pci_->close(this);
		opened_ = false;
	}
	IOService::stop(provider);
}

void RDNA3Graphics::free()
{
	unmapBars();
	if (regs_) {
		IOFree(regs_, sizeof(*regs_));
		regs_ = nullptr;
		regsOk_ = false;
	}
	if (mmioIdxLock_) {
		IOLockFree(mmioIdxLock_);
		mmioIdxLock_ = nullptr;
	}
	if (pci_) {
		pci_->release();
		pci_ = nullptr;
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

uint32_t RDNA3Graphics::rreg32(uint32_t dw) const
{
	if (!regInRange(dw)) {
		LOG("rreg32: dword 0x%x out of BAR5 range (0x%llx bytes)", dw, mmioSize_);
		return 0xFFFFFFFFu;
	}
	const uint32_t v = mmio_[dw];
	OSSynchronizeIO();
	return v;
}

void RDNA3Graphics::wreg32(uint32_t dw, uint32_t v)
{
	if (!regInRange(dw)) {
		LOG("wreg32: dword 0x%x out of BAR5 range (0x%llx bytes)", dw, mmioSize_);
		return;
	}
	mmio_[dw] = v;
	OSSynchronizeIO();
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
	return true;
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
	return true;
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

rdna3::RegIo RDNA3Graphics::makeIo() { return rdna3::RegIo{this, ioRead, ioWrite, ioUdelay, ioMdelay}; }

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
	for (uint32_t i = 0; i < regs::kPspFwBufSize / 4; i++)
		p[i] = 0;
	const uint32_t full = len / 4;
	for (uint32_t i = 0; i < full; i++) {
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

void RDNA3Graphics::runSmu13()
{
	OSDictionary *d = OSDictionary::withCapacity(20);
	if (!d)
		return;
	const char *err = "none";
	bool ok = false, testOk = false, testPlus1 = false, golden = false;
	smu13::MsgResult rt{}, rv{}, ri{};
	smu13::Mailbox mb{};

	if (bootArgFlag("-rdna3-nosmu")) {
		err = "skipped (boot-arg -rdna3-nosmu)";
		LOG("smu13: %s", err);
		goto publish;
	}
	if (!regsOk_ || !regs_) {
		err = "no IpRegTable";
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
		LOG("smu13: mailbox MSG 0x%x ARG 0x%x RESP 0x%x; RESP before = 0x%x", mb.msgDw, mb.argDw, mb.respDw,
		    rreg32(mb.respDw));
		smu13::sendMsg(io, mb, smu13::kMsgTestMessage, 0x12345678u, 0, &rt);
		LOG("smu13: TestMessage(0x12345678) -> %s resp 0x%x (%s) out 0x%08x pre 0x%x poll %u us", smu13::statusName(rt.status),
		    rt.resp, smu13::respName(rt.resp), rt.out, rt.preResp, rt.pollUs);
		smu13::sendMsg(io, mb, smu13::kMsgGetSmuVersion, 0, 0, &rv);
		LOG("smu13: GetSmuVersion -> %s resp 0x%x out 0x%08x (%u.%u.%u) poll %u us", smu13::statusName(rv.status), rv.resp,
		    rv.out, (rv.out >> 16) & 0xFF, (rv.out >> 8) & 0xFF, rv.out & 0xFF, rv.pollUs);
		smu13::sendMsg(io, mb, smu13::kMsgGetDriverIfVersion, 0, 0, &ri);
		LOG("smu13: GetDriverIfVersion -> %s resp 0x%x out 0x%08x poll %u us", smu13::statusName(ri.status), ri.resp,
		    ri.out, ri.pollUs);
		testOk = rt.status == smu13::kOk;
		testPlus1 = testOk && rt.out == 0x12345679u;
		ok = testOk && rv.status == smu13::kOk && ri.status == smu13::kOk;
		golden = ok && rv.out == 0x004e8300u && ri.out == 0x40u;
		if (!ok) err = "message failed";
	}

publish:
	dictBool(d, "test_ok", testOk);
	dictNum(d, "test_param", 0x12345678u);
	dictNum(d, "test_out", rt.out);
	dictBool(d, "test_out_is_param_plus_1", testPlus1);
	dictNum(d, "test_resp", rt.resp);
	dictNum(d, "smu_version", rv.out);
	{
		char v[24];
		snprintf(v, sizeof(v), "%u.%u.%u", (rv.out >> 16) & 0xFF, (rv.out >> 8) & 0xFF, rv.out & 0xFF);
		dictStr(d, "smu_version_str", v);
	}
	dictNum(d, "smu_version_resp", rv.resp);
	dictNum(d, "driver_if_version", ri.out);
	dictNum(d, "driver_if_resp", ri.resp);
	dictBool(d, "ok", ok);
	dictBool(d, "golden_match", golden);
	dictStr(d, "error", err);
	dictNum(d, "writes", rt.writes + rv.writes + ri.writes);
	setProperty("RDNA3Smu13", d);
	d->release();
	LOG("smu13 done: ok=%d golden_match=%d (%s)", ok, golden, err);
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
	bool ok = false, coherent = false, crcOk = false;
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

	// 4. BAR0 -> VRAM coherence (pattern through BAR0 + HDP flush, read back through MM_INDEX)
	coherent = bar0VramCoherent(regs::kPspFwBufVramOffset, &coherenceBad);
	LOG("psp13: BAR0/VRAM coherence at VRAM+0x%llx: %s", regs::kPspFwBufVramOffset, coherent ? "OK" : "FAILED");
	if (!coherent) {
		err = "BAR0/VRAM coherence check failed";
		goto publish;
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
