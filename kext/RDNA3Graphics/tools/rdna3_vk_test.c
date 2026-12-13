// SPDX-License-Identifier: MIT
// Copyright (c) 2026 rdna3-macos contributors
//
// rdna3_vk_test: real Vulkan on the RX 7900 XTX through RDNA3Graphics.kext and Mesa RADV (Darwin backend), with no
// Vulkan loader: dlopen(libvulkan_radeon.dylib) + vk_icdGetInstanceProcAddr (task 019, Phase 3.1).
//
//   Test 1  device enumeration: name, IDs, RADV driver, heaps, queue families, timestamp period, calibrated
//           timestamps (SMUIO GOLDEN_TSC through the non-privileged ReadRegs window)
//   Test 2  compute: SPIR-V -> ACO -> RDNA3, out[i] = in[i] * 3 + 7 over 1024 uint32, on the compute queue (KCQ0)
//           and the universal queue (KGQ0), output in GTT and in host-visible VRAM: 4 x 1024/1024 exact
//   Test 3  3D: VS + FS, render pass clear + vkCmdDraw(3) into a 256x256 RGBA8 image on the universal queue (KGQ0),
//           copy to a host buffer, exact pixel checks, analytic area window, optional PPM
//   Test 4  VK_EXT_external_memory_host (task 021, kext selector 21 BO_IMPORT_HOST): two posix_memalign buffers
//           imported as VkDeviceMemory, the Test 2 shader reads one and writes the other on both queues, checked in
//           the malloc'd memory itself (4 x 1024/1024 exact); an unaligned pointer is refused
//
// The whole sequence runs twice per process (a fresh VkInstance each time); prints PASS/FAIL lines and exits 0 only
// when every check passed.
//
// Build (macOS): clang -O2 -Wall -Wextra -Werror -I<mesa>/include -Itools rdna3_vk_test.c -o rdna3_vk_test
// Run:           ./rdna3_vk_test [--icd path/libvulkan_radeon.dylib] [--ppm out.ppm] [--loops N]
#define VK_NO_PROTOTYPES 1
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifndef RDNA3_VK_COMMON_ONLY
#include "shaders/scale.comp.spv.h"
#include "shaders/tri.frag.spv.h"
#include "shaders/tri.vert.spv.h"
#endif

