// SPDX-License-Identifier: MIT
// Copyright (c) 2026 rdna3-macos contributors
//
// rdna3_vkvideo_test: hardware video decode through Vulkan Video (RADV used directly as an ICD, no loader) compared with
// a software decoder, pixel by pixel (task 045).
//   rdna3_vkvideo_test <libvulkan_radeon.dylib> <clip.bit|clip.ivf> [ref.yuv] [--perf N] [--serial]
//     ref.yuv   tight NV12 / P010 pictures in presentation order (vtclip / xiphclip write them): every shown picture is
//               copied off the decode image by the graphics queue and the compute queue in turn, and compared in full
//     --perf N  decodes the whole clip N times without copies, 8 pictures in flight
//     --serial  one picture at a time
// Per picture: bitstream in host-visible memory, decode on the video queue into a DEVICE_LOCAL (Hi-VRAM) output image and
// DPB, a timeline semaphore to the copying queue, which waits on it. At the end the kext's counters, from the registry.
// build: clang++ -std=c++17 -O2 -Wall -Wextra -Wno-missing-field-initializers -Wno-deprecated-declarations -I <mesa>/include
//        rdna3_vkvideo_test.cpp -o rdna3_vkvideo_test -framework IOKit -framework CoreFoundation
// Exit 0 = PASS, 1 = setup, 2 = wrong pictures or a fault, 3 = the parser met something it does not cover.
#include <CommonCrypto/CommonDigest.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <time.h>
#include <unistd.h>

#include "parse.hpp"

static double now() { return (double)clock_gettime_nsec_np(CLOCK_MONOTONIC) / 1e6; }
#define VK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { printf("%s: VkResult %d (line %d)\n", #x, r_, __LINE__); exit(1); } } while (0)

#define FNS(X) \
	X(vkCreateDevice) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceQueueFamilyProperties2) X(vkGetPhysicalDeviceMemoryProperties) \
	X(vkGetPhysicalDeviceProperties) X(vkGetPhysicalDeviceVideoCapabilitiesKHR) X(vkGetPhysicalDeviceVideoFormatPropertiesKHR) X(vkDestroyInstance) \
	X(vkDestroyDevice) X(vkGetDeviceQueue) X(vkDeviceWaitIdle) X(vkCreateCommandPool) X(vkDestroyCommandPool) X(vkAllocateCommandBuffers) \
	X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkQueueSubmit2) X(vkCreateSemaphore) X(vkDestroySemaphore) X(vkWaitSemaphores) X(vkCreateImage) \
	X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkCreateImageView) X(vkDestroyImageView) X(vkCreateBuffer) X(vkDestroyBuffer) \
	X(vkGetBufferMemoryRequirements) X(vkAllocateMemory) X(vkFreeMemory) X(vkBindImageMemory) X(vkBindBufferMemory) X(vkMapMemory) \
	X(vkCmdPipelineBarrier2) X(vkCmdCopyImageToBuffer) X(vkCreateVideoSessionKHR) X(vkDestroyVideoSessionKHR) \
	X(vkGetVideoSessionMemoryRequirementsKHR) X(vkBindVideoSessionMemoryKHR) X(vkCreateVideoSessionParametersKHR) \
	X(vkDestroyVideoSessionParametersKHR) X(vkCmdBeginVideoCodingKHR) X(vkCmdEndVideoCodingKHR) X(vkCmdControlVideoCodingKHR) X(vkCmdDecodeVideoKHR)
#define X(n) static PFN_##n n;
FNS(X)
#undef X

static VkPhysicalDevice pd;
static VkDevice dev;
static VkPhysicalDeviceMemoryProperties mp;

