/* SPDX-License-Identifier: MIT */
/* GPU-free recording checks for zero-count indexed indirect draws. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <vulkan/vulkan_core.h>

#define VK_FROM_HANDLE(type, name, handle) struct type *name = (struct type *)(uintptr_t)(handle)
#define rd_set_error(vk, err) ((vk)->error = (err))

struct rd_buffer {
   struct { VkDeviceSize size; VkBufferUsageFlags usage; } vk;
   void *memory;
};
struct rd_draw {
   bool indexed;
   struct rd_buffer *indirect;
   VkDeviceSize indirect_offset;
};
struct rd_command_buffer {
   struct { int error; } vk;
   bool index_buffer;
   unsigned count;
   struct rd_draw draw;
};

static struct rd_draw *rd_record_draw(struct rd_command_buffer *command, bool ordinary)
{
   (void)ordinary;
   command->count++;
   return &command->draw;
}

#include "indirect_record_under_test.h"

int main(void)
{
   struct rd_buffer buffer = {
      .vk.size = 64, .vk.usage = VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT,
      .memory = &buffer,
   };
   struct rd_command_buffer command = {0};
   VkCommandBuffer handle = (VkCommandBuffer)(uintptr_t)&command;
   VkBuffer arguments = (VkBuffer)(uintptr_t)&buffer;

   rd_record_indirect(handle, arguments, 0, 0, 20, true);
   assert(!command.vk.error && !command.count);

   /* Empty indexed draws still validate the indirect range, not index state. */
   rd_record_indirect(handle, arguments, 2, 0, 20, true);
   assert(command.vk.error == VK_ERROR_UNKNOWN && !command.count);

   command.vk.error = 0;
   rd_record_indirect(handle, arguments, 0, 1, 20, true);
   assert(command.vk.error == VK_ERROR_UNKNOWN && !command.count);

   command.vk.error = 0;
   command.index_buffer = true;
   rd_record_indirect(handle, arguments, 4, 1, 20, true);
   assert(!command.vk.error && command.count == 1);
   assert(command.draw.indexed && command.draw.indirect == &buffer &&
          command.draw.indirect_offset == 4);

   command.vk.error = 0;
   command.count = 0;
   command.index_buffer = false;
   buffer.vk.size = (VkDeviceSize)(4097 * sizeof(VkDrawIndirectCommand));
   rd_record_indirect(handle, arguments, 0, 4097, sizeof(VkDrawIndirectCommand), false);
   assert(command.vk.error == VK_ERROR_UNKNOWN && !command.count);
   puts("INDIRECT_RECORD PASS: count limits, zero-count indexed draws and range checks");
   return 0;
}
