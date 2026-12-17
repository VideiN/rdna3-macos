// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Vermilion contributors (IOAccelPhxNativeClient, adapted)
// RDNA3Graphics — Phase 2.6 (task 018): N48N user client. See RDNA3UserClient.hpp.
// Adapted from Vermilion src/vermilion-boot/phx_client.cpp (doHello, doQueryInfo, doReadRegs, doBoCreate, doBoFree,
// finishFree, reap, settleOverlaps, doGemVa, doCtx, ibCovered, doSubmit, clientClose, clientMemoryForType, shape),
// phx_wait.cpp (doWaitSeq: 20 us spin, then 50 us timed sleeps, capped at PHXN_WAIT_CAP_NS) and phx_classes.cpp
// (ensureVmid, waitGpuPastLast). MIT; THIRD_PARTY_NOTICES.md.
#include "RDNA3UserClient.hpp"

#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <libkern/OSAtomic.h>
#include <mach/mach_time.h>
#include <string.h>

#include "RDNA3Graphics.hpp"
#include "amd/gpuvm.hpp"
#include "amd/n48n_abi.h"
#include "amd/rdna3_fb_abi.h"
#include "amd/rdna3_surfmark_abi.h"

#define LOG(fmt, ...) IOLog("[RDNA3] " fmt "\n", ##__VA_ARGS__)

OSDefineMetaClassAndStructors(IOAccelRDNA3NativeClient, IOUserClient)

using namespace rdna3;

namespace {
constexpr uint32_t kKextBuild = 1603;   // 0.16.3
constexpr uint64_t kRecoverGraceNs = 250000000ull;   // task 029: after a soft recovery, up to 250 ms more for the target
constexpr uint32_t kWaitSpinUs = 20, kWaitStepUs = 50;
// task 029 (d1): a waiter checks the stall clock this often while it waits, so the recovery fires near the 1 s
// threshold instead of at the end of a long WAITSEQ timeout (a stalled wave keeps the GPU at ~145 W)
constexpr uint64_t kRecoverCheckNs = 50000000ull;

uint64_t nowNs()
{
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns;
}

// Exact shape check, as in the contract: scalar counts and struct sizes must match, no descriptors.
bool shape(const IOExternalMethodArguments *a, uint32_t sin, uint32_t sout, uint32_t stin, uint32_t stout)
{
	return a->scalarInputCount == sin && a->scalarOutputCount == sout && a->structureInputSize == stin &&
	       a->structureOutputSize == stout && !a->structureInputDescriptor && !a->structureOutputDescriptor;
}
}  // namespace

// ---- lifecycle ------------------------------------------------------------------------------------------------

bool IOAccelRDNA3NativeClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type))
		return false;
	task_ = owningTask;
	privileged_ = clientHasPrivilege(owningTask, kIOClientPrivilegeAdministrator) == kIOReturnSuccess;
	lock_ = IOLockAlloc();
	sleepLock_ = IOLockAlloc();
	bos_ = static_cast<Bo *>(IOMalloc(sizeof(Bo) * PHXN_MAX_BOS));
	if (bos_) bzero(bos_, sizeof(Bo) * PHXN_MAX_BOS);
	return lock_ && sleepLock_ && bos_ && growMaps();
}

bool IOAccelRDNA3NativeClient::start(IOService *provider)
{
	owner_ = OSDynamicCast(RDNA3Graphics, provider);
	if (!owner_ || !owner_->uvmReady())
		return false;
	if (!IOUserClient::start(provider))
		return false;
	owner_->uvmClientEvent(0);
	return true;
}

void IOAccelRDNA3NativeClient::boRelease(Bo &b)
{
	if (b.md) {
		if (b.host) {
			// mappings are already gone (finishFree / uvmCtxFree unmap + TLB flush first): unpin, then release
			b.md->complete();
			owner_->uvmHostAccount(-(int64_t)b.size);
			hostUsed_ -= b.size;
		} else if (!b.vram) {
			b.md->complete();
			owner_->uvmGttAccount(-(int64_t)b.size);
			gttUsed_ -= b.size;
		} else {
			owner_->uvmVramFree(b.vramOff, b.size);
			vramUsed_ -= b.size;
		}
		b.md->release();
	} else if (b.hi) {
		owner_->uvmHiFree(b.vramOff, b.size);
		vramUsed_ -= b.size;
	}
	b = Bo{};
	bosLive_--;
}

// The next size of the map table (the first one included). false: at kMaxMaps already, or no kernel memory.
bool IOAccelRDNA3NativeClient::growMaps()
{
	const uint32_t was = maps_.cap, cap = gpuvm::MapTable::nextCap(was);
	void *mem = cap ? IOMalloc(gpuvm::MapTable::bytes(cap)) : nullptr;
	if (!mem)
		return false;
	if (void *old = maps_.adopt(mem, cap))
		IOFree(old, gpuvm::MapTable::bytes(was));
	return true;
}

uint32_t IOAccelRDNA3NativeClient::freeHandle()
{
	for (uint32_t h = 1; h < PHXN_MAX_BOS; h++)
		if (!bos_[h].live)
			return h;
	owner_->uvmTableFull(false, bosLive_);
	return 0;
}

void IOAccelRDNA3NativeClient::boInstall(uint32_t h, const Bo &b)
{
	bos_[h] = b;
	owner_->uvmTableHigh(false, ++bosLive_);
}

void IOAccelRDNA3NativeClient::freeAll()
{
	if (!bos_)
		return;
	maps_.reset();
	for (uint32_t h = 1; h < PHXN_MAX_BOS; h++)
		if (bos_[h].live) boRelease(bos_[h]);
	deferred_ = 0;
}