static int g_pass, g_fail;
#define EXPECT(cond, ...)                                                                                              \
	do {                                                                                                           \
		if (cond) {                                                                                            \
			g_pass++;                                                                                      \
		} else {                                                                                               \
			g_fail++;                                                                                      \
			printf("  FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond);                                       \
			printf(__VA_ARGS__);                                                                           \
			printf("\n");                                                                                  \
		}                                                                                                      \
	} while (0)
#define VKCHECK(call)                                                                                                  \
	do {                                                                                                           \
		VkResult r_ = (call);                                                                                  \
		if (r_ != VK_SUCCESS) {                                                                                \
			g_fail++;                                                                                      \
			printf("  FAIL %s:%d: %s -> VkResult %d\n", __FILE__, __LINE__, #call, (int)r_);               \
			goto out;                                                                                      \
		}                                                                                                      \
	} while (0)

static double now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

// ---- dispatch ---------------------------------------------------------------------------------------------------

static PFN_vkGetInstanceProcAddr gipa;
#define FN(name) static PFN_##name name
FN(vkCreateInstance);
FN(vkDestroyInstance);
FN(vkEnumeratePhysicalDevices);
FN(vkGetPhysicalDeviceProperties2);
FN(vkGetPhysicalDeviceMemoryProperties);
FN(vkGetPhysicalDeviceQueueFamilyProperties);
FN(vkEnumerateDeviceExtensionProperties);
FN(vkCreateDevice);
FN(vkGetDeviceProcAddr);
FN(vkDestroyDevice);
FN(vkGetDeviceQueue);
FN(vkAllocateMemory);
FN(vkFreeMemory);
FN(vkMapMemory);
FN(vkUnmapMemory);
FN(vkCreateBuffer);
FN(vkGetMemoryHostPointerPropertiesEXT);
FN(vkDestroyBuffer);
FN(vkGetBufferMemoryRequirements);
FN(vkBindBufferMemory);
FN(vkCreateImage);
FN(vkDestroyImage);
FN(vkGetImageMemoryRequirements);
FN(vkBindImageMemory);
FN(vkCreateImageView);
FN(vkDestroyImageView);
FN(vkCreateShaderModule);
FN(vkDestroyShaderModule);
FN(vkCreateDescriptorSetLayout);
FN(vkDestroyDescriptorSetLayout);
FN(vkCreatePipelineLayout);
FN(vkDestroyPipelineLayout);
FN(vkCreateComputePipelines);
FN(vkCreateGraphicsPipelines);
FN(vkDestroyPipeline);
FN(vkCreateDescriptorPool);
FN(vkDestroyDescriptorPool);
FN(vkAllocateDescriptorSets);
FN(vkUpdateDescriptorSets);
FN(vkCreateRenderPass);
FN(vkDestroyRenderPass);
FN(vkCreateFramebuffer);
FN(vkDestroyFramebuffer);
FN(vkCreateCommandPool);
FN(vkDestroyCommandPool);
FN(vkAllocateCommandBuffers);
FN(vkBeginCommandBuffer);
FN(vkEndCommandBuffer);
FN(vkCmdBindPipeline);
FN(vkCmdBindDescriptorSets);
FN(vkCmdPushConstants);
FN(vkCmdDispatch);
FN(vkCmdPipelineBarrier);
FN(vkCmdBeginRenderPass);
FN(vkCmdEndRenderPass);
FN(vkCmdDraw);
FN(vkCmdCopyImageToBuffer);
FN(vkCreateFence);
FN(vkDestroyFence);
FN(vkWaitForFences);
FN(vkGetFenceStatus);
FN(vkQueueSubmit);
FN(vkQueueWaitIdle);
FN(vkDeviceWaitIdle);
FN(vkGetCalibratedTimestampsKHR);
FN(vkGetPhysicalDeviceCalibrateableTimeDomainsKHR);

#define LI(inst, name) (name = (PFN_##name)gipa(inst, #name))

static bool load_global(void)
{
	return LI(NULL, vkCreateInstance) != NULL;
}

static bool load_instance(VkInstance i)
{
	LI(i, vkDestroyInstance);
	LI(i, vkEnumeratePhysicalDevices);
	LI(i, vkGetPhysicalDeviceProperties2);
	LI(i, vkGetPhysicalDeviceMemoryProperties);
	LI(i, vkGetPhysicalDeviceQueueFamilyProperties);
	LI(i, vkEnumerateDeviceExtensionProperties);
	LI(i, vkCreateDevice);
	LI(i, vkGetDeviceProcAddr);
	LI(i, vkGetPhysicalDeviceCalibrateableTimeDomainsKHR);
	return vkDestroyInstance && vkEnumeratePhysicalDevices && vkGetPhysicalDeviceProperties2 &&
	       vkGetPhysicalDeviceMemoryProperties && vkGetPhysicalDeviceQueueFamilyProperties &&
	       vkEnumerateDeviceExtensionProperties && vkCreateDevice && vkGetDeviceProcAddr;
}

#define LD(dev, name) (name = (PFN_##name)vkGetDeviceProcAddr(dev, #name), ok &= name != NULL)
static bool load_device(VkDevice d, bool calibrated)
{
	bool ok = true;
	LD(d, vkDestroyDevice);
	LD(d, vkGetDeviceQueue);
	LD(d, vkAllocateMemory);
	LD(d, vkFreeMemory);
	LD(d, vkMapMemory);
	LD(d, vkUnmapMemory);
	LD(d, vkCreateBuffer);
	LD(d, vkDestroyBuffer);
	LD(d, vkGetBufferMemoryRequirements);
	LD(d, vkBindBufferMemory);
	LD(d, vkCreateImage);
	LD(d, vkDestroyImage);
	LD(d, vkGetImageMemoryRequirements);
	LD(d, vkBindImageMemory);
	LD(d, vkCreateImageView);
	LD(d, vkDestroyImageView);
	LD(d, vkCreateShaderModule);
	LD(d, vkDestroyShaderModule);
	LD(d, vkCreateDescriptorSetLayout);
	LD(d, vkDestroyDescriptorSetLayout);
	LD(d, vkCreatePipelineLayout);
	LD(d, vkDestroyPipelineLayout);
	LD(d, vkCreateComputePipelines);
	LD(d, vkCreateGraphicsPipelines);
	LD(d, vkDestroyPipeline);
	LD(d, vkCreateDescriptorPool);
	LD(d, vkDestroyDescriptorPool);
	LD(d, vkAllocateDescriptorSets);
	LD(d, vkUpdateDescriptorSets);
	LD(d, vkCreateRenderPass);
	LD(d, vkDestroyRenderPass);
	LD(d, vkCreateFramebuffer);
	LD(d, vkDestroyFramebuffer);
	LD(d, vkCreateCommandPool);
	LD(d, vkDestroyCommandPool);
	LD(d, vkAllocateCommandBuffers);
	LD(d, vkBeginCommandBuffer);
	LD(d, vkEndCommandBuffer);
	LD(d, vkCmdBindPipeline);
	LD(d, vkCmdBindDescriptorSets);
	LD(d, vkCmdPushConstants);
	LD(d, vkCmdDispatch);
	LD(d, vkCmdPipelineBarrier);
	LD(d, vkCmdBeginRenderPass);
	LD(d, vkCmdEndRenderPass);
	LD(d, vkCmdDraw);
	LD(d, vkCmdCopyImageToBuffer);
	LD(d, vkCreateFence);
	LD(d, vkDestroyFence);
	LD(d, vkWaitForFences);
	LD(d, vkGetFenceStatus);
	LD(d, vkQueueSubmit);
	LD(d, vkQueueWaitIdle);
	LD(d, vkDeviceWaitIdle);
	if (calibrated)
		LD(d, vkGetCalibratedTimestampsKHR);
	vkGetMemoryHostPointerPropertiesEXT =
	    (PFN_vkGetMemoryHostPointerPropertiesEXT)vkGetDeviceProcAddr(d, "vkGetMemoryHostPointerPropertiesEXT");
	return ok;
}

// ---- helpers ----------------------------------------------------------------------------------------------------

struct ctx {
	VkInstance inst;
	VkPhysicalDevice pd;
	VkDevice dev;
	VkPhysicalDeviceMemoryProperties mp;
	uint32_t qf_univ, qf_comp;   // universal (GRAPHICS|COMPUTE) and compute-only families
	VkQueue q_univ, q_comp;
	bool calibrated;
	bool host_import;            // VK_EXT_external_memory_host enabled
	VkDeviceSize host_align;     // minImportedHostPointerAlignment
};

struct buf {
	VkBuffer b;
	VkDeviceMemory m;
	void *p;
	VkDeviceSize size;
};

static int find_mem(const struct ctx *c, uint32_t bits, VkMemoryPropertyFlags want, VkMemoryPropertyFlags avoid)
{
	for (uint32_t i = 0; i < c->mp.memoryTypeCount; i++)
		if ((bits & (1u << i)) && (c->mp.memoryTypes[i].propertyFlags & want) == want &&
		    !(c->mp.memoryTypes[i].propertyFlags & avoid))
			return (int)i;
	return -1;
}

static VkResult buf_create(const struct ctx *c, VkDeviceSize size, VkBufferUsageFlags usage,
                           VkMemoryPropertyFlags want, VkMemoryPropertyFlags avoid, struct buf *o)
{
	memset(o, 0, sizeof(*o));
	o->size = size;
	VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = usage,
	                         .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
	VkResult r = vkCreateBuffer(c->dev, &bi, NULL, &o->b);
	if (r)
		return r;
	VkMemoryRequirements mr;
	vkGetBufferMemoryRequirements(c->dev, o->b, &mr);
	int t = find_mem(c, mr.memoryTypeBits, want, avoid);
	if (t < 0)
		return VK_ERROR_FEATURE_NOT_PRESENT;
	VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
	                           .memoryTypeIndex = (uint32_t)t};
	if ((r = vkAllocateMemory(c->dev, &ai, NULL, &o->m)))
		return r;
	if ((r = vkBindBufferMemory(c->dev, o->b, o->m, 0)))
		return r;
	return vkMapMemory(c->dev, o->m, 0, VK_WHOLE_SIZE, 0, &o->p);
}

static void buf_destroy(const struct ctx *c, struct buf *b)
{
	if (b->p)
		vkUnmapMemory(c->dev, b->m);
	if (b->b)
		vkDestroyBuffer(c->dev, b->b, NULL);
	if (b->m)
		vkFreeMemory(c->dev, b->m, NULL);
	memset(b, 0, sizeof(*b));
}

static VkResult shader(const struct ctx *c, const uint32_t *code, size_t bytes, VkShaderModule *m)
{
	if (bytes < 20 || code[0] != 0x07230203u)
		return VK_ERROR_INVALID_SHADER_NV;
	VkShaderModuleCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = bytes,
	                               .pCode = code};
	return vkCreateShaderModule(c->dev, &si, NULL, m);
}

// one primary command buffer, recorded by rec(), submitted with a fence and waited for (5 s)
static VkResult submit_once(const struct ctx *c, uint32_t qf, VkQueue q, void (*rec)(VkCommandBuffer, void *),
                            void *arg, double *ms)
{
	VkCommandPool pool = VK_NULL_HANDLE;
	VkFence fence = VK_NULL_HANDLE;
	VkCommandBuffer cb;
	VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = qf};
	VkResult r = vkCreateCommandPool(c->dev, &pi, NULL, &pool);
	if (r)
		return r;
	VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
	                                  .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
	VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
	                               .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
	VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
	if ((r = vkAllocateCommandBuffers(c->dev, &ai, &cb)) || (r = vkBeginCommandBuffer(cb, &bi)))
		goto done;
	rec(cb, arg);
	if ((r = vkEndCommandBuffer(cb)) || (r = vkCreateFence(c->dev, &fi, NULL, &fence)))
		goto done;
	VkSubmitInfo s = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
	const double t0 = now_ms();
	if ((r = vkQueueSubmit(q, 1, &s, fence)))
		goto done;
	r = vkWaitForFences(c->dev, 1, &fence, VK_TRUE, 5000000000ull);
	if (ms)
		*ms = now_ms() - t0;
	if (!r)
		r = vkGetFenceStatus(c->dev, fence);
	if (!r)
		r = vkQueueWaitIdle(q);
done:
	if (fence)
		vkDestroyFence(c->dev, fence, NULL);
	vkDestroyCommandPool(c->dev, pool, NULL);
	return r;
}

// ---- Test 1: enumeration + device ---------------------------------------------------------------------------------

static bool test1(struct ctx *c)
{
	printf("Test 1: device enumeration\n");
	const int f0 = g_fail;
	uint32_t n = 0;
	VkPhysicalDevice pds[4];
	VKCHECK(vkEnumeratePhysicalDevices(c->inst, &n, NULL));
	EXPECT(n == 1, "physical devices %u", n);
	if (n < 1)
		goto out;
	n = 1;
	VkResult er = vkEnumeratePhysicalDevices(c->inst, &n, pds);
	EXPECT(er == VK_SUCCESS || er == VK_INCOMPLETE, "enumerate -> %d", (int)er);
	c->pd = pds[0];

	VkPhysicalDeviceDriverProperties drv = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
	VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &drv};
	vkGetPhysicalDeviceProperties2(c->pd, &p2);
	const VkPhysicalDeviceProperties *p = &p2.properties;
	printf("  deviceName \"%s\" vendor 0x%04x device 0x%04x api %u.%u.%u driver %u \"%s\" \"%s\"\n", p->deviceName,
	       p->vendorID, p->deviceID, VK_API_VERSION_MAJOR(p->apiVersion), VK_API_VERSION_MINOR(p->apiVersion),
	       VK_API_VERSION_PATCH(p->apiVersion), drv.driverID, drv.driverName, drv.driverInfo);
	printf("  timestampPeriod %.3f ns, maxComputeWorkGroupInvocations %u, subgroup default wave\n",
	       p->limits.timestampPeriod, p->limits.maxComputeWorkGroupInvocations);
	EXPECT(strncmp(p->deviceName, "AMD Radeon RX 7900 XTX", 22) == 0, "deviceName \"%s\"", p->deviceName);
	EXPECT(p->vendorID == 0x1002, "vendorID 0x%x", p->vendorID);
	EXPECT(p->deviceID == 0x744c, "deviceID 0x%x", p->deviceID);
	EXPECT(p->deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, "deviceType %d", (int)p->deviceType);
	EXPECT(drv.driverID == VK_DRIVER_ID_MESA_RADV, "driverID %d", (int)drv.driverID);
	EXPECT(p->apiVersion >= VK_API_VERSION_1_3, "apiVersion 0x%x", p->apiVersion);
	EXPECT(p->limits.timestampPeriod > 9.99f && p->limits.timestampPeriod < 10.01f, "timestampPeriod %f",
	       p->limits.timestampPeriod);

	vkGetPhysicalDeviceMemoryProperties(c->pd, &c->mp);
	VkDeviceSize local = 0, host = 0;
	for (uint32_t i = 0; i < c->mp.memoryHeapCount; i++) {
		const VkMemoryHeap *h = &c->mp.memoryHeaps[i];
		printf("  heap %u: %llu MiB%s\n", i, (unsigned long long)(h->size >> 20),
		       (h->flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) ? " DEVICE_LOCAL" : "");
		if (h->flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
			local += h->size;
		else
			host += h->size;
	}
	for (uint32_t i = 0; i < c->mp.memoryTypeCount; i++)
		printf("  type %u: heap %u flags 0x%x\n", i, c->mp.memoryTypes[i].heapIndex,
		       c->mp.memoryTypes[i].propertyFlags);
	printf("  RDNA3HEAPS device_local_mib=%llu host_mib=%llu\n", (unsigned long long)(local >> 20),
	       (unsigned long long)(host >> 20));
	// patch 0020: exactly the kext's 832 MiB of allocatable VRAM (880 before task 022's 48 MiB framebuffer slice), no phantom non-visible heap
	EXPECT(local == (832ull << 20), "device-local heaps %llu MiB (want 832)", (unsigned long long)(local >> 20));
	for (uint32_t h = 0; h < c->mp.memoryHeapCount; h++) {
		if (!(c->mp.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT))
			continue;
		bool vis = false;
		for (uint32_t i = 0; i < c->mp.memoryTypeCount; i++)
			vis |= c->mp.memoryTypes[i].heapIndex == h &&
			       (c->mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
		EXPECT(vis, "device-local heap %u has no host-visible type (phantom heap)", h);
	}
	EXPECT(host > 0, "no host heap");

	uint32_t nq = 0;
	VkQueueFamilyProperties qfp[8];
	vkGetPhysicalDeviceQueueFamilyProperties(c->pd, &nq, NULL);
	if (nq > 8)
		nq = 8;
	vkGetPhysicalDeviceQueueFamilyProperties(c->pd, &nq, qfp);
	c->qf_univ = c->qf_comp = UINT32_MAX;
	for (uint32_t i = 0; i < nq; i++) {
		printf("  queue family %u: flags 0x%x count %u timestampValidBits %u\n", i, qfp[i].queueFlags,
		       qfp[i].queueCount, qfp[i].timestampValidBits);
		const VkQueueFlags gc = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
		if ((qfp[i].queueFlags & gc) == gc && c->qf_univ == UINT32_MAX)
			c->qf_univ = i;
		else if ((qfp[i].queueFlags & gc) == VK_QUEUE_COMPUTE_BIT && c->qf_comp == UINT32_MAX)
			c->qf_comp = i;
	}
	EXPECT(c->qf_univ != UINT32_MAX && qfp[c->qf_univ].queueCount == 1, "universal family");
	EXPECT(c->qf_comp != UINT32_MAX && qfp[c->qf_comp].queueCount == 1, "compute-only family");
	if (c->qf_univ == UINT32_MAX || c->qf_comp == UINT32_MAX)
		goto out;

	uint32_t ne = 0;
	vkEnumerateDeviceExtensionProperties(c->pd, NULL, &ne, NULL);
	VkExtensionProperties *ext = calloc(ne ? ne : 1, sizeof(*ext));
	if (ext && !vkEnumerateDeviceExtensionProperties(c->pd, NULL, &ne, ext))
		for (uint32_t i = 0; i < ne; i++) {
			c->calibrated |= !strcmp(ext[i].extensionName, VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME);
			c->host_import |= !strcmp(ext[i].extensionName, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);
		}
	free(ext);
	printf("  %u device extensions, %s %s\n", ne, VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME,
	       c->calibrated ? "present" : "absent");
	EXPECT(c->calibrated, "VK_KHR_calibrated_timestamps not exposed");
	printf("  %s %s\n", VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME, c->host_import ? "present" : "absent");
	EXPECT(c->host_import, "VK_EXT_external_memory_host not exposed (kext ABI minor < 9?)");
	if (c->host_import) {
		VkPhysicalDeviceExternalMemoryHostPropertiesEXT hp = {
			.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT};
		VkPhysicalDeviceProperties2 pp = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &hp};
		vkGetPhysicalDeviceProperties2(c->pd, &pp);
		c->host_align = hp.minImportedHostPointerAlignment;
		printf("  minImportedHostPointerAlignment %llu\n", (unsigned long long)c->host_align);
		EXPECT(c->host_align >= 4096 && !(c->host_align & (c->host_align - 1)), "host alignment %llu",
		       (unsigned long long)c->host_align);
	}

	const float prio = 1.0f;
	VkDeviceQueueCreateInfo qci[2] = {
		{.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = c->qf_univ, .queueCount = 1,
		 .pQueuePriorities = &prio},
		{.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = c->qf_comp, .queueCount = 1,
		 .pQueuePriorities = &prio},
	};
	const char *exts[2];
	uint32_t nexts = 0;
	if (c->calibrated)
		exts[nexts++] = VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME;
	if (c->host_import)
		exts[nexts++] = VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME;
	VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 2,
	                          .pQueueCreateInfos = qci, .enabledExtensionCount = nexts,
	                          .ppEnabledExtensionNames = exts};
	const double t0 = now_ms();
	VKCHECK(vkCreateDevice(c->pd, &dci, NULL, &c->dev));
	printf("  vkCreateDevice %.1f ms\n", now_ms() - t0);
	if (!load_device(c->dev, c->calibrated)) {
		EXPECT(0, "device entry points");
		goto out;
	}
	vkGetDeviceQueue(c->dev, c->qf_univ, 0, &c->q_univ);
	vkGetDeviceQueue(c->dev, c->qf_comp, 0, &c->q_comp);

	if (c->calibrated && vkGetPhysicalDeviceCalibrateableTimeDomainsKHR) {
		uint32_t nd = 0;
		VkTimeDomainKHR dom[8];
		vkGetPhysicalDeviceCalibrateableTimeDomainsKHR(c->pd, &nd, NULL);
		if (nd > 8)
			nd = 8;
		vkGetPhysicalDeviceCalibrateableTimeDomainsKHR(c->pd, &nd, dom);
		bool has_dev = false;
		for (uint32_t i = 0; i < nd; i++)
			has_dev |= dom[i] == VK_TIME_DOMAIN_DEVICE_KHR;
		EXPECT(has_dev, "no DEVICE time domain");
		VkCalibratedTimestampInfoKHR ti = {.sType = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR,
		                                   .timeDomain = VK_TIME_DOMAIN_DEVICE_KHR};
		uint64_t a = 0, b = 0, dev_a = 0, dev_b = 0;
		VkResult r1 = vkGetCalibratedTimestampsKHR(c->dev, 1, &ti, &a, &dev_a);
		const double t1 = now_ms();
		while (now_ms() - t1 < 20.0) {
		}
		VkResult r2 = vkGetCalibratedTimestampsKHR(c->dev, 1, &ti, &b, &dev_b);
		const double dt = now_ms() - t1;
		const double gpu_ms = (double)(b - a) * p->limits.timestampPeriod / 1e6;
		printf("  GOLDEN_TSC: %" PRIu64 " -> %" PRIu64 " (%.3f ms GPU over %.3f ms host)\n", a, b, gpu_ms, dt);
		EXPECT(r1 == VK_SUCCESS && r2 == VK_SUCCESS, "vkGetCalibratedTimestampsKHR %d %d", (int)r1, (int)r2);
		EXPECT(a != 0 && b > a, "TSC not advancing: %" PRIu64 " %" PRIu64, a, b);
		EXPECT(gpu_ms > dt * 0.8 && gpu_ms < dt * 1.2 + 1.0, "TSC rate: %.3f ms GPU vs %.3f ms host", gpu_ms, dt);
	}
out:
	printf("Test 1: %s\n", g_fail == f0 ? "PASS" : "FAIL");
	return g_fail == f0 && c->dev;
}

