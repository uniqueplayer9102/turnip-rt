#define _POSIX_C_SOURCE 200809L
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#define SENTINEL UINT32_C(0xcdcdcdcd)
#define ARGUMENT_BYTES 64u
#define DESCRIPTOR_OFFSET 16u
#define GUARD_WORDS 16u
#define MAX_INVOCATIONS 256u
#define RECORD_WORDS 14u
#define OUTPUT_WORDS (DESCRIPTOR_OFFSET / 4u + 2u * GUARD_WORDS + MAX_INVOCATIONS * RECORD_WORDS)
#define CHECK(call) do { VkResult result = (call); if (result != VK_SUCCESS) { \
   fprintf(stderr, "%s: VkResult %d\n", #call, result); exit(1); } } while (0)

struct buffer {
   VkBuffer buffer;
   VkDeviceMemory memory;
   VkDeviceSize size;
   VkDeviceSize binding_offset;
   void *mapping;
   uint32_t *words;
   bool coherent;
};

struct context {
   VkInstance instance;
   VkPhysicalDevice physical;
   VkPhysicalDeviceMemoryProperties memory;
   VkDevice device;
   VkQueue queue;
   uint32_t family;
   VkDescriptorSetLayout set_layout;
   VkDescriptorPool descriptor_pool;
   VkDescriptorSet set;
   VkPipelineLayout layout;
   VkPipeline producer;
   VkPipeline consumers[2];
   VkCommandPool pool;
   VkCommandBuffer command;
   VkFence fence;
   struct buffer arguments;
   struct buffer input;
   struct buffer output;
};

static void *
allocate(size_t bytes)
{
   void *allocation = malloc(bytes);
   if (!allocation) {
      fprintf(stderr, "Out of memory allocating %zu bytes\n", bytes);
      exit(1);
   }
   return allocation;
}

static void
select_device(struct context *ctx)
{
   VkApplicationInfo app = {
      .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
      .pApplicationName = "Radish indirect correctness probe",
      .apiVersion = VK_API_VERSION_1_1,
   };
   VkInstanceCreateInfo create = {
      .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
      .pApplicationInfo = &app,
   };
   CHECK(vkCreateInstance(&create, NULL, &ctx->instance));
   uint32_t count = 0;
   CHECK(vkEnumeratePhysicalDevices(ctx->instance, &count, NULL));
   if (!count) {
      fprintf(stderr, "No Vulkan devices; runtime requires an on-device Radish ICD\n");
      exit(1);
   }
   VkPhysicalDevice *devices = allocate(count * sizeof(*devices));
   CHECK(vkEnumeratePhysicalDevices(ctx->instance, &count, devices));
   for (uint32_t i = 0; i < count; i++) {
      VkPhysicalDeviceProperties properties;
      vkGetPhysicalDeviceProperties(devices[i], &properties);
      if (strncmp(properties.deviceName, "Radish ", 7) != 0) {
         fprintf(stderr, "Ignoring non-Radish device: %s\n", properties.deviceName);
         continue;
      }
      uint32_t families = 0;
      vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &families, NULL);
      VkQueueFamilyProperties *queues = allocate(families * sizeof(*queues));
      vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &families, queues);
      for (uint32_t family = 0; family < families; family++) {
         if (queues[family].queueCount &&
             (queues[family].queueFlags & VK_QUEUE_COMPUTE_BIT)) {
            ctx->physical = devices[i];
            ctx->family = family;
            printf("RADISH_INDIRECT_DEVICE name=%s queue_family=%u\n",
                   properties.deviceName, family);
            break;
         }
      }
      free(queues);
      if (ctx->physical)
         break;
   }
   free(devices);
   if (!ctx->physical) {
      fprintf(stderr, "No Radish compute device; select its ICD with VK_DRIVER_FILES "
                      "and VK_ICD_FILENAMES. Host builds must use --compile-only.\n");
      exit(1);
   }
   vkGetPhysicalDeviceMemoryProperties(ctx->physical, &ctx->memory);
   float priority = 1.0f;
   VkDeviceQueueCreateInfo queue = {
      .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
      .queueFamilyIndex = ctx->family,
      .queueCount = 1,
      .pQueuePriorities = &priority,
   };
   VkDeviceCreateInfo device = {
      .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .queueCreateInfoCount = 1,
      .pQueueCreateInfos = &queue,
   };
   CHECK(vkCreateDevice(ctx->physical, &device, NULL, &ctx->device));
   vkGetDeviceQueue(ctx->device, ctx->family, 0, &ctx->queue);
}