// Answer 018 / question item 3: (1) wait until the client's last submission retired (<= 2 s), (2) zero its tables,
// HDP flush, TLB flush of its VMID, release the VMID and the context (uvmCtxFree), (3) free the BOs. A client whose work
// did not finish keeps its BOs wired and mapped (leak counted) instead of freeing pages the GPU may still touch.
IOReturn IOAccelRDNA3NativeClient::clientClose()
{
	if (closed_)
		return kIOReturnSuccess;
	closed_ = true;
	bool idle = true;
	if (owner_ && vmCtx_) {
		idle = owner_->uvmCtxFree(vmCtx_, lastSeq_);
		if (idle) vmCtx_ = 0;
	}
	IOLockLock(lock_);
	if (idle)
		freeAll();
	else
		leaked_ = true;
	IOLockUnlock(lock_);
	if (owner_) {
		if (leaked_) owner_->uvmClientEvent(2);
		owner_->uvmClientEvent(1);
		owner_->uvmPublish("client close");
	}
	LOG("uc: client closed (last seq %llu, VMID %u, %s)", lastSeq_, lastVmid_, idle ? "freed" : "NOT IDLE: BOs kept");
	terminate();
	return kIOReturnSuccess;
}

void IOAccelRDNA3NativeClient::free()
{
	if (!closed_ && owner_) {
		// clientDied without clientClose: same order
		bool idle = true;
		if (vmCtx_) idle = owner_->uvmCtxFree(vmCtx_, lastSeq_);
		if (idle && bos_) freeAll();
		owner_->uvmClientEvent(1);
	} else if (!leaked_ && bos_ && owner_) {
		freeAll();
	}
	if (bos_) IOFree(bos_, sizeof(Bo) * PHXN_MAX_BOS);
	if (maps_.m) IOFree(maps_.m, gpuvm::MapTable::bytes(maps_.cap));
	if (lock_) IOLockFree(lock_);
	if (sleepLock_) IOLockFree(sleepLock_);
	bos_ = nullptr;
	maps_ = gpuvm::MapTable{};
	lock_ = sleepLock_ = nullptr;
	IOUserClient::free();
}

IOAccelRDNA3NativeClient::Bo *IOAccelRDNA3NativeClient::findBo(uint32_t h)
{
	if (h == 0 || h >= PHXN_MAX_BOS || !bos_[h].live || bos_[h].freeSeq)
		return nullptr;
	return &bos_[h];
}

IOReturn IOAccelRDNA3NativeClient::clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory)
{
	IOLockLock(lock_);
	Bo *b = findBo(type);
	if (!b) {
		IOLockUnlock(lock_);
		return kIOReturnNotFound;
	}
	if (b->host) {   // the caller already has these pages; never map them a second time
		IOLockUnlock(lock_);
		return kIOReturnNotPermitted;
	}
	if (b->hi || !b->md || !gpuvm::boMmapAllowed(b->bits)) {   // task 044: above BAR0, no CPU address exists
		IOLockUnlock(lock_);
		return kIOReturnUnsupported;
	}
	b->md->retain();
	*memory = b->md;
	*options = b->vram ? kIOMapWriteCombineCache : 0;   // BAR0 aperture: write-combined, as the kext's own mapping
	IOLockUnlock(lock_);
	return kIOReturnSuccess;
}

bool IOAccelRDNA3NativeClient::ensureCtx()
{
	if (vmCtx_) return true;
	vmCtx_ = owner_->uvmCtxAlloc();
	return vmCtx_ != 0;
}

// ---- dispatch -------------------------------------------------------------------------------------------------

IOReturn IOAccelRDNA3NativeClient::externalMethod(uint32_t selector, IOExternalMethodArguments *a, IOExternalMethodDispatch *,
                                         OSObject *, void *)
{
	if (!owner_ || !owner_->uvmReady() || closed_)
		return kIOReturnNotReady;
	if (selector == PHXN_SEL_WAITSEQ)
		return hello_ ? doWaitSeq(a) : kIOReturnNotReady;   // waits without the client lock
	if (selector == PHXN_SEL_SURFGPUMARK)
		return hello_ ? doSurfGpuMark(a) : kIOReturnNotReady;   // touches no client state; NMXAccel takes its own lock
	IOLockLock(lock_);
	reap();
	IOReturn r;
	if (selector != PHXN_SEL_HELLO && !hello_) {
		r = kIOReturnNotReady;
	} else {
		switch (selector) {
		case PHXN_SEL_HELLO:     r = doHello(a); break;
		case PHXN_SEL_QUERYINFO: r = doQueryInfo(a); break;
		case PHXN_SEL_READREGS:  r = doReadRegs(a); break;
		case PHXN_SEL_BOCREATE:  r = doBoCreate(a); break;
		case PHXN_SEL_BOFREE:    r = doBoFree(a); break;
		case PHXN_SEL_GEMVA:     r = doGemVa(a); break;
		case PHXN_SEL_CTX:       r = doCtx(a); break;
		case PHXN_SEL_SUBMIT:    r = doSubmit(a); break;
		case PHXN_SEL_BOIMPORTHOST: r = doBoImportHost(a); break;
		case RDNA3_SEL_FB_READ:  r = doFbRead(a); break;
		case RDNA3_SEL_SCANOUT:  r = doScanout(a); break;
		case RDNA3_SEL_SMU_METRICS: r = doSmuMetrics(a); break;
		case RDNA3_SEL_DCN_FLIP: r = doDcnFlip(a); break;
		default:                 r = kIOReturnBadArgument; break;
		}
	}
	IOLockUnlock(lock_);
	return r;
}

IOReturn IOAccelRDNA3NativeClient::doHello(IOExternalMethodArguments *a)
{
	if (!shape(a, 2, 4, 0, 0))
		return kIOReturnBadArgument;
	if (a->scalarInput[1] != 0 && a->scalarInput[1] != PHXN_HELLO_F_MINOR)
		return kIOReturnBadArgument;
	if (a->scalarInput[0] != PHXN_ABI_VERSION)
		return kIOReturnUnsupported;
	hello_ = true;
	a->scalarOutput[0] = PHXN_ABI_VERSION | (a->scalarInput[1] ? (uint64_t)PHXN_ABI_MINOR << 16 : 0);
	a->scalarOutput[1] = kKextBuild;
	a->scalarOutput[2] = PHXN_MAX_IBS;
	a->scalarOutput[3] = vmCtx_ ? owner_->uvmVmidOf(vmCtx_) : 0;   // 0 until the context is first bound
	return kIOReturnSuccess;
}

