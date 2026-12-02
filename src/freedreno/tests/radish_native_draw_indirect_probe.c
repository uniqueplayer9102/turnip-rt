#define _POSIX_C_SOURCE 200809L
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#define WIDTH 128u
#define HEIGHT 128u
#define COPY_WORDS 48u
#define COPY_BYTES (COPY_WORDS * 4u)
#define INDEX_BYTES 512u
#define CASES 18u
#define INDIRECT_DRAWS (CASES * 5u)
#define SENTINEL 7u
#define CHECK(call) do { VkResult r_ = (call); if (r_ != VK_SUCCESS) { \
   fprintf(stderr, "%s: VkResult %d\n", #call, r_); exit(1); } } while (0)

struct buffer {
   VkBuffer handle;
   VkDeviceMemory memory;
   VkDeviceSize size, binding_offset;
   void *mapping;
   uint8_t *data;
   bool coherent;
};
struct context {
   VkInstance instance;
   VkPhysicalDevice physical;
   VkPhysicalDeviceMemoryProperties memory;
   VkPhysicalDeviceProperties properties;
   VkDevice device;
   VkQueue queue;
   uint32_t family;
   VkDeviceSize descriptor_offset;
   struct buffer source, arguments, indexes, readback;
   VkImage image;
   VkDeviceMemory image_memory;
   VkImageView view;
   VkRenderPass pass;
   VkFramebuffer framebuffer;
   VkDescriptorSetLayout set_layout;
   VkDescriptorPool descriptor_pool;
   VkDescriptorSet set;
   VkPipelineLayout compute_layout, graphics_layout;
   VkPipeline compute, graphics;
   VkCommandPool pool;
   VkCommandBuffer command;
   VkFence fence;
};
struct draw {
   uint32_t count, instances, first_vertex, first_instance, first_index;
   int32_t vertex_offset;
};

static void *
allocate(size_t size)
{
   void *p = malloc(size);
   if (!p) {
      fprintf(stderr, "Allocation failed: %zu bytes\n", size);
      exit(1);
   }
   return p;
}

static void
select_device(struct context *ctx)
{
   VkApplicationInfo app = {
      .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
      .pApplicationName = "Radish native indirect draw readback probe",
      .apiVersion = VK_API_VERSION_1_1,
   };
   VkInstanceCreateInfo instance = {
      .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
   };
   CHECK(vkCreateInstance(&instance, NULL, &ctx->instance));
   uint32_t count = 0;
   CHECK(vkEnumeratePhysicalDevices(ctx->instance, &count, NULL));
   VkPhysicalDevice *devices = allocate((count ? count : 1u) * sizeof(*devices));
   CHECK(vkEnumeratePhysicalDevices(ctx->instance, &count, devices));
   for (uint32_t i = 0; i < count && !ctx->physical; ++i) {
      VkPhysicalDeviceProperties properties;
      vkGetPhysicalDeviceProperties(devices[i], &properties);
      if (strncmp(properties.deviceName, "Radish ", 7)) {
         fprintf(stderr, "Ignoring non-Radish device: %s\n", properties.deviceName);
         continue;
      }
      VkPhysicalDeviceFeatures features;
      vkGetPhysicalDeviceFeatures(devices[i], &features);
      if (!features.multiDrawIndirect || !features.drawIndirectFirstInstance ||
          properties.limits.maxDrawIndirectCount < 4) {
         fprintf(stderr, "Radish lacks multiDrawIndirect/drawIndirectFirstInstance\n");
         exit(1);
      }
      uint32_t count_families = 0;
      vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &count_families, NULL);
      VkQueueFamilyProperties *families = allocate(count_families * sizeof(*families));
      vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &count_families, families);
      for (uint32_t f = 0; f < count_families; ++f) {
         const VkQueueFlags required = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
         if (families[f].queueCount && (families[f].queueFlags & required) == required) {
            ctx->physical = devices[i];
            ctx->properties = properties;
            ctx->family = f;
            break;
         }
      }
      free(families);
   }
   free(devices);
   if (!ctx->physical) {
      fprintf(stderr, "Runtime requires Radish graphics+compute, not another Vulkan ICD; "
                      "use --icd-json or --compile-only on the host.\n");
      exit(1);
   }
   printf("RADISH_NATIVE_DRAW_INDIRECT_DEVICE name=%s queue_family=%u\n",
          ctx->properties.deviceName, ctx->family);
   vkGetPhysicalDeviceMemoryProperties(ctx->physical, &ctx->memory);
   float priority = 1.0f;
   VkDeviceQueueCreateInfo queue = {
      .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
      .queueFamilyIndex = ctx->family, .queueCount = 1, .pQueuePriorities = &priority,
   };
   VkPhysicalDeviceFeatures enabled = {
      .multiDrawIndirect = VK_TRUE, .drawIndirectFirstInstance = VK_TRUE,
   };
   VkDeviceCreateInfo device = {
      .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue, .pEnabledFeatures = &enabled,
   };
   CHECK(vkCreateDevice(ctx->physical, &device, NULL, &ctx->device));
   vkGetDeviceQueue(ctx->device, ctx->family, 0, &ctx->queue);
   ctx->descriptor_offset = ctx->properties.limits.minStorageBufferOffsetAlignment;
   if (ctx->descriptor_offset < 16)
      ctx->descriptor_offset = 16;
}

