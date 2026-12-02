#define _POSIX_C_SOURCE 200809L
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#define W 192u
#define H 64u
#define CHECK(call) do { VkResult r = (call); if (r != VK_SUCCESS) { \
   fprintf(stderr, "%s: %d\n", #call, r); exit(1); } } while (0)
static VkDevice device;
static VkPhysicalDeviceMemoryProperties memory_properties;

static VkDeviceMemory allocate(VkMemoryRequirements req, bool host)
{
   for (unsigned i = 0; i < memory_properties.memoryTypeCount; i++) {
      VkMemoryPropertyFlags flags = memory_properties.memoryTypes[i].propertyFlags;
      if (!(req.memoryTypeBits & (1u << i)) ||
          (host && !(flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)))
         continue;
      VkMemoryAllocateInfo info = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
         .allocationSize = req.size, .memoryTypeIndex = i };
      VkDeviceMemory memory;
      CHECK(vkAllocateMemory(device, &info, NULL, &memory));
      return memory;
   }
   fprintf(stderr, "No compatible memory type\n");
   exit(1);
}

static VkShaderModule shader(const char *path)
{
   FILE *file = fopen(path, "rb");
   if (!file || fseek(file, 0, SEEK_END)) exit(2);
   long size = ftell(file);
   if (size <= 0 || size % 4 || fseek(file, 0, SEEK_SET)) exit(2);
   uint32_t *code = malloc((size_t)size);
   if (!code || fread(code, 1, (size_t)size, file) != (size_t)size) exit(2);
   fclose(file);
   VkShaderModuleCreateInfo info = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
      .codeSize = (size_t)size, .pCode = code };
   VkShaderModule module;
   CHECK(vkCreateShaderModule(device, &info, NULL, &module));
   free(code);
   return module;
}

static bool red(const uint8_t *pixels, unsigned x, unsigned y)
{
   const uint8_t expected[] = {255, 0, 0, 255};
   return !memcmp(pixels + 4 * (y * W + x), expected, 4);
}

static void validate_shape(const uint8_t *pixels, unsigned cell, VkPolygonMode mode)
{
   unsigned lit = 0;
   for (unsigned y = 0; y < H; y++) for (unsigned x = 0; x < 64; x++) {
      const uint8_t *p = pixels + 4 * (y * W + cell * 64 + x);
      if (p[1] || p[2] || p[3] != 255 || (p[0] != 0 && p[0] != 255)) {
         fprintf(stderr, "Unexpected color at %u,%u\n", cell * 64 + x, y); exit(5);
      }
      lit += p[0] == 255;
   }
   unsigned base = cell * 64;
   bool interior = red(pixels, base + 24, 24);
   bool edge = red(pixels, base + 32, 16);
   bool vertex = red(pixels, base + 16, 16);
   bool outside = red(pixels, base + 55, 55);
   bool valid = !outside;
   if (mode == VK_POLYGON_MODE_FILL)
      valid &= interior && lit > 400 && lit < 600;
   else if (mode == VK_POLYGON_MODE_LINE)
      valid &= !interior && edge && lit > 60 && lit < 120;
   else
      valid &= !interior && !edge && vertex && lit == 3 &&
               red(pixels, base + 48, 16) && red(pixels, base + 16, 48);
   if (!valid) {
      fprintf(stderr, "Shape failure mode=%u cell=%u lit=%u interior=%u edge=%u vertex=%u\n",
              mode, cell, lit, interior, edge, vertex); exit(5);
   }
}

