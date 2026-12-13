// SPDX-License-Identifier: MIT
// Copyright (c) 2026 rdna3-macos contributors
//
// rdna3_msl_test: Metal Shading Language on the RX 7900 XTX through the Metal plugin's shader pipeline (task 020,
// Phase 3.2), without a Metal device:
//
//   .metal --(xcrun metal, build time)--> .air (AIR bitcode)
//          --(Apple libLLVM, GPUCompiler 32023: LLVMParseBitcodeInContext2 + LLVMPrintModuleToString)--> LLVM IR text
//          --(libnvmtl_translate.dylib, LGPL, dlopen only: nvmtl_translate)--> SPIR-V
//          --(SPIR-V reflection below: descriptor bindings, push constants, spec constants)--> Vulkan pipeline
//          --(libvulkan_radeon.dylib, RADV + RDNA3Graphics.kext)--> RX 7900 XTX
//
//   Test 1  device (shared with rdna3_vk_test: identity, exact 832 MiB device-local heap, queues, GOLDEN_TSC)
//   Test M1 MSL compute `add` (c[i] = a[i] + b[i], the metaltest.m kernel) over 4096 floats: bit-exact on the compute
//           queue (KCQ0) and the universal queue (KGQ0)
//   Test M2 MSL vertex + fragment (tri.metal) -> 256x256 RGBA8 triangle on KGQ0, exact pixel checks, optional PPM
//
// The plugin conventions are reproduced exactly (Vermilion nvmtl_vk.c): the kernel's 12-word push constant
// metal2vulkan_dispatch_region {threads_per_grid[3], thread_base[3], threadgroup_base[3], threadgroups_per_grid[3]},
// SpecId 0..2 = threads per threadgroup, and a negative-height viewport (Metal NDC is +y up).
//
// Build (macOS): clang -fobjc-arc -O2 -Wall -Wextra -Werror -I<mesa>/include -Itools rdna3_msl_test.m -o rdna3_msl_test
// Run:  ./rdna3_msl_test --icd libvulkan_radeon.dylib --xlate libnvmtl_translate.dylib --air <dir with add.air tri.air>
//                        [--ppm out.ppm] [--loops N]
#define RDNA3_VK_COMMON_ONLY 1
#include "rdna3_vk_test.c"

#import <Foundation/Foundation.h>

// ---- AIR -> LLVM IR text (Apple libLLVM from the dyld shared cache) -------------------------------------------------

#define APPLE_LIBLLVM "/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/32023/Libraries/libLLVM.dylib"
static void *(*pLLVMContextCreate)(void);
static void (*pLLVMContextDispose)(void *);
static void *(*pLLVMCreateMemoryBufferWithMemoryRangeCopy)(const char *, size_t, const char *);
static int (*pLLVMParseBitcodeInContext2)(void *, void *, void **);
static char *(*pLLVMPrintModuleToString)(void *);
static void (*pLLVMDisposeMessage)(char *);
static void (*pLLVMDisposeModule)(void *);

typedef int32_t (*xlate_fn)(const char *, const char *, uint8_t **, size_t *, char *, size_t);
typedef void (*xlate_free_fn)(uint8_t *, size_t);
static xlate_fn pXlate;
static xlate_free_fn pXlateFree;

static bool load_llvm(void)
{
	void *h = dlopen(APPLE_LIBLLVM, RTLD_NOW | RTLD_LOCAL);
	if (!h) {
		printf("FAIL dlopen(%s): %s\n", APPLE_LIBLLVM, dlerror());
		return false;
	}
#define L(n) (p##n = (__typeof__(p##n))dlsym(h, #n))
	return L(LLVMContextCreate) && L(LLVMContextDispose) && L(LLVMCreateMemoryBufferWithMemoryRangeCopy) &&
	       L(LLVMParseBitcodeInContext2) && L(LLVMPrintModuleToString) && L(LLVMDisposeMessage) &&
	       L(LLVMDisposeModule);
#undef L
}

static char *air_to_ll(const char *path)
{
	NSData *air = [NSData dataWithContentsOfFile:@(path)];
	if (!air) {
		printf("  FAIL cannot read %s\n", path);
		return NULL;
	}
	void *ctx = pLLVMContextCreate();
	// the module takes ownership of the memory buffer
	void *mb = pLLVMCreateMemoryBufferWithMemoryRangeCopy(air.bytes, air.length, "air");
	void *mod = NULL;
	char *ll = NULL;
	if (pLLVMParseBitcodeInContext2(ctx, mb, &mod) || !mod) {
		printf("  FAIL LLVMParseBitcodeInContext2(%s)\n", path);
	} else {
		char *t = pLLVMPrintModuleToString(mod);
		ll = t ? strdup(t) : NULL;
		if (t)
			pLLVMDisposeMessage(t);
		pLLVMDisposeModule(mod);
	}
	pLLVMContextDispose(ctx);
	return ll;
}