static uint32_t memType(uint32_t bits, VkMemoryPropertyFlags want, VkMemoryPropertyFlags not_ = 0)
{
	for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
		if ((bits >> i & 1) && (mp.memoryTypes[i].propertyFlags & want) == want && !(mp.memoryTypes[i].propertyFlags & not_)) return i;
	if (not_) return memType(bits, want);
	printf("no memory type for bits 0x%x flags 0x%x\n", bits, want);
	exit(1);
}
static VkDeviceMemory alloc(VkMemoryRequirements r, VkMemoryPropertyFlags want, VkMemoryPropertyFlags not_ = 0)
{
	VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, r.size, memType(r.memoryTypeBits, want, not_)};
	VkDeviceMemory m;
	VK(vkAllocateMemory(dev, &ai, nullptr, &m));
	return m;
}
struct Buf { VkBuffer b; VkDeviceMemory m; uint8_t *p; };
static Buf mkBuf(VkDeviceSize size, VkBufferUsageFlags use, const void *next, VkMemoryPropertyFlags want)
{
	Buf o{};
	VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, next, 0, size, use};
	VK(vkCreateBuffer(dev, &ci, nullptr, &o.b));
	VkMemoryRequirements r;
	vkGetBufferMemoryRequirements(dev, o.b, &r);
	o.m = alloc(r, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | want);
	VK(vkBindBufferMemory(dev, o.b, o.m, 0));
	VK(vkMapMemory(dev, o.m, 0, VK_WHOLE_SIZE, 0, (void **)&o.p));
	return o;
}
struct Img { VkImage i; VkDeviceMemory m; VkImageView v; };

// kext counters (published when a client closes)
struct Kext { long long submits = -1, mmFault = -1, flushTo = -1, gcFault = -1, hiHigh = -1, tlbTo = -1, leaks = -1; };
static long long regNum(io_service_t s, const char *dict, const char *key)
{
	CFStringRef ds = CFStringCreateWithCString(nullptr, dict, kCFStringEncodingUTF8), ks = CFStringCreateWithCString(nullptr, key, kCFStringEncodingUTF8);
	CFTypeRef d = IORegistryEntryCreateCFProperty(s, ds, nullptr, 0);
	long long x = -1;
	if (d && CFGetTypeID(d) == CFDictionaryGetTypeID()) {
		CFTypeRef v = CFDictionaryGetValue((CFDictionaryRef)d, ks);
		if (v && CFGetTypeID(v) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)v, kCFNumberLongLongType, &x);
	}
	if (d) CFRelease(d);
	CFRelease(ds);
	CFRelease(ks);
	return x;
}
static Kext readKext()
{
	Kext k;
	io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RDNA3Graphics"));
	if (!s) return k;
	k.submits = regNum(s, "RDNA3Vcn4", "vcn_submits");
	k.mmFault = regNum(s, "RDNA3Vcn4", "mmhub_fault_status");
	k.flushTo = regNum(s, "RDNA3Vcn4", "mmhub_flush_timeouts");
	k.gcFault = regNum(s, "RDNA3UserVm", "GCVM_L2_PROTECTION_FAULT_STATUS");
	k.hiHigh = regNum(s, "RDNA3UserVm", "vram_hi_high_water");
	k.tlbTo = regNum(s, "RDNA3UserVm", "tlb_timeouts");
	k.leaks = regNum(s, "RDNA3UserVm", "client_leaks");
	IOObjectRelease(s);
	return k;
}

static Bytes readFile(const char *p)
{
	FILE *f = fopen(p, "rb");
	if (!f) {
		printf("cannot open %s\n", p);
		exit(1);
	}
	Bytes b;
	fseek(f, 0, SEEK_END);
	b.resize((size_t)ftell(f));
	rewind(f);
	if (fread(b.data(), 1, b.size(), f) != b.size()) exit(1);
	fclose(f);
	return b;
}
static std::string md5(const std::vector<std::array<uint8_t, 16>> &d)   // of the per-picture digests, in order
{
	uint8_t o[16];
	char t[33];
	CC_MD5(d.data(), (CC_LONG)(d.size() * 16), o);
	for (int i = 0; i < 16; i++) snprintf(t + 2 * i, 3, "%02x", o[i]);
	return t;
}