static uint32_t
memory_type(struct context *ctx, uint32_t bits, bool host)
{
   uint32_t fallback = UINT32_MAX;
   for (uint32_t i = 0; i < ctx->memory.memoryTypeCount; ++i) {
      VkMemoryPropertyFlags flags = ctx->memory.memoryTypes[i].propertyFlags;
      if (!(bits & (1u << i)) || (host && !(flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)))
         continue;
      if (fallback == UINT32_MAX)
         fallback = i;
      if (flags & (host ? VK_MEMORY_PROPERTY_HOST_COHERENT_BIT : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
         return i;
   }
   if (fallback == UINT32_MAX) {
      fprintf(stderr, "No compatible %s memory\n", host ? "host-visible" : "image");
      exit(1);
   }
   return fallback;
}

static struct buffer
create_buffer(struct context *ctx, VkDeviceSize size, VkBufferUsageFlags usage)
{
   struct buffer b = { .size = size };
   VkBufferCreateInfo create = {
      .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
      .size = size, .usage = usage, .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
   };
   CHECK(vkCreateBuffer(ctx->device, &create, NULL, &b.handle));
   VkMemoryRequirements requirements;
   vkGetBufferMemoryRequirements(ctx->device, b.handle, &requirements);
   uint32_t type = memory_type(ctx, requirements.memoryTypeBits, true);
   b.coherent = !!(ctx->memory.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
   /* Independent of the descriptor offset, indirect offset and index bind offset. */
   b.binding_offset = requirements.alignment;
   VkMemoryAllocateInfo allocation = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = requirements.size + b.binding_offset, .memoryTypeIndex = type,
   };
   CHECK(vkAllocateMemory(ctx->device, &allocation, NULL, &b.memory));
   CHECK(vkBindBufferMemory(ctx->device, b.handle, b.memory, b.binding_offset));
   CHECK(vkMapMemory(ctx->device, b.memory, 0, VK_WHOLE_SIZE, 0, &b.mapping));
   b.data = (uint8_t *)b.mapping + b.binding_offset;
   return b;
}

static void
sync_mapping(struct context *ctx, const struct buffer *b, bool invalidate)
{
   if (b->coherent)
      return;
   VkMappedMemoryRange range = {
      .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
      .memory = b->memory, .offset = 0, .size = VK_WHOLE_SIZE,
   };
   if (invalidate)
      CHECK(vkInvalidateMappedMemoryRanges(ctx->device, 1, &range));
   else
      CHECK(vkFlushMappedMemoryRanges(ctx->device, 1, &range));
}

static VkShaderModule
load_shader(struct context *ctx, const char *path)
{
   FILE *file = fopen(path, "rb");
   if (!file) {
      perror(path);
      exit(1);
   }
   if (fseek(file, 0, SEEK_END)) {
      perror(path);
      exit(1);
   }
   long length = ftell(file);
   if (length <= 0 || length % 4 || fseek(file, 0, SEEK_SET)) {
      fprintf(stderr, "Invalid SPIR-V file: %s\n", path);
      exit(1);
   }
   uint32_t *code = allocate((size_t)length);
   if (fread(code, 1, (size_t)length, file) != (size_t)length) {
      fprintf(stderr, "Cannot read %s\n", path);
      exit(1);
   }
   fclose(file);
   VkShaderModuleCreateInfo create = {
      .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
      .codeSize = (size_t)length, .pCode = code,
   };
   VkShaderModule module;
   CHECK(vkCreateShaderModule(ctx->device, &create, NULL, &module));
   free(code);
   return module;
}

static void
create_resources(struct context *ctx, const char *vert, const char *frag, const char *comp)
{
   VkDeviceSize argument_size = ctx->descriptor_offset + COPY_BYTES;
   ctx->source = create_buffer(ctx, argument_size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
   ctx->arguments = create_buffer(ctx, argument_size,
      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT);
   ctx->indexes = create_buffer(ctx, INDEX_BYTES, VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
   ctx->readback = create_buffer(ctx, WIDTH * HEIGHT * 4u, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   printf("RADISH_NATIVE_DRAW_INDIRECT_OFFSETS argument_binding=%llu descriptor=%llu "
          "index_binding=%llu\n", (unsigned long long)ctx->arguments.binding_offset,
          (unsigned long long)ctx->descriptor_offset,
          (unsigned long long)ctx->indexes.binding_offset);
   VkImageCreateInfo image = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
      .extent = {WIDTH, HEIGHT, 1}, .mipLevels = 1, .arrayLayers = 1,
      .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
      .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
   };
   CHECK(vkCreateImage(ctx->device, &image, NULL, &ctx->image));
   VkMemoryRequirements requirements;
   vkGetImageMemoryRequirements(ctx->device, ctx->image, &requirements);
   VkMemoryAllocateInfo allocation = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = requirements.size,
      .memoryTypeIndex = memory_type(ctx, requirements.memoryTypeBits, false),
   };
   CHECK(vkAllocateMemory(ctx->device, &allocation, NULL, &ctx->image_memory));
   CHECK(vkBindImageMemory(ctx->device, ctx->image, ctx->image_memory, 0));
   VkImageViewCreateInfo view = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = ctx->image,
      .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = image.format,
      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
   };
   CHECK(vkCreateImageView(ctx->device, &view, NULL, &ctx->view));
   VkAttachmentDescription attachment = {
      .format = image.format, .samples = VK_SAMPLE_COUNT_1_BIT,
      .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
      .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
      .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
      .finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
   };
   VkAttachmentReference reference = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
   VkSubpassDescription subpass = {
      .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
      .colorAttachmentCount = 1, .pColorAttachments = &reference,
   };
   VkSubpassDependency dependencies[] = {
      { .srcSubpass = VK_SUBPASS_EXTERNAL, .dstSubpass = 0,
        .srcStageMask = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT },
      { .srcSubpass = 0, .dstSubpass = VK_SUBPASS_EXTERNAL,
        .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT,
        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT },
   };
   VkRenderPassCreateInfo pass = {
      .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
      .attachmentCount = 1, .pAttachments = &attachment,
      .subpassCount = 1, .pSubpasses = &subpass,
      .dependencyCount = 2, .pDependencies = dependencies,
   };
   CHECK(vkCreateRenderPass(ctx->device, &pass, NULL, &ctx->pass));
   VkFramebufferCreateInfo framebuffer = {
      .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = ctx->pass,
      .attachmentCount = 1, .pAttachments = &ctx->view,
      .width = WIDTH, .height = HEIGHT, .layers = 1,
   };
   CHECK(vkCreateFramebuffer(ctx->device, &framebuffer, NULL, &ctx->framebuffer));
   VkDescriptorSetLayoutBinding bindings[] = {
      { .binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT },
      { .binding = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT },
   };
   VkDescriptorSetLayoutCreateInfo set_layout = {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
      .bindingCount = 2, .pBindings = bindings,
   };
   CHECK(vkCreateDescriptorSetLayout(ctx->device, &set_layout, NULL, &ctx->set_layout));
   VkDescriptorPoolSize pool_size = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2};
   VkDescriptorPoolCreateInfo descriptor_pool = {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
      .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &pool_size,
   };
   CHECK(vkCreateDescriptorPool(ctx->device, &descriptor_pool, NULL, &ctx->descriptor_pool));
   VkDescriptorSetAllocateInfo set = {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
      .descriptorPool = ctx->descriptor_pool, .descriptorSetCount = 1,
      .pSetLayouts = &ctx->set_layout,
   };
   CHECK(vkAllocateDescriptorSets(ctx->device, &set, &ctx->set));
   VkDescriptorBufferInfo infos[] = {
      {ctx->source.handle, ctx->descriptor_offset, COPY_BYTES},
      {ctx->arguments.handle, ctx->descriptor_offset, COPY_BYTES},
   };
   VkWriteDescriptorSet writes[2];
   for (uint32_t i = 0; i < 2; ++i) {
      writes[i] = (VkWriteDescriptorSet) {
         .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
         .dstSet = ctx->set, .dstBinding = i, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &infos[i],
      };
   }
   vkUpdateDescriptorSets(ctx->device, 2, writes, 0, NULL);
   VkPipelineLayoutCreateInfo compute_layout = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .setLayoutCount = 1, .pSetLayouts = &ctx->set_layout,
   };
   CHECK(vkCreatePipelineLayout(ctx->device, &compute_layout, NULL, &ctx->compute_layout));
   VkPushConstantRange push = {VK_SHADER_STAGE_VERTEX_BIT, 0, 4};
   VkPipelineLayoutCreateInfo graphics_layout = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .pushConstantRangeCount = 1, .pPushConstantRanges = &push,
   };
   CHECK(vkCreatePipelineLayout(ctx->device, &graphics_layout, NULL, &ctx->graphics_layout));
   VkShaderModule modules[] = {load_shader(ctx, vert), load_shader(ctx, frag), load_shader(ctx, comp)};
   VkComputePipelineCreateInfo compute = {
      .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
      .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                 .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = modules[2], .pName = "main" },
      .layout = ctx->compute_layout,
   };
   CHECK(vkCreateComputePipelines(ctx->device, VK_NULL_HANDLE, 1, &compute, NULL, &ctx->compute));
   VkPipelineShaderStageCreateInfo stages[] = {
      { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
        .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = modules[0], .pName = "main" },
      { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
        .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = modules[1], .pName = "main" },
   };
   VkPipelineVertexInputStateCreateInfo vertex = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
   };
   VkPipelineInputAssemblyStateCreateInfo assembly = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
      .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
   };
   VkViewport viewport = {0, 0, WIDTH, HEIGHT, 0, 1};
   VkRect2D scissor = {{0, 0}, {WIDTH, HEIGHT}};
   VkPipelineViewportStateCreateInfo viewport_state = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
      .viewportCount = 1, .pViewports = &viewport, .scissorCount = 1, .pScissors = &scissor,
   };
   VkPipelineRasterizationStateCreateInfo raster = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
      .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1.0f,
   };
   VkPipelineMultisampleStateCreateInfo multisample = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
      .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
   };
   VkPipelineColorBlendAttachmentState blend_attachment = { .colorWriteMask = 15 };
   VkPipelineColorBlendStateCreateInfo blend = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
      .attachmentCount = 1, .pAttachments = &blend_attachment,
   };
   VkGraphicsPipelineCreateInfo graphics = {
      .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
      .stageCount = 2, .pStages = stages, .pVertexInputState = &vertex,
      .pInputAssemblyState = &assembly, .pViewportState = &viewport_state,
      .pRasterizationState = &raster, .pMultisampleState = &multisample,
      .pColorBlendState = &blend, .layout = ctx->graphics_layout, .renderPass = ctx->pass,
   };
   CHECK(vkCreateGraphicsPipelines(ctx->device, VK_NULL_HANDLE, 1, &graphics, NULL, &ctx->graphics));
   for (uint32_t i = 0; i < 3; ++i)
      vkDestroyShaderModule(ctx->device, modules[i], NULL);
   VkCommandPoolCreateInfo pool = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
      .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = ctx->family,
   };
   CHECK(vkCreateCommandPool(ctx->device, &pool, NULL, &ctx->pool));
   VkCommandBufferAllocateInfo command = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .commandPool = ctx->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1,
   };
   CHECK(vkAllocateCommandBuffers(ctx->device, &command, &ctx->command));
   VkFenceCreateInfo fence = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
   CHECK(vkCreateFence(ctx->device, &fence, NULL, &ctx->fence));
}

