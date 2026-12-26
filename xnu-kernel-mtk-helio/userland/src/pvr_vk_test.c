/*
 * pvr_vk_test: standalone Vulkan hardware render test for PowerVR Rogue GE8320
 * on HakiOS (XNU 8796 / Redmi 9A / MT6765).
 *
 * Loads /hakios/lib/libvulkan_powervr_mesa.dylib directly as a Vulkan ICD and runs:
 *   Test 1: 256x256 RenderPass LOAD_OP_CLEAR (mint green 0xFF80FF00) + vkCmdCopyImageToBuffer
 *   Test 2: 256x256 Graphics Pipeline with SPIR-V vertex+fragment shaders (RGB triangle)
 *           + vkCmdCopyImageToBuffer + pixel check (corner == clear, center == triangle)
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <mach/mach_time.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include "pvr_vk_shaders.h"

#define IMG_W 256u
#define IMG_H 256u
#define IMG_BYTES (IMG_W * IMG_H * 4u)

static void
say(const char *fmt, ...)
{
	char buf[384];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	printf("%s\n", buf);
	fflush(stdout);
	sysctlbyname("kern.hakios.say", NULL, NULL, buf, strlen(buf));
}

static uint32_t
get_pvr_irqs(void)
{
	uint32_t v = 0;
	size_t sz = sizeof(v);
	if (sysctlbyname("kern.hakios.pvr_irqs", &v, &sz, NULL, 0) != 0)
		return 0;
	return v;
}

static uint64_t
now_ms(void)
{
	static mach_timebase_info_data_t tb;
	if (tb.denom == 0)
		mach_timebase_info(&tb);
	return mach_absolute_time() * tb.numer / tb.denom / 1000000ULL;
}

static uint32_t
find_mem_type(const VkPhysicalDeviceMemoryProperties *mp, uint32_t bits, VkMemoryPropertyFlags req)
{
	for (uint32_t i = 0; i < mp->memoryTypeCount; i++) {
		if ((bits & (1u << i)) && ((mp->memoryTypes[i].propertyFlags & req) == req))
			return i;
	}
	return UINT32_MAX;
}

int
main(void)
{
	setenv("PVR_I_WANT_A_BROKEN_VULKAN_DRIVER", "1", 0);
	setenv("MESA_SHADER_CACHE_DISABLE", "true", 0);

	uint32_t irqs_start = get_pvr_irqs();
	say("pvr_vk_test: start (pvr_irqs=%u)", irqs_start);

	void *icd = dlopen("/hakios/lib/libvulkan_powervr_mesa.dylib", RTLD_NOW | RTLD_LOCAL);
	if (!icd) {
		say("pvr_vk_test: FAIL dlopen: %s", dlerror());
		return 1;
	}
	PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(icd, "vk_icdGetInstanceProcAddr");
	if (!gipa) {
		say("pvr_vk_test: FAIL dlsym vk_icdGetInstanceProcAddr");
		return 1;
	}

#define LOAD_G(fn) PFN_##fn p_##fn = (PFN_##fn)gipa(VK_NULL_HANDLE, #fn); \
	if (!p_##fn) { say("pvr_vk_test: FAIL missing global %s", #fn); return 1; }
	LOAD_G(vkCreateInstance);

	VkApplicationInfo app = {
		.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
		.pApplicationName = "pvr_vk_test",
		.applicationVersion = 1,
		.pEngineName = "HakiOS",
		.engineVersion = 1,
		.apiVersion = VK_API_VERSION_1_0,
	};
	VkInstanceCreateInfo ici = {
		.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
		.pApplicationInfo = &app,
	};
	VkInstance inst = VK_NULL_HANDLE;
	VkResult r = p_vkCreateInstance(&ici, NULL, &inst);
	if (r != VK_SUCCESS) {
		say("pvr_vk_test: FAIL vkCreateInstance=%d", (int)r);
		return 1;
	}

#define LOAD_I(fn) PFN_##fn p_##fn = (PFN_##fn)gipa(inst, #fn); \
	if (!p_##fn) { say("pvr_vk_test: FAIL missing inst %s", #fn); return 1; }
	LOAD_I(vkDestroyInstance);
	LOAD_I(vkEnumeratePhysicalDevices);
	LOAD_I(vkGetPhysicalDeviceProperties);
	LOAD_I(vkGetPhysicalDeviceMemoryProperties);
	LOAD_I(vkGetPhysicalDeviceQueueFamilyProperties);
	LOAD_I(vkCreateDevice);
	LOAD_I(vkGetDeviceProcAddr);

	uint32_t ndev = 0;
	r = p_vkEnumeratePhysicalDevices(inst, &ndev, NULL);
	if (r != VK_SUCCESS || ndev == 0) {
		say("pvr_vk_test: FAIL EnumeratePhysicalDevices r=%d ndev=%u", (int)r, ndev);
		return 1;
	}
	VkPhysicalDevice pdev = VK_NULL_HANDLE;
	ndev = 1;
	r = p_vkEnumeratePhysicalDevices(inst, &ndev, &pdev);
	if (r != VK_SUCCESS || pdev == VK_NULL_HANDLE) {
		say("pvr_vk_test: FAIL EnumeratePhysicalDevices(get) r=%d", (int)r);
		return 1;
	}

	VkPhysicalDeviceProperties props;
	VkPhysicalDeviceMemoryProperties mem_props;
	p_vkGetPhysicalDeviceProperties(pdev, &props);
	p_vkGetPhysicalDeviceMemoryProperties(pdev, &mem_props);
	say("pvr_vk_test: GPU=\"%s\" api=0x%x vendor=0x%x dev=0x%x heaps=%u types=%u",
	    props.deviceName, props.apiVersion, props.vendorID, props.deviceID,
	    mem_props.memoryHeapCount, mem_props.memoryTypeCount);

	uint32_t qf_count = 0;
	p_vkGetPhysicalDeviceQueueFamilyProperties(pdev, &qf_count, NULL);
	VkQueueFamilyProperties qfp[8];
	if (qf_count > 8) qf_count = 8;
	p_vkGetPhysicalDeviceQueueFamilyProperties(pdev, &qf_count, qfp);
	uint32_t qf_idx = 0;
	for (uint32_t i = 0; i < qf_count; i++) {
		if (qfp[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
			qf_idx = i;
			break;
		}
	}

	float prio = 1.0f;
	VkDeviceQueueCreateInfo qci = {
		.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
		.queueFamilyIndex = qf_idx,
		.queueCount = 1,
		.pQueuePriorities = &prio,
	};
	VkDeviceCreateInfo dci = {
		.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
		.queueCreateInfoCount = 1,
		.pQueueCreateInfos = &qci,
	};
	VkDevice dev = VK_NULL_HANDLE;
	r = p_vkCreateDevice(pdev, &dci, NULL, &dev);
	if (r != VK_SUCCESS) {
		say("pvr_vk_test: FAIL vkCreateDevice=%d", (int)r);
		return 1;
	}
	say("pvr_vk_test: vkCreateDevice OK (qf=%u)", qf_idx);

#define LOAD_D(fn) PFN_##fn p_##fn = (PFN_##fn)p_vkGetDeviceProcAddr(dev, #fn); \
	if (!p_##fn) { say("pvr_vk_test: FAIL missing dev %s", #fn); return 1; }
	LOAD_D(vkDestroyDevice);
	LOAD_D(vkGetDeviceQueue);
	LOAD_D(vkCreateImage);
	LOAD_D(vkDestroyImage);
	LOAD_D(vkGetImageMemoryRequirements);
	LOAD_D(vkBindImageMemory);
	LOAD_D(vkCreateImageView);
	LOAD_D(vkDestroyImageView);
	LOAD_D(vkCreateBuffer);
	LOAD_D(vkDestroyBuffer);
	LOAD_D(vkGetBufferMemoryRequirements);
	LOAD_D(vkBindBufferMemory);
	LOAD_D(vkAllocateMemory);
	LOAD_D(vkFreeMemory);
	LOAD_D(vkMapMemory);
	LOAD_D(vkUnmapMemory);
	LOAD_D(vkCreateRenderPass);
	LOAD_D(vkDestroyRenderPass);
	LOAD_D(vkCreateFramebuffer);
	LOAD_D(vkDestroyFramebuffer);
	LOAD_D(vkCreateCommandPool);
	LOAD_D(vkDestroyCommandPool);
	LOAD_D(vkAllocateCommandBuffers);
	LOAD_D(vkResetCommandBuffer);
	LOAD_D(vkBeginCommandBuffer);
	LOAD_D(vkEndCommandBuffer);
	LOAD_D(vkCmdBeginRenderPass);
	LOAD_D(vkCmdEndRenderPass);
	LOAD_D(vkCmdCopyImageToBuffer);
	LOAD_D(vkCmdBindPipeline);
	LOAD_D(vkCmdDraw);
	LOAD_D(vkQueueSubmit);
	LOAD_D(vkQueueWaitIdle);
	LOAD_D(vkCreateShaderModule);
	LOAD_D(vkDestroyShaderModule);
	LOAD_D(vkCreatePipelineLayout);
	LOAD_D(vkDestroyPipelineLayout);
	LOAD_D(vkCreateGraphicsPipelines);
	LOAD_D(vkDestroyPipeline);

	VkQueue queue = VK_NULL_HANDLE;
	p_vkGetDeviceQueue(dev, qf_idx, 0, &queue);

	/* Color target image 256x256 RGBA8 */
	VkImageCreateInfo img_ci = {
		.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
		.imageType = VK_IMAGE_TYPE_2D,
		.format = VK_FORMAT_R8G8B8A8_UNORM,
		.extent = { IMG_W, IMG_H, 1 },
		.mipLevels = 1,
		.arrayLayers = 1,
		.samples = VK_SAMPLE_COUNT_1_BIT,
		.tiling = VK_IMAGE_TILING_OPTIMAL,
		.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
		.sharingMode = VK_SHARING_MODE_EXCLUSIVE,
		.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
	};
	VkImage img = VK_NULL_HANDLE;
	r = p_vkCreateImage(dev, &img_ci, NULL, &img);
	if (r != VK_SUCCESS) { say("pvr_vk_test: FAIL vkCreateImage=%d", (int)r); return 1; }

	VkMemoryRequirements img_req;
	p_vkGetImageMemoryRequirements(dev, img, &img_req);
	uint32_t img_mt = find_mem_type(&mem_props, img_req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
	VkMemoryAllocateInfo img_ai = {
		.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
		.allocationSize = img_req.size,
		.memoryTypeIndex = img_mt,
	};
	VkDeviceMemory img_mem = VK_NULL_HANDLE;
	r = p_vkAllocateMemory(dev, &img_ai, NULL, &img_mem);
	if (r != VK_SUCCESS) { say("pvr_vk_test: FAIL vkAllocateMemory(img)=%d", (int)r); return 1; }
	r = p_vkBindImageMemory(dev, img, img_mem, 0);
	if (r != VK_SUCCESS) { say("pvr_vk_test: FAIL vkBindImageMemory=%d", (int)r); return 1; }

	VkImageViewCreateInfo iv_ci = {
		.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
		.image = img,
		.viewType = VK_IMAGE_VIEW_TYPE_2D,
		.format = VK_FORMAT_R8G8B8A8_UNORM,
		.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
	};
	VkImageView iv = VK_NULL_HANDLE;
	r = p_vkCreateImageView(dev, &iv_ci, NULL, &iv);
	if (r != VK_SUCCESS) { say("pvr_vk_test: FAIL vkCreateImageView=%d", (int)r); return 1; }

	/* Host-visible readback buffer */
	VkBufferCreateInfo buf_ci = {
		.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
		.size = IMG_BYTES,
		.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
		.sharingMode = VK_SHARING_MODE_EXCLUSIVE,
	};
	VkBuffer buf = VK_NULL_HANDLE;
	r = p_vkCreateBuffer(dev, &buf_ci, NULL, &buf);
	if (r != VK_SUCCESS) { say("pvr_vk_test: FAIL vkCreateBuffer=%d", (int)r); return 1; }

	VkMemoryRequirements buf_req;
	p_vkGetBufferMemoryRequirements(dev, buf, &buf_req);
	uint32_t buf_mt = find_mem_type(&mem_props, buf_req.memoryTypeBits,
	    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
	VkMemoryAllocateInfo buf_ai = {
		.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
		.allocationSize = buf_req.size,
		.memoryTypeIndex = buf_mt,
	};
	VkDeviceMemory buf_mem = VK_NULL_HANDLE;
	r = p_vkAllocateMemory(dev, &buf_ai, NULL, &buf_mem);
	if (r != VK_SUCCESS) { say("pvr_vk_test: FAIL vkAllocateMemory(buf)=%d", (int)r); return 1; }
	r = p_vkBindBufferMemory(dev, buf, buf_mem, 0);
	if (r != VK_SUCCESS) { say("pvr_vk_test: FAIL vkBindBufferMemory=%d", (int)r); return 1; }

	uint32_t *mapped = NULL;
	r = p_vkMapMemory(dev, buf_mem, 0, IMG_BYTES, 0, (void **)&mapped);
	if (r != VK_SUCCESS || !mapped) { say("pvr_vk_test: FAIL vkMapMemory=%d", (int)r); return 1; }

	/* Render pass + framebuffer */
	VkAttachmentDescription att = {
		.format = VK_FORMAT_R8G8B8A8_UNORM,
		.samples = VK_SAMPLE_COUNT_1_BIT,
		.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
		.storeOp = VK_ATTACHMENT_STORE_OP_STORE,
		.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
		.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
		.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
		.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	};
	VkAttachmentReference ref = { .attachment = 0, .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
	VkSubpassDescription sp = {
		.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
		.colorAttachmentCount = 1,
		.pColorAttachments = &ref,
	};
	VkRenderPassCreateInfo rp_ci = {
		.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
		.attachmentCount = 1,
		.pAttachments = &att,
		.subpassCount = 1,
		.pSubpasses = &sp,
	};
	VkRenderPass rp = VK_NULL_HANDLE;
	r = p_vkCreateRenderPass(dev, &rp_ci, NULL, &rp);
	if (r != VK_SUCCESS) { say("pvr_vk_test: FAIL vkCreateRenderPass=%d", (int)r); return 1; }

	VkFramebufferCreateInfo fb_ci = {
		.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
		.renderPass = rp,
		.attachmentCount = 1,
		.pAttachments = &iv,
		.width = IMG_W,
		.height = IMG_H,
		.layers = 1,
	};
	VkFramebuffer fb = VK_NULL_HANDLE;
	r = p_vkCreateFramebuffer(dev, &fb_ci, NULL, &fb);
	if (r != VK_SUCCESS) { say("pvr_vk_test: FAIL vkCreateFramebuffer=%d", (int)r); return 1; }

	VkCommandPoolCreateInfo cp_ci = {
		.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
		.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
		.queueFamilyIndex = qf_idx,
	};
	VkCommandPool cpool = VK_NULL_HANDLE;
	r = p_vkCreateCommandPool(dev, &cp_ci, NULL, &cpool);
	if (r != VK_SUCCESS) { say("pvr_vk_test: FAIL vkCreateCommandPool=%d", (int)r); return 1; }

	VkCommandBufferAllocateInfo cb_ai = {
		.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
		.commandPool = cpool,
		.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
		.commandBufferCount = 1,
	};
	VkCommandBuffer cb = VK_NULL_HANDLE;
	r = p_vkAllocateCommandBuffers(dev, &cb_ai, &cb);
	if (r != VK_SUCCESS) { say("pvr_vk_test: FAIL vkAllocateCommandBuffers=%d", (int)r); return 1; }

	VkBufferImageCopy copy_reg = {
		.bufferOffset = 0,
		.bufferRowLength = 0,
		.bufferImageHeight = 0,
		.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
		.imageOffset = { 0, 0, 0 },
		.imageExtent = { IMG_W, IMG_H, 1 },
	};

	/* ---- TEST 1: Clear RenderPass + CopyImageToBuffer ---- */
	for (uint32_t i = 0; i < IMG_W * IMG_H; i++) mapped[i] = 0xDEADBEEFu;

	VkCommandBufferBeginInfo bi = {
		.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
		.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
	};
	p_vkBeginCommandBuffer(cb, &bi);
	VkClearValue clear1 = { .color = { .float32 = { 0.0f, 1.0f, 0.5f, 1.0f } } };
	VkRenderPassBeginInfo rpbi = {
		.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
		.renderPass = rp,
		.framebuffer = fb,
		.renderArea = { { 0, 0 }, { IMG_W, IMG_H } },
		.clearValueCount = 1,
		.pClearValues = &clear1,
	};
	p_vkCmdBeginRenderPass(cb, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
	p_vkCmdEndRenderPass(cb);
	p_vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &copy_reg);
	r = p_vkEndCommandBuffer(cb);
	if (r != VK_SUCCESS) { say("pvr_vk_test: FAIL Test1 EndCmd=%d", (int)r); return 1; }

	uint64_t t0 = now_ms();
	uint32_t irqs0 = get_pvr_irqs();
	VkSubmitInfo si = {
		.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
		.commandBufferCount = 1,
		.pCommandBuffers = &cb,
	};
	r = p_vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
	if (r != VK_SUCCESS) {
		say("pvr_vk_test: FAIL Test1 vkQueueSubmit=%d (irqs=%u)", (int)r, get_pvr_irqs());
		return 1;
	}
	r = p_vkQueueWaitIdle(queue);
	uint64_t dt1 = now_ms() - t0;
	uint32_t irqs1 = get_pvr_irqs();
	uint32_t p0 = mapped[0];
	uint32_t pc = mapped[128 * IMG_W + 128];
	uint32_t pe = mapped[(IMG_H - 1) * IMG_W + (IMG_W - 1)];
	int ok1 = (r == VK_SUCCESS) &&
	    ((pc & 0xFFu) <= 2u) && (((pc >> 8) & 0xFFu) >= 253u) &&
	    ((((pc >> 16) & 0xFFu) >= 126u) && (((pc >> 16) & 0xFFu) <= 130u)) &&
	    (((pc >> 24) & 0xFFu) >= 254u);
	say("pvr_vk_test: Test1(CLEAR) %s r=%d %llums irqs+%u p(0)=0x%08x p(128)=0x%08x p(255)=0x%08x",
	    ok1 ? "PASS" : "FAIL", (int)r, (unsigned long long)dt1, irqs1 - irqs0, p0, pc, pe);

	/* ---- TEST 2: SPIR-V Vertex + Fragment Shader RGB Triangle ---- */
	VkShaderModuleCreateInfo vs_ci = {
		.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
		.codeSize = sizeof(kTriVertSpv),
		.pCode = kTriVertSpv,
	};
	VkShaderModuleCreateInfo fs_ci = {
		.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
		.codeSize = sizeof(kTriFragSpv),
		.pCode = kTriFragSpv,
	};
	VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
	r = p_vkCreateShaderModule(dev, &vs_ci, NULL, &vs);
	if (r != VK_SUCCESS) { say("pvr_vk_test: FAIL CreateVS=%d", (int)r); return 1; }
	r = p_vkCreateShaderModule(dev, &fs_ci, NULL, &fs);
	if (r != VK_SUCCESS) { say("pvr_vk_test: FAIL CreateFS=%d", (int)r); return 1; }

	VkPipelineLayoutCreateInfo pl_ci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
	VkPipelineLayout pl = VK_NULL_HANDLE;
	r = p_vkCreatePipelineLayout(dev, &pl_ci, NULL, &pl);
	if (r != VK_SUCCESS) { say("pvr_vk_test: FAIL CreatePipelineLayout=%d", (int)r); return 1; }

	VkPipelineShaderStageCreateInfo stages[2] = {
		{
			.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
			.stage = VK_SHADER_STAGE_VERTEX_BIT,
			.module = vs,
			.pName = "main",
		},
		{
			.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
			.stage = VK_SHADER_STAGE_FRAGMENT_BIT,
			.module = fs,
			.pName = "main",
		},
	};
	VkPipelineVertexInputStateCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
	VkPipelineInputAssemblyStateCreateInfo ia = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
		.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
	};
	VkViewport vp = { 0.0f, 0.0f, (float)IMG_W, (float)IMG_H, 0.0f, 1.0f };
	VkRect2D sc = { { 0, 0 }, { IMG_W, IMG_H } };
	VkPipelineViewportStateCreateInfo vps = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
		.viewportCount = 1, .pViewports = &vp,
		.scissorCount = 1, .pScissors = &sc,
	};
	VkPipelineRasterizationStateCreateInfo rs = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
		.polygonMode = VK_POLYGON_MODE_FILL,
		.cullMode = VK_CULL_MODE_NONE,
		.frontFace = VK_FRONT_FACE_CLOCKWISE,
		.lineWidth = 1.0f,
	};
	VkPipelineMultisampleStateCreateInfo ms = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
		.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
	};
	VkPipelineColorBlendAttachmentState cba = {
		.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
		                  VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT,
	};
	VkPipelineColorBlendStateCreateInfo cb_st = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
		.attachmentCount = 1,
		.pAttachments = &cba,
	};
	VkGraphicsPipelineCreateInfo gp_ci = {
		.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
		.stageCount = 2,
		.pStages = stages,
		.pVertexInputState = &vi,
		.pInputAssemblyState = &ia,
		.pViewportState = &vps,
		.pRasterizationState = &rs,
		.pMultisampleState = &ms,
		.pColorBlendState = &cb_st,
		.layout = pl,
		.renderPass = rp,
		.subpass = 0,
	};
	VkPipeline pipe = VK_NULL_HANDLE;
	uint64_t tp0 = now_ms();
	r = p_vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gp_ci, NULL, &pipe);
	if (r != VK_SUCCESS) {
		say("pvr_vk_test: FAIL CreateGraphicsPipelines=%d", (int)r);
		return 1;
	}
	say("pvr_vk_test: PCO shader pipeline compiled in %llums", (unsigned long long)(now_ms() - tp0));

	for (uint32_t i = 0; i < IMG_W * IMG_H; i++) mapped[i] = 0xCAFEBABEu;
	p_vkResetCommandBuffer(cb, 0);
	p_vkBeginCommandBuffer(cb, &bi);
	VkClearValue clear2 = { .color = { .float32 = { 0.1f, 0.1f, 0.2f, 1.0f } } };
	rpbi.pClearValues = &clear2;
	p_vkCmdBeginRenderPass(cb, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
	p_vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
	p_vkCmdDraw(cb, 3, 1, 0, 0);
	p_vkCmdEndRenderPass(cb);
	p_vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &copy_reg);
	p_vkEndCommandBuffer(cb);

	t0 = now_ms();
	uint32_t irqs2 = get_pvr_irqs();
	r = p_vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
	if (r == VK_SUCCESS)
		r = p_vkQueueWaitIdle(queue);
	uint64_t dt2 = now_ms() - t0;
	uint32_t irqs3 = get_pvr_irqs();

	uint32_t c_px = mapped[2 * IMG_W + 2];
	uint32_t m_px = mapped[128 * IMG_W + 128];
	uint32_t top_px = mapped[48 * IMG_W + 128];
	int ok2 = (r == VK_SUCCESS) &&
	    (c_px != 0xCAFEBABEu) && (m_px != c_px) &&
	    ((m_px & 0xFFu) > 60u) && (((m_px >> 8) & 0xFFu) > 60u) && (((m_px >> 16) & 0xFFu) > 60u);
	say("pvr_vk_test: Test2(TRIANGLE) %s r=%d %llums irqs+%u corner=0x%08x mid=0x%08x top=0x%08x",
	    ok2 ? "PASS" : "FAIL", (int)r, (unsigned long long)dt2, irqs3 - irqs2, c_px, m_px, top_px);

	p_vkUnmapMemory(dev, buf_mem);
	p_vkDestroyPipeline(dev, pipe, NULL);
	p_vkDestroyPipelineLayout(dev, pl, NULL);
	p_vkDestroyShaderModule(dev, fs, NULL);
	p_vkDestroyShaderModule(dev, vs, NULL);
	p_vkDestroyCommandPool(dev, cpool, NULL);
	p_vkDestroyFramebuffer(dev, fb, NULL);
	p_vkDestroyRenderPass(dev, rp, NULL);
	p_vkDestroyBuffer(dev, buf, NULL);
	p_vkFreeMemory(dev, buf_mem, NULL);
	p_vkDestroyImageView(dev, iv, NULL);
	p_vkDestroyImage(dev, img, NULL);
	p_vkFreeMemory(dev, img_mem, NULL);
	p_vkDestroyDevice(dev, NULL);
	p_vkDestroyInstance(inst, NULL);
	dlclose(icd);
	return (ok1 && ok2) ? 0 : 1;
}