int main(int argc, char **argv)
{
	const char *lib = nullptr, *clip = nullptr, *refp = nullptr;
	int perf = 0;
	bool serial = false;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--perf") && i + 1 < argc) perf = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--serial")) serial = true;
		else if (!lib) lib = argv[i];
		else if (!clip) clip = argv[i];
		else refp = argv[i];
	}
	if (!clip || (!refp && !perf)) {
		printf("usage: rdna3_vkvideo_test <libvulkan_radeon.dylib> <clip> [ref.yuv] [--perf N] [--serial]\n");
		return 1;
	}
	setvbuf(stdout, nullptr, _IOLBF, 0);
	Stream s;
	parseFile(readFile(clip), s);
	size_t maxData = 0, nref = 0, nintra = 0, nslice = 0;
	for (auto &p : s.pics) {
		linkPic(s, *p);
		maxData = std::max(maxData, p->data.size());
		nref = std::max(nref, p->refs.size());
		nintra += p->intra;
		nslice = std::max(nslice, p->offs.size());
	}
	const bool h4 = s.op == VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR, h5 = s.op == VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR,
	           a1 = s.op == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR;
	printf("%s: %s %d-bit, %dx%d (coded %dx%d), %zu pictures decoded, %d shown, %zu intra, up to %zu references, %zu slices/tiles, %d DPB slots\n",
	       clip, h4 ? "H.264" : h5 ? "HEVC" : a1 ? "AV1" : "VP9", s.bits, s.w, s.h, s.cw, s.ch, s.pics.size(), s.shown, nintra, nref, nslice, s.slots);

	const Kext k0 = readKext();
	void *so = dlopen(lib, RTLD_NOW | RTLD_LOCAL);
	if (!so) {
		printf("%s\n", dlerror());
		return 1;
	}
	auto gipa = (PFN_vkGetInstanceProcAddr)dlsym(so, "vk_icdGetInstanceProcAddr");
	VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "rdna3_vkvideo_test", 1, nullptr, 0, VK_API_VERSION_1_3};
	VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &app};
	VkInstance inst;
	VK(((PFN_vkCreateInstance)gipa(nullptr, "vkCreateInstance"))(&ici, nullptr, &inst));
#define X(n) n = (PFN_##n)gipa(inst, #n);
	FNS(X)