IOReturn IOAccelRDNA3NativeClient::doQueryInfo(IOExternalMethodArguments *a)
{
	if (!shape(a, 0, 0, 0, sizeof(phxn_info)))
		return kIOReturnBadArgument;
	phxn_info inf;
	bzero(&inf, sizeof(inf));
	owner_->uvmFillInfo(&inf);
	inf.abi_version = PHXN_ABI_VERSION;
	inf.kext_build = kKextBuild;
	inf.reserved[2] = PHXN_ABI_MINOR;
	inf.vmid = vmCtx_ ? owner_->uvmVmidOf(vmCtx_) : 0;
	inf.seq_emitted = emitted_;
	inf.seq_retired = owner_->uvmRetired();
	bcopy(&inf, a->structureOutput, sizeof(inf));
	return kIOReturnSuccess;
}

IOReturn IOAccelRDNA3NativeClient::doReadRegs(IOExternalMethodArguments *a)
{
	if (a->scalarInputCount != 3 || a->scalarOutputCount != 0 || a->structureInputSize != 0 ||
	    a->structureOutputDescriptor)
		return kIOReturnBadArgument;
	const uint64_t count = a->scalarInput[1];
	if (count < 1 || count > 16 || a->scalarInput[2] != 0xFFFFFFFFull || a->structureOutputSize != count * 4 ||
	    a->scalarInput[0] > 0xFFFFFFFFull)
		return kIOReturnBadArgument;
	// answer 019: every client may read SMUIO GOLDEN_TSC (Mesa AMDGPU_INFO_TIMESTAMP); the rest stays admin-only
	if (!privileged_ && !owner_->uvmTscWindow(a->scalarInput[0], count))
		return kIOReturnNotPrivileged;
	return owner_->uvmReadRegs((uint32_t)a->scalarInput[0], (uint32_t)count, static_cast<uint32_t *>(a->structureOutput));
}

// Task 022 (answer D7): selector 99 FB_READ. Administrator only, read-only, bounded to the published framebuffer slice;
// the bytes go straight from the BAR0 mapping into the caller's buffer (prepared for the copy, released before return).
IOReturn IOAccelRDNA3NativeClient::doScanout(IOExternalMethodArguments *a)
{
	if (!shape(a, 0, 1 + rdna3::scanout::kStatusRegs, 0, 0))
		return kIOReturnBadArgument;
	if (!privileged_)
		return kIOReturnNotPrivileged;
	return owner_->scanoutStatus(a->scalarOutput);
}

// Task 026 R-f: selector 97 SMU_METRICS. Administrator only, read-only (one SMU table read into the driver table).
IOReturn IOAccelRDNA3NativeClient::doSmuMetrics(IOExternalMethodArguments *a)
{
	if (!shape(a, 0, 0, 0, sizeof(rdna3_smu_sample)))
		return kIOReturnBadArgument;
	if (!privileged_)
		return kIOReturnNotPrivileged;
	return owner_->smuMetrics(static_cast<rdna3_smu_sample *>(a->structureOutput));
}

// task 032: selector 100, root only. Action 0 = vbl-info, 1..3 = RDNA3_FLIP_QUERY / _TO / _PRIME_B.
// Task 038: selector 30. RADV marks every surface a WindowServer command buffer writes as pending at commit and ready at
// GPU completion; NMXAccel's swap waits for a pending surface before it copies it to the scanout buffer. Without these
// marks it copied CoreDisplay's display surfaces while their GPU write was still queued (an older frame on screen).
// Only the mark plane is forwarded; NMXAccel itself takes marks from WindowServer alone.
IOReturn IOAccelRDNA3NativeClient::doSurfGpuMark(IOExternalMethodArguments *a)
{
	if (!shape(a, 2, 1, 0, 0))
		return kIOReturnBadArgument;
	a->scalarOutput[0] = RDNA3_SURFMARK_OFF;
	if (a->scalarInput[0] > 0xFFFFFFFFull || !rdna3_surfmark_plane_ok(a->scalarInput[1]))
		return kIOReturnSuccess;
	static IOService *accel;   // NMXAccel never unloads once matched; one reference kept, as fNative in the accelerator
	if (!accel) {
		OSDictionary *m = IOService::serviceMatching(RDNA3_SURFMARK_SERVICE);
		IOService *s = m ? IOService::copyMatchingService(m) : nullptr;
		if (m)
			m->release();
		if (!s) {
			owner_->uvmSurfMark(false);
			return kIOReturnSuccess;
		}
		if (!OSCompareAndSwapPtr(nullptr, s, &accel))
			s->release();
	}
	const OSSymbol *fn = OSSymbol::withCStringNoCopy(RDNA3_SURFMARK_FN);
	if (!fn)
		return kIOReturnSuccess;
	rdna3_surfmark_esc e = {};
	e.version = RDNA3_SURFMARK_VERSION;
	e.surface_id = static_cast<uint32_t>(a->scalarInput[0]);
	e.plane = static_cast<uint32_t>(a->scalarInput[1]);
	e.status = RDNA3_SURFMARK_OFF;
	const IOReturn r = accel->callPlatformFunction(fn, false, &e, current_task(),
	                                               reinterpret_cast<void *>(static_cast<uintptr_t>(RDNA3_SURFMARK_CMD)), nullptr);
	fn->release();
	a->scalarOutput[0] = r == kIOReturnSuccess ? e.status : RDNA3_SURFMARK_OFF;
	owner_->uvmSurfMark(r == kIOReturnSuccess && e.status == 0);
	return kIOReturnSuccess;
}

