/* Standalone on-device probe; Vulkan setup follows radish_polygon_mode_probe.c.
 * AI-generated test code. No visibility/overflow counters are exposed by Vulkan.
 */
#define _POSIX_C_SOURCE 200809L
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#define W 1024u
#define H 768u
#define CHECK(call) do { VkResult r = (call); if (r != VK_SUCCESS) { \
   fprintf(stderr, "%s: %d\n", #call, r); exit(1); } } while (0)
static VkDevice device;
static VkPhysicalDeviceMemoryProperties memory_properties;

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

/* The indexed path deliberately uses a nonzero index-buffer offset,
 * firstIndex and vertexOffset; all six resulting VertexIndex values are 0..5. */
static void draw(VkCommandBuffer command, bool indexed, unsigned instances)
{
   if (indexed) vkCmdDrawIndexed(command, 6, instances, 1, -7, 0);
   else vkCmdDraw(command, 6, instances, 0, 0);
}

int main(int argc, char **argv)
{
   if (argc != 5) {
      fprintf(stderr, "Usage: %s vert.spv frag.spv output.rgba stress-primitives\n", argv[0]);
      return 2;
   }
   char *end;
   unsigned long stress = strtoul(argv[4], &end, 10);
   if (!*argv[4] || *end || stress < 2 || stress > 2000000 || stress % 2) return 2;
   VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
      .pApplicationName = "Radish hardware binning pixel probe", .apiVersion = VK_API_VERSION_1_1 };
   VkInstanceCreateInfo ii = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
   VkInstance instance;
   VkResult result = vkCreateInstance(&ii, NULL, &instance);
   if (result == VK_ERROR_INCOMPATIBLE_DRIVER) {
      puts("RADISH_HW_BINNING_UNSUPPORTED no Vulkan ICD"); return 3;
   }
   CHECK(result);
   uint32_t count = 0;
   CHECK(vkEnumeratePhysicalDevices(instance, &count, NULL));
   VkPhysicalDevice *devices = calloc(count ? count : 1, sizeof(*devices));
   if (!devices) return 2;
   CHECK(vkEnumeratePhysicalDevices(instance, &count, devices));
   VkPhysicalDevice physical = VK_NULL_HANDLE;
   uint32_t family = UINT32_MAX;
   for (unsigned i = 0; i < count && !physical; i++) {
      VkPhysicalDeviceProperties properties;
      vkGetPhysicalDeviceProperties(devices[i], &properties);
      if (strncmp(properties.deviceName, "Radish ", 7)) continue;
      VkFormatProperties format;
      vkGetPhysicalDeviceFormatProperties(devices[i], VK_FORMAT_R8G8B8A8_UNORM, &format);
      VkFormatFeatureFlags needed = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT;
      if ((format.optimalTilingFeatures & needed) != needed ||
          properties.limits.maxFramebufferWidth < W || properties.limits.maxFramebufferHeight < H) continue;
      uint32_t n = 0;
      vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &n, NULL);
      VkQueueFamilyProperties *families = calloc(n ? n : 1, sizeof(*families));
      if (!families) return 2;
      vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &n, families);
      for (unsigned f = 0; f < n; f++) {
         if (families[f].queueCount && (families[f].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
            physical = devices[i]; family = f;
            printf("RADISH_HW_BINNING_DEVICE name=%s\n", properties.deviceName);
            break;
         }
      }
      free(families);
   }
   free(devices);
   if (!physical) {
      puts("RADISH_HW_BINNING_UNSUPPORTED requires Radish graphics and 1024x768 RGBA8 attachment");
      vkDestroyInstance(instance, NULL); return 3;
   }
   vkGetPhysicalDeviceMemoryProperties(physical, &memory_properties);
   float priority = 1;
   VkDeviceQueueCreateInfo qi = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
      .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority };
   VkDeviceCreateInfo di = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi };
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
   VkBuffer buffers[4]; VkDeviceMemory memories[4]; void *maps[4];
   const VkDeviceSize sizes[] = {W*H*4, 8*4, 16, 16};
   const VkBufferUsageFlags usages[] = {VK_BUFFER_USAGE_TRANSFER_DST_BIT,
      VK_BUFFER_USAGE_INDEX_BUFFER_BIT, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT};
   for (unsigned i = 0; i < 4; i++) {
      VkBufferCreateInfo bi = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
         .size = sizes[i], .usage = usages[i] };
      CHECK(vkCreateBuffer(device, &bi, NULL, &buffers[i]));
      vkGetBufferMemoryRequirements(device, buffers[i], &req);
      memories[i] = allocate(req, true);
      CHECK(vkBindBufferMemory(device, buffers[i], memories[i], 0));
      CHECK(vkMapMemory(device, memories[i], 0, VK_WHOLE_SIZE, 0, &maps[i]));
   }
   const uint32_t indices[] = {999,999,7,8,9,10,11,12};
   const float colors[2][4] = {{1,0,0,1},{0,1,0,1}};
   memcpy(maps[1], indices, sizeof(indices));
   for (unsigned i = 0; i < 2; i++) memcpy(maps[i+2], colors[i], sizeof(colors[i]));
   for (unsigned i = 1; i < 4; i++) {
      VkMappedMemoryRange range = { .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
         .memory = memories[i], .size = VK_WHOLE_SIZE };
      CHECK(vkFlushMappedMemoryRanges(device, 1, &range));
   }
   VkDescriptorSetLayoutBinding binding = { .binding = 0,
      .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .descriptorCount = 1,
      .stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT };
   VkDescriptorSetLayoutCreateInfo sli = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
      .bindingCount = 1, .pBindings = &binding };
   VkDescriptorSetLayout set_layout;
   CHECK(vkCreateDescriptorSetLayout(device, &sli, NULL, &set_layout));
   VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,2};
   VkDescriptorPoolCreateInfo dpi = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
      .maxSets = 2, .poolSizeCount = 1, .pPoolSizes = &ps };
   VkDescriptorPool descriptor_pool;
   CHECK(vkCreateDescriptorPool(device, &dpi, NULL, &descriptor_pool));
   VkDescriptorSetLayout set_layouts[] = {set_layout,set_layout};
   VkDescriptorSetAllocateInfo sai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
      .descriptorPool = descriptor_pool, .descriptorSetCount = 2, .pSetLayouts = set_layouts };
   VkDescriptorSet sets[2];
   CHECK(vkAllocateDescriptorSets(device, &sai, sets));
   for (unsigned i = 0; i < 2; i++) {
      VkDescriptorBufferInfo buffer_info = {buffers[i+2],0,16};
      VkWriteDescriptorSet write = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
         .dstSet = sets[i], .descriptorCount = 1, .descriptorType = binding.descriptorType,
         .pBufferInfo = &buffer_info };
      vkUpdateDescriptorSets(device, 1, &write, 0, NULL);
   }
   VkPushConstantRange push = {VK_SHADER_STAGE_VERTEX_BIT,0,4};
   VkPipelineLayoutCreateInfo pli = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .setLayoutCount = 1, .pSetLayouts = &set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &push };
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
   VkViewport viewport = {0,0,W,H,0,1};
   VkPipelineViewportStateCreateInfo vpi = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
      .viewportCount = 1, .pViewports = &viewport, .scissorCount = 1 };
   VkDynamicState dynamic = VK_DYNAMIC_STATE_SCISSOR;
   VkPipelineDynamicStateCreateInfo dyn = { .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
      .dynamicStateCount = 1, .pDynamicStates = &dynamic };
   VkPipelineRasterizationStateCreateInfo raster = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
      .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1 };
   VkPipelineMultisampleStateCreateInfo ms = { .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
      .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
   VkPipelineColorBlendAttachmentState blend = { .colorWriteMask = 15 };
   VkPipelineColorBlendStateCreateInfo cb = { .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
      .attachmentCount = 1, .pAttachments = &blend };
   VkGraphicsPipelineCreateInfo gpi = { .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
      .stageCount = 2, .pStages = stages, .pVertexInputState = &vertex, .pInputAssemblyState = &assembly,
      .pViewportState = &vpi, .pRasterizationState = &raster, .pMultisampleState = &ms,
      .pColorBlendState = &cb, .pDynamicState = &dyn, .layout = layout, .renderPass = pass };
   VkPipeline pipeline;
   CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gpi, NULL, &pipeline));
   VkCommandPoolCreateInfo cpi = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
      .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = family };
   VkCommandPool pool;
   CHECK(vkCreateCommandPool(device, &cpi, NULL, &pool));
   VkCommandBufferAllocateInfo cai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
   VkCommandBuffer command;
   CHECK(vkAllocateCommandBuffers(device, &cai, &command));
   VkClearValue clear = { .color = {{0,0,0,1}} };
   VkRenderPassBeginInfo begin_pass = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
      .renderPass = pass, .framebuffer = framebuffer, .renderArea = {{0,0},{W,H}},
      .clearValueCount = 1, .pClearValues = &clear };
   FILE *output = fopen(argv[3], "wb");
   if (!output) return 2;
   /* Four independent renders: nonindexed/indexed x regular/primitive-heavy.
    * Small repeated geometry concentrates VSC pressure without huge fill cost.
    * Later full-screen/scissored draws do NOT hide the stress pixels at (0..1,0..1).
    */
   for (unsigned trial = 0; trial < 4; trial++) {
      bool indexed = trial % 2, heavy = trial >= 2;
      CHECK(vkResetCommandBuffer(command, 0));
      VkCommandBufferBeginInfo begin = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
      CHECK(vkBeginCommandBuffer(command, &begin));
      vkCmdBeginRenderPass(command, &begin_pass, VK_SUBPASS_CONTENTS_INLINE);
      vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
      vkCmdBindIndexBuffer(command, buffers[1], 4, VK_INDEX_TYPE_UINT32);
      /* Anchor at origin makes the accumulated render bounds eligible for VSC. */
      uint32_t small = 1;
      vkCmdPushConstants(command, layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 4, &small);
      VkRect2D full = {{0,0},{W,H}};
      vkCmdSetScissor(command, 0, 1, &full);
      vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &sets[0], 0, NULL);
      draw(command, indexed, heavy ? (unsigned)stress / 2 : 1);
      small = 0;
      vkCmdPushConstants(command, layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 4, &small);
      /* Disjoint A -> B -> B; final B leaves the set untouched to exercise reuse.
       * Empty scissors between changes must not desynchronize VSC consumers. */
      const VkRect2D scissors[] = {{{17,13},{300,701}}, {{365,29},{270,655}}, {{701,7},{301,733}}};
      for (unsigned i = 0; i < 3; i++) {
         if (i < 2) vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, layout,
                                           0, 1, &sets[i], 0, NULL);
         VkRect2D empty_width = {{0,0},{0,H}}, empty_height = {{0,0},{W,0}};
         vkCmdSetScissor(command, 0, 1, &empty_width);
         draw(command, indexed, 1);
         vkCmdSetScissor(command, 0, 1, &empty_height);
         draw(command, indexed, 1);
         vkCmdSetScissor(command, 0, 1, &scissors[i]);
         draw(command, indexed, 1);
      }
      vkCmdEndRenderPass(command);
      VkMemoryBarrier barrier = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
         .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT };
      vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &barrier, 0, NULL, 0, NULL);
      VkBufferImageCopy copy = { .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT,0,0,1}, .imageExtent = {W,H,1} };
      vkCmdCopyImageToBuffer(command, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffers[0], 1, &copy);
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
         .memory = memories[0], .size = VK_WHOLE_SIZE };
      CHECK(vkInvalidateMappedMemoryRanges(device, 1, &range));
      const uint8_t *pixels = maps[0];
      for (unsigned y = 0; y < H; y++) for (unsigned x = 0; x < W; x++) {
         uint8_t expected[] = {0,0,0,255};
         if (x < 2 && y < 2) expected[0] = 255;
         for (unsigned i = 0; i < 3; i++) {
            if (x >= (unsigned)scissors[i].offset.x && x < (unsigned)scissors[i].offset.x + scissors[i].extent.width &&
                y >= (unsigned)scissors[i].offset.y && y < (unsigned)scissors[i].offset.y + scissors[i].extent.height)
               expected[i ? 1 : 0] = 255;
         }
         const uint8_t *p = pixels + 4*(y*W+x);
         if (memcmp(p, expected, 4)) {
            fprintf(stderr, "PIXEL_FAIL trial=%u x=%u y=%u got=%u,%u,%u,%u expected=%u,%u,%u,%u\n",
                    trial,x,y,p[0],p[1],p[2],p[3],expected[0],expected[1],expected[2],expected[3]);
            return 5;
         }
      }
      if (fwrite(pixels, 1, W*H*4, output) != W*H*4) return 2;
      printf("RADISH_HW_BINNING_PIXELS trial=%u indexed=%u heavy=%u checked=%u PASS\n", trial,indexed,heavy,W*H);
   }
   if (fclose(output)) return 2;
   printf("RADISH_HW_BINNING_GPU_READBACK PASS renders=4 stress_primitives=%lu\n", stress);
   puts("RADISH_HW_BINNING_OVERFLOW unobserved (stress is not evidence of fallback)");
   vkDestroyCommandPool(device, pool, NULL);
   vkDestroyPipeline(device, pipeline, NULL);
   for (unsigned i = 0; i < 2; i++) vkDestroyShaderModule(device, modules[i], NULL);
   vkDestroyFramebuffer(device, framebuffer, NULL);
   vkDestroyRenderPass(device, pass, NULL);
   vkDestroyPipelineLayout(device, layout, NULL);
   vkDestroyDescriptorPool(device, descriptor_pool, NULL);
   vkDestroyDescriptorSetLayout(device, set_layout, NULL);
   for (unsigned i = 0; i < 4; i++) {
      vkUnmapMemory(device, memories[i]);
      vkDestroyBuffer(device, buffers[i], NULL);
      vkFreeMemory(device, memories[i], NULL);
   }
   vkDestroyImageView(device, view, NULL);
   vkDestroyImage(device, image, NULL);
   vkFreeMemory(device, image_memory, NULL);
   vkDestroyDevice(device, NULL);
   vkDestroyInstance(instance, NULL);
   return 0;
}