// ---- SPIR-V reflection (only what these modules need; anything else is a FAIL, never a guess) -----------------------

#define MAX_BIND 16
struct spv_refl {
	uint32_t nbind, binding[MAX_BIND], set[MAX_BIND];
	bool nonwritable[MAX_BIND];
	uint32_t pc_bytes;        // push-constant block size, 0 if none
	uint32_t spec_ids;        // bit mask of SpecIds present
	bool unsupported;
	char why[160];
};

static bool reflect(const uint32_t *w, size_t nw, struct spv_refl *r)
{
	memset(r, 0, sizeof(*r));
	if (nw < 5 || w[0] != 0x07230203u) {
		snprintf(r->why, sizeof r->why, "bad SPIR-V magic");
		return false;
	}
	const uint32_t bound = w[3];
	uint32_t *set = calloc(bound, 4), *bind = calloc(bound, 4), *ptr_sc = calloc(bound, 4), *ptr_to = calloc(bound, 4);
	uint32_t *var_sc = calloc(bound, 4), *var_ty = calloc(bound, 4), *struct_max_off = calloc(bound, 4);
	uint8_t *has_set = calloc(bound, 1), *has_bind = calloc(bound, 1), *nonwr = calloc(bound, 1), *is_var = calloc(bound, 1);
	for (size_t i = 5; i < nw;) {
		const uint32_t op = w[i] & 0xffff, n = w[i] >> 16;
		if (!n || i + n > nw) {
			snprintf(r->why, sizeof r->why, "truncated instruction at word %zu", i);
			r->unsupported = true;
			break;
		}
		const uint32_t *a = w + i + 1;
		switch (op) {
		case 71:   // OpDecorate
			if (a[0] < bound) {
				if (a[1] == 34) { set[a[0]] = a[2]; has_set[a[0]] = 1; }
				if (a[1] == 33) { bind[a[0]] = a[2]; has_bind[a[0]] = 1; }
				if (a[1] == 24) nonwr[a[0]] = 1;
				if (a[1] == 1 && a[2] < 32) r->spec_ids |= 1u << a[2];   // SpecId
			}
			break;
		case 72:   // OpMemberDecorate ... Offset
			if (a[0] < bound && a[2] == 35 && a[3] + 4 > struct_max_off[a[0]])
				struct_max_off[a[0]] = a[3] + 4;   // the members here are 32-bit scalars (checked below)
			break;
		case 32:   // OpTypePointer result sc type
			if (a[0] < bound) { ptr_sc[a[0]] = a[1]; ptr_to[a[0]] = a[2]; }
			break;
		case 59:   // OpVariable type result sc
			if (a[1] < bound) { var_ty[a[1]] = a[0]; var_sc[a[1]] = a[2]; is_var[a[1]] = 1; }
			break;
		}
		i += n;
	}
	for (uint32_t id = 0; id < bound && !r->unsupported; id++) {
		if (!is_var[id])
			continue;
		const uint32_t sc = var_sc[id];
		if (sc == 12) {   // StorageBuffer
			if (!has_set[id] || !has_bind[id] || r->nbind == MAX_BIND) {
				snprintf(r->why, sizeof r->why, "storage buffer %%%u without set/binding", id);
				r->unsupported = true;
				break;
			}
			r->set[r->nbind] = set[id];
			r->binding[r->nbind] = bind[id];
			r->nonwritable[r->nbind] = nonwr[id];
			r->nbind++;
		} else if (sc == 9) {   // PushConstant
			r->pc_bytes = struct_max_off[ptr_to[var_ty[id]]];
		} else if (sc == 0 || sc == 2 || sc == 5349) {
			snprintf(r->why, sizeof r->why, "resource %%%u in storage class %u (not handled by this test)", id, sc);
			r->unsupported = true;
		}
	}
	free(set); free(bind); free(ptr_sc); free(ptr_to); free(var_sc); free(var_ty); free(struct_max_off);
	free(has_set); free(has_bind); free(nonwr); free(is_var);
	return !r->unsupported;
}

struct spv {
	uint32_t *w;
	size_t bytes;
};