IOReturn IOAccelRDNA3NativeClient::doDcnFlip(IOExternalMethodArguments *a)
{
	if (a->scalarInputCount != 2 || a->scalarOutputCount != 0 || a->structureInputSize != 0 ||
	    a->structureInputDescriptor || a->structureOutputDescriptor)
		return kIOReturnBadArgument;
	if (!privileged_)
		return kIOReturnNotPrivileged;
	const uint64_t action = a->scalarInput[0], index = a->scalarInput[1];
	if (action == 0) {
		if (a->structureOutputSize != sizeof(rdna3_vbl_info))
			return kIOReturnBadArgument;
		rdna3_vbl_info *v = static_cast<rdna3_vbl_info *>(a->structureOutput);
		bzero(v, sizeof(*v));
		v->version = RDNA3_FB_ABI_VERSION;
		v->size = sizeof(*v);
		return owner_->dcnVblInfo(v);
	}
	if (action > RDNA3_FLIP_PRIME_B || index > 0xffffffffull || a->structureOutputSize != sizeof(rdna3_flip_req))
		return kIOReturnBadArgument;
	rdna3_flip_req *q = static_cast<rdna3_flip_req *>(a->structureOutput);
	bzero(q, sizeof(*q));
	q->version = RDNA3_FB_ABI_VERSION;
	q->size = sizeof(*q);
	q->action = static_cast<uint32_t>(action);
	q->index = static_cast<uint32_t>(index);
	if (action == RDNA3_FLIP_PRIME_B)
		return owner_->dcnFlipPrimeB(q);
	return owner_->dcnFlip(q);
}

IOReturn IOAccelRDNA3NativeClient::doFbRead(IOExternalMethodArguments *a)
{
	if (!shape(a, 3, 1, 0, 0))
		return kIOReturnBadArgument;
	if (!privileged_)
		return kIOReturnNotPrivileged;
	const uint64_t off = a->scalarInput[0], len = a->scalarInput[1], va = a->scalarInput[2];
	if (!owner_->uvmFbReady())
		return kIOReturnNotReady;
	if (!gpuvm::fbReadCheck(off, len, owner_->uvmFbSize()) || !va || va + len < va || !task_)
		return kIOReturnBadArgument;
	IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRange(va, len, kIODirectionIn, task_);
	if (!md)
		return kIOReturnNoMemory;
	IOReturn r = md->prepare(kIODirectionIn);
	if (r == kIOReturnSuccess) {
		r = owner_->uvmFbRead(off, len, md);
		md->complete(kIODirectionIn);
	}
	md->release();
	if (r == kIOReturnSuccess)
		a->scalarOutput[0] = len;
	return r;
}

// ---- BOs ------------------------------------------------------------------------------------------------------

IOReturn IOAccelRDNA3NativeClient::doBoCreate(IOExternalMethodArguments *a)
{
	if (!shape(a, 0, 4, sizeof(phxn_gem_create_in), 0))
		return kIOReturnBadArgument;
	const phxn_gem_create_in *in = static_cast<const phxn_gem_create_in *>(a->structureInput);
	uint64_t size = in->bo_size;
	if (size == 0 || size > (1ull << 32))
		return kIOReturnBadArgument;
	size = (size + 4095) & ~4095ull;
	const uint64_t align = in->alignment;
	if (align && ((align & (align - 1)) || align > (2ull << 20)))
		return kIOReturnBadArgument;
	const uint64_t d = in->domains, f = in->domain_flags;
	if (d == 0 || (d & ~(uint64_t)(PHX_AMDGPU_GEM_DOMAIN_GTT | PHX_AMDGPU_GEM_DOMAIN_VRAM)))
		return kIOReturnUnsupported;
	if (f & (PHX_AMDGPU_GEM_CREATE_ENCRYPTED | PHX_AMDGPU_GEM_CREATE_CP_MQD_GFX9 | PHX_AMDGPU_GEM_CREATE_PREEMPTIBLE))
		return kIOReturnUnsupported;
	const uint32_t h = freeHandle();
	if (!h)
		return kIOReturnNoResources;

	Bo b{};
	b.live = true;
	b.size = b.len = size;
	// Task 044: VRAM the caller will never map (NO_CPU_ACCESS) comes from Hi-VRAM, above BAR0, which leaves the visible
	// pool to BOs that need it. No room there: the rules below, unchanged.
	// VRAM requested: the visible pool (64 KiB granules, zeroed, CPU-mappable through BAR0). Full: task 033 spills the
	// BO to GTT (Vermilion b70) whatever the flags, within the GTT budget (gpuvm::placeBo), and counts it.
	const bool wantVram = (d & PHX_AMDGPU_GEM_DOMAIN_VRAM) != 0;
	bool vramOk = false, hiOk = false;
	if (gpuvm::wantHiVram(wantVram, f, owner_->uvmHiOn())) {
		uint64_t off = 0;
		const uint64_t hsize = gpuvm::hiRound(size);
		if (owner_->uvmHiAlloc(hsize, &off)) {
			hiOk = true;
			b.vram = b.hi = true;
			b.vramOff = off;
			b.size = hsize;
			b.domain = PHX_AMDGPU_GEM_DOMAIN_VRAM;
			b.bits = PHXN_PLACED_HI_POOL | PHXN_PLACED_ZEROED;
			vramUsed_ += hsize;
		}
	}
	if (wantVram && !hiOk) {
		uint64_t off = 0;
		const uint64_t vsize = (size + gpuvm::kBoGranule - 1) & ~(uint64_t)(gpuvm::kBoGranule - 1);
		if (owner_->uvmVramAlloc(vsize, &off)) {
			b.md = IOMemoryDescriptor::withPhysicalAddress(owner_->uvmBar0Phys() + off, size, kIODirectionInOut);
			if (!b.md) {
				owner_->uvmVramFree(off, vsize);
				return kIOReturnNoMemory;
			}
			vramOk = true;
			b.vram = true;
			b.vramOff = off;
			b.size = vsize;   // granules are owned whole; the map / CPU size stays `size` (md length)
			b.domain = PHX_AMDGPU_GEM_DOMAIN_VRAM;
			b.bits = PHXN_PLACED_CPU_MAPPABLE | PHXN_PLACED_ZEROED;
			vramUsed_ += vsize;
		}
	}
	const gpuvm::Place place = gpuvm::placeBo(wantVram, hiOk, vramOk, size, owner_->uvmGttUsed());
	if (place == gpuvm::kPlaceRefuse)
		return kIOReturnNoMemory;
	if (place != gpuvm::kPlaceVram && place != gpuvm::kPlaceHi) {
		if (!owner_->uvmGttReserve(size))   // the same budget, taken atomically against other clients
			return kIOReturnNoMemory;
		// page alignment only: the GPU maps BOs page by page (Vermilion: a larger alignment made XNU allocate
		// physically contiguous memory)
		IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::inTaskWithOptions(
		    kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared, size, PAGE_SIZE);
		if (md && md->prepare() != kIOReturnSuccess) {
			md->release();
			md = nullptr;
		}
		if (!md) {
			owner_->uvmGttAccount(-(int64_t)size);
			return kIOReturnNoMemory;
		}
		bzero(md->getBytesNoCopy(), size);
		b.md = md;
		b.kva = static_cast<uint8_t *>(md->getBytesNoCopy());
		b.domain = PHX_AMDGPU_GEM_DOMAIN_GTT;
		// a spilled VRAM BO: CPU-mappable like any GTT BO (clientMemoryForType maps its pages), and said so, since the
		// caller asked for VRAM, which it would have mapped through BAR0
		b.bits = place == gpuvm::kPlaceSpill ? PHXN_PLACED_CPU_MAPPABLE | PHXN_PLACED_ZEROED : PHXN_PLACED_ZEROED;
		if (place == gpuvm::kPlaceSpill)
			owner_->uvmVisSpill();
		gttUsed_ += size;
	}
	boInstall(h, b);
	a->scalarOutput[0] = h;
	a->scalarOutput[1] = b.vram ? size : b.size;
	a->scalarOutput[2] = b.domain;
	a->scalarOutput[3] = b.bits;
	return kIOReturnSuccess;
}