#undef X
	uint32_t n = 1;
	vkEnumeratePhysicalDevices(inst, &n, &pd);
	if (!n) {
		printf("no Vulkan device\n");
		return 1;
	}
	vkGetPhysicalDeviceMemoryProperties(pd, &mp);
	VkQueueFamilyVideoPropertiesKHR vq[8]{};
	VkQueueFamilyProperties2 qp[8]{};
	for (int i = 0; i < 8; i++) {
		vq[i].sType = VK_STRUCTURE_TYPE_QUEUE_FAMILY_VIDEO_PROPERTIES_KHR;
		qp[i] = {VK_STRUCTURE_TYPE_QUEUE_FAMILY_PROPERTIES_2, &vq[i]};
	}
	n = 8;
	vkGetPhysicalDeviceQueueFamilyProperties2(pd, &n, qp);
	int qf[3] = {-1, -1, -1};   // video, graphics, compute
	for (uint32_t i = 0; i < n; i++) {
		const VkQueueFlags f = qp[i].queueFamilyProperties.queueFlags;
		if (qf[0] < 0 && (f & VK_QUEUE_VIDEO_DECODE_BIT_KHR) && (vq[i].videoCodecOperations & s.op)) qf[0] = (int)i;
		if (qf[1] < 0 && (f & VK_QUEUE_GRAPHICS_BIT)) qf[1] = (int)i;
		if (qf[2] < 0 && (f & VK_QUEUE_COMPUTE_BIT) && !(f & VK_QUEUE_GRAPHICS_BIT)) qf[2] = (int)i;
	}
	if (qf[0] < 0 || qf[1] < 0 || qf[2] < 0) {
		printf("FAIL: no queue family for this codec (video %d graphics %d compute %d)\n", qf[0], qf[1], qf[2]);
		return 1;
	}
	const float prio = 1;
	VkDeviceQueueCreateInfo qci[3];
	for (int i = 0; i < 3; i++) qci[i] = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, (uint32_t)qf[i], 1, &prio};
	const char *ext[4] = {"VK_KHR_video_queue", "VK_KHR_video_decode_queue",
	                      h4 ? "VK_KHR_video_decode_h264" : h5 ? "VK_KHR_video_decode_h265" : a1 ? "VK_KHR_video_decode_av1" : "VK_KHR_video_decode_vp9"};
	VkPhysicalDeviceVideoDecodeVP9FeaturesKHR f9{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_DECODE_VP9_FEATURES_KHR, nullptr, VK_TRUE};
	VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
	f12.timelineSemaphore = VK_TRUE;
	if (!h4 && !h5 && !a1) f12.pNext = &f9;
	VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &f12};
	f13.synchronization2 = VK_TRUE;
	VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f13, 0, 3, qci, 0, nullptr, 3, ext};
	VK(vkCreateDevice(pd, &dci, nullptr, &dev));
	VkQueue q[3];
	for (int i = 0; i < 3; i++) vkGetDeviceQueue(dev, (uint32_t)qf[i], 0, &q[i]);

	// profile, capabilities, session
	VkVideoDecodeH264ProfileInfoKHR p4{VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PROFILE_INFO_KHR, nullptr, s.sps4.profile_idc, VK_VIDEO_DECODE_H264_PICTURE_LAYOUT_PROGRESSIVE_KHR};
	VkVideoDecodeH265ProfileInfoKHR p5{VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PROFILE_INFO_KHR, nullptr, s.ptl5.general_profile_idc};
	VkVideoDecodeAV1ProfileInfoKHR p1{VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_PROFILE_INFO_KHR, nullptr, STD_VIDEO_AV1_PROFILE_MAIN, VK_FALSE};
	VkVideoDecodeVP9ProfileInfoKHR p9{VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_PROFILE_INFO_KHR, nullptr, s.bits == 8 ? STD_VIDEO_VP9_PROFILE_0 : STD_VIDEO_VP9_PROFILE_2};
	const VkVideoComponentBitDepthFlagsKHR bd = s.bits == 8 ? VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR : VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR;
	VkVideoProfileInfoKHR prof{VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR, h4 ? (void *)&p4 : h5 ? (void *)&p5 : a1 ? (void *)&p1 : (void *)&p9, s.op,
	                           VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, bd, bd};
	VkVideoProfileListInfoKHR plist{VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR, nullptr, 1, &prof};
	VkVideoDecodeH264CapabilitiesKHR c4{VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_CAPABILITIES_KHR};
	VkVideoDecodeH265CapabilitiesKHR c5{VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_CAPABILITIES_KHR};
	VkVideoDecodeAV1CapabilitiesKHR c1{VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_CAPABILITIES_KHR};
	VkVideoDecodeVP9CapabilitiesKHR c9{VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_CAPABILITIES_KHR};
	VkVideoDecodeCapabilitiesKHR dc{VK_STRUCTURE_TYPE_VIDEO_DECODE_CAPABILITIES_KHR, h4 ? (void *)&c4 : h5 ? (void *)&c5 : a1 ? (void *)&c1 : (void *)&c9};
	VkVideoCapabilitiesKHR cap{VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR, &dc};
	VK(vkGetPhysicalDeviceVideoCapabilitiesKHR(pd, &prof, &cap));
	const VkFormat fmt = s.bits == 8 ? VK_FORMAT_G8_B8R8_2PLANE_420_UNORM : VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16;
	const VkExtent2D gran = cap.pictureAccessGranularity;
	const VkExtent2D ce{((uint32_t)s.cw + gran.width - 1) / gran.width * gran.width, ((uint32_t)s.ch + gran.height - 1) / gran.height * gran.height};
	VkVideoSessionCreateInfoKHR sci{VK_STRUCTURE_TYPE_VIDEO_SESSION_CREATE_INFO_KHR, nullptr, (uint32_t)qf[0], 0, &prof, fmt, ce, fmt,
	                                (uint32_t)s.slots, std::min(cap.maxActiveReferencePictures, (uint32_t)s.slots), &cap.stdHeaderVersion};
	VkVideoSessionKHR vs;
	VK(vkCreateVideoSessionKHR(dev, &sci, nullptr, &vs));
	VkVideoSessionMemoryRequirementsKHR mr[8]{};
	for (auto &m : mr) m.sType = VK_STRUCTURE_TYPE_VIDEO_SESSION_MEMORY_REQUIREMENTS_KHR;
	n = 8;
	vkGetVideoSessionMemoryRequirementsKHR(dev, vs, &n, mr);
	std::vector<VkBindVideoSessionMemoryInfoKHR> bi;
	std::vector<VkDeviceMemory> smem;
	for (uint32_t i = 0; i < n; i++) {
		smem.push_back(alloc(mr[i].memoryRequirements, 0));
		bi.push_back({VK_STRUCTURE_TYPE_BIND_VIDEO_SESSION_MEMORY_INFO_KHR, nullptr, mr[i].memoryBindIndex, smem.back(), 0, mr[i].memoryRequirements.size});
	}
	VK(vkBindVideoSessionMemoryKHR(dev, vs, n, bi.data()));
	VkVideoDecodeH264SessionParametersAddInfoKHR ad4{VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_SESSION_PARAMETERS_ADD_INFO_KHR, nullptr, 1, &s.sps4, 1, &s.pps4};
	VkVideoDecodeH264SessionParametersCreateInfoKHR sp4{VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_SESSION_PARAMETERS_CREATE_INFO_KHR, nullptr, 1, 1, &ad4};
	VkVideoDecodeH265SessionParametersAddInfoKHR ad5{VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_SESSION_PARAMETERS_ADD_INFO_KHR, nullptr, 1, &s.vps5, 1, &s.sps5, 1, &s.pps5};
	VkVideoDecodeH265SessionParametersCreateInfoKHR sp5{VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_SESSION_PARAMETERS_CREATE_INFO_KHR, nullptr, 1, 1, 1, &ad5};
	VkVideoDecodeAV1SessionParametersCreateInfoKHR sp1{VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_SESSION_PARAMETERS_CREATE_INFO_KHR, nullptr, &s.seq1};
	VkVideoSessionParametersCreateInfoKHR pci{VK_STRUCTURE_TYPE_VIDEO_SESSION_PARAMETERS_CREATE_INFO_KHR, h4 ? (void *)&sp4 : h5 ? (void *)&sp5 : (void *)&sp1, 0, VK_NULL_HANDLE, vs};
	VkVideoSessionParametersKHR params = VK_NULL_HANDLE;
	if (h4 || h5 || a1) VK(vkCreateVideoSessionParametersKHR(dev, &pci, nullptr, &params));

	// images: separate DPB pictures and output pictures, all in memory the CPU cannot see
	const uint32_t qfs[3] = {(uint32_t)qf[0], (uint32_t)qf[1], (uint32_t)qf[2]};
	VkDeviceSize imgBytes = 0;
	uint32_t imgType = 0;
	auto mkImg = [&](VkImageUsageFlags use, bool out) {
		Img o;
		VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &plist, out ? VkImageCreateFlags(VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT) : 0,
		                     VK_IMAGE_TYPE_2D, fmt, {ce.width, ce.height, 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL, use,
		                     out ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE, out ? 3u : 0u, qfs, VK_IMAGE_LAYOUT_UNDEFINED};
		VK(vkCreateImage(dev, &ci, nullptr, &o.i));
		VkMemoryRequirements r;
		vkGetImageMemoryRequirements(dev, o.i, &r);
		o.m = alloc(r, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
		imgType = memType(r.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
		imgBytes += r.size;
		VK(vkBindImageMemory(dev, o.i, o.m, 0));
		VkImageViewUsageCreateInfo vu{VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO, nullptr, out ? VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR : VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR};
		VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, &vu, 0, o.i, VK_IMAGE_VIEW_TYPE_2D, fmt, {}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
		VK(vkCreateImageView(dev, &vi, nullptr, &o.v));
		return o;
	};
	std::vector<Img> dpb;
	for (int i = 0; i < s.slots; i++) dpb.push_back(mkImg(VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR, false));

	const int F = serial ? 1 : perf ? 8 : 4;
	const size_t bpp = s.bits == 8 ? 1 : 2, ySize = (size_t)s.w * (size_t)s.h * bpp, picSize = ySize * 3 / 2;
	const VkDeviceSize bsCap = (maxData + 256 + cap.minBitstreamBufferSizeAlignment - 1) / cap.minBitstreamBufferSizeAlignment * cap.minBitstreamBufferSizeAlignment;
	VkCommandPool pool[3];
	for (int i = 0; i < 3; i++) {
		VkCommandPoolCreateInfo ci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, (uint32_t)qf[i]};
		VK(vkCreateCommandPool(dev, &ci, nullptr, &pool[i]));
	}
	VkSemaphoreTypeCreateInfo sti{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, nullptr, VK_SEMAPHORE_TYPE_TIMELINE, 0};
	VkSemaphoreCreateInfo smi{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &sti};
	struct Ctx { Buf bs, rb; Img out; VkCommandBuffer cb[3]; VkSemaphore dec, copy; int pic = -1; uint64_t v = 0; };
	std::vector<Ctx> fr((size_t)F);
	for (auto &c : fr) {
		c.bs = mkBuf(bsCap, VK_BUFFER_USAGE_VIDEO_DECODE_SRC_BIT_KHR, &plist, 0);
		if (refp) c.rb = mkBuf(picSize, VK_BUFFER_USAGE_TRANSFER_DST_BIT, nullptr, VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
		c.out = mkImg(VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, true);
		for (int i = 0; i < 3; i++) {
			VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool[i], VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
			VK(vkAllocateCommandBuffers(dev, &ai, &c.cb[i]));
		}
		VK(vkCreateSemaphore(dev, &smi, nullptr, &c.dec));
		VK(vkCreateSemaphore(dev, &smi, nullptr, &c.copy));
	}
	VkPhysicalDeviceProperties props;
	vkGetPhysicalDeviceProperties(pd, &props);
	printf("%s: %zu images, %.0f MiB in memory type %u (flags 0x%x, heap %.1f GiB)\n", props.deviceName, dpb.size() + fr.size(), (double)imgBytes / 1048576.0,
	       imgType, mp.memoryTypes[imgType].propertyFlags, (double)mp.memoryHeaps[mp.memoryTypes[imgType].heapIndex].size / 1073741824.0);

	FILE *rf = refp ? fopen(refp, "rb") : nullptr;
	if (refp) {
		if (!rf) {
			printf("cannot open %s\n", refp);
			return 1;
		}
		fseeko(rf, 0, SEEK_END);
		if (ftello(rf) != (off_t)(picSize * (size_t)s.shown)) {
			printf("FAIL: the reference has %lld bytes, the clip shows %d pictures (%zu bytes)\n", (long long)ftello(rf), s.shown, picSize * (size_t)s.shown);
			return 2;
		}
	}
	Bytes refPic(refp ? picSize : 0);
	std::vector<std::array<uint8_t, 16>> dHw((size_t)s.shown), dSw((size_t)s.shown);
	int compared = 0, badPics = 0, firstBad = -1, maxDiff = 0;
	uint64_t badSamples = 0;
	double sse = 0;

	auto waitSem = [&](VkSemaphore sm, uint64_t v, int pic) {
		VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &sm, &v};
		const VkResult r = vkWaitSemaphores(dev, &wi, 5000000000ull);
		if (r) {
			printf("FAIL: picture %d not finished within 5 s (VkResult %d)\n", pic, r);
			_exit(2);
		}
	};
	auto finish = [&](Ctx &c) {
		if (c.pic < 0) return;
		const Pic &p = *s.pics[(size_t)c.pic % s.pics.size()];
		if (!rf) {
			waitSem(c.dec, c.v, c.pic);
		} else {
			waitSem(c.copy, c.v, c.pic);
			for (int o : p.out) {
				fseeko(rf, (off_t)picSize * o, SEEK_SET);
				if (fread(refPic.data(), 1, picSize, rf) != picSize) exit(1);
				CC_MD5(c.rb.p, (CC_LONG)picSize, dHw[(size_t)o].data());
				CC_MD5(refPic.data(), (CC_LONG)picSize, dSw[(size_t)o].data());
				compared++;
				if (!memcmp(c.rb.p, refPic.data(), picSize)) continue;
				badPics++;
				if (firstBad < 0) firstBad = c.pic;
				for (size_t i = 0; i < picSize / bpp; i++) {
					const int a = bpp == 1 ? c.rb.p[i] : ((const uint16_t *)(const void *)c.rb.p)[i] >> 6;
					const int b = bpp == 1 ? refPic[i] : ((const uint16_t *)(const void *)refPic.data())[i] >> 6;
					if (a == b) continue;
					badSamples++;
					maxDiff = std::max(maxDiff, std::abs(a - b));
					sse += (double)(a - b) * (a - b);
				}
			}
		}
		c.pic = -1;
	};
	auto imgBar = [](VkImage im, VkImageLayout a, VkImageLayout b, VkPipelineStageFlags2 ss, VkAccessFlags2 sa, VkPipelineStageFlags2 ds, VkAccessFlags2 da) {
		return VkImageMemoryBarrier2{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, nullptr, ss, sa, ds, da, a, b, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
		                             im, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
	};
	const VkCommandBufferBeginInfo bgi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
	const int total = (int)s.pics.size() * (perf ? perf : 1);
	uint32_t active = 0;   // slots that hold a picture
	int copies[2] = {0, 0};
	const double t0 = now();
	for (int k = 0; k < total; k++) {
		Ctx &c = fr[(size_t)(k % F)];
		finish(c);
		const Pic &p = *s.pics[(size_t)k % s.pics.size()];
		memcpy(c.bs.p, p.data.data(), p.data.size());
		const VkDeviceSize range = (p.data.size() + cap.minBitstreamBufferSizeAlignment - 1) / cap.minBitstreamBufferSizeAlignment * cap.minBitstreamBufferSizeAlignment;
		memset(c.bs.p + p.data.size(), 0, range - p.data.size());

		VkCommandBuffer cb = c.cb[0];
		VK(vkBeginCommandBuffer(cb, &bgi));
		std::vector<VkImageMemoryBarrier2> br;
		const auto VD = VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR;
		br.push_back(imgBar(c.out.i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR, VD, 0, VD, VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR));
		for (int i = 0; k == 0 && i < s.slots; i++)
			br.push_back(imgBar(dpb[(size_t)i].i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR, VD, 0, VD,
			                    VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR | VK_ACCESS_2_VIDEO_DECODE_READ_BIT_KHR));
		VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr, VD, VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR, VD,
		                    VK_ACCESS_2_VIDEO_DECODE_READ_BIT_KHR | VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR};
		VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 1, &mb, 0, nullptr, (uint32_t)br.size(), br.data()};
		vkCmdPipelineBarrier2(cb, &di);

		const VkExtent2D pe{(uint32_t)p.w, (uint32_t)p.h};
		auto res = [&](VkImageView v) { return VkVideoPictureResourceInfoKHR{VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR, nullptr, {0, 0}, pe, 0, v}; };
		std::vector<VkVideoPictureResourceInfoKHR> rr(p.refs.size() + 1);
		std::vector<VkVideoReferenceSlotInfoKHR> rs;
		for (size_t i = 0; i < p.refs.size(); i++) {
			const int sl = p.refs[i].slot;
			if (!(active >> sl & 1)) {
				printf("FAIL: picture %d refers to slot %d, which holds nothing\n", k, sl);
				return 2;
			}
			rr[i] = res(dpb[(size_t)sl].v);
			rs.push_back({VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR, slotInfo(s, p.refs[i]), sl, &rr[i]});
		}
		rr[p.refs.size()] = res(dpb[(size_t)p.setup.slot].v);
		VkVideoReferenceSlotInfoKHR setup{VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR, slotInfo(s, p.setup), p.setup.slot, &rr[p.refs.size()]};
		std::vector<VkVideoReferenceSlotInfoKHR> bound = rs;
		bound.push_back(setup);
		bound.back().slotIndex = -1;
		VkVideoBeginCodingInfoKHR bc{VK_STRUCTURE_TYPE_VIDEO_BEGIN_CODING_INFO_KHR, nullptr, 0, vs, params, (uint32_t)bound.size(), bound.data()};
		vkCmdBeginVideoCodingKHR(cb, &bc);
		if ((size_t)k % s.pics.size() == 0) {
			VkVideoCodingControlInfoKHR cc{VK_STRUCTURE_TYPE_VIDEO_CODING_CONTROL_INFO_KHR, nullptr, VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR};
			vkCmdControlVideoCodingKHR(cb, &cc);
			active = 0;
		}
		VkVideoDecodeInfoKHR dinf{VK_STRUCTURE_TYPE_VIDEO_DECODE_INFO_KHR, p.info, 0, c.bs.b, 0, range, res(c.out.v), &setup, (uint32_t)rs.size(), rs.data()};
		vkCmdDecodeVideoKHR(cb, &dinf);
		active |= 1u << p.setup.slot;
		VkVideoEndCodingInfoKHR ec{VK_STRUCTURE_TYPE_VIDEO_END_CODING_INFO_KHR};
		vkCmdEndVideoCodingKHR(cb, &ec);
		VK(vkEndCommandBuffer(cb));
		c.pic = k;
		c.v++;
		VkCommandBufferSubmitInfo cs{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, cb};
		VkSemaphoreSubmitInfo sg{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, c.dec, c.v, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};
		VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2, nullptr, 0, 0, nullptr, 1, &cs, 1, &sg};
		VK(vkQueueSubmit2(q[0], 1, &si, VK_NULL_HANDLE));
		if (!rf) continue;

		// the picture leaves on the graphics queue, the next one on the compute queue
		const int w = 1 + (k & 1);
		copies[w - 1]++;
		cb = c.cb[w];
		VK(vkBeginCommandBuffer(cb, &bgi));
		VkImageMemoryBarrier2 tb = imgBar(c.out.i, VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0,
		                                  VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
		VkDependencyInfo d2{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 0, nullptr, 0, nullptr, 1, &tb};
		vkCmdPipelineBarrier2(cb, &d2);
		VkBufferImageCopy rg[2] = {{0, 0, 0, {VK_IMAGE_ASPECT_PLANE_0_BIT, 0, 0, 1}, {0, 0, 0}, {(uint32_t)s.w, (uint32_t)s.h, 1}},
		                           {ySize, 0, 0, {VK_IMAGE_ASPECT_PLANE_1_BIT, 0, 0, 1}, {0, 0, 0}, {(uint32_t)s.w / 2, (uint32_t)s.h / 2, 1}}};
		vkCmdCopyImageToBuffer(cb, c.out.i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, c.rb.b, 2, rg);
		VkMemoryBarrier2 hb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT};
		VkDependencyInfo d3{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 1, &hb};
		vkCmdPipelineBarrier2(cb, &d3);
		VK(vkEndCommandBuffer(cb));
		VkSemaphoreSubmitInfo ws{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, c.dec, c.v, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};
		VkSemaphoreSubmitInfo s2{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, c.copy, c.v, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};
		VkCommandBufferSubmitInfo cs2{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, cb};
		VkSubmitInfo2 si2{VK_STRUCTURE_TYPE_SUBMIT_INFO_2, nullptr, 0, 1, &ws, 1, &cs2, 1, &s2};
		VK(vkQueueSubmit2(q[w], 1, &si2, VK_NULL_HANDLE));
	}
	for (int i = 0; i < F; i++) finish(fr[(size_t)((total + i) % F)]);
	const double ms = now() - t0;

	VK(vkDeviceWaitIdle(dev));
	auto freeImg = [&](Img &i) {
		vkDestroyImageView(dev, i.v, nullptr);
		vkDestroyImage(dev, i.i, nullptr);
		vkFreeMemory(dev, i.m, nullptr);
	};
	auto freeBuf = [&](Buf &b) {
		vkDestroyBuffer(dev, b.b, nullptr);
		vkFreeMemory(dev, b.m, nullptr);
	};
	for (auto &c : fr) {
		freeImg(c.out);
		freeBuf(c.bs);
		if (refp) freeBuf(c.rb);
		vkDestroySemaphore(dev, c.dec, nullptr);
		vkDestroySemaphore(dev, c.copy, nullptr);
	}
	for (auto &i : dpb) freeImg(i);
	if (params) vkDestroyVideoSessionParametersKHR(dev, params, nullptr);
	vkDestroyVideoSessionKHR(dev, vs, nullptr);
	for (auto m : smem) vkFreeMemory(dev, m, nullptr);
	for (auto p : pool) vkDestroyCommandPool(dev, p, nullptr);
	vkDestroyDevice(dev, nullptr);
	vkDestroyInstance(inst, nullptr);

	Kext k1;
	for (int i = 0; i < 40; i++) {   // published when the connection closes
		k1 = readKext();
		if (k1.submits >= k0.submits + total) break;
		usleep(50000);
	}
	bool ok = true;
	if (perf) printf("decode only: %d pictures in %.1f ms = %.1f fps, %.2f ms each (%d in flight)\n", total, ms, total * 1000.0 / ms, ms / total, F);
	if (rf) {
		const double mse = sse / ((double)(picSize / bpp) * std::max(compared, 1)), pk = s.bits == 8 ? 255 : 1023;
		printf("compared %d of %d shown pictures (%d copied on the graphics queue, %d on the compute queue)\n", compared, s.shown, copies[0], copies[1]);
		printf("  wrong pictures %d, wrong samples %llu, max difference %d, PSNR %s", badPics, (unsigned long long)badSamples, maxDiff, badSamples ? "" : "infinite (identical)");
		if (badSamples) {
			const double db = 10 * __builtin_log10(pk * pk / mse);
			printf("%.2f dB, first wrong: decode %d", db, firstBad);
		}
		printf("\n  MD5 hardware %s\n      software %s\n", md5(dHw).c_str(), md5(dSw).c_str());
		ok = compared == s.shown && !badPics;
	}
	printf("kext: vcn_submits +%lld, mmhub_fault_status 0x%llx, mmhub_flush_timeouts %lld, GCVM fault status 0x%llx, tlb_timeouts +%lld, client_leaks +%lld, vram_hi_high_water %lld MiB\n",
	       k1.submits - k0.submits, k1.mmFault, k1.flushTo, k1.gcFault, k1.tlbTo - k0.tlbTo, k1.leaks - k0.leaks, k1.hiHigh >> 20);
	if (k1.submits - k0.submits < total) printf("FAIL: fewer VCN submissions than pictures\n"), ok = false;
	if (k1.mmFault || k1.flushTo || k1.gcFault || k1.tlbTo != k0.tlbTo || k1.leaks != k0.leaks) printf("FAIL: kext fault counters\n"), ok = false;
	printf("RESULT: %s\n", ok ? "PASS" : "FAIL");
	return ok ? 0 : 2;
}