int main(int argc, char **argv)
{
   if (argc != 3) return 2;
   VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
      .pApplicationName = "Radish polygon mode pixel probe", .apiVersion = VK_API_VERSION_1_1 };
   VkInstanceCreateInfo ii = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
   VkInstance instance;
   CHECK(vkCreateInstance(&ii, NULL, &instance));
   uint32_t count = 0;
   CHECK(vkEnumeratePhysicalDevices(instance, &count, NULL));
   VkPhysicalDevice *devices = calloc(count ? count : 1, sizeof(*devices));
   if (!devices) return 2;
   CHECK(vkEnumeratePhysicalDevices(instance, &count, devices));
   VkPhysicalDevice physical = VK_NULL_HANDLE;
   uint32_t family = UINT32_MAX;
   for (unsigned i = 0; i < count && !physical; i++) {
      VkPhysicalDeviceProperties properties;
      VkPhysicalDeviceFeatures features;
      vkGetPhysicalDeviceProperties(devices[i], &properties);
      vkGetPhysicalDeviceFeatures(devices[i], &features);
      if (strncmp(properties.deviceName, "Radish ", 7) || !features.fillModeNonSolid) continue;
      uint32_t families_count = 0;
      vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &families_count, NULL);
      VkQueueFamilyProperties *families = calloc(families_count, sizeof(*families));
      if (!families) return 2;
      vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &families_count, families);
      for (unsigned f = 0; f < families_count; f++) {
         if (families[f].queueCount && (families[f].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
            physical = devices[i]; family = f;
            printf("RADISH_POLYGON_DEVICE name=%s\n", properties.deviceName);
            break;
         }
      }
      free(families);
   }
   free(devices);
   if (!physical) { fprintf(stderr, "Requires Radish with fillModeNonSolid\n"); return 3; }
   vkGetPhysicalDeviceMemoryProperties(physical, &memory_properties);
   float priority = 1;
   VkDeviceQueueCreateInfo qi = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
      .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority };
   VkPhysicalDeviceFeatures enabled = { .fillModeNonSolid = VK_TRUE };
   VkDeviceCreateInfo di = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi, .pEnabledFeatures = &enabled };
   CHECK(vkCreateDevice(physical, &di, NULL, &device));
   VkQueue queue;
   vkGetDeviceQueue(device, family, 0, &queue);
   VkImageCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
      .extent = {W,H,1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
      .tiling = VK_IMAGE_TILING_OPTIMAL,
      .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT };
   VkImage image;
   CHECK(vkCreateImage(device, &ici, NULL, &image));
   VkMemoryRequirements req;
   vkGetImageMemoryRequirements(device, image, &req);
   VkDeviceMemory image_memory = allocate(req, false);
   CHECK(vkBindImageMemory(device, image, image_memory, 0));
   VkImageViewCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
      .image = image, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = ici.format,
      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1} };
   VkImageView view;
   CHECK(vkCreateImageView(device, &vi, NULL, &view));
   VkBufferCreateInfo bi = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
      .size = W*H*4, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT };
   VkBuffer buffer;
   CHECK(vkCreateBuffer(device, &bi, NULL, &buffer));
   vkGetBufferMemoryRequirements(device, buffer, &req);
   VkDeviceMemory buffer_memory = allocate(req, true);
   CHECK(vkBindBufferMemory(device, buffer, buffer_memory, 0));
   void *mapping;
   CHECK(vkMapMemory(device, buffer_memory, 0, VK_WHOLE_SIZE, 0, &mapping));
   VkPushConstantRange push = {VK_SHADER_STAGE_VERTEX_BIT,0,8};
   VkPipelineLayoutCreateInfo pli = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .pushConstantRangeCount = 1, .pPushConstantRanges = &push };
   VkPipelineLayout layout;
   CHECK(vkCreatePipelineLayout(device, &pli, NULL, &layout));
   VkAttachmentDescription attachment = { .format = ici.format, .samples = VK_SAMPLE_COUNT_1_BIT,
      .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED, .finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL };
   VkAttachmentReference reference = {0,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
   VkSubpassDescription subpass = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
      .colorAttachmentCount = 1, .pColorAttachments = &reference };
   VkRenderPassCreateInfo rpi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
      .attachmentCount = 1, .pAttachments = &attachment, .subpassCount = 1, .pSubpasses = &subpass };
   VkRenderPass pass;
   CHECK(vkCreateRenderPass(device, &rpi, NULL, &pass));
   VkFramebufferCreateInfo fi = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
      .renderPass = pass, .attachmentCount = 1, .pAttachments = &view, .width = W, .height = H, .layers = 1 };
   VkFramebuffer framebuffer;
   CHECK(vkCreateFramebuffer(device, &fi, NULL, &framebuffer));
   VkShaderModule modules[] = {shader(argv[1]),shader(argv[2])};
   VkPipelineShaderStageCreateInfo stages[] = {
      { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
        .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = modules[0], .pName = "main" },
      { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
        .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = modules[1], .pName = "main" }};
   VkPipelineVertexInputStateCreateInfo vertex = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
   VkPipelineInputAssemblyStateCreateInfo assembly = { .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
      .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
   VkViewport viewport = {0,0,W,H,0,1}; VkRect2D scissor = {{0,0},{W,H}};
   VkPipelineViewportStateCreateInfo vpi = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
      .viewportCount = 1, .pViewports = &viewport, .scissorCount = 1, .pScissors = &scissor };
   VkPipelineRasterizationStateCreateInfo raster = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
      .lineWidth = 1 };
   VkPipelineMultisampleStateCreateInfo ms = { .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
      .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
   VkPipelineColorBlendAttachmentState blend = { .colorWriteMask = 15 };
   VkPipelineColorBlendStateCreateInfo cb = { .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
      .attachmentCount = 1, .pAttachments = &blend };
   VkGraphicsPipelineCreateInfo gpi = { .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
      .stageCount = 2, .pStages = stages, .pVertexInputState = &vertex, .pInputAssemblyState = &assembly,
      .pViewportState = &vpi, .pRasterizationState = &raster, .pMultisampleState = &ms,
      .pColorBlendState = &cb, .layout = layout, .renderPass = pass };
   VkPipeline pipelines[3][2][4];
   for (unsigned mode = 0; mode < 3; mode++) for (unsigned front = 0; front < 2; front++)
      for (unsigned cull = 0; cull < 4; cull++) {
         raster.polygonMode = (VkPolygonMode)mode;
         raster.frontFace = (VkFrontFace)front;
         raster.cullMode = cull;
         CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gpi, NULL, &pipelines[mode][front][cull]));
      }
   VkCommandPoolCreateInfo cpi = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
      .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = family };
   VkCommandPool pool;
   CHECK(vkCreateCommandPool(device, &cpi, NULL, &pool));
   VkCommandBufferAllocateInfo cai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
   VkCommandBuffer command, secondary;
   CHECK(vkAllocateCommandBuffers(device, &cai, &command));
   cai.level = VK_COMMAND_BUFFER_LEVEL_SECONDARY;
   CHECK(vkAllocateCommandBuffers(device, &cai, &secondary));
   VkCommandBufferInheritanceInfo inheritance = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO,
      .renderPass = pass, .framebuffer = framebuffer };
   VkCommandBufferBeginInfo secondary_begin = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
      .flags = VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT, .pInheritanceInfo = &inheritance };
   VkCommandBufferBeginInfo begin = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
   VkClearValue clear = { .color = {{0,0,0,1}} };
   VkRenderPassBeginInfo begin_pass = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
      .renderPass = pass, .framebuffer = framebuffer, .renderArea = {{0,0},{W,H}},
      .clearValueCount = 1, .pClearValues = &clear };
   uint8_t baseline[3][W*H*4];
   for (unsigned trial = 0; trial < 98; trial++) {
      bool mixed = trial >= 96;
      unsigned mode = mixed ? 0 : trial / 32;
      unsigned front = mixed ? 0 : (trial / 16) % 2;
      unsigned reverse = mixed ? 0 : (trial / 8) % 2;
      unsigned cull = mixed ? 0 : (trial / 2) % 4;
      bool use_secondary = trial % 2;
      CHECK(vkResetCommandBuffer(command, 0));
      CHECK(vkBeginCommandBuffer(command, &begin));
      vkCmdBeginRenderPass(command, &begin_pass, use_secondary ?
         VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS : VK_SUBPASS_CONTENTS_INLINE);
      VkCommandBuffer draw = use_secondary ? secondary : command;
      if (use_secondary) {
         CHECK(vkResetCommandBuffer(secondary, 0));
         CHECK(vkBeginCommandBuffer(secondary, &secondary_begin));
      }
      for (unsigned cell = 0; cell < (mixed ? 3u : 1u); cell++) {
         vkCmdBindPipeline(draw, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelines[mixed ? cell : mode][front][cull]);
         uint32_t params[] = {reverse,cell};
         vkCmdPushConstants(draw, layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(params), params);
         vkCmdDraw(draw, 3, 1, 0, 0);
      }
      if (use_secondary) {
         CHECK(vkEndCommandBuffer(secondary));
         vkCmdExecuteCommands(command, 1, &secondary);
      }
      vkCmdEndRenderPass(command);
      VkMemoryBarrier barrier = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
         .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT };
      vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &barrier, 0, NULL, 0, NULL);
      VkBufferImageCopy copy = { .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT,0,0,1}, .imageExtent = {W,H,1} };
      vkCmdCopyImageToBuffer(command, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &copy);
      barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
      vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                           0, 1, &barrier, 0, NULL, 0, NULL);
      CHECK(vkEndCommandBuffer(command));
      VkSubmitInfo submit = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
         .commandBufferCount = 1, .pCommandBuffers = &command };
      CHECK(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE));
      CHECK(vkQueueWaitIdle(queue));
      VkMappedMemoryRange range = { .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
         .memory = buffer_memory, .size = VK_WHOLE_SIZE };
      CHECK(vkInvalidateMappedMemoryRanges(device, 1, &range));
      /* Positive-height viewport: the original triangle is clockwise. */
      bool front_facing = reverse == front;
      bool culled = (front_facing && (cull & VK_CULL_MODE_FRONT_BIT)) ||
                    (!front_facing && (cull & VK_CULL_MODE_BACK_BIT));
      if (mixed) {
         for (unsigned cell = 0; cell < 3; cell++) validate_shape(mapping, cell, (VkPolygonMode)cell);
      } else if (culled) {
         for (unsigned p = 0; p < W*H; p++) {
            const uint8_t black[] = {0,0,0,255};
            if (memcmp((uint8_t *)mapping + p*4, black, 4)) {
               fprintf(stderr, "Cull failure trial=%u pixel=%u\n", trial, p); return 5;
            }
         }
      } else {
         validate_shape(mapping, 0, (VkPolygonMode)mode);
         if (trial % 32 == 0) memcpy(baseline[mode], mapping, W*H*4);
         else if (memcmp(baseline[mode], mapping, W*H*4)) {
            fprintf(stderr, "Winding/recording mismatch trial=%u\n", trial); return 5;
         }
      }
   }
   puts("RADISH_POLYGON_GPU_READBACK PASS: 98 renders, polygon modes, winding, culling, secondary and mixed draws");
   vkDestroyCommandPool(device, pool, NULL);
   for (unsigned m = 0; m < 3; m++) for (unsigned f = 0; f < 2; f++)
      for (unsigned c = 0; c < 4; c++) vkDestroyPipeline(device, pipelines[m][f][c], NULL);
   for (unsigned i = 0; i < 2; i++) vkDestroyShaderModule(device, modules[i], NULL);
   vkDestroyFramebuffer(device, framebuffer, NULL);
   vkDestroyRenderPass(device, pass, NULL);
   vkDestroyPipelineLayout(device, layout, NULL);
   vkUnmapMemory(device, buffer_memory);
   vkDestroyBuffer(device, buffer, NULL);
   vkFreeMemory(device, buffer_memory, NULL);
   vkDestroyImageView(device, view, NULL);
   vkDestroyImage(device, image, NULL);
   vkFreeMemory(device, image_memory, NULL);
   vkDestroyDevice(device, NULL);
   vkDestroyInstance(instance, NULL);
   return 0;
}