static struct buffer
create_buffer(struct context *ctx, VkDeviceSize size, VkBufferUsageFlags usage)
{
   struct buffer buffer = { .size = size };
   VkBufferCreateInfo create = {
      .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
      .size = size,
      .usage = usage,
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
   };
   CHECK(vkCreateBuffer(ctx->device, &create, NULL, &buffer.buffer));
   VkMemoryRequirements requirements;
   vkGetBufferMemoryRequirements(ctx->device, buffer.buffer, &requirements);
   uint32_t type = UINT32_MAX;
   for (uint32_t i = 0; i < ctx->memory.memoryTypeCount; i++) {
      VkMemoryPropertyFlags flags = ctx->memory.memoryTypes[i].propertyFlags;
      if (!(requirements.memoryTypeBits & (1u << i)) ||
          !(flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT))
         continue;
      if (type == UINT32_MAX)
         type = i;
      if (flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) {
         type = i;
         break;
      }
   }
   if (type == UINT32_MAX) {
      fprintf(stderr, "No compatible HOST_VISIBLE memory for probe buffer\n");
      exit(1);
   }
   buffer.coherent = ctx->memory.memoryTypes[type].propertyFlags &
                     VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
   // Deliberately bind away from the beginning of the allocation. This is
   // distinct from the nonzero descriptor and vkCmdDispatchIndirect offsets.
   buffer.binding_offset = requirements.alignment;
   VkMemoryAllocateInfo allocation = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = buffer.binding_offset + requirements.size,
      .memoryTypeIndex = type,
   };
   CHECK(vkAllocateMemory(ctx->device, &allocation, NULL, &buffer.memory));
   CHECK(vkBindBufferMemory(ctx->device, buffer.buffer, buffer.memory,
                           buffer.binding_offset));
   CHECK(vkMapMemory(ctx->device, buffer.memory, 0, VK_WHOLE_SIZE, 0,
                    &buffer.mapping));
   buffer.words = (uint32_t *)((uint8_t *)buffer.mapping + buffer.binding_offset);
   printf("RADISH_INDIRECT_MEMORY bytes=%llu binding_offset=%llu coherent=%u\n",
          (unsigned long long)size, (unsigned long long)buffer.binding_offset,
          buffer.coherent);
   return buffer;
}

static void
sync_mapping(struct context *ctx, const struct buffer *buffer, bool invalidate)
{
   if (buffer->coherent)
      return;
   // Mapping and synchronizing the whole allocation also satisfies the
   // nonCoherentAtomSize alignment rules for every nonzero binding offset.
   VkMappedMemoryRange range = {
      .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
      .memory = buffer->memory,
      .offset = 0,
      .size = VK_WHOLE_SIZE,
   };
   if (invalidate)
      CHECK(vkInvalidateMappedMemoryRanges(ctx->device, 1, &range));
   else
      CHECK(vkFlushMappedMemoryRanges(ctx->device, 1, &range));
}

static VkPipeline
create_pipeline(struct context *ctx, const char *path)
{
   FILE *file = fopen(path, "rb");
   if (!file) {
      perror(path);
      exit(1);
   }
   if (fseek(file, 0, SEEK_END) != 0) {
      perror(path);
      exit(1);
   }
   long length = ftell(file);
   if (length <= 0 || length % 4 || fseek(file, 0, SEEK_SET) != 0) {
      fprintf(stderr, "Invalid SPIR-V file: %s\n", path);
      exit(1);
   }
   uint32_t *code = allocate((size_t)length);
   if (fread(code, 1, (size_t)length, file) != (size_t)length) {
      fprintf(stderr, "Cannot read SPIR-V file: %s\n", path);
      exit(1);
   }
   fclose(file);
   VkShaderModuleCreateInfo shader_info = {
      .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
      .codeSize = (size_t)length,
      .pCode = code,
   };
   VkShaderModule shader;
   CHECK(vkCreateShaderModule(ctx->device, &shader_info, NULL, &shader));
   free(code);
   VkComputePipelineCreateInfo pipeline_info = {
      .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
      .stage = {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
         .stage = VK_SHADER_STAGE_COMPUTE_BIT,
         .module = shader,
         .pName = "main",
      },
      .layout = ctx->layout,
   };
   VkPipeline pipeline;
   CHECK(vkCreateComputePipelines(ctx->device, VK_NULL_HANDLE, 1,
                                 &pipeline_info, NULL, &pipeline));
   vkDestroyShaderModule(ctx->device, shader, NULL);
   return pipeline;
}