#ifndef RDNA3_VK_COMMON_ONLY
// ---- Test 2: compute ----------------------------------------------------------------------------------------------

#define N_ELEMS 1024u
struct comp_rec {
	VkPipeline pipe;
	VkPipelineLayout layout;
	VkDescriptorSet set;
	VkBuffer out;
};

static void rec_compute(VkCommandBuffer cb, void *arg)
{
	struct comp_rec *r = arg;
	const uint32_t n = N_ELEMS;
	vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, r->pipe);
	vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, r->layout, 0, 1, &r->set, 0, NULL);
	vkCmdPushConstants(cb, r->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 4, &n);
	vkCmdDispatch(cb, N_ELEMS / 64, 1, 1);
	VkMemoryBarrier mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
	                      .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
	vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0,
	                     NULL);
}

static bool test2(struct ctx *c)
{
	printf("Test 2: compute (SPIR-V -> ACO -> RDNA3)\n");
	const int f0 = g_fail;
	VkShaderModule sm = VK_NULL_HANDLE;
	VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
	VkPipelineLayout pl = VK_NULL_HANDLE;
	VkPipeline pipe = VK_NULL_HANDLE;
	VkDescriptorPool dp = VK_NULL_HANDLE;
	struct buf in = {0}, out_gtt = {0}, out_vram = {0};

	VKCHECK(shader(c, scale_comp, sizeof(scale_comp), &sm));
	VkDescriptorSetLayoutBinding b[2] = {
		{.binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1,
		 .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT},
		{.binding = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1,
		 .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT},
	};
	VkDescriptorSetLayoutCreateInfo dli = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
	                                       .bindingCount = 2, .pBindings = b};
	VKCHECK(vkCreateDescriptorSetLayout(c->dev, &dli, NULL, &dsl));
	VkPushConstantRange pcr = {.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT, .offset = 0, .size = 4};
	VkPipelineLayoutCreateInfo pli = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
	                                  .pSetLayouts = &dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr};
	VKCHECK(vkCreatePipelineLayout(c->dev, &pli, NULL, &pl));
	VkComputePipelineCreateInfo cpi = {
		.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
		.stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
		          .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = sm, .pName = "main"},
		.layout = pl};
	double t0 = now_ms();
	VKCHECK(vkCreateComputePipelines(c->dev, VK_NULL_HANDLE, 1, &cpi, NULL, &pipe));
	printf("  compute pipeline (ACO) %.1f ms\n", now_ms() - t0);

	const VkMemoryPropertyFlags hv = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
	const VkBufferUsageFlags su = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
	VKCHECK(buf_create(c, N_ELEMS * 4, su, hv, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &in));
	VKCHECK(buf_create(c, N_ELEMS * 4, su, hv, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &out_gtt));
	VKCHECK(buf_create(c, N_ELEMS * 4, su, hv | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, &out_vram));

	VkDescriptorPoolSize ps = {.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 4};
	VkDescriptorPoolCreateInfo dpi = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 2,
	                                  .poolSizeCount = 1, .pPoolSizes = &ps};
	VKCHECK(vkCreateDescriptorPool(c->dev, &dpi, NULL, &dp));
	VkDescriptorSetLayout dsls[2] = {dsl, dsl};
	VkDescriptorSet sets[2];
	VkDescriptorSetAllocateInfo dai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
	                                   .descriptorPool = dp, .descriptorSetCount = 2, .pSetLayouts = dsls};
	VKCHECK(vkAllocateDescriptorSets(c->dev, &dai, sets));
	const struct buf *outs[2] = {&out_gtt, &out_vram};
	for (int s = 0; s < 2; s++) {
		VkDescriptorBufferInfo bi[2] = {{in.b, 0, VK_WHOLE_SIZE}, {outs[s]->b, 0, VK_WHOLE_SIZE}};
		VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = sets[s],
		                          .dstBinding = 0, .descriptorCount = 2,
		                          .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = bi};
		vkUpdateDescriptorSets(c->dev, 1, &w, 0, NULL);
	}

	static const char *qn[2] = {"compute queue (KCQ0)", "universal queue (KGQ0)"};
	static const char *on[2] = {"GTT", "VRAM"};
	for (int q = 0; q < 2; q++)
		for (int s = 0; s < 2; s++) {
			uint32_t *src = in.p, *dst = outs[s]->p;
			const uint32_t salt = 0x9E3779B9u * (uint32_t)(q * 2 + s + 1);
			for (uint32_t i = 0; i < N_ELEMS; i++) {
				src[i] = i * 2654435761u ^ salt;
				dst[i] = 0xDEADBEEFu;
			}
			struct comp_rec r = {pipe, pl, sets[s], outs[s]->b};
			double ms = 0;
			VkResult vr = submit_once(c, q ? c->qf_univ : c->qf_comp, q ? c->q_univ : c->q_comp, rec_compute,
			                          &r, &ms);
			uint32_t ok = 0, first_bad = UINT32_MAX;
			for (uint32_t i = 0; i < N_ELEMS; i++) {
				if (dst[i] == src[i] * 3u + 7u)
					ok++;
				else if (first_bad == UINT32_MAX)
					first_bad = i;
			}
			printf("  %s, out in %s: VkResult %d, %u/%u exact, %.3f ms submit->fence\n", qn[q], on[s], (int)vr,
			       ok, N_ELEMS, ms);
			EXPECT(vr == VK_SUCCESS, "submit %d", (int)vr);
			EXPECT(ok == N_ELEMS, "%u/%u, first bad [%u] = 0x%08x (want 0x%08x)", ok, N_ELEMS, first_bad,
			       first_bad < N_ELEMS ? dst[first_bad] : 0,
			       first_bad < N_ELEMS ? src[first_bad] * 3u + 7u : 0);
		}