// Selector 21 (task 021, answer 021 D2): pin the caller's pages as a GTT-like BO. The GPU maps it later through GEMVA
// (uvmMapGtt walks the physical pages: SYSTEM | SNOOPED). No kernel mapping, so it is never a fence target or flushed;
// clientMemoryForType refuses it. Released by BOFREE / close after unmap + TLB flush: complete(), then release().
IOReturn IOAccelRDNA3NativeClient::doBoImportHost(IOExternalMethodArguments *a)
{
	if (!shape(a, 4, 4, 0, 0))
		return kIOReturnBadArgument;
	const uint64_t va = a->scalarInput[0], size = a->scalarInput[1];
	if (!task_)
		return kIOReturnNotPermitted;
	switch (gpuvm::hostImportCheck(va, size, a->scalarInput[2], a->scalarInput[3], hostUsed_, owner_->uvmHostUsed())) {
	case gpuvm::kHostOk: break;
	case gpuvm::kHostNoResources: return kIOReturnNoResources;
	default: return kIOReturnBadArgument;
	}
	const uint32_t h = freeHandle();
	if (!h)
		return kIOReturnNoResources;
	if (!owner_->uvmHostReserve(size))   // global cap, reserved atomically against other clients
		return kIOReturnNoResources;
	IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRange(va, size, kIODirectionInOut, task_);
	if (!md) {
		owner_->uvmHostAccount(-(int64_t)size);
		return kIOReturnNoMemory;
	}
	// read-write always: a read-only or unmapped range fails here and is refused, never mapped writable for the GPU
	const IOReturn pr = md->prepare(kIODirectionInOut);
	if (pr != kIOReturnSuccess) {
		md->release();
		owner_->uvmHostAccount(-(int64_t)size);
		LOG("uc: host import 0x%llx+0x%llx: prepare 0x%x", va, size, pr);
		return pr == kIOReturnNoMemory || pr == kIOReturnNoResources ? kIOReturnNoMemory : kIOReturnNotPermitted;
	}
	Bo b{};
	b.live = true;
	b.md = md;
	b.size = b.len = size;
	b.domain = PHX_AMDGPU_GEM_DOMAIN_GTT;
	b.bits = PHXN_PLACED_HOST_IMPORT;
	b.host = true;
	boInstall(h, b);
	hostUsed_ += size;
	a->scalarOutput[0] = h;
	a->scalarOutput[1] = size;
	a->scalarOutput[2] = 0;
	a->scalarOutput[3] = b.bits;
	return kIOReturnSuccess;
}

bool IOAccelRDNA3NativeClient::dropMap(uint32_t pos)
{
	const gpuvm::Map e = maps_.at(pos);
	if (e.unmapSeq)
		deferred_--;
	bos_[e.handle].maps--;
	maps_.removeAt(pos);
	return !vmCtx_ || owner_->uvmUnmap(vmCtx_, e.va, e.size) == kIOReturnSuccess;
}

void IOAccelRDNA3NativeClient::finishFree(uint32_t h)
{
	bool unmapped = true;
	for (uint32_t i = maps_.n; i-- > 0 && bos_[h].maps;)   // downwards: a removal moves only what was already seen
		if (maps_.at(i).handle == h && !dropMap(i))
			unmapped = false;
	// order for host imports: unmap -> TLB flush (acknowledged) -> complete() -> release(). Without the TLB
	// acknowledgement the caller's pages stay pinned (counted as a leak) rather than unpinned under a stale TLB.
	if (bos_[h].host && !unmapped) {
		LOG("uc: host BO %u: TLB flush not acknowledged, pages stay pinned", h);
		owner_->uvmClientEvent(2);
		bos_[h].freeSeq = 0;
		bos_[h].md = nullptr;   // dropped from the table; the descriptor stays prepared (leaked on purpose)
		bos_[h].live = false;
		bosLive_--;
		return;
	}
	if (bos_[h].hi && !unmapped) {   // the same for Hi-VRAM: never another process's memory under a stale TLB
		LOG("uc: Hi-VRAM BO %u: TLB flush not acknowledged, its memory stays allocated", h);
		owner_->uvmClientEvent(2);
		vramUsed_ -= bos_[h].size;
		bos_[h] = Bo{};
		bosLive_--;
		return;
	}
	boRelease(bos_[h]);
}

