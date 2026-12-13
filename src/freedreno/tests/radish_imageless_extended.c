/* SPDX-License-Identifier: MIT
 * AI-generated focused GPU attachment substitution/readback tests.
 * Exit 3 is reserved for an explicit pre-creation capability rejection;
 * API errors, device loss and pixel mismatches are never unsupported skips.
 */
#define _POSIX_C_SOURCE 200809L
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>
#define W 128u
#define H 96u
#define CHECK(call) do { VkResult r_ = (call); if (r_ != VK_SUCCESS) { \
   fprintf(stderr, "API_FAIL %s: %d\n", #call, r_); exit(1); } } while (0)
static VkDevice device;
static VkPhysicalDevice physical;
static VkPhysicalDeviceMemoryProperties memory_properties;
static const char *case_name;
static int unsupported(const char *reason)
{
   printf("RADISH_IMAGELESS_EXTENDED_UNSUPPORTED case=%s reason=%s\n", case_name, reason);
   return 3;
}
static VkDeviceMemory allocate(VkMemoryRequirements req, bool host)
{
   for (unsigned i = 0; i < memory_properties.memoryTypeCount; i++) {
      if (!(req.memoryTypeBits & (1u << i)) ||
          (host && !(memory_properties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)))
         continue;
      VkMemoryAllocateInfo info = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
         .allocationSize = req.size, .memoryTypeIndex = i };
      VkDeviceMemory memory;
      CHECK(vkAllocateMemory(device, &info, NULL, &memory));
      return memory;
   }
   fprintf(stderr, "API_FAIL no compatible memory type\n");
   exit(1);
}
static VkShaderModule shader(const char *path)
{
   FILE *f = fopen(path, "rb");
   if (!f || fseek(f, 0, SEEK_END)) exit(2);
   long size = ftell(f);
   if (size <= 0 || size % 4 || fseek(f, 0, SEEK_SET)) exit(2);
   uint32_t *code = malloc((size_t)size);
   if (!code || fread(code, 1, (size_t)size, f) != (size_t)size) exit(2);
   fclose(f);
   VkShaderModuleCreateInfo info = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
      .codeSize = (size_t)size, .pCode = code };
   VkShaderModule module;
   CHECK(vkCreateShaderModule(device, &info, NULL, &module));
   free(code);
   return module;
}
static bool image_support(VkFormat format, VkImageUsageFlags usage,
                          VkSampleCountFlagBits samples, unsigned layers)
{
   VkImageFormatProperties p;
   VkResult r = vkGetPhysicalDeviceImageFormatProperties(physical, format, VK_IMAGE_TYPE_2D,
      VK_IMAGE_TILING_OPTIMAL, usage, 0, &p);
   if (r == VK_ERROR_FORMAT_NOT_SUPPORTED) return false;
   CHECK(r);
   printf("RADISH_IMAGELESS_EXTENDED_CAP case=%s format=%u usage=0x%x samples=0x%x maxLayers=%u\n",
          case_name, format, usage, p.sampleCounts, p.maxArrayLayers);
   return (p.sampleCounts & samples) && p.maxExtent.width >= W && p.maxExtent.height >= H &&
          p.maxArrayLayers >= layers;
}
struct image { VkImage image; VkImageView view; VkDeviceMemory memory; };
static struct image make_image(VkFormat format, VkImageUsageFlags usage,
                              VkSampleCountFlagBits samples, unsigned layers,
                              unsigned base, unsigned view_layers, VkImageAspectFlags aspect)
{
   struct image im;
   VkImageCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .imageType = VK_IMAGE_TYPE_2D, .format = format, .extent = {W,H,1},
      .mipLevels = 1, .arrayLayers = layers, .samples = samples,
      .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage };
   CHECK(vkCreateImage(device, &ci, NULL, &im.image));
   VkMemoryRequirements req;
   vkGetImageMemoryRequirements(device, im.image, &req);
   im.memory = allocate(req, false);
   CHECK(vkBindImageMemory(device, im.image, im.memory, 0));
   VkImageViewCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
      .image = im.image, .viewType = layers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D,
      .format = format, .subresourceRange = {aspect,0,1,base,view_layers} };
   CHECK(vkCreateImageView(device, &vi, NULL, &im.view));
   return im;
}
static void destroy_image(struct image im)
{
   vkDestroyImageView(device, im.view, NULL);
   vkDestroyImage(device, im.image, NULL);
   vkFreeMemory(device, im.memory, NULL);
}
static VkRenderPass make_pass(bool depth, bool msaa, bool load, bool multiview, VkFormat ds)
{
   VkAttachmentDescription a[2] = {
      { .format = VK_FORMAT_R8G8B8A8_UNORM,
        .samples = msaa ? VK_SAMPLE_COUNT_4_BIT : VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .finalLayout = msaa ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL },
      { .format = depth ? ds : VK_FORMAT_R8G8B8A8_UNORM, .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = load ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = load ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR,
        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE,
        .initialLayout = load ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
        .finalLayout = depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL }
   };
   VkAttachmentReference color = {0,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
   VkAttachmentReference other = {1,depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL :
                                           VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
   VkSubpassDescription sub = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
      .colorAttachmentCount = 1, .pColorAttachments = &color,
      .pDepthStencilAttachment = depth ? &other : NULL, .pResolveAttachments = msaa ? &other : NULL };
   /* Explicit external dependencies cover stored DS across submissions and color readback. */
   VkSubpassDependency deps[2] = {
      { .srcSubpass = VK_SUBPASS_EXTERNAL, .dstSubpass = 0,
        .srcStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                        VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                         VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT },
      { .srcSubpass = 0, .dstSubpass = VK_SUBPASS_EXTERNAL,
        .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                        VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT }
   };
   uint32_t mask = 3;
   VkRenderPassMultiviewCreateInfo mv = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_MULTIVIEW_CREATE_INFO,
      .subpassCount = 1, .pViewMasks = &mask };
   VkRenderPassCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
      .pNext = multiview ? &mv : NULL, .attachmentCount = depth || msaa ? 2 : 1,
      .pAttachments = a, .subpassCount = 1, .pSubpasses = &sub,
      .dependencyCount = 2, .pDependencies = deps };
   VkRenderPass pass;
   CHECK(vkCreateRenderPass(device, &ci, NULL, &pass));
   return pass;
}
static VkPipeline make_pipeline(VkRenderPass pass, VkPipelineLayout layout,
                               VkShaderModule *modules, bool depth, bool write, bool msaa)
{
   VkPipelineShaderStageCreateInfo stages[2] = {
      { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
        .module = modules[0], .pName = "main" },
      { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
        .module = modules[1], .pName = "main" }
   };
   VkPipelineVertexInputStateCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
   VkPipelineInputAssemblyStateCreateInfo ia = { .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
      .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
   VkViewport vp = {0,0,W,H,0,1};
   VkPipelineViewportStateCreateInfo vs = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
      .viewportCount = 1, .pViewports = &vp, .scissorCount = 1 };
   VkPipelineRasterizationStateCreateInfo rs = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
      .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1 };
   VkPipelineMultisampleStateCreateInfo ms = { .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
      .rasterizationSamples = msaa ? VK_SAMPLE_COUNT_4_BIT : VK_SAMPLE_COUNT_1_BIT };
   VkPipelineDepthStencilStateCreateInfo ds = { .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
      .depthTestEnable = depth, .depthWriteEnable = depth, .depthCompareOp = VK_COMPARE_OP_LESS,
      .stencilTestEnable = depth,
      .front = { .failOp = VK_STENCIL_OP_KEEP, .passOp = write ? VK_STENCIL_OP_REPLACE : VK_STENCIL_OP_KEEP,
         .depthFailOp = VK_STENCIL_OP_KEEP, .compareOp = write ? VK_COMPARE_OP_ALWAYS : VK_COMPARE_OP_EQUAL,
         .compareMask = 255, .writeMask = 255 } };
   ds.back = ds.front;
   VkPipelineColorBlendAttachmentState ba = { .colorWriteMask = 15 };
   VkPipelineColorBlendStateCreateInfo cb = { .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
      .attachmentCount = 1, .pAttachments = &ba };
   VkDynamicState states[] = {VK_DYNAMIC_STATE_SCISSOR,VK_DYNAMIC_STATE_STENCIL_REFERENCE};
   VkPipelineDynamicStateCreateInfo dy = { .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
      .dynamicStateCount = depth ? 2 : 1, .pDynamicStates = states };
   VkGraphicsPipelineCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
      .stageCount = 2, .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
      .pViewportState = &vs, .pRasterizationState = &rs, .pMultisampleState = &ms,
      .pDepthStencilState = &ds, .pColorBlendState = &cb, .pDynamicState = &dy,
      .layout = layout, .renderPass = pass };
   VkPipeline pipeline;
   CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &ci, NULL, &pipeline));
   return pipeline;
}
static void draw(VkCommandBuffer cmd, VkPipelineLayout layout, VkRect2D rect,
                 float r, float g, float b, float z)
{
   struct { float color[4]; float depth; } pc = {{r,g,b,1},z};
   vkCmdSetScissor(cmd, 0, 1, &rect);
   vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                      0, sizeof(pc), &pc);
   vkCmdDraw(cmd, 3, 1, 0, 0);
}
int main(int argc, char **argv)
{
   if (argc != 5) {
      fprintf(stderr, "Usage: %s depth-stencil|msaa-resolve|array-layer|multiview vert.spv frag.spv output.rgba\n", argv[0]);
      return 2;
   }
   case_name = argv[1];
   bool depth = !strcmp(case_name, "depth-stencil"), msaa = !strcmp(case_name, "msaa-resolve");
   bool array = !strcmp(case_name, "array-layer"), multiview = !strcmp(case_name, "multiview");
   if (!depth && !msaa && !array && !multiview) return 2;
   unsigned layers = array || multiview ? 2 : 1;
   VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
      .pApplicationName = "Radish extended imageless probe", .apiVersion = VK_API_VERSION_1_1 };
   VkInstanceCreateInfo ii = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
   VkInstance instance;
   VkResult result = vkCreateInstance(&ii, NULL, &instance);
   if (result == VK_ERROR_INCOMPATIBLE_DRIVER) return unsupported("no Vulkan ICD");
   CHECK(result);
   uint32_t count = 0;
   CHECK(vkEnumeratePhysicalDevices(instance, &count, NULL));
   VkPhysicalDevice *devices = calloc(count ? count : 1, sizeof(*devices));
   if (!devices) return 2;
   CHECK(vkEnumeratePhysicalDevices(instance, &count, devices));
   VkPhysicalDeviceProperties properties = {0};
   for (unsigned i = 0; i < count; i++) {
      vkGetPhysicalDeviceProperties(devices[i], &properties);
      if (!strncmp(properties.deviceName, "Radish ", 7)) { physical = devices[i]; break; }
   }
   free(devices);
   if (!physical) return unsupported("requires Radish device");
   printf("RADISH_IMAGELESS_EXTENDED_DEVICE name=%s\n", properties.deviceName);
   if (properties.limits.maxFramebufferWidth < W || properties.limits.maxFramebufferHeight < H)
      return unsupported("framebuffer extent limits");
   uint32_t family_count = 0, family = UINT32_MAX;
   vkGetPhysicalDeviceQueueFamilyProperties(physical, &family_count, NULL);
   VkQueueFamilyProperties *families = calloc(family_count ? family_count : 1, sizeof(*families));
   if (!families) return 2;
   vkGetPhysicalDeviceQueueFamilyProperties(physical, &family_count, families);
   for (unsigned i = 0; i < family_count; i++)
      if (families[i].queueCount && (families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) { family = i; break; }
   free(families);
   if (family == UINT32_MAX) return unsupported("no graphics queue");
   uint32_t extension_count = 0;
   CHECK(vkEnumerateDeviceExtensionProperties(physical, NULL, &extension_count, NULL));
   VkExtensionProperties *extensions = calloc(extension_count ? extension_count : 1, sizeof(*extensions));
   if (!extensions) return 2;
   CHECK(vkEnumerateDeviceExtensionProperties(physical, NULL, &extension_count, extensions));
   bool supported = false;
   for (unsigned i = 0; i < extension_count; i++)
      supported |= !strcmp(extensions[i].extensionName, VK_KHR_IMAGELESS_FRAMEBUFFER_EXTENSION_NAME);
   free(extensions);
   VkPhysicalDeviceMultiviewFeatures mv = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_FEATURES };
   VkPhysicalDeviceImagelessFramebufferFeatures feature = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGELESS_FRAMEBUFFER_FEATURES, .pNext = &mv };
   VkPhysicalDeviceFeatures2 features = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &feature };
   vkGetPhysicalDeviceFeatures2(physical, &features);
   if (!supported || !feature.imagelessFramebuffer) return unsupported("imageless extension/feature absent");
   if (multiview) {
      VkPhysicalDeviceMultiviewProperties mp = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_PROPERTIES };
      VkPhysicalDeviceProperties2 p = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &mp };
      vkGetPhysicalDeviceProperties2(physical, &p);
      printf("RADISH_IMAGELESS_EXTENDED_MULTIVIEW feature=%u maxViews=%u\n", mv.multiview, mp.maxMultiviewViewCount);
      if (!mv.multiview || mp.maxMultiviewViewCount < 2) return unsupported("two multiview views unavailable");
   }
   VkImageUsageFlags color_usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                  (array ? VK_IMAGE_USAGE_TRANSFER_DST_BIT : 0);
   if (!(properties.limits.framebufferColorSampleCounts & (msaa ? VK_SAMPLE_COUNT_4_BIT : VK_SAMPLE_COUNT_1_BIT)))
      return unsupported("framebuffer color sample limits");
   if (!image_support(VK_FORMAT_R8G8B8A8_UNORM, color_usage, VK_SAMPLE_COUNT_1_BIT, layers))
      return unsupported("RGBA8 output image properties");
   if (msaa && !image_support(VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_SAMPLE_COUNT_4_BIT, 1))
      return unsupported("RGBA8 four-sample color image properties");
   VkFormat ds_format = VK_FORMAT_UNDEFINED;
   if (depth) {
      const VkFormat formats[] = {VK_FORMAT_D24_UNORM_S8_UINT,VK_FORMAT_D32_SFLOAT_S8_UINT};
      if (!(properties.limits.framebufferDepthSampleCounts & properties.limits.framebufferStencilSampleCounts & VK_SAMPLE_COUNT_1_BIT))
         return unsupported("depth/stencil sample limits");
      for (unsigned i = 0; i < 2; i++)
         if (image_support(formats[i], VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_SAMPLE_COUNT_1_BIT, 1)) {
            ds_format = formats[i]; break;
         }
      if (ds_format == VK_FORMAT_UNDEFINED) return unsupported("no combined depth/stencil format");
   }
   /* Enable only the requested supported features; keep the application API at 1.1. */
   mv.multiview = multiview;
   mv.multiviewGeometryShader = mv.multiviewTessellationShader = false;
   vkGetPhysicalDeviceMemoryProperties(physical, &memory_properties);
   float priority = 1;
   VkDeviceQueueCreateInfo qi = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
      .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority };
   const char *extension = VK_KHR_IMAGELESS_FRAMEBUFFER_EXTENSION_NAME;
   VkDeviceCreateInfo di = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &feature,
      .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi, .enabledExtensionCount = 1, .ppEnabledExtensionNames = &extension };
   CHECK(vkCreateDevice(physical, &di, NULL, &device));
   VkQueue queue;
   vkGetDeviceQueue(device, family, 0, &queue);
   struct image colors[2], others[2];
   for (unsigned i = 0; i < 2; i++) {
      colors[i] = make_image(VK_FORMAT_R8G8B8A8_UNORM, msaa ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : color_usage,
         msaa ? VK_SAMPLE_COUNT_4_BIT : VK_SAMPLE_COUNT_1_BIT, layers, array ? i : 0,
         multiview ? 2 : 1, VK_IMAGE_ASPECT_COLOR_BIT);
      if (depth || msaa)
         others[i] = make_image(depth ? ds_format : VK_FORMAT_R8G8B8A8_UNORM,
            depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : color_usage,
            VK_SAMPLE_COUNT_1_BIT, 1, 0, 1,
            depth ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT);
   }
   VkRenderPass pass = make_pass(depth, msaa, false, multiview, ds_format);
   VkRenderPass load_pass = depth ? make_pass(true, false, true, false, ds_format) : pass;
   VkFormat formats[] = {VK_FORMAT_R8G8B8A8_UNORM,depth ? ds_format : VK_FORMAT_R8G8B8A8_UNORM};
   VkFramebufferAttachmentImageInfo ai[2] = {
      { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_ATTACHMENT_IMAGE_INFO,
        .usage = msaa ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : color_usage,
        .width = W, .height = H, .layerCount = multiview ? 2 : 1,
        .viewFormatCount = 1, .pViewFormats = &formats[0] },
      { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_ATTACHMENT_IMAGE_INFO,
        .usage = depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : color_usage,
        .width = W, .height = H, .layerCount = 1, .viewFormatCount = 1, .pViewFormats = &formats[1] }
   };
   unsigned attachment_count = depth || msaa ? 2 : 1;
   VkFramebufferAttachmentsCreateInfo ac = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_ATTACHMENTS_CREATE_INFO,
      .attachmentImageInfoCount = attachment_count, .pAttachmentImageInfos = ai };
   VkFramebufferCreateInfo fi = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
      .pNext = &ac, .flags = VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT, .renderPass = pass,
      .attachmentCount = attachment_count, .pAttachments = NULL, .width = W, .height = H, .layers = 1 };
   VkFramebuffer framebuffer;
   CHECK(vkCreateFramebuffer(device, &fi, NULL, &framebuffer));
   VkPushConstantRange push = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,0,20};
   VkPipelineLayoutCreateInfo li = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .pushConstantRangeCount = 1, .pPushConstantRanges = &push };
   VkPipelineLayout layout;
   CHECK(vkCreatePipelineLayout(device, &li, NULL, &layout));
   VkShaderModule modules[] = {shader(argv[2]),shader(argv[3])};
   VkPipeline pipeline = make_pipeline(pass, layout, modules, depth, true, msaa);
   VkPipeline test_pipeline = depth ? make_pipeline(pass, layout, modules, true, false, false) : pipeline;
   VkBufferCreateInfo bi = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
      .size = W*H*4*layers, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT };
   VkBuffer buffer;
   CHECK(vkCreateBuffer(device, &bi, NULL, &buffer));
   VkMemoryRequirements req;
   vkGetBufferMemoryRequirements(device, buffer, &req);
   VkDeviceMemory memory = allocate(req, true);
   CHECK(vkBindBufferMemory(device, buffer, memory, 0));
   void *map;
   CHECK(vkMapMemory(device, memory, 0, VK_WHOLE_SIZE, 0, &map));
   VkCommandPoolCreateInfo pi = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
      .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = family };
   VkCommandPool pool;
   CHECK(vkCreateCommandPool(device, &pi, NULL, &pool));
   VkCommandBufferAllocateInfo ca = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
   VkCommandBuffer cmd;
   CHECK(vkAllocateCommandBuffers(device, &ca, &cmd));
   FILE *output = fopen(argv[4], "wb");
   if (!output) return 2;
   VkRect2D full = {{0,0},{W,H}}, left = {{0,0},{W/2,H}}, lower_left = {{0,H/2},{W/2,H/2}};
   /* Both slots substitute ALL attachments; revisit each after rendering the other. */
   for (unsigned trial = 0; trial < 4; trial++) {
      unsigned slot = trial % 2;
      CHECK(vkResetCommandBuffer(cmd, 0));
      VkCommandBufferBeginInfo cb = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
      CHECK(vkBeginCommandBuffer(cmd, &cb));
      if (array) {
         VkImageMemoryBarrier ib = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = trial >= 2 ? VK_ACCESS_TRANSFER_READ_BIT : 0, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = trial >= 2 ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = colors[slot].image, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,2} };
         vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                              0, 0, NULL, 0, NULL, 1, &ib);
         VkClearColorValue blue = {{0,0,1,1}};
         vkCmdClearColorImage(cmd, colors[slot].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &blue, 1, &ib.subresourceRange);
         ib.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
         ib.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
         ib.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
         ib.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
         vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                              0, 0, NULL, 0, NULL, 1, &ib);
      }
      VkImageView selected[] = {colors[slot].view,depth || msaa ? others[slot].view : VK_NULL_HANDLE};
      VkRenderPassAttachmentBeginInfo ab = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO,
         .attachmentCount = attachment_count, .pAttachments = selected };
      VkClearValue clears[2] = {{ .color = {{0,0,0,1}} },{ .depthStencil = {1,0} }};
      VkRenderPassBeginInfo rb = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .pNext = &ab,
         .renderPass = depth && trial >= 2 ? load_pass : pass, .framebuffer = framebuffer,
         .renderArea = full, .clearValueCount = attachment_count, .pClearValues = clears };
      vkCmdBeginRenderPass(cmd, &rb, VK_SUBPASS_CONTENTS_INLINE);
      if (depth) {
         vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, trial < 2 ? pipeline : test_pipeline);
         vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, slot+1);
         if (trial < 2) draw(cmd, layout, left, 1,0,0,.25f);
         vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, test_pipeline);
         /* Equal stencil blocks the untouched right half; stored near depth
          * blocks the far blue draw on the left, including after LOAD. */
         draw(cmd, layout, full, 0,0,1,.75f);
         if (trial >= 2) draw(cmd, layout, lower_left, 0,1,0,.125f);
         vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, 2-slot);
         draw(cmd, layout, full, 1,0,1,0);
      } else {
         vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
         /* Integer scissors give all four MSAA samples the same exact value. */
         draw(cmd, layout, left, slot == 0, slot == 1, 0,0);
         VkRect2D right = {{W/2,0},{W/2,H}};
         draw(cmd, layout, right, 0,0,trial >= 2 ? 1 : 0,0);
      }
      vkCmdEndRenderPass(cmd);
      VkImage read_image = msaa ? others[slot].image : colors[slot].image;
      if (array) {
         /* Only selected layer was transitioned by the render pass. */
         VkImageMemoryBarrier ib = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = read_image, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT,0,1,1-slot,1} };
         vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                              0, 0, NULL, 0, NULL, 1, &ib);
      }
      VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
         .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
         .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT };
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           0, 1, &mb, 0, NULL, 0, NULL);
      VkBufferImageCopy copy = { .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT,0,0,layers}, .imageExtent = {W,H,1} };
      vkCmdCopyImageToBuffer(cmd, read_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &copy);
      mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                           0, 1, &mb, 0, NULL, 0, NULL);
      CHECK(vkEndCommandBuffer(cmd));
      VkSubmitInfo submit = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmd };
      CHECK(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE));
      CHECK(vkQueueWaitIdle(queue));
      VkMappedMemoryRange range = { .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
         .memory = memory, .size = VK_WHOLE_SIZE };
      CHECK(vkInvalidateMappedMemoryRanges(device, 1, &range));
      for (unsigned l = 0; l < layers; l++) for (unsigned y = 0; y < H; y++) for (unsigned x = 0; x < W; x++) {
         uint8_t expected[4] = {0,0,0,255};
         if (depth) {
            if (x < W/2 && trial < 2) expected[0] = 255;
            if (x < W/2 && trial >= 2 && y >= H/2) expected[1] = 255;
         } else if (array && l != slot) expected[2] = 255;
         else if (x < W/2) expected[slot] = 255;
         else if (trial >= 2) expected[2] = 255;
         const uint8_t *p = (const uint8_t *)map + 4*((l*H+y)*W+x);
         if (memcmp(p, expected, 4)) {
            fprintf(stderr, "PIXEL_FAIL case=%s trial=%u image=%u layer=%u x=%u y=%u got=%u,%u,%u,%u expected=%u,%u,%u,%u\n",
               case_name,trial,slot,l,x,y,p[0],p[1],p[2],p[3],expected[0],expected[1],expected[2],expected[3]);
            return 5;
         }
      }
      if (fwrite(map, 1, (size_t)bi.size, output) != bi.size) return 2;
      printf("RADISH_IMAGELESS_EXTENDED_PIXELS case=%s trial=%u image=%u layers=%u checked=%u PASS\n",
             case_name,trial,slot,layers,W*H*layers);
   }
   if (fclose(output)) return 2;
   printf("RADISH_IMAGELESS_EXTENDED_GPU_READBACK case=%s PASS renders=4 images=2 framebuffer=1\n", case_name);
   vkDestroyCommandPool(device, pool, NULL);
   vkUnmapMemory(device, memory);
   vkDestroyBuffer(device, buffer, NULL);
   vkFreeMemory(device, memory, NULL);
   if (depth) vkDestroyPipeline(device, test_pipeline, NULL);
   vkDestroyPipeline(device, pipeline, NULL);
   for (unsigned i = 0; i < 2; i++) vkDestroyShaderModule(device, modules[i], NULL);
   vkDestroyPipelineLayout(device, layout, NULL);
   vkDestroyFramebuffer(device, framebuffer, NULL);
   if (depth) vkDestroyRenderPass(device, load_pass, NULL);
   vkDestroyRenderPass(device, pass, NULL);
   for (unsigned i = 0; i < 2; i++) {
      destroy_image(colors[i]);
      if (depth || msaa) destroy_image(others[i]);
   }
   vkDestroyDevice(device, NULL);
   vkDestroyInstance(instance, NULL);
   return 0;
}