static void
store_draw(uint32_t *words, uint32_t word, const struct draw *draw, bool indexed)
{
   words[word] = draw->count;
   words[word + 1] = draw->instances;
   words[word + 2] = indexed ? draw->first_index : draw->first_vertex;
   words[word + 3] = indexed ? (uint32_t)draw->vertex_offset : draw->first_instance;
   if (indexed)
      words[word + 4] = draw->first_instance;
}

static void
store_indexes(struct context *ctx, const struct draw *draw, bool wide, uint32_t bind_offset)
{
   /* Even a zero-count record has valid, visible geometry available if a
    * consumer incorrectly retains a previous nonzero count. */
   uint32_t available = draw->count ? draw->count : 12u;
   for (uint32_t i = 0; i < available; ++i) {
      uint32_t value = (uint32_t)((int32_t)(draw->first_vertex + i) - draw->vertex_offset);
      uint8_t *p = ctx->indexes.data + bind_offset + (draw->first_index + i) * (wide ? 4u : 2u);
      if (wide)
         memcpy(p, &value, 4);
      else {
         uint16_t short_value = (uint16_t)value;
         memcpy(p, &short_value, 2);
      }
   }
}

static void
expect_draw(uint8_t *expected, const struct draw *draw, uint32_t epoch)
{
   for (uint32_t instance = draw->first_instance;
        instance < draw->first_instance + draw->instances; ++instance) {
      for (uint32_t cell = draw->first_vertex / 6u;
           cell < (draw->first_vertex + draw->count) / 6u; ++cell) {
         for (uint32_t y = instance * 8u; y < (instance + 1u) * 8u; ++y) {
            for (uint32_t x = cell * 8u; x < (cell + 1u) * 8u; ++x) {
               uint8_t *pixel = expected + (y * WIDTH + x) * 4u;
               pixel[0] = (uint8_t)(cell + 1u);
               pixel[1] = (uint8_t)(instance + 1u);
               pixel[2] = (uint8_t)epoch;
               pixel[3] = 255;
            }
         }
      }
   }
}