bool IOAccelRDNA3NativeClient::waitRetired(uint64_t s)
{
	for (int i = 0; i < 2000 && owner_->uvmRetired() < s; i++)
		IODelay(1000);
	return owner_->uvmRetired() >= s;
}

IOReturn IOAccelRDNA3NativeClient::doBoFree(IOExternalMethodArguments *a)
{
	if (!shape(a, 1, 0, 0, 0))
		return kIOReturnBadArgument;
	const uint32_t h = (uint32_t)a->scalarInput[0];
	Bo *b = findBo(h);
	if (!b)
		return kIOReturnNotFound;
	// the GPU may still run work that uses this BO: released by reap() once the client's last submission retired
	if (gpuvm::freeMustDefer(vmCtx_ != 0, owner_->uvmRetired(), lastSeq_)) {
		b->freeSeq = lastSeq_;
		deferred_++;
		return kIOReturnSuccess;
	}
	finishFree(h);
	return kIOReturnSuccess;
}

void IOAccelRDNA3NativeClient::reap()
{
	if (!deferred_)
		return;
	const uint64_t r = owner_->uvmRetired();
	if (r == reapedAt_)
		return;
	reapedAt_ = r;
	for (uint32_t i = maps_.n; i-- > 0 && deferred_;)
		if (maps_.at(i).unmapSeq && maps_.at(i).unmapSeq <= r)
			(void)dropMap(i);
	for (uint32_t h = 1; h < PHXN_MAX_BOS && deferred_; h++)
		if (bos_[h].live && gpuvm::deferredReady(bos_[h].freeSeq, r)) {
			deferred_--;
			bos_[h].freeSeq = 0;
			finishFree(h);
		}
}

// A new map over a VA whose release still waits for the GPU: finish that release first.
bool IOAccelRDNA3NativeClient::settleOverlaps(uint64_t va, uint64_t size)
{
	for (uint32_t p = maps_.firstEndingAfter(va); p < maps_.n && maps_.at(p).va < va + size;) {
		const uint32_t h = maps_.at(p).handle;
		const bool unmapOnly = maps_.at(p).unmapSeq != 0;
		const uint64_t s = unmapOnly ? maps_.at(p).unmapSeq : bos_[h].freeSeq;
		if (!s) {
			p++;   // a live map: the caller refuses the overlap
			continue;
		}
		if (!waitRetired(s))
			return false;
		if (unmapOnly) {
			(void)dropMap(p);
		} else {
			deferred_--;
			bos_[h].freeSeq = 0;
			finishFree(h);
		}
		p = maps_.firstEndingAfter(va);   // the BO may have had other maps anywhere
	}
	return true;
}

// ---- GPU VA ---------------------------------------------------------------------------------------------------

IOReturn IOAccelRDNA3NativeClient::mapBo(Bo &b, uint64_t va, uint64_t off, uint64_t size, uint32_t flags)
{
	if (!ensureCtx())
		return kIOReturnNoResources;
	return b.vram ? owner_->uvmMapVram(vmCtx_, va, b.vramOff + off, size, flags)
	              : owner_->uvmMapGtt(vmCtx_, va, b.md, off, size, flags);
}

IOReturn IOAccelRDNA3NativeClient::doGemVa(IOExternalMethodArguments *a)
{
	if (!shape(a, 0, 0, sizeof(phxn_gem_va), 0))
		return kIOReturnBadArgument;
	const phxn_gem_va *v = static_cast<const phxn_gem_va *>(a->structureInput);
	if (v->_pad || v->vm_timeline_point || v->vm_timeline_syncobj_out || v->num_syncobj_handles ||
	    v->input_fence_syncobj_handles)
		return kIOReturnBadArgument;
	if (v->handle == 0 || (v->flags & PHX_AMDGPU_VM_PAGE_PRT))
		return kIOReturnUnsupported;
	if (v->operation == PHX_AMDGPU_VA_OP_CLEAR || v->operation == PHX_AMDGPU_VA_OP_REPLACE)
		return kIOReturnUnsupported;
	if (v->operation != PHX_AMDGPU_VA_OP_MAP && v->operation != PHX_AMDGPU_VA_OP_UNMAP)
		return kIOReturnBadArgument;
	Bo *b = findBo(v->handle);
	if (!b)
		return kIOReturnNotFound;
	if (!gpuvm::vaCanonical(v->va_address))
		return kIOReturnBadArgument;
	const uint64_t va = v->va_address & gpuvm::kVaMask;
	if (((v->va_address | v->offset_in_bo | v->map_size) & 4095) || v->map_size == 0)
		return kIOReturnBadArgument;
	if (va < gpuvm::kVaLowFirst || va + v->map_size > (1ull << 48) || va + v->map_size < va)
		return kIOReturnBadArgument;
	const uint64_t boLen = b->len;
	if (v->offset_in_bo + v->map_size > boLen || v->offset_in_bo + v->map_size < v->offset_in_bo)
		return kIOReturnBadArgument;

	if (v->operation == PHX_AMDGPU_VA_OP_MAP) {
		if (deferred_ && !settleOverlaps(va, v->map_size))
			return kIOReturnTimeout;
		if (maps_.overlaps(va, v->map_size))
			return kIOReturnBadArgument;   // overlaps a live map
		if (maps_.n == maps_.cap && !growMaps()) {
			owner_->uvmTableFull(true, maps_.n);
			return kIOReturnNoMemory;
		}
		const IOReturn r = mapBo(*b, va, v->offset_in_bo, v->map_size, v->flags);
		if (r != kIOReturnSuccess)
			return r;
		(void)maps_.insert(gpuvm::Map{v->handle, v->flags, va, v->map_size, v->offset_in_bo, 0});   // checked above
		b->maps++;
		owner_->uvmTableHigh(true, maps_.n);
		return kIOReturnSuccess;
	}
	const uint32_t p = maps_.find(va);
	if (p == maps_.n)
		return kIOReturnBadArgument;
	gpuvm::Map &m = maps_.at(p);
	if (m.unmapSeq || m.handle != v->handle || m.va != va || m.size != v->map_size)
		return kIOReturnBadArgument;
	if (gpuvm::freeMustDefer(vmCtx_ != 0, owner_->uvmRetired(), lastSeq_)) {   // cleared by reap() once the GPU is past it
		m.unmapSeq = lastSeq_;
		deferred_++;
		return kIOReturnSuccess;
	}
	(void)dropMap(p);
	return kIOReturnSuccess;
}