static void
create_resources(struct context *ctx, char **shaders)
{
   ctx->arguments = create_buffer(ctx, ARGUMENT_BYTES,
                                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                 VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT);
   ctx->input = create_buffer(ctx, 4u * sizeof(uint32_t),
                             VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
   ctx->output = create_buffer(ctx, OUTPUT_WORDS * sizeof(uint32_t),
                              VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
   VkDescriptorSetLayoutBinding bindings[3];
   for (uint32_t i = 0; i < 3; i++) {
      bindings[i] = (VkDescriptorSetLayoutBinding) {
         .binding = i,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
         .descriptorCount = 1,
         .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
      };
   }
   VkDescriptorSetLayoutCreateInfo set_info = {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
      .bindingCount = 3,
      .pBindings = bindings,
   };
   CHECK(vkCreateDescriptorSetLayout(ctx->device, &set_info, NULL, &ctx->set_layout));
   VkDescriptorPoolSize size = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3 };
   VkDescriptorPoolCreateInfo pool_info = {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
      .maxSets = 1,
      .poolSizeCount = 1,
      .pPoolSizes = &size,
   };
   CHECK(vkCreateDescriptorPool(ctx->device, &pool_info, NULL, &ctx->descriptor_pool));
   VkDescriptorSetAllocateInfo set_allocation = {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
      .descriptorPool = ctx->descriptor_pool,
      .descriptorSetCount = 1,
      .pSetLayouts = &ctx->set_layout,
   };
   CHECK(vkAllocateDescriptorSets(ctx->device, &set_allocation, &ctx->set));
   VkDescriptorBufferInfo buffers[3] = {
      { ctx->arguments.buffer, DESCRIPTOR_OFFSET, ARGUMENT_BYTES - DESCRIPTOR_OFFSET },
      { ctx->input.buffer, 0, ctx->input.size },
      { ctx->output.buffer, DESCRIPTOR_OFFSET, ctx->output.size - DESCRIPTOR_OFFSET },
   };
   VkWriteDescriptorSet writes[3];
   for (uint32_t i = 0; i < 3; i++) {
      writes[i] = (VkWriteDescriptorSet) {
         .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
         .dstSet = ctx->set,
         .dstBinding = i,
         .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
         .pBufferInfo = &buffers[i],
      };
   }
   vkUpdateDescriptorSets(ctx->device, 3, writes, 0, NULL);
   VkPushConstantRange push = { VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(uint32_t) };
   VkPipelineLayoutCreateInfo layout = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .setLayoutCount = 1,
      .pSetLayouts = &ctx->set_layout,
      .pushConstantRangeCount = 1,
      .pPushConstantRanges = &push,
   };
   CHECK(vkCreatePipelineLayout(ctx->device, &layout, NULL, &ctx->layout));
   ctx->producer = create_pipeline(ctx, shaders[0]);
   ctx->consumers[0] = create_pipeline(ctx, shaders[1]);
   ctx->consumers[1] = create_pipeline(ctx, shaders[2]);
   VkCommandPoolCreateInfo command_pool = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
      .queueFamilyIndex = ctx->family,
      .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
   };
   CHECK(vkCreateCommandPool(ctx->device, &command_pool, NULL, &ctx->pool));
   VkCommandBufferAllocateInfo command = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .commandPool = ctx->pool,
      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
      .commandBufferCount = 1,
   };
   CHECK(vkAllocateCommandBuffers(ctx->device, &command, &ctx->command));
   VkFenceCreateInfo fence = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
   CHECK(vkCreateFence(ctx->device, &fence, NULL, &ctx->fence));
}