out:
	buf_destroy(c, &in);
	buf_destroy(c, &out_gtt);
	buf_destroy(c, &out_vram);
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
	printf("Test 2: %s\n", g_fail == f0 ? "PASS" : "FAIL");
	return g_fail == f0;
}

// ---- Test 3: 3D triangle -------------------------------------------------------------------------------------------

#define W 256u
#define H 256u
static const uint8_t kClear[4] = {0, 0, 64, 255}, kTri[4] = {255, 128, 0, 255};
// pixels (x, y) of the triangle's vertices; the VS has the same points in NDC (p / 128 - 1)
static const double kV[3][2] = {{128, 32}, {32, 224}, {224, 224}};

struct gfx_rec {
	VkRenderPass rp;
	VkFramebuffer fb;
	VkPipeline pipe;
	VkImage img;
	VkBuffer dst;
};

static void rec_draw(VkCommandBuffer cb, void *arg)
{
	struct gfx_rec *r = arg;
	VkClearValue cv = {.color.float32 = {kClear[0] / 255.0f, kClear[1] / 255.0f, kClear[2] / 255.0f, 1.0f}};
	VkRenderPassBeginInfo rb = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = r->rp,
	                            .framebuffer = r->fb, .renderArea = {{0, 0}, {W, H}}, .clearValueCount = 1,
	                            .pClearValues = &cv};
	vkCmdBeginRenderPass(cb, &rb, VK_SUBPASS_CONTENTS_INLINE);
	vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, r->pipe);
	vkCmdDraw(cb, 3, 1, 0, 0);
	vkCmdEndRenderPass(cb);   // final layout TRANSFER_SRC_OPTIMAL, external dependency covers the copy
	VkBufferImageCopy bic = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {W, H, 1}};
	vkCmdCopyImageToBuffer(cb, r->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, r->dst, 1, &bic);
	VkMemoryBarrier mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
	                      .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
	vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
}