static bool translate(const char *ll, const char *stage, struct spv *o)
{
	uint8_t *out = NULL;
	size_t len = 0;
	char err[1024] = {0};
	const double t0 = now_ms();
	int32_t rc = pXlate(ll, stage, &out, &len, err, sizeof err);
	printf("  nvmtl_translate(%s): rc %d, %zu bytes, %.1f ms%s%s\n", stage, rc, len, now_ms() - t0, err[0] ? ": " : "",
	       err);
	EXPECT(rc == 0 && out && len >= 20 && len % 4 == 0, "translate %s", stage);
	if (rc || !out)
		return false;
	o->w = malloc(len);
	memcpy(o->w, out, len);
	o->bytes = len;
	pXlateFree(out, len);
	EXPECT(o->w[0] == 0x07230203u, "SPIR-V magic 0x%08x", o->w[0]);
	printf("  SPIR-V version %u.%u, id bound %u\n", (o->w[1] >> 16) & 0xff, (o->w[1] >> 8) & 0xff, o->w[3]);
	return o->w[0] == 0x07230203u;
}

// ---- Test M1: MSL compute ------------------------------------------------------------------------------------------

#define M_N 4096u
#define M_TG 64u
struct mcomp_rec {
	VkPipeline pipe;
	VkPipelineLayout layout;
	VkDescriptorSet set;
	uint32_t pc_bytes;
};

static void rec_mcompute(VkCommandBuffer cb, void *arg)
{
	struct mcomp_rec *r = arg;
	// Vermilion nvmtl_vk.c: {threads_per_grid, thread_base, threadgroup_base, threadgroups_per_grid}
	const uint32_t pc[12] = {M_N, 1, 1, 0, 0, 0, 0, 0, 0, M_N / M_TG, 1, 1};
	vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, r->pipe);
	vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, r->layout, 0, 1, &r->set, 0, NULL);
	if (r->pc_bytes)
		vkCmdPushConstants(cb, r->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, r->pc_bytes, pc);
	vkCmdDispatch(cb, M_N / M_TG, 1, 1);
	VkMemoryBarrier mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
	                      .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
	vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0,
	                     NULL);
}

