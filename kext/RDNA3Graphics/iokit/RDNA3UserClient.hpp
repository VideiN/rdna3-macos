// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Vermilion contributors (IOAccelPhxNativeClient, adapted)
// RDNA3Graphics — Phase 2.6 (task 018): the RADV-compatible "N48N" IOUserClient (UC type 0x4E34384E, ABI 1.12,
// selectors 0..8, since task 021 21 BO_IMPORT_HOST, since task 022 the private 99 FB_READ of amd/n48n_abi.h). Class name
// IOAccelRDNA3NativeClient since task 022 (0.8.0): WindowServer's sandbox admits iokit-open only for IOAccel* classes
// (Vermilion ABI 1.9 renamed its client IOAccelNavi48NativeClient for the same reason); the files keep their names. Adapted from Vermilion src/vermilion-boot/phx_client.cpp, phx_wait.cpp and
// phx_classes.cpp (MIT; THIRD_PARTY_NOTICES.md). Changes: no scanout / surface-mark / debug selectors (the
// PolyForm-NC vermilion-accel code is not used), real visible-VRAM BOs next to the GTT ones, IOBufferMemoryDescriptor
// prepare() / complete(), READREGS limited to a read-only allowlist, the hardware VMID taken from the kext (1..7).
#pragma once

#include <IOKit/IOUserClient.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOBufferMemoryDescriptor.h>

#include "amd/map_table.hpp"

class RDNA3Graphics;

class IOAccelRDNA3NativeClient : public IOUserClient {
	OSDeclareDefaultStructors(IOAccelRDNA3NativeClient)

public:
	bool initWithTask(task_t owningTask, void *securityID, UInt32 type) override;
	bool start(IOService *provider) override;
	IOReturn clientClose() override;
	void free() override;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *a, IOExternalMethodDispatch *dispatch,
	                        OSObject *target, void *reference) override;
	IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override;

private:
	struct Bo {
		IOMemoryDescriptor *md;   // GTT: IOBufferMemoryDescriptor (prepared); VRAM: physical BAR0 range; Hi-VRAM: none
		uint64_t size;            // what it occupies (VRAM: whole granules)
		uint64_t len;             // what may be mapped (the size asked for, whole pages)
		uint32_t domain, bits;
		uint8_t *kva;             // GTT only (kernel mapping)
		uint64_t vramOff;         // VRAM only
		uint64_t freeSeq;         // deferred BOFREE: released once this seqno retired
		uint32_t maps;            // entries of maps_ with this handle (deferred unmaps included)
		bool live;                // the handle is in use
		bool vram;
		bool hi;                  // task 044: vram above BAR0, GPU only
		bool host;                // selector 21: caller pages pinned with withAddressRange + prepare()
	};

	RDNA3Graphics *owner_ = nullptr;
	IOLock *lock_ = nullptr;
	IOLock *sleepLock_ = nullptr;   // WAITSEQ timed sleeps (never signalled)
	bool privileged_ = false, hello_ = false, leaked_ = false, closed_ = false;
	uint32_t vmCtx_ = 0;            // kext VM context (taken on the first map / submit)
	uint64_t lastSeq_ = 0, emitted_ = 0;
	uint32_t lastVmid_ = 0;
	Bo *bos_ = nullptr;             // PHXN_MAX_BOS, index = handle
	uint32_t bosLive_ = 0;
	rdna3::gpuvm::MapTable maps_;   // task 048: in VA order, grows 256 -> 8192 (amd/map_table.hpp)
	bool ctx_[65] = {};
	uint32_t deferred_ = 0;
	uint64_t reapedAt_ = ~0ull;
	uint32_t pendFenceHandle_ = 0, pendFenceOffset_ = 0;
	uint64_t pendFenceSeq_ = 0;
	uint64_t gttUsed_ = 0, vramUsed_ = 0, hostUsed_ = 0;
	task_t task_ = nullptr;         // owning task (host imports); valid while the client lives

	bool ensureCtx();
	Bo *findBo(uint32_t h);
	uint32_t freeHandle();          // 0 = the BO table is full (counted)
	void boInstall(uint32_t h, const Bo &b);
	bool growMaps();
	bool dropMap(uint32_t pos);     // entry, page tables, TLB; false = the TLB flush was not acknowledged
	void boRelease(Bo &b);
	void finishFree(uint32_t h);
	void freeAll();
	void reap();
	bool waitRetired(uint64_t s);
	bool settleOverlaps(uint64_t va, uint64_t size);
	bool ibCovered(uint64_t vaCanon, uint64_t bytes);
	void flushGtt();
	IOReturn mapBo(Bo &b, uint64_t va, uint64_t off, uint64_t size, uint32_t flags);

	IOReturn doHello(IOExternalMethodArguments *a);
	IOReturn doQueryInfo(IOExternalMethodArguments *a);
	IOReturn doReadRegs(IOExternalMethodArguments *a);
	IOReturn doBoCreate(IOExternalMethodArguments *a);
	IOReturn doBoFree(IOExternalMethodArguments *a);
	IOReturn doGemVa(IOExternalMethodArguments *a);
	IOReturn doCtx(IOExternalMethodArguments *a);
	IOReturn doSubmit(IOExternalMethodArguments *a);
	IOReturn doWaitSeq(IOExternalMethodArguments *a);
	IOReturn doBoImportHost(IOExternalMethodArguments *a);
	IOReturn doFbRead(IOExternalMethodArguments *a);
	IOReturn doScanout(IOExternalMethodArguments *a);   // task 026: selector 98
	IOReturn doSmuMetrics(IOExternalMethodArguments *a);   // task 026 R-f: selector 97
	IOReturn doDcnFlip(IOExternalMethodArguments *a);      // task 032: selector 100
	IOReturn doSurfGpuMark(IOExternalMethodArguments *a);  // task 038: selector 30
};