static void
record_command(struct context *ctx, uint32_t argument_offset, unsigned consumer)
{
   CHECK(vkResetCommandBuffer(ctx->command, 0));
   VkCommandBufferBeginInfo begin = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
   CHECK(vkBeginCommandBuffer(ctx->command, &begin));
   VkMemoryBarrier host = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_HOST_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                       VK_ACCESS_INDIRECT_COMMAND_READ_BIT,
   };
   vkCmdPipelineBarrier(ctx->command, VK_PIPELINE_STAGE_HOST_BIT,
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,
                        0, 1, &host, 0, NULL, 0, NULL);
   vkCmdBindDescriptorSets(ctx->command, VK_PIPELINE_BIND_POINT_COMPUTE,
                           ctx->layout, 0, 1, &ctx->set, 0, NULL);
   vkCmdBindPipeline(ctx->command, VK_PIPELINE_BIND_POINT_COMPUTE, ctx->producer);
   uint32_t argument_word = (argument_offset - DESCRIPTOR_OFFSET) / sizeof(uint32_t);
   vkCmdPushConstants(ctx->command, ctx->layout, VK_SHADER_STAGE_COMPUTE_BIT,
                      0, sizeof(argument_word), &argument_word);
   vkCmdDispatch(ctx->command, 1, 1, 1);
   VkBufferMemoryBarrier indirect = {
      .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_INDIRECT_COMMAND_READ_BIT,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .buffer = ctx->arguments.buffer,
      .offset = argument_offset,
      .size = sizeof(VkDispatchIndirectCommand),
   };
   vkCmdPipelineBarrier(ctx->command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                        VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,
                        0, 0, NULL, 1, &indirect, 0, NULL);
   vkCmdBindPipeline(ctx->command, VK_PIPELINE_BIND_POINT_COMPUTE,
                     ctx->consumers[consumer]);
   vkCmdDispatchIndirect(ctx->command, ctx->arguments.buffer, argument_offset);
   VkMemoryBarrier readback = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
   };
   vkCmdPipelineBarrier(ctx->command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                        VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &readback, 0, NULL, 0, NULL);
   CHECK(vkEndCommandBuffer(ctx->command));
}

static void
expect_word(const char *buffer, uint32_t word, uint32_t actual, uint32_t expected)
{
   if (actual != expected) {
      fprintf(stderr, "RADISH_INDIRECT_FAIL buffer=%s word=%u got=%08x expected=%08x\n",
              buffer, word, actual, expected);
      exit(1);
   }
}

static void
verify(struct context *ctx, const uint32_t grid[4], uint32_t argument_offset,
       unsigned consumer)
{
   uint32_t argument_word = argument_offset / sizeof(uint32_t);
   for (uint32_t i = 0; i < ARGUMENT_BYTES / sizeof(uint32_t); i++) {
      uint32_t expected = (i >= argument_word && i < argument_word + 3) ?
                          grid[i - argument_word] : SENTINEL;
      expect_word("arguments", i, ctx->arguments.words[i], expected);
   }
   for (uint32_t i = 0; i < 4; i++)
      expect_word("input", i, ctx->input.words[i], grid[i]);
   const uint32_t extent[3] = { grid[0] * 2, grid[1] * 3, grid[2] * 2 };
   uint32_t invocations = extent[0] * extent[1] * extent[2];
   uint32_t first = DESCRIPTOR_OFFSET / sizeof(uint32_t) + GUARD_WORDS;
   for (uint32_t i = 0; i < first; i++)
      expect_word("output-prefix", i, ctx->output.words[i], SENTINEL);
   for (uint32_t slot = 0; slot < invocations; slot++) {
      uint32_t x = slot % extent[0];
      uint32_t y = (slot / extent[0]) % extent[1];
      uint32_t z = slot / (extent[0] * extent[1]);
      uint32_t local_index = x % 2 + 2 * (y % 3 + 3 * (z % 2));
      uint32_t expected[RECORD_WORDS] = {
         grid[0], grid[1], grid[2],
         x / 2, y / 3, z / 2,
         x, y, z,
         x % 2, y % 3, z % 2,
         local_index, consumer ? grid[3] ^ ((local_index + 1) % 12) : grid[3],
      };
      for (uint32_t field = 0; field < RECORD_WORDS; field++) {
         uint32_t word = first + slot * RECORD_WORDS + field;
         expect_word("output", word, ctx->output.words[word], expected[field]);
      }
   }
   for (uint32_t i = first + invocations * RECORD_WORDS; i < OUTPUT_WORDS; i++)
      expect_word("output-unused-and-suffix", i, ctx->output.words[i], SENTINEL);
}