static bool test_m1(struct ctx *c, const char *ll)
{
	printf("Test M1: MSL compute add (AIR -> nvmtl_translate -> SPIR-V -> ACO -> RDNA3)\n");
	const int f0 = g_fail;
	struct spv sp = {0};
	struct spv_refl rf;
	VkShaderModule sm = VK_NULL_HANDLE;
	VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
	VkPipelineLayout pl = VK_NULL_HANDLE;
	VkPipeline pipe = VK_NULL_HANDLE;
	VkDescriptorPool dp = VK_NULL_HANDLE;
	struct buf bufs[3] = {{0}};

	if (!translate(ll, "kernel", &sp))
		goto out;
	bool ok = reflect(sp.w, sp.bytes / 4, &rf);
	printf("  reflection: %u storage buffers, push constants %u B, SpecIds 0x%x%s%s\n", rf.nbind, rf.pc_bytes,
	       rf.spec_ids, rf.why[0] ? ", " : "", rf.why);
	EXPECT(ok, "reflection: %s", rf.why);
	EXPECT(rf.nbind == 3, "storage buffers %u (want a, b, c)", rf.nbind);
	EXPECT(rf.pc_bytes == 0 || rf.pc_bytes == 48, "push constants %u B (want 0 or the 48 B dispatch region)",
	       rf.pc_bytes);
	EXPECT((rf.spec_ids & 7) == 7, "SpecIds 0x%x (want 0..2 = threads per threadgroup)", rf.spec_ids);
	if (!ok || rf.nbind != 3)
		goto out;
	// a and b are read-only, c is written: the reflected binding of each comes from the module (NonWritable says
	// which one is c); a and b are told apart by binding order (the translator keeps Metal's argument order)
	int ia = -1, ib = -1, ic = -1;
	for (uint32_t i = 0; i < 3; i++) {
		EXPECT(rf.set[i] == 0, "binding %u in set %u", rf.binding[i], rf.set[i]);
		if (!rf.nonwritable[i])
			ic = (int)i;
		else if (ia < 0 || rf.binding[i] < rf.binding[ia])
			ib = ia, ia = (int)i;
		else
			ib = (int)i;
	}
	EXPECT(ia >= 0 && ib >= 0 && ic >= 0, "a/b/c by NonWritable: %d %d %d", ia, ib, ic);
	if (ia < 0 || ib < 0 || ic < 0)
		goto out;
	printf("  bindings: a=%u b=%u c=%u (set 0)\n", rf.binding[ia], rf.binding[ib], rf.binding[ic]);

	VKCHECK(shader(c, sp.w, sp.bytes, &sm));
	VkDescriptorSetLayoutBinding b[3];
	for (uint32_t i = 0; i < 3; i++)
		b[i] = (VkDescriptorSetLayoutBinding){.binding = rf.binding[i],
		                                      .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
		                                      .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT};
	VkDescriptorSetLayoutCreateInfo dli = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
	                                       .bindingCount = 3, .pBindings = b};
	VKCHECK(vkCreateDescriptorSetLayout(c->dev, &dli, NULL, &dsl));
	VkPushConstantRange pcr = {.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT, .offset = 0, .size = rf.pc_bytes};
	VkPipelineLayoutCreateInfo pli = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
	                                  .pSetLayouts = &dsl, .pushConstantRangeCount = rf.pc_bytes ? 1u : 0u,
	                                  .pPushConstantRanges = &pcr};
	VKCHECK(vkCreatePipelineLayout(c->dev, &pli, NULL, &pl));
	const uint32_t tg[3] = {M_TG, 1, 1};
	VkSpecializationMapEntry me[3] = {{0, 0, 4}, {1, 4, 4}, {2, 8, 4}};
	VkSpecializationInfo si = {.mapEntryCount = 3, .pMapEntries = me, .dataSize = sizeof tg, .pData = tg};
	VkComputePipelineCreateInfo cpi = {
		.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
		.stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
		          .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = sm, .pName = "main", .pSpecializationInfo = &si},
		.layout = pl};
	double t0 = now_ms();
	VKCHECK(vkCreateComputePipelines(c->dev, VK_NULL_HANDLE, 1, &cpi, NULL, &pipe));
	printf("  compute pipeline (ACO) %.1f ms\n", now_ms() - t0);

	const VkMemoryPropertyFlags hv = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
	for (int i = 0; i < 3; i++)
		VKCHECK(buf_create(c, M_N * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, hv, 0, &bufs[i]));
	VkDescriptorPoolSize ps = {.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 3};
	VkDescriptorPoolCreateInfo dpi = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1,
	                                  .poolSizeCount = 1, .pPoolSizes = &ps};
	VKCHECK(vkCreateDescriptorPool(c->dev, &dpi, NULL, &dp));
	VkDescriptorSet set;
	VkDescriptorSetAllocateInfo dai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
	                                   .descriptorPool = dp, .descriptorSetCount = 1, .pSetLayouts = &dsl};
	VKCHECK(vkAllocateDescriptorSets(c->dev, &dai, &set));
	const int role[3] = {ia, ib, ic};   // bufs[0] = a, bufs[1] = b, bufs[2] = c
	VkDescriptorBufferInfo bi[3];
	VkWriteDescriptorSet wr[3];
	for (int i = 0; i < 3; i++) {
		bi[i] = (VkDescriptorBufferInfo){bufs[i].b, 0, VK_WHOLE_SIZE};
		wr[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
		                               .dstBinding = rf.binding[role[i]], .descriptorCount = 1,
		                               .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi[i]};
	}
	vkUpdateDescriptorSets(c->dev, 3, wr, 0, NULL);

	static const char *qn[2] = {"compute queue (KCQ0)", "universal queue (KGQ0)"};
	for (int q = 0; q < 2; q++) {
		float *A = bufs[0].p, *B = bufs[1].p, *C = bufs[2].p;
		// exactly representable sums: integers and binary fractions well inside float's 24-bit mantissa
		for (uint32_t i = 0; i < M_N; i++) {
			A[i] = (float)i * 0.5f + (float)q;
			B[i] = 1000.0f - (float)(i % 97) * 0.25f;
			uint32_t poison = 0x7FC0DEADu;
			memcpy(&C[i], &poison, 4);
		}
		struct mcomp_rec r = {pipe, pl, set, rf.pc_bytes};
		double ms = 0;
		VkResult vr = submit_once(c, q ? c->qf_univ : c->qf_comp, q ? c->q_univ : c->q_comp, rec_mcompute, &r, &ms);
		uint32_t okn = 0, first_bad = UINT32_MAX;
		for (uint32_t i = 0; i < M_N; i++) {
			const float want = A[i] + B[i];
			if (!memcmp(&C[i], &want, 4))
				okn++;
			else if (first_bad == UINT32_MAX)
				first_bad = i;
		}
		printf("  %s: VkResult %d, %u/%u bit-exact, %.3f ms submit->fence\n", qn[q], (int)vr, okn, M_N, ms);
		EXPECT(vr == VK_SUCCESS, "submit %d", (int)vr);
		EXPECT(okn == M_N, "%u/%u, first bad [%u] = %g (want %g)", okn, M_N, first_bad,
		       first_bad < M_N ? C[first_bad] : 0.0, first_bad < M_N ? A[first_bad] + B[first_bad] : 0.0);
	}