static double edge(const double *a, const double *b, double x, double y)
{
	return (b[0] - a[0]) * (y - a[1]) - (b[1] - a[1]) * (x - a[0]);
}

// pixel centre strictly inside (all edge functions of one sign, no tie handling needed for the window)
static bool inside(double x, double y)
{
	const double e0 = edge(kV[0], kV[1], x, y), e1 = edge(kV[1], kV[2], x, y), e2 = edge(kV[2], kV[0], x, y);
	return (e0 > 0 && e1 > 0 && e2 > 0) || (e0 < 0 && e1 < 0 && e2 < 0);
}

static bool px_is(const uint8_t *p, const uint8_t *want)
{
	return p[0] == want[0] && p[1] == want[1] && p[2] == want[2] && p[3] == want[3];
}

static bool test3(struct ctx *c, const char *ppm)
{
	printf("Test 3: 3D graphics pipeline (VS + FS, 256x256 RGBA8, vkCmdDraw(3) on KGQ0)\n");
	const int f0 = g_fail;
	VkImage img = VK_NULL_HANDLE;
	VkDeviceMemory imem = VK_NULL_HANDLE;
	VkImageView view = VK_NULL_HANDLE;
	VkRenderPass rp = VK_NULL_HANDLE;
	VkFramebuffer fb = VK_NULL_HANDLE;
	VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
	VkPipelineLayout pl = VK_NULL_HANDLE;
	VkPipeline pipe = VK_NULL_HANDLE;
	struct buf dst = {0};

	VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
	                        .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {W, H, 1}, .mipLevels = 1,
	                        .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
	                        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
	                        .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
	VKCHECK(vkCreateImage(c->dev, &ii, NULL, &img));
	VkMemoryRequirements mr;
	vkGetImageMemoryRequirements(c->dev, img, &mr);
	int t = find_mem(c, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
	EXPECT(t >= 0, "no device-local type for the image (bits 0x%x)", mr.memoryTypeBits);
	if (t < 0)
		goto out;
	VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
	                           .memoryTypeIndex = (uint32_t)t};
	VKCHECK(vkAllocateMemory(c->dev, &ai, NULL, &imem));
	VKCHECK(vkBindImageMemory(c->dev, img, imem, 0));
	printf("  image: %llu bytes, memory type %d\n", (unsigned long long)mr.size, t);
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

	VKCHECK(shader(c, tri_vert, sizeof(tri_vert), &vs));
	VKCHECK(shader(c, tri_frag, sizeof(tri_frag), &fs));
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
	VkViewport vp = {0, 0, (float)W, (float)H, 0, 1};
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
	struct gfx_rec r = {rp, fb, pipe, img, dst.b};
	double ms = 0;
	VkResult vr = submit_once(c, c->qf_univ, c->q_univ, rec_draw, &r, &ms);
	printf("  draw + copy: VkResult %d, %.3f ms submit->fence\n", (int)vr, ms);
	EXPECT(vr == VK_SUCCESS, "submit %d", (int)vr);
	if (vr)
		goto out;

	const uint8_t *px = dst.p;
	uint32_t tri = 0, clr = 0, other = 0, mismatch_inside = 0, mismatch_outside = 0, expect_in = 0;
	for (uint32_t y = 0; y < H; y++)
		for (uint32_t x = 0; x < W; x++) {
			const uint8_t *p = px + (y * W + x) * 4;
			const bool is_t = px_is(p, kTri), is_c = px_is(p, kClear);
			tri += is_t;
			clr += is_c;
			other += !is_t && !is_c;
			// away from the edges (1 px margin) the coverage is unambiguous
			const double cx = x + 0.5, cy = y + 0.5;
			bool all_in = true, all_out = true;
			for (int dy = -1; dy <= 1; dy++)
				for (int dx = -1; dx <= 1; dx++) {
					const bool in = inside(cx + dx, cy + dy);
					all_in &= in;
					all_out &= !in;
				}
			expect_in += inside(cx, cy);
			if (all_in && !is_t)
				mismatch_inside++;
			if (all_out && !is_c)
				mismatch_outside++;
		}
	const double area = 0.5 * 192.0 * 192.0;
	printf("  pixels: triangle %u, clear %u, other %u; analytic area %.0f, centres inside %u; "
	       "interior mismatches %u, exterior mismatches %u\n",
	       tri, clr, other, area, expect_in, mismatch_inside, mismatch_outside);
	static const uint32_t kIn[5][2] = {{128, 160}, {128, 100}, {80, 200}, {176, 200}, {128, 215}};
	static const uint32_t kOut[6][2] = {{0, 0}, {255, 0}, {0, 255}, {255, 255}, {128, 16}, {40, 40}};
	for (int i = 0; i < 5; i++) {
		const uint8_t *p = px + (kIn[i][1] * W + kIn[i][0]) * 4;
		EXPECT(px_is(p, kTri), "interior (%u,%u) = %u,%u,%u,%u", kIn[i][0], kIn[i][1], p[0], p[1], p[2], p[3]);
	}
	for (int i = 0; i < 6; i++) {
		const uint8_t *p = px + (kOut[i][1] * W + kOut[i][0]) * 4;
		EXPECT(px_is(p, kClear), "exterior (%u,%u) = %u,%u,%u,%u", kOut[i][0], kOut[i][1], p[0], p[1], p[2],
		       p[3]);
	}
	EXPECT(tri >= area * 0.98 && tri <= area * 1.02, "triangle pixels %u outside %.0f +-2%%", tri, area);
	EXPECT(other == 0, "%u pixels of an unexpected colour", other);
	EXPECT(tri + clr == W * H, "tri %u + clear %u != %u", tri, clr, W * H);
	EXPECT(mismatch_inside == 0 && mismatch_outside == 0, "coverage mismatches %u / %u", mismatch_inside,
	       mismatch_outside);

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
	printf("Test 3: %s\n", g_fail == f0 ? "PASS" : "FAIL");
	return g_fail == f0;
}

