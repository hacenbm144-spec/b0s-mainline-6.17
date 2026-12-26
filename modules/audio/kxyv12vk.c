// SPDX-License-Identifier: GPL-2.0
// kxyv12vk: import a YV12 AHardwareBuffer into Vulkan the way SurfaceFlinger/skia does, print every step.
#define VK_USE_PLATFORM_ANDROID_KHR 1
#include <android/hardware_buffer.h>
#include <dlfcn.h>
typedef struct { int version, numFds, numInts; int data[0]; } native_handle_t;
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define CK(x) do { VkResult r_ = (x); printf("%-60s -> %d\n", #x, r_); if (r_ != VK_SUCCESS) return 1; } while (0)

int main(int argc, char **argv)
{
	uint32_t fmt = argc > 1 ? strtoul(argv[1], 0, 0) : 0x32315659; /* YV12 */
	AHardwareBuffer_Desc d = { .width = 720, .height = 1280, .layers = 1, .format = fmt,
		.usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN };
	AHardwareBuffer *ahb = NULL;
	int ar = AHardwareBuffer_allocate(&d, &ahb);
	printf("AHardwareBuffer_allocate fmt 0x%x -> %d\n", fmt, ar);
	if (ar) return 1;
	AHardwareBuffer_describe(ahb, &d);
	printf("desc %ux%u stride %u fmt 0x%x\n", d.width, d.height, d.stride, d.format);
	{	/* what the producer (CPU / codec) sees */
		AHardwareBuffer_Planes pl;
		int lr = AHardwareBuffer_lockPlanes(ahb, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, -1, NULL, &pl);
		printf("lockPlanes -> %d, %u planes\n", lr, pl.planeCount);
		for (unsigned i = 0; lr == 0 && i < pl.planeCount; i++)
			printf("  plane %u: off %ld pixelStride %u rowStride %u\n", i,
			       (long)((char *)pl.planes[i].data - (char *)pl.planes[0].data), pl.planes[i].pixelStride, pl.planes[i].rowStride);
		if (!lr) AHardwareBuffer_unlock(ahb, NULL);
		/* what the handle says (minigbm cros_gralloc_handle) */
		const native_handle_t *(*gnh)(const AHardwareBuffer *) =
			dlsym(dlopen("libnativewindow.so", RTLD_NOW), "AHardwareBuffer_getNativeHandle");
		const native_handle_t *h = gnh(ahb);
		const unsigned *u = (const unsigned *)h->data;
		printf("handle numFds %d numInts %d\n", h->numFds, h->numInts);
		for (int k = 0; k < h->numFds + h->numInts && k < 40; k++) printf("%s%08x", k % 8 ? " " : "\n  ", u[k]);
		printf("\n");
	}

	VkApplicationInfo ai = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1 };
	VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &ai };
	VkInstance inst; CK(vkCreateInstance(&ici, NULL, &inst));
	uint32_t n = 1; VkPhysicalDevice pd; vkEnumeratePhysicalDevices(inst, &n, &pd);
	VkPhysicalDeviceProperties pp; vkGetPhysicalDeviceProperties(pd, &pp); printf("gpu %s\n", pp.deviceName);
	float prio = 1.0f;
	VkDeviceQueueCreateInfo qci = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio };
	const char *ext[] = { "VK_ANDROID_external_memory_android_hardware_buffer", "VK_KHR_external_memory",
		"VK_EXT_queue_family_foreign", "VK_KHR_sampler_ycbcr_conversion", "VK_KHR_dedicated_allocation",
		"VK_KHR_get_memory_requirements2", "VK_KHR_bind_memory2", "VK_KHR_maintenance1" };
	VkPhysicalDeviceSamplerYcbcrConversionFeatures yf = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES, .samplerYcbcrConversion = VK_TRUE };
	VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &yf, .queueCreateInfoCount = 1,
		.pQueueCreateInfos = &qci, .enabledExtensionCount = 8, .ppEnabledExtensionNames = ext };
	VkDevice dev; CK(vkCreateDevice(pd, &dci, NULL, &dev));
	PFN_vkGetAndroidHardwareBufferPropertiesANDROID gp = (void *)vkGetDeviceProcAddr(dev, "vkGetAndroidHardwareBufferPropertiesANDROID");

	VkAndroidHardwareBufferFormatPropertiesANDROID fp = { .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID };
	VkAndroidHardwareBufferPropertiesANDROID hp = { .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID, .pNext = &fp };
	CK(gp(dev, ahb, &hp));
	printf("alloc %llu memTypeBits 0x%x format %d extFormat %llu features 0x%x model %d range %d\n",
	       (unsigned long long)hp.allocationSize, hp.memoryTypeBits, fp.format, (unsigned long long)fp.externalFormat,
	       fp.formatFeatures, fp.suggestedYcbcrModel, fp.suggestedYcbcrRange);

	VkExternalFormatANDROID ef = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_FORMAT_ANDROID, .externalFormat = fp.format == VK_FORMAT_UNDEFINED ? fp.externalFormat : 0 };
	VkExternalMemoryImageCreateInfo emi = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, .pNext = &ef,
		.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID };
	VkImageCreateInfo ii = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = &emi, .imageType = VK_IMAGE_TYPE_2D,
		.format = fp.format, .extent = { d.width, d.height, 1 }, .mipLevels = 1, .arrayLayers = 1,
		.samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
		.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
	VkImage img; CK(vkCreateImage(dev, &ii, NULL, &img));
	VkImportAndroidHardwareBufferInfoANDROID imp = { .sType = VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID, .buffer = ahb };
	VkMemoryDedicatedAllocateInfo ded = { .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .pNext = &imp, .image = img };
	uint32_t mt = 0; while (mt < 32 && !(hp.memoryTypeBits & (1u << mt))) mt++;
	VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &ded, .allocationSize = hp.allocationSize, .memoryTypeIndex = mt };
	VkDeviceMemory mem; CK(vkAllocateMemory(dev, &mai, NULL, &mem));
	CK(vkBindImageMemory(dev, img, mem, 0));
	VkSamplerYcbcrConversionCreateInfo yc = { .sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_CREATE_INFO, .pNext = NULL,
		.format = fp.format, .ycbcrModel = fp.suggestedYcbcrModel, .ycbcrRange = fp.suggestedYcbcrRange,
		.components = fp.samplerYcbcrConversionComponents, .xChromaOffset = fp.suggestedXChromaOffset,
		.yChromaOffset = fp.suggestedYChromaOffset, .chromaFilter = VK_FILTER_NEAREST };
	VkSamplerYcbcrConversion conv; CK(vkCreateSamplerYcbcrConversion(dev, &yc, NULL, &conv));
	VkSamplerYcbcrConversionInfo yci = { .sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO, .conversion = conv };
	VkImageViewCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .pNext = &yci, .image = img,
		.viewType = VK_IMAGE_VIEW_TYPE_2D, .format = fp.format,
		.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
	VkImageView view; CK(vkCreateImageView(dev, &vi, NULL, &view));
	printf("ALL OK\n");
	return 0;
}