out:
	for (int i = 0; i < 3; i++)
		buf_destroy(c, &bufs[i]);
	if (dp)
		vkDestroyDescriptorPool(c->dev, dp, NULL);
	if (pipe)
		vkDestroyPipeline(c->dev, pipe, NULL);
	if (pl)
		vkDestroyPipelineLayout(c->dev, pl, NULL);
	if (dsl)
		vkDestroyDescriptorSetLayout(c->dev, dsl, NULL);
	if (sm)
		vkDestroyShaderModule(c->dev, sm, NULL);
	free(sp.w);
	printf("Test M1: %s\n", g_fail == f0 ? "PASS" : "FAIL");
	return g_fail == f0;
}

// ---- Test M2: MSL vertex + fragment ---------------------------------------------------------------------------------

#define W 256u
#define H 256u
static const uint8_t kClear[4] = {0, 0, 64, 255}, kTri[4] = {255, 128, 0, 255};
static const double kV[3][2] = {{128, 32}, {32, 224}, {224, 224}};   // pixels (tri.metal's NDC, y up)

static double edge(const double *a, const double *b, double x, double y)
{
	return (b[0] - a[0]) * (y - a[1]) - (b[1] - a[1]) * (x - a[0]);
}
static bool inside(double x, double y)
{
	const double e0 = edge(kV[0], kV[1], x, y), e1 = edge(kV[1], kV[2], x, y), e2 = edge(kV[2], kV[0], x, y);
	return (e0 > 0 && e1 > 0 && e2 > 0) || (e0 < 0 && e1 < 0 && e2 < 0);
}
static bool px_is(const uint8_t *p, const uint8_t *want)
{
	return p[0] == want[0] && p[1] == want[1] && p[2] == want[2] && p[3] == want[3];
}

struct mgfx_rec {
	VkRenderPass rp;
	VkFramebuffer fb;
	VkPipeline pipe;
	VkImage img;
	VkBuffer dst;
};

static void rec_mdraw(VkCommandBuffer cb, void *arg)
{
	struct mgfx_rec *r = arg;
	VkClearValue cv = {.color.float32 = {kClear[0] / 255.0f, kClear[1] / 255.0f, kClear[2] / 255.0f, 1.0f}};
	VkRenderPassBeginInfo rb = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = r->rp,
	                            .framebuffer = r->fb, .renderArea = {{0, 0}, {W, H}}, .clearValueCount = 1,
	                            .pClearValues = &cv};
	vkCmdBeginRenderPass(cb, &rb, VK_SUBPASS_CONTENTS_INLINE);
	vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, r->pipe);
	vkCmdDraw(cb, 3, 1, 0, 0);
	vkCmdEndRenderPass(cb);
	VkBufferImageCopy bic = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {W, H, 1}};
	vkCmdCopyImageToBuffer(cb, r->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, r->dst, 1, &bic);
	VkMemoryBarrier mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
	                      .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
	vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
}