static void
run_case(struct context *ctx, uint32_t variant, uint32_t repetition)
{
   bool indexed = variant >= 2;
   bool wide = variant >= 4;
   uint32_t color_epoch = 31u + repetition * 53u + variant * 3u;
   uint32_t bind_offset = 16u + repetition * 8u;
   uint32_t final_word = indexed ? 43u : 44u;
   const int32_t offset = variant % 2u ? 6 : -12;
   struct draw draws[5] = {
      {12, 2, 6u * (1u + (repetition + variant) % 3u), 1u + variant % 2u + repetition, 3, offset},
      {6, 2, 6u * (6u + (repetition + variant) % 2u), 2u + repetition, 23, -offset},
      {0, 1, 60, 0, 43, offset},
      {6, 0, 66, 0, 63, -offset},
      {6, 2, 6u * (9u + repetition % 2u), 7u + variant % 2u, 83, offset / 2},
   };
   struct draw direct[] = {
      {6, 2, 0, 12, 0, 0},
      {6, 2, 78, 3u + repetition, 103, -6},
      {6, 2, 84, 10, 0, 0},
   };
   uint32_t words[COPY_WORDS] = {0};
   words[final_word - 1u] = SENTINEL;
   for (uint32_t i = 0; i < 4; ++i)
      store_draw(words, 4u + 8u * i, &draws[i], indexed);
   store_draw(words, final_word, &draws[4], indexed);
   memset(ctx->source.data, 0, (size_t)ctx->source.size);
   memcpy(ctx->source.data + ctx->descriptor_offset, words, sizeof(words));
   memset(ctx->arguments.data, 0, (size_t)ctx->arguments.size);
   for (VkDeviceSize i = 0; i < ctx->descriptor_offset / 4u; ++i)
      ((uint32_t *)ctx->arguments.data)[i] = SENTINEL;
   /* Stale records are valid but visibly wrong if the GPU producer is ignored. */
   struct draw stale = {6, 1, 0, 0, 0, 0};
   uint32_t *argument_words = (uint32_t *)(ctx->arguments.data + ctx->descriptor_offset);
   for (uint32_t i = 0; i < 4; ++i)
      store_draw(argument_words, 4u + 8u * i, &stale, indexed);
   store_draw(argument_words, final_word, &stale, indexed);
   memset(ctx->indexes.data, 0, INDEX_BYTES);
   if (indexed) {
      for (uint32_t i = 0; i < 5; ++i)
         store_indexes(ctx, &draws[i], wide, bind_offset);
      store_indexes(ctx, &direct[1], wide, bind_offset);
   }
   memset(ctx->readback.data, 0xa5, (size_t)ctx->readback.size);
   const struct buffer *buffers[] = {&ctx->source, &ctx->arguments, &ctx->indexes, &ctx->readback};
   for (uint32_t i = 0; i < 4; ++i)
      sync_mapping(ctx, buffers[i], false);
   CHECK(vkResetCommandBuffer(ctx->command, 0));
   VkCommandBufferBeginInfo begin = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
      .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
   };
   CHECK(vkBeginCommandBuffer(ctx->command, &begin));
   VkMemoryBarrier host = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_HOST_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                       VK_ACCESS_INDEX_READ_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT |
                       VK_ACCESS_TRANSFER_WRITE_BIT,
   };
   vkCmdPipelineBarrier(ctx->command, VK_PIPELINE_STAGE_HOST_BIT,
      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_INPUT_BIT |
      VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
      0, 1, &host, 0, NULL, 0, NULL);
   vkCmdBindPipeline(ctx->command, VK_PIPELINE_BIND_POINT_COMPUTE, ctx->compute);
   vkCmdBindDescriptorSets(ctx->command, VK_PIPELINE_BIND_POINT_COMPUTE,
      ctx->compute_layout, 0, 1, &ctx->set, 0, NULL);
   vkCmdDispatch(ctx->command, 1, 1, 1);
   VkBufferMemoryBarrier produced = {
      .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_INDIRECT_COMMAND_READ_BIT,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .buffer = ctx->arguments.handle, .offset = ctx->descriptor_offset, .size = COPY_BYTES,
   };
   vkCmdPipelineBarrier(ctx->command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
      VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT, 0, 0, NULL, 1, &produced, 0, NULL);
   VkClearValue clear = { .color = { .float32 = {0, 0, 0, 0} } };
   VkRenderPassBeginInfo render = {
      .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
      .renderPass = ctx->pass, .framebuffer = ctx->framebuffer,
      .renderArea = {{0, 0}, {WIDTH, HEIGHT}}, .clearValueCount = 1, .pClearValues = &clear,
   };
   vkCmdBeginRenderPass(ctx->command, &render, VK_SUBPASS_CONTENTS_INLINE);
   vkCmdBindPipeline(ctx->command, VK_PIPELINE_BIND_POINT_GRAPHICS, ctx->graphics);
   vkCmdPushConstants(ctx->command, ctx->graphics_layout, VK_SHADER_STAGE_VERTEX_BIT,
      0, 4, &color_epoch);
   if (indexed)
      vkCmdBindIndexBuffer(ctx->command, ctx->indexes.handle, bind_offset,
         wide ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
   vkCmdDraw(ctx->command, direct[0].count, direct[0].instances,
      direct[0].first_vertex, direct[0].first_instance);
   VkDeviceSize arg_offset = ctx->descriptor_offset + 16u;
   if (indexed)
      vkCmdDrawIndexedIndirect(ctx->command, ctx->arguments.handle, arg_offset, 4, 32);
   else
      vkCmdDrawIndirect(ctx->command, ctx->arguments.handle, arg_offset, 4, 32);
   if (indexed)
      vkCmdDrawIndexed(ctx->command, direct[1].count, direct[1].instances,
         direct[1].first_index, direct[1].vertex_offset, direct[1].first_instance);
   else
      vkCmdDraw(ctx->command, direct[1].count, direct[1].instances,
         direct[1].first_vertex, direct[1].first_instance);
   arg_offset = ctx->descriptor_offset + final_word * 4u;
   if (indexed)
      vkCmdDrawIndexedIndirect(ctx->command, ctx->arguments.handle, arg_offset, 1, 20);
   else
      vkCmdDrawIndirect(ctx->command, ctx->arguments.handle, arg_offset, 1, 16);
   vkCmdDraw(ctx->command, direct[2].count, direct[2].instances,
      direct[2].first_vertex, direct[2].first_instance);
   vkCmdEndRenderPass(ctx->command);
   VkBufferImageCopy copy = {
      .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
      .imageExtent = {WIDTH, HEIGHT, 1},
   };
   vkCmdCopyImageToBuffer(ctx->command, ctx->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
      ctx->readback.handle, 1, &copy);
   VkMemoryBarrier readback = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
   };
   vkCmdPipelineBarrier(ctx->command,
      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
      VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &readback, 0, NULL, 0, NULL);
   CHECK(vkEndCommandBuffer(ctx->command));
   CHECK(vkResetFences(ctx->device, 1, &ctx->fence));
   VkSubmitInfo submit = {
      .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
      .commandBufferCount = 1, .pCommandBuffers = &ctx->command,
   };
   CHECK(vkQueueSubmit(ctx->queue, 1, &submit, ctx->fence));
   CHECK(vkWaitForFences(ctx->device, 1, &ctx->fence, VK_TRUE, UINT64_C(10000000000)));
   sync_mapping(ctx, &ctx->arguments, true);
   sync_mapping(ctx, &ctx->readback, true);
   for (uint32_t i = 0; i < COPY_WORDS; ++i) {
      if (argument_words[i] != words[i]) {
         fprintf(stderr, "GPU_ARGUMENT_FAIL variant=%u repetition=%u word=%u got=%08x expected=%08x\n",
            variant, repetition, i, argument_words[i], words[i]);
         exit(1);
      }
   }
   for (VkDeviceSize i = 0; i < ctx->descriptor_offset / 4u; ++i) {
      if (((uint32_t *)ctx->arguments.data)[i] != SENTINEL) {
         fprintf(stderr, "GPU_ARGUMENT_PREFIX_FAIL word=%llu\n", (unsigned long long)i);
         exit(1);
      }
   }
   uint8_t expected[WIDTH * HEIGHT * 4u] = {0};
   expect_draw(expected, &direct[0], color_epoch);
   for (uint32_t i = 0; i < 4; ++i)
      expect_draw(expected, &draws[i], color_epoch);
   expect_draw(expected, &direct[1], color_epoch);
   expect_draw(expected, &draws[4], color_epoch);
   expect_draw(expected, &direct[2], color_epoch);
   for (uint32_t i = 0; i < sizeof(expected); ++i) {
      if (ctx->readback.data[i] != expected[i]) {
         fprintf(stderr, "GPU_IMAGE_FAIL variant=%u repetition=%u indexed=%u index_bits=%u "
                         "pixel=(%u,%u) channel=%u got=%u expected=%u\n",
            variant, repetition, indexed, indexed ? (wide ? 32u : 16u) : 0u,
            (i / 4u) % WIDTH, (i / 4u) / WIDTH, i % 4u, ctx->readback.data[i], expected[i]);
         exit(1);
      }
   }
   printf("RADISH_NATIVE_DRAW_INDIRECT_CASE PASS variant=%u repetition=%u indexed=%u "
          "index_bits=%u arg_offset=%llu final_offset=%llu sentinel_word=%u "
          "index_bind_offset=%u vertex_offset=%d first_instance=%u\n",
      variant, repetition, indexed, indexed ? (wide ? 32u : 16u) : 0u,
      (unsigned long long)(ctx->descriptor_offset + 16u), (unsigned long long)arg_offset,
      final_word - 1u, indexed ? bind_offset : 0u, indexed ? offset : 0,
      draws[0].first_instance);
}