IOReturn IOAccelRDNA3NativeClient::doCtx(IOExternalMethodArguments *a)
{
	if (!shape(a, 0, 0, sizeof(phxn_ctx), sizeof(phxn_ctx)))
		return kIOReturnBadArgument;
	phxn_ctx in, out;
	bcopy(a->structureInput, &in, sizeof(in));
	bzero(&out, sizeof(out));
	if (in.op == PHX_AMDGPU_CTX_OP_ALLOC_CTX) {
		uint32_t id = 1;
		while (id <= PHXN_MAX_CTX && ctx_[id])
			id++;
		if (id > PHXN_MAX_CTX)
			return kIOReturnNoResources;
		ctx_[id] = true;
		out.op = id;
	} else if (in.op == PHX_AMDGPU_CTX_OP_FREE_CTX) {
		if (in.ctx_id == 0 || in.ctx_id > PHXN_MAX_CTX || !ctx_[in.ctx_id])
			return kIOReturnNotFound;
		ctx_[in.ctx_id] = false;
	} else if (in.op == PHX_AMDGPU_CTX_OP_QUERY_STATE2) {
		out.op = 0;   // no GPU reset / recovery in this phase
	} else {
		return kIOReturnBadArgument;
	}
	bcopy(&out, a->structureOutput, sizeof(out));
	return kIOReturnSuccess;
}

// ---- submission -----------------------------------------------------------------------------------------------

bool IOAccelRDNA3NativeClient::ibCovered(uint64_t vaCanon, uint64_t bytes)
{
	uint64_t cur = vaCanon & gpuvm::kVaMask;
	const uint64_t end = cur + bytes;
	while (cur < end) {
		const uint32_t p = maps_.find(cur);
		if (p == maps_.n)
			return false;
		const gpuvm::Map &mp = maps_.at(p);
		if (mp.unmapSeq || bos_[mp.handle].freeSeq || !(mp.flags & PHX_AMDGPU_VM_PAGE_EXECUTABLE))
			return false;
		cur = mp.va + mp.size;
	}
	return true;
}

// Optional (-rdna3-gttflush, answer 018 item 5): write back + invalidate the CPU lines of every GTT BO.
void IOAccelRDNA3NativeClient::flushGtt()
{
	for (uint32_t h = 1; h < PHXN_MAX_BOS; h++) {
		if (!bos_[h].kva)
			continue;
		for (uint64_t o = 0; o < bos_[h].size; o += 64)
			__asm__ volatile("clflush (%0)" ::"r"(bos_[h].kva + o) : "memory");
	}
	__asm__ volatile("mfence" ::: "memory");
}

IOReturn IOAccelRDNA3NativeClient::doSubmit(IOExternalMethodArguments *a)
{
	if (a->scalarInputCount != 0 || a->scalarOutputCount != 1 || a->structureOutputSize != 0 ||
	    a->structureInputDescriptor || a->structureInputSize < sizeof(phxn_cs_in) + sizeof(phxn_cs_ib) ||
	    a->structureInputSize > sizeof(phxn_cs_in) + sizeof(phxn_cs_ib) * PHXN_MAX_IBS)
		return kIOReturnBadArgument;
	const uint8_t *in = static_cast<const uint8_t *>(a->structureInput);
	phxn_cs_in h;
	bcopy(in, &h, sizeof(h));
	if (h.abi != PHXN_ABI_VERSION || h.num_ibs < 1 || h.num_ibs > PHXN_MAX_IBS ||
	    a->structureInputSize != sizeof(h) + h.num_ibs * sizeof(phxn_cs_ib) || h.reserved != 0 ||
	    (h.flags & ~PHXN_CS_HAS_FENCE))
		return kIOReturnBadArgument;
	if (h.ctx_id == 0 || h.ctx_id > PHXN_MAX_CTX || !ctx_[h.ctx_id])
		return kIOReturnNotFound;
	gpuvm::Ib ibs[PHXN_MAX_IBS];
	uint32_t ip0 = 0;
	for (uint32_t i = 0; i < h.num_ibs; i++) {
		phxn_cs_ib ib;
		bcopy(in + sizeof(h) + i * sizeof(ib), &ib, sizeof(ib));
		if (ib._pad ||
		    (ib.ip_type != PHX_AMDGPU_HW_IP_GFX && ib.ip_type != PHX_AMDGPU_HW_IP_COMPUTE &&
		     ib.ip_type != PHX_AMDGPU_HW_IP_VCN_ENC) ||
		    ib.ip_instance != 0 || ib.ring != 0)
			return kIOReturnBadArgument;
		if (ib.ip_type == PHX_AMDGPU_HW_IP_VCN_ENC && (ib.flags || h.num_ibs > vcn4::kMaxFrameIbs))
			return kIOReturnBadArgument;   // task 031: no IB flags on the VCN unified queue, at most 4 IBs a frame
		if (i == 0) ip0 = ib.ip_type;
		else if (ib.ip_type != ip0)
			return kIOReturnBadArgument;   // one engine per submission
		if (ib.ib_bytes == 0 || (ib.ib_bytes & 3) || ib.ib_bytes > gpuvm::kIbMaxDw * 4)
			return kIOReturnBadArgument;
		if (!gpuvm::vaCanonical(ib.va_start) || (ib.va_start & 3))
			return kIOReturnBadArgument;
		if (ib.flags & (PHX_AMDGPU_IB_FLAG_CE | PHX_AMDGPU_IB_FLAG_RESET_GDS_MAX_WAVE_ID | PHX_AMDGPU_IB_FLAGS_SECURE |
		                PHX_AMDGPU_IB_FLAG_EMIT_MEM_SYNC))
			return kIOReturnUnsupported;
		if (ib.flags & ~(uint32_t)(PHX_AMDGPU_IB_FLAG_PREAMBLE | PHX_AMDGPU_IB_FLAG_PREEMPT |
		                           PHX_AMDGPU_IB_FLAG_TC_WB_NOT_INVALIDATE))
			return kIOReturnBadArgument;
		if (!ibCovered(ib.va_start, ib.ib_bytes))
			return kIOReturnBadArgument;
		ibs[i].va = ib.va_start & gpuvm::kVaMask;   // uvmSubmit puts the canonical form in the packet
		ibs[i].dwords = ib.ib_bytes / 4;
	}
	Bo *fb = nullptr;
	if (h.flags & PHXN_CS_HAS_FENCE) {
		fb = findBo(h.fence_handle);
		if (!fb)
			return kIOReturnNotFound;
		if (!fb->kva || (h.fence_offset & 7) || (uint64_t)h.fence_offset + 8 > fb->size)
			return kIOReturnBadArgument;   // the kernel writes the fence: GTT BOs only
	} else if (h.fence_handle || h.fence_offset) {
		return kIOReturnBadArgument;
	}
	if (!ensureCtx())
		return kIOReturnNoResources;
	if (owner_->uvmGttFlush())
		flushGtt();
	uint64_t seq = 0;
	uint32_t vmid = 0;
	const IOReturn r = ip0 == PHX_AMDGPU_HW_IP_VCN_ENC
	                       ? owner_->uvmSubmitVcn(vmCtx_, ibs, h.num_ibs, &seq, &vmid)   // task 031: NotReady if VCN off / stuck
	                       : owner_->uvmSubmit(vmCtx_, ip0 == PHX_AMDGPU_HW_IP_GFX, ibs, h.num_ibs, &seq, &vmid);
	if (r != kIOReturnSuccess)
		return r;
	lastSeq_ = seq;
	emitted_ = seq;
	lastVmid_ = vmid;
	if (fb) {
		pendFenceHandle_ = h.fence_handle;
		pendFenceOffset_ = h.fence_offset;
		pendFenceSeq_ = seq;
	}
	a->scalarOutput[0] = seq;
	return kIOReturnSuccess;
}