static void
run_cases(struct context *ctx)
{
   const uint32_t grids[][4] = {
      { 2, 3, 2, UINT32_C(0x12345678) },
      { 3, 1, 2, UINT32_C(0x87654321) },
      { 0, 3, 2, UINT32_C(0x11111111) },
      { 2, 0, 2, UINT32_C(0x22222222) },
      { 2, 3, 0, UINT32_C(0x33333333) },
      { 1, 2, 3, UINT32_C(0xabcdef01) },
   };
   const uint32_t offsets[] = { 24, ARGUMENT_BYTES - sizeof(VkDispatchIndirectCommand) };
   unsigned cases = 0;
   for (unsigned consumer = 0; consumer < 2; consumer++) {
      for (unsigned placement = 0; placement < 2; placement++) {
         // Each command is reused for all six input grids. Nothing about the
         // changed GPU-produced argument values is available at recording time.
         record_command(ctx, offsets[placement], consumer);
         for (unsigned trial = 0; trial < sizeof(grids) / sizeof(grids[0]); trial++) {
            memcpy(ctx->input.words, grids[trial], sizeof(grids[trial]));
            for (uint32_t i = 0; i < ARGUMENT_BYTES / sizeof(uint32_t); i++)
               ctx->arguments.words[i] = SENTINEL;
            for (uint32_t i = 0; i < OUTPUT_WORDS; i++)
               ctx->output.words[i] = SENTINEL;
            sync_mapping(ctx, &ctx->input, false);
            sync_mapping(ctx, &ctx->arguments, false);
            sync_mapping(ctx, &ctx->output, false);
            CHECK(vkResetFences(ctx->device, 1, &ctx->fence));
            VkSubmitInfo submit = {
               .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
               .commandBufferCount = 1,
               .pCommandBuffers = &ctx->command,
            };
            CHECK(vkQueueSubmit(ctx->queue, 1, &submit, ctx->fence));
            CHECK(vkWaitForFences(ctx->device, 1, &ctx->fence, VK_TRUE,
                                  UINT64_C(5000000000)));
            sync_mapping(ctx, &ctx->arguments, true);
            sync_mapping(ctx, &ctx->output, true);
            verify(ctx, grids[trial], offsets[placement], consumer);
            printf("RADISH_INDIRECT_CASE consumer=%s placement=%s trial=%u grid=%ux%ux%u PASS\n",
                   consumer ? "barrier-fallback" : "barrier-free",
                   placement ? "final-12-bytes" : "nonzero-offset", trial,
                   grids[trial][0], grids[trial][1], grids[trial][2]);
            cases++;
         }
      }
   }
   printf("RADISH_INDIRECT_GPU_READBACK PASS cases=%u\n", cases);
}

static void
destroy_buffer(struct context *ctx, struct buffer *buffer)
{
   vkUnmapMemory(ctx->device, buffer->memory);
   vkDestroyBuffer(ctx->device, buffer->buffer, NULL);
   vkFreeMemory(ctx->device, buffer->memory, NULL);
}

int
main(int argc, char **argv)
{
   if (argc == 2 && strcmp(argv[1], "--help") == 0) {
      puts("Usage: radish_indirect_probe producer.spv consumer.spv barrier.spv\n"
           "Run on an Adreno device using the Radish ICD selected by VK_DRIVER_FILES\n"
           "and VK_ICD_FILENAMES. Prefer radish_indirect_test.py for compilation and\n"
           "the native/async off/on matrix; use its --compile-only on a host.\n"
           "This probe checks GPU readback, not whether native packets were emitted.");
      return 0;
   }
   if (argc != 4) {
      fprintf(stderr, "Usage: %s producer.spv consumer.spv barrier.spv (or --help)\n", argv[0]);
      return 2;
   }
   setvbuf(stdout, NULL, _IOLBF, 0);
   struct context ctx = {0};
   select_device(&ctx);
   create_resources(&ctx, &argv[1]);
   run_cases(&ctx);
   vkDestroyFence(ctx.device, ctx.fence, NULL);
   vkDestroyCommandPool(ctx.device, ctx.pool, NULL);
   vkDestroyPipeline(ctx.device, ctx.producer, NULL);
   for (unsigned i = 0; i < 2; i++)
      vkDestroyPipeline(ctx.device, ctx.consumers[i], NULL);
   vkDestroyPipelineLayout(ctx.device, ctx.layout, NULL);
   vkDestroyDescriptorPool(ctx.device, ctx.descriptor_pool, NULL);
   vkDestroyDescriptorSetLayout(ctx.device, ctx.set_layout, NULL);
   destroy_buffer(&ctx, &ctx.arguments);
   destroy_buffer(&ctx, &ctx.input);
   destroy_buffer(&ctx, &ctx.output);
   vkDestroyDevice(ctx.device, NULL);
   vkDestroyInstance(ctx.instance, NULL);
   return 0;
}