static bool test_m2(struct ctx *c, const char *ll, const char *ppm)
{
	printf("Test M2: MSL vertex + fragment (tri.metal) -> 256x256 RGBA8 on KGQ0\n");
	const int f0 = g_fail;
	struct spv vsp = {0}, fsp = {0};
	struct spv_refl vr_, fr_;
	VkImage img = VK_NULL_HANDLE;
	VkDeviceMemory imem = VK_NULL_HANDLE;
	VkImageView view = VK_NULL_HANDLE;
	VkRenderPass rp = VK_NULL_HANDLE;
	VkFramebuffer fb = VK_NULL_HANDLE;
	VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
	VkPipelineLayout pl = VK_NULL_HANDLE;
	VkPipeline pipe = VK_NULL_HANDLE;
	struct buf dst = {0};

	if (!translate(ll, "vertex", &vsp) || !translate(ll, "fragment", &fsp))
		goto out;
	EXPECT(reflect(vsp.w, vsp.bytes / 4, &vr_), "VS reflection: %s", vr_.why);
	EXPECT(reflect(fsp.w, fsp.bytes / 4, &fr_), "FS reflection: %s", fr_.why);
	printf("  reflection: VS %u buffers %u B push, FS %u buffers %u B push\n", vr_.nbind, vr_.pc_bytes, fr_.nbind,
	       fr_.pc_bytes);
	EXPECT(vr_.nbind == 0 && fr_.nbind == 0 && vr_.pc_bytes == 0 && fr_.pc_bytes == 0,
	       "tri.metal binds no resources");

	VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
	                        .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {W, H, 1}, .mipLevels = 1,
	                        .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
	                        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
	                        .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
	VKCHECK(vkCreateImage(c->dev, &ii, NULL, &img));
	VkMemoryRequirements mr;
	vkGetImageMemoryRequirements(c->dev, img, &mr);
	int t = find_mem(c, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
	EXPECT(t >= 0, "no device-local type for the image");
	if (t < 0)
		goto out;
	VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
	                           .memoryTypeIndex = (uint32_t)t};
	VKCHECK(vkAllocateMemory(c->dev, &ai, NULL, &imem));
	VKCHECK(vkBindImageMemory(c->dev, img, imem, 0));
	VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img,
	                            .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
	                            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
	VKCHECK(vkCreateImageView(c->dev, &vi, NULL, &view));
	VkAttachmentDescription att = {.format = VK_FORMAT_R8G8B8A8_UNORM, .samples = VK_SAMPLE_COUNT_1_BIT,
	                               .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
	                               .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
	                               .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
	                               .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
	                               .finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL};
	VkAttachmentReference ref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
	VkSubpassDescription sp = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1,
	                           .pColorAttachments = &ref};
	VkSubpassDependency dep = {.srcSubpass = 0, .dstSubpass = VK_SUBPASS_EXTERNAL,
	                           .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
	                           .dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT,
	                           .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
	                           .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT};
	VkRenderPassCreateInfo rpi = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 1,
	                              .pAttachments = &att, .subpassCount = 1, .pSubpasses = &sp,
	                              .dependencyCount = 1, .pDependencies = &dep};
	VKCHECK(vkCreateRenderPass(c->dev, &rpi, NULL, &rp));
	VkFramebufferCreateInfo fbi = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = rp,
	                               .attachmentCount = 1, .pAttachments = &view, .width = W, .height = H,
	                               .layers = 1};
	VKCHECK(vkCreateFramebuffer(c->dev, &fbi, NULL, &fb));
	VKCHECK(shader(c, vsp.w, vsp.bytes, &vs));
	VKCHECK(shader(c, fsp.w, fsp.bytes, &fs));
	VkPipelineLayoutCreateInfo pli = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
	VKCHECK(vkCreatePipelineLayout(c->dev, &pli, NULL, &pl));
	VkPipelineShaderStageCreateInfo st[2] = {
		{.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
		 .module = vs, .pName = "main"},
		{.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
		 .module = fs, .pName = "main"},
	};
	VkPipelineVertexInputStateCreateInfo vin = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
	VkPipelineInputAssemblyStateCreateInfo ia = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
		.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
	// Metal NDC is +y up: the plugin's negative-height viewport (Vermilion nvmtl_vk.c)
	VkViewport vp = {0, (float)H, (float)W, -(float)H, 0, 1};
	VkRect2D sc = {{0, 0}, {W, H}};
	VkPipelineViewportStateCreateInfo vps = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
	                                         .viewportCount = 1, .pViewports = &vp, .scissorCount = 1,
	                                         .pScissors = &sc};
	VkPipelineRasterizationStateCreateInfo rs = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL,
		.cullMode = VK_CULL_MODE_NONE, .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f};
	VkPipelineMultisampleStateCreateInfo msi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
	                                            .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
	VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xF};
	VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
	                                          .attachmentCount = 1, .pAttachments = &cba};
	VkGraphicsPipelineCreateInfo gpi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2,
	                                    .pStages = st, .pVertexInputState = &vin, .pInputAssemblyState = &ia,
	                                    .pViewportState = &vps, .pRasterizationState = &rs,
	                                    .pMultisampleState = &msi, .pColorBlendState = &cb, .layout = pl,
	                                    .renderPass = rp, .subpass = 0};
	double t0 = now_ms();
	VKCHECK(vkCreateGraphicsPipelines(c->dev, VK_NULL_HANDLE, 1, &gpi, NULL, &pipe));
	printf("  graphics pipeline (ACO VS+FS) %.1f ms\n", now_ms() - t0);
	VKCHECK(buf_create(c, W * H * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
	                   VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
	                   VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &dst));
	memset(dst.p, 0xA5, W * H * 4);
	struct mgfx_rec r = {rp, fb, pipe, img, dst.b};
	double ms = 0;
	VkResult vr = submit_once(c, c->qf_univ, c->q_univ, rec_mdraw, &r, &ms);
	printf("  draw + copy: VkResult %d, %.3f ms submit->fence\n", (int)vr, ms);
	EXPECT(vr == VK_SUCCESS, "submit %d", (int)vr);
	if (vr)
		goto out;
	const uint8_t *px = dst.p;
	uint32_t tri = 0, clr = 0, other = 0, mis_in = 0, mis_out = 0, expect_in = 0;
	for (uint32_t y = 0; y < H; y++)
		for (uint32_t x = 0; x < W; x++) {
			const uint8_t *p = px + (y * W + x) * 4;
			const bool is_t = px_is(p, kTri), is_c = px_is(p, kClear);
			tri += is_t;
			clr += is_c;
			other += !is_t && !is_c;
			const double cx = x + 0.5, cy = y + 0.5;
			bool all_in = true, all_out = true;
			for (int dy = -1; dy <= 1; dy++)
				for (int dx = -1; dx <= 1; dx++) {
					const bool in = inside(cx + dx, cy + dy);
					all_in &= in;
					all_out &= !in;
				}
			expect_in += inside(cx, cy);
			mis_in += all_in && !is_t;
			mis_out += all_out && !is_c;
		}
	const double area = 0.5 * 192.0 * 192.0;
	printf("  pixels: triangle %u, clear %u, other %u; analytic area %.0f, centres inside %u; interior mismatches %u, "
	       "exterior mismatches %u\n",
	       tri, clr, other, area, expect_in, mis_in, mis_out);
	static const uint32_t kIn[5][2] = {{128, 160}, {128, 100}, {80, 200}, {176, 200}, {128, 215}};
	static const uint32_t kOut[6][2] = {{0, 0}, {255, 0}, {0, 255}, {255, 255}, {128, 16}, {40, 40}};
	for (int i = 0; i < 5; i++) {
		const uint8_t *p = px + (kIn[i][1] * W + kIn[i][0]) * 4;
		EXPECT(px_is(p, kTri), "interior (%u,%u) = %u,%u,%u,%u", kIn[i][0], kIn[i][1], p[0], p[1], p[2], p[3]);
	}
	for (int i = 0; i < 6; i++) {
		const uint8_t *p = px + (kOut[i][1] * W + kOut[i][0]) * 4;
		EXPECT(px_is(p, kClear), "exterior (%u,%u) = %u,%u,%u,%u", kOut[i][0], kOut[i][1], p[0], p[1], p[2], p[3]);
	}
	EXPECT(tri == 18432, "triangle pixels %u (want 18432)", tri);
	EXPECT(clr == 47104, "clear pixels %u (want 47104)", clr);
	EXPECT(other == 0, "%u pixels of an unexpected colour", other);
	EXPECT(mis_in == 0 && mis_out == 0, "coverage mismatches %u / %u", mis_in, mis_out);
	if (ppm) {
		FILE *f = fopen(ppm, "wb");
		EXPECT(f != NULL, "cannot write %s", ppm);
		if (f) {
			fprintf(f, "P6\n%u %u\n255\n", W, H);
			for (uint32_t i = 0; i < W * H; i++)
				fwrite(px + i * 4, 1, 3, f);
			fclose(f);
			printf("  wrote %s\n", ppm);
		}
	}