// ---- Test 4: VK_EXT_external_memory_host (kext selector 21) ------------------------------------------------------

#define HOST_BYTES (64u << 10)   // 16 pages each: the import pins and maps them page by page (SYSTEM | SNOOPED)

static VkResult import_host(const struct ctx *c, void *ptr, VkDeviceSize size, struct buf *o)
{
	memset(o, 0, sizeof(*o));
	o->size = size;
	o->p = ptr;
	VkMemoryHostPointerPropertiesEXT hpp = {.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
	VkResult r = vkGetMemoryHostPointerPropertiesEXT(
	    c->dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, ptr, &hpp);
	if (r)
		return r;
	VkExternalMemoryBufferCreateInfo eb = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
	                                       .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
	VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &eb, .size = size,
	                         .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
	if ((r = vkCreateBuffer(c->dev, &bi, NULL, &o->b)))
		return r;
	VkMemoryRequirements mr;
	vkGetBufferMemoryRequirements(c->dev, o->b, &mr);
	const int mt = find_mem(c, mr.memoryTypeBits & hpp.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, 0);
	if (mt < 0)
		return VK_ERROR_FEATURE_NOT_PRESENT;
	VkImportMemoryHostPointerInfoEXT imp = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
	                                        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
	                                        .pHostPointer = ptr};
	VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &imp,
	                           .allocationSize = size, .memoryTypeIndex = (uint32_t)mt};
	if ((r = vkAllocateMemory(c->dev, &ai, NULL, &o->m)))
		return r;
	return vkBindBufferMemory(c->dev, o->b, o->m, 0);
}