static void
destroy_buffer(struct context *ctx, struct buffer *b)
{
   vkUnmapMemory(ctx->device, b->memory);
   vkDestroyBuffer(ctx->device, b->handle, NULL);
   vkFreeMemory(ctx->device, b->memory, NULL);
}

static void
cleanup(struct context *ctx)
{
   vkDestroyFence(ctx->device, ctx->fence, NULL);
   vkDestroyCommandPool(ctx->device, ctx->pool, NULL);
   vkDestroyPipeline(ctx->device, ctx->graphics, NULL);
   vkDestroyPipeline(ctx->device, ctx->compute, NULL);
   vkDestroyPipelineLayout(ctx->device, ctx->graphics_layout, NULL);
   vkDestroyPipelineLayout(ctx->device, ctx->compute_layout, NULL);
   vkDestroyDescriptorPool(ctx->device, ctx->descriptor_pool, NULL);
   vkDestroyDescriptorSetLayout(ctx->device, ctx->set_layout, NULL);
   vkDestroyFramebuffer(ctx->device, ctx->framebuffer, NULL);
   vkDestroyRenderPass(ctx->device, ctx->pass, NULL);
   vkDestroyImageView(ctx->device, ctx->view, NULL);
   vkDestroyImage(ctx->device, ctx->image, NULL);
   vkFreeMemory(ctx->device, ctx->image_memory, NULL);
   destroy_buffer(ctx, &ctx->source);
   destroy_buffer(ctx, &ctx->arguments);
   destroy_buffer(ctx, &ctx->indexes);
   destroy_buffer(ctx, &ctx->readback);
   vkDestroyDevice(ctx->device, NULL);
   vkDestroyInstance(ctx->instance, NULL);
}

int
main(int argc, char **argv)
{
   if (argc != 4) {
      fprintf(stderr, "Usage: %s vertex.spv fragment.spv compute.spv\n", argv[0]);
      return 2;
   }
   struct context ctx = {0};
   select_device(&ctx);
   create_resources(&ctx, argv[1], argv[2], argv[3]);
   /* Reuse allocations, descriptor sets, command buffer, and the same pipelines. */
   for (uint32_t repetition = 0; repetition < 3; ++repetition)
      for (uint32_t variant = 0; variant < 6; ++variant)
         run_case(&ctx, variant, repetition);
   cleanup(&ctx);
   printf("RADISH_NATIVE_DRAW_INDIRECT_GPU_READBACK PASS cases=%u indirect_draws=%u\n",
      CASES, INDIRECT_DRAWS);
   return 0;
}