out:
	buf_destroy(c, &dst);
	if (pipe)
		vkDestroyPipeline(c->dev, pipe, NULL);
	if (pl)
		vkDestroyPipelineLayout(c->dev, pl, NULL);
	if (vs)
		vkDestroyShaderModule(c->dev, vs, NULL);
	if (fs)
		vkDestroyShaderModule(c->dev, fs, NULL);
	if (fb)
		vkDestroyFramebuffer(c->dev, fb, NULL);
	if (rp)
		vkDestroyRenderPass(c->dev, rp, NULL);
	if (view)
		vkDestroyImageView(c->dev, view, NULL);
	if (img)
		vkDestroyImage(c->dev, img, NULL);
	if (imem)
		vkFreeMemory(c->dev, imem, NULL);
	free(vsp.w);
	free(fsp.w);
	printf("Test M2: %s\n", g_fail == f0 ? "PASS" : "FAIL");
	return g_fail == f0;
}

// ---- main -------------------------------------------------------------------------------------------------------

static bool run_once(int loop, const char *add_ll, const char *tri_ll, const char *ppm)
{
	struct ctx c = {0};
	const int f0 = g_fail;
	printf("==== loop %d: new VkInstance ====\n", loop);
	VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "rdna3_msl_test",
	                         .apiVersion = VK_API_VERSION_1_3};
	VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
	VkResult r = vkCreateInstance(&ici, NULL, &c.inst);
	EXPECT(r == VK_SUCCESS, "vkCreateInstance %d", (int)r);
	if (r)
		return false;
	if (!load_instance(c.inst)) {
		EXPECT(0, "instance entry points");
		return false;
	}
	if (test1(&c)) {
		test_m1(&c, add_ll);
		test_m2(&c, tri_ll, ppm);
	}
	if (c.dev) {
		EXPECT(vkDeviceWaitIdle(c.dev) == VK_SUCCESS, "vkDeviceWaitIdle");
		vkDestroyDevice(c.dev, NULL);
	}
	vkDestroyInstance(c.inst, NULL);
	printf("==== loop %d: %s ====\n", loop, g_fail == f0 ? "PASS" : "FAIL");
	return g_fail == f0;
}