static void import_free(const struct ctx *c, struct buf *b)
{
	if (b->b)
		vkDestroyBuffer(c->dev, b->b, NULL);
	if (b->m)
		vkFreeMemory(c->dev, b->m, NULL);   // the caller's pages stay the caller's: nothing is unmapped from it
	b->b = VK_NULL_HANDLE;
	b->m = VK_NULL_HANDLE;
}

static bool test4(struct ctx *c)
{
	printf("Test 4: VK_EXT_external_memory_host (selector 21 BO_IMPORT_HOST)\n");
	const int f0 = g_fail;
	VkShaderModule sm = VK_NULL_HANDLE;
	VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
	VkPipelineLayout pl = VK_NULL_HANDLE;
	VkPipeline pipe = VK_NULL_HANDLE;
	VkDescriptorPool dp = VK_NULL_HANDLE;
	struct buf in = {0}, out = {0};
	uint32_t *hin = NULL, *hout = NULL;
	if (!c->host_import || !vkGetMemoryHostPointerPropertiesEXT) {
		EXPECT(0, "extension not enabled");
		goto out;
	}
	const size_t al = c->host_align > 4096 ? (size_t)c->host_align : 4096;
	EXPECT(!posix_memalign((void **)&hin, al, HOST_BYTES) && !posix_memalign((void **)&hout, al, HOST_BYTES),
	       "posix_memalign");
	if (!hin || !hout)
		goto out;
	memset(hin, 0, HOST_BYTES);
	memset(hout, 0, HOST_BYTES);

	// an unaligned pointer is refused by RADV before it reaches the kext
	{
		VkMemoryHostPointerPropertiesEXT hpp = {.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
		VkImportMemoryHostPointerInfoEXT imp = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
		                                        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
		                                        .pHostPointer = (uint8_t *)hin + 64};
		vkGetMemoryHostPointerPropertiesEXT(c->dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, hin, &hpp);
		const int mt = find_mem(c, hpp.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, 0);
		VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &imp,
		                           .allocationSize = 4096, .memoryTypeIndex = mt < 0 ? 0u : (uint32_t)mt};
		VkDeviceMemory m = VK_NULL_HANDLE;
		const VkResult r = vkAllocateMemory(c->dev, &ai, NULL, &m);
		printf("  unaligned import (ptr + 64): VkResult %d (refused)\n", (int)r);
		EXPECT(r != VK_SUCCESS, "an unaligned host pointer was imported");
		if (m)
			vkFreeMemory(c->dev, m, NULL);
	}

	VKCHECK(import_host(c, hin, HOST_BYTES, &in));
	VKCHECK(import_host(c, hout, HOST_BYTES, &out));
	VKCHECK(shader(c, scale_comp, sizeof(scale_comp), &sm));
	VkDescriptorSetLayoutBinding b[2] = {
		{.binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1,
		 .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT},
		{.binding = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1,
		 .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT},
	};
	VkDescriptorSetLayoutCreateInfo dli = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
	                                       .bindingCount = 2, .pBindings = b};
	VKCHECK(vkCreateDescriptorSetLayout(c->dev, &dli, NULL, &dsl));
	VkPushConstantRange pcr = {.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT, .offset = 0, .size = 4};
	VkPipelineLayoutCreateInfo pli = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
	                                  .pSetLayouts = &dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr};
	VKCHECK(vkCreatePipelineLayout(c->dev, &pli, NULL, &pl));
	VkComputePipelineCreateInfo cpi = {
		.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
		.stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
		          .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = sm, .pName = "main"},
		.layout = pl};
	VKCHECK(vkCreateComputePipelines(c->dev, VK_NULL_HANDLE, 1, &cpi, NULL, &pipe));
	VkDescriptorPoolSize ps = {.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 2};
	VkDescriptorPoolCreateInfo dpi = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1,
	                                  .poolSizeCount = 1, .pPoolSizes = &ps};
	VKCHECK(vkCreateDescriptorPool(c->dev, &dpi, NULL, &dp));
	VkDescriptorSet set;
	VkDescriptorSetAllocateInfo dai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
	                                   .descriptorPool = dp, .descriptorSetCount = 1, .pSetLayouts = &dsl};
	VKCHECK(vkAllocateDescriptorSets(c->dev, &dai, &set));
	VkDescriptorBufferInfo bi[2] = {{in.b, 0, N_ELEMS * 4}, {out.b, 0, N_ELEMS * 4}};
	VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0,
	                          .descriptorCount = 2, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
	                          .pBufferInfo = bi};
	vkUpdateDescriptorSets(c->dev, 1, &w, 0, NULL);

	static const char *qn[2] = {"compute queue (KCQ0)", "universal queue (KGQ0)"};
	for (int rep = 0; rep < 2; rep++)
		for (int q = 0; q < 2; q++) {
			const uint32_t salt = 0x85EBCA6Bu * (uint32_t)(rep * 2 + q + 1);
			for (uint32_t i = 0; i < N_ELEMS; i++) {
				hin[i] = i * 2246822519u ^ salt;   // written through the plain malloc pointer
				hout[i] = 0xDEADBEEFu;
			}
			for (uint32_t i = N_ELEMS; i < HOST_BYTES / 4; i++)
				hout[i] = 0xA5A5A5A5u;            // beyond the bound range: must stay untouched
			struct comp_rec r = {pipe, pl, set, out.b};
			double ms = 0;
			VkResult vr = submit_once(c, q ? c->qf_univ : c->qf_comp, q ? c->q_univ : c->q_comp, rec_compute,
			                          &r, &ms);
			uint32_t ok = 0, first_bad = UINT32_MAX, tail_bad = 0;
			for (uint32_t i = 0; i < N_ELEMS; i++) {
				if (hout[i] == hin[i] * 3u + 7u)
					ok++;
				else if (first_bad == UINT32_MAX)
					first_bad = i;
			}
			for (uint32_t i = N_ELEMS; i < HOST_BYTES / 4; i++)
				tail_bad += hout[i] != 0xA5A5A5A5u;
			printf("  run %d, %s, host in -> host out: VkResult %d, %u/%u exact, tail %u changed, %.3f ms\n", rep,
			       qn[q], (int)vr, ok, N_ELEMS, tail_bad, ms);
			EXPECT(vr == VK_SUCCESS, "submit %d", (int)vr);
			EXPECT(ok == N_ELEMS, "%u/%u, first bad [%u] = 0x%08x", ok, N_ELEMS, first_bad,
			       first_bad < N_ELEMS ? hout[first_bad] : 0);
			EXPECT(tail_bad == 0, "%u words beyond the bound range changed", tail_bad);
		}
