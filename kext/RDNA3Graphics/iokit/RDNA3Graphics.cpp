// SPDX-License-Identifier: MIT
// RDNA3Graphics — Phase 1.0. See RDNA3Graphics.hpp.
#include "RDNA3Graphics.hpp"

#include <IOKit/IOLib.h>
#include <libkern/OSAtomic.h>
#include <libkern/libkern.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>

#include "amd/discovery.hpp"
#include "amd/navi31_regs.hpp"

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
		runHwProbe();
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