int main(int argc, char **argv)
{
	@autoreleasepool {
		const char *icd = "./libvulkan_radeon.dylib", *xl = "./libnvmtl_translate.dylib", *air = ".", *ppm = NULL;
		int loops = 2;
		for (int i = 1; i < argc; i++) {
			if (!strcmp(argv[i], "--icd") && i + 1 < argc)
				icd = argv[++i];
			else if (!strcmp(argv[i], "--xlate") && i + 1 < argc)
				xl = argv[++i];
			else if (!strcmp(argv[i], "--air") && i + 1 < argc)
				air = argv[++i];
			else if (!strcmp(argv[i], "--ppm") && i + 1 < argc)
				ppm = argv[++i];
			else if (!strcmp(argv[i], "--loops") && i + 1 < argc)
				loops = atoi(argv[++i]);
			else {
				fprintf(stderr, "usage: %s [--icd lib] [--xlate lib] [--air dir] [--ppm out.ppm] [--loops N]\n",
				        argv[0]);
				return 2;
			}
		}
		if (!load_llvm())
			return 1;
		void *xh = dlopen(xl, RTLD_NOW | RTLD_LOCAL);
		pXlate = xh ? (xlate_fn)dlsym(xh, "nvmtl_translate") : NULL;
		pXlateFree = xh ? (xlate_free_fn)dlsym(xh, "nvmtl_translate_free") : NULL;
		if (!pXlate || !pXlateFree) {
			printf("FAIL translator %s: %s\n", xl, xh ? "missing nvmtl_translate" : dlerror());
			return 1;
		}
		printf("translator %s, Apple libLLVM %s\n", xl, APPLE_LIBLLVM);
		char path[1024];
		snprintf(path, sizeof path, "%s/add.air", air);
		char *add_ll = air_to_ll(path);
		snprintf(path, sizeof path, "%s/tri.air", air);
		char *tri_ll = air_to_ll(path);
		if (!add_ll || !tri_ll)
			return 1;
		printf("AIR -> LLVM IR: add %zu chars, tri %zu chars\n", strlen(add_ll), strlen(tri_ll));
		void *h = dlopen(icd, RTLD_NOW | RTLD_LOCAL);
		if (!h) {
			printf("FAIL dlopen(%s): %s\n", icd, dlerror());
			return 1;
		}
		typedef VkResult(VKAPI_PTR * PFN_negotiate)(uint32_t *);
		PFN_negotiate neg = (PFN_negotiate)dlsym(h, "vk_icdNegotiateLoaderICDInterfaceVersion");
		gipa = (PFN_vkGetInstanceProcAddr)dlsym(h, "vk_icdGetInstanceProcAddr");
		uint32_t ver = 5;
		if (neg)
			neg(&ver);
		if (!gipa || !load_global()) {
			printf("FAIL ICD entry points\n");
			return 1;
		}
		bool ok = true;
		for (int l = 1; l <= loops; l++)
			ok &= run_once(l, add_ll, tri_ll, l == 1 ? ppm : NULL);
		printf("rdna3_msl_test: %d passed, %d failed -> %s\n", g_pass, g_fail, ok && !g_fail ? "PASS" : "FAIL");
		free(add_ll);
		free(tri_ll);
		return ok && !g_fail ? 0 : 1;
	}
}