out:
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
	import_free(c, &in);
	import_free(c, &out);
	if (hin) {   // still ours after the import is gone: write and read it back
		hin[0] = 0x12345678u;
		EXPECT(hin[0] == 0x12345678u, "host page unusable after free");
	}
	free(hin);
	free(hout);
	printf("Test 4: %s\n", g_fail == f0 ? "PASS" : "FAIL");
	return g_fail == f0;
}

// ---- main -----------------------------------------------------------------------------------------------------------

static bool run_once(int loop, const char *ppm)
{
	struct ctx c = {0};
	const int f0 = g_fail;
	printf("==== loop %d: new VkInstance ====\n", loop);
	VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "rdna3_vk_test",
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
		test2(&c);
		test3(&c, ppm);
		test4(&c);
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
	const char *icd = "./libvulkan_radeon.dylib", *ppm = NULL;
	int loops = 2;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--icd") && i + 1 < argc)
			icd = argv[++i];
		else if (!strcmp(argv[i], "--ppm") && i + 1 < argc)
			ppm = argv[++i];
		else if (!strcmp(argv[i], "--loops") && i + 1 < argc)
			loops = atoi(argv[++i]);
		else {
			fprintf(stderr, "usage: %s [--icd libvulkan_radeon.dylib] [--ppm out.ppm] [--loops N]\n", argv[0]);
			return 2;
		}
	}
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
	printf("ICD %s: interface version %u, vk_icdGetInstanceProcAddr %p\n", icd, ver, (void *)gipa);
	if (!gipa || !load_global()) {
		printf("FAIL ICD entry points\n");
		return 1;
	}
	bool ok = true;
	for (int l = 1; l <= loops; l++)
		ok &= run_once(l, l == 1 ? ppm : NULL);
	printf("rdna3_vk_test: %d passed, %d failed -> %s\n", g_pass, g_fail, ok && !g_fail ? "PASS" : "FAIL");
	dlclose(h);
	return ok && !g_fail ? 0 : 1;
}
#endif /* RDNA3_VK_COMMON_ONLY */