// ---- WAITSEQ (phx_wait.cpp: spin 20 us, then 50 us timed sleeps; real-time timeout capped at 2 s) ----------------

IOReturn IOAccelRDNA3NativeClient::doWaitSeq(IOExternalMethodArguments *a)
{
	if (!shape(a, 3, 3, 0, 0))
		return kIOReturnBadArgument;
	IOLockLock(lock_);
	uint64_t target = a->scalarInput[0];
	const uint64_t em = emitted_;
	IOLockUnlock(lock_);
	if (target == PHXN_SEQ_LAST)
		target = em;
	if (target > em)
		return kIOReturnBadArgument;
	uint64_t timeout = a->scalarInput[1];
	if (timeout > PHXN_WAIT_CAP_NS)
		timeout = PHXN_WAIT_CAP_NS;
	uint64_t retired = owner_->uvmRetired();
	const uint64_t w0 = nowNs();
	uint64_t moved = w0;   // task 029: when retired last changed during this wait (the stall clock)
	int rec = -1;
	uint64_t lastCheck = 0;
	auto waitUntil = [&](uint64_t start, uint64_t limit, bool check) {
		while (retired < target) {
			const uint64_t waited = nowNs() - start;
			if (waited >= limit)
				break;
			if (waited < (uint64_t)kWaitSpinUs * 1000) {
				IODelay(5);
			} else {
				uint64_t dl;
				clock_interval_to_deadline(kWaitStepUs, kMicrosecondScale, &dl);
				IOLockLock(sleepLock_);
				IOLockSleepDeadline(sleepLock_, &sleepLock_, dl, THREAD_UNINT);
				IOLockUnlock(sleepLock_);
			}
			const uint64_t r = owner_->uvmRetired();
			const uint64_t n = nowNs();
			if (r != retired)
				moved = n;
			retired = r;
			// task 029 (W4): the stall clock, checked while waiting (uvmRecoverStall acts once per stall, >= 1 s)
			if (check && rec < 0 && retired < target && n - moved >= kRecoverCheckNs && n - lastCheck >= kRecoverCheckNs) {
				lastCheck = n;
				rec = owner_->uvmRecoverStall(retired, n - moved);
				if (rec >= 0)
					retired = owner_->uvmRetired();
			}
		}
	};
	waitUntil(w0, timeout, true);
	// a user VMID stall -> SQ_CMD soft recovery (-rdna3-norecover: never); once more at the timeout if not yet acted
	if (retired < target && rec < 0)
		rec = owner_->uvmRecoverStall(retired, nowNs() - moved);
	if (retired < target && rec == 0) {
		retired = owner_->uvmRetired();
		waitUntil(nowNs(), kRecoverGraceNs, false);   // what was queued behind the killed waves
	}
	const bool reached = retired >= target;
	if (reached) {
		IOLockLock(lock_);
		reap();
		if (owner_->uvmGttFlush())
			flushGtt();
		if (pendFenceSeq_ && pendFenceSeq_ <= retired) {
			Bo *fb = findBo(pendFenceHandle_);
			if (fb && fb->kva && pendFenceOffset_ + 8 <= fb->size)
				bcopy(&pendFenceSeq_, fb->kva + pendFenceOffset_, 8);
			pendFenceSeq_ = 0;
		}
		IOLockUnlock(lock_);
	} else {
		uint32_t lo = 0, hi = 0;
		const uint32_t st = owner_->uvmFaultStatus(&lo, &hi);
		owner_->uvmDiag("WAITSEQ timeout");
		LOG("uc: fence stalled at %llu (want %llu, emitted %llu): VM fault 0x%08x VMID %u CID %u VA 0x%llx", retired,
		    target, em, st, (st >> 20) & 15, (st >> 9) & 0x1ff, (((uint64_t)(hi & 0xf) << 32) | lo) << 12);
	}
	a->scalarOutput[0] = !reached;
	a->scalarOutput[1] = retired;
	a->scalarOutput[2] = em;
	return kIOReturnSuccess;
}
