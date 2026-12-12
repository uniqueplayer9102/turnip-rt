/* SPDX-License-Identifier: MIT */
/* GPU-free transfer usage validation using the real recording bodies. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <vulkan/vulkan_core.h>

#define VK_FROM_HANDLE(type, name, handle) struct type *name = (struct type *)(uintptr_t)(handle)
#define rd_set_error(vk, err) ((vk)->error = (err), (vk)->record_result = (err))

enum rd_command_type { RD_CMD_COPY, RD_CMD_FILL, RD_CMD_UPDATE };
struct fd_bo { int unused; };
struct rd_memory {
   struct { VkDeviceSize size; } vk;
   struct fd_bo *bo;
};
struct rd_buffer {
   struct { VkDeviceSize size; VkBufferUsageFlags usage; } vk;
   struct rd_memory *memory;
   VkDeviceSize offset;
};
struct rd_transfer {
   struct rd_buffer *src, *dst;
   VkDeviceSize src_offset, dst_offset, size;
   uint32_t value;
   const void *data;
};
struct rd_command {
   enum rd_command_type type;
   struct rd_transfer transfer;
};
struct rd_allocation_pool { int alloc; };
struct rd_command_buffer {
   struct { int error; VkResult record_result; struct rd_allocation_pool *pool; } vk;
   unsigned count;
   struct rd_command commands[4];
};

static struct rd_command *rd_command_append(struct rd_command_buffer *command,
                                            enum rd_command_type type)
{
   assert(command->count < 4);
   struct rd_command *recorded = &command->commands[command->count++];
   *recorded = (struct rd_command) { .type = type };
   return recorded;
}

static uint8_t update_copy[64];
static void *vk_alloc(void *alloc, size_t size, unsigned alignment, unsigned scope)
{
   (void)alloc; (void)alignment; (void)scope;
   assert(size <= sizeof(update_copy));
   return update_copy;
}

#include "transfer_record_under_test.h"

static struct rd_allocation_pool pool;
static void reset(struct rd_command_buffer *command)
{
   memset(command, 0, sizeof(*command));
   command->vk.pool = &pool;
}

int main(void)
{
   struct fd_bo src_bo, dst_bo;
   struct rd_memory src_memory = { .vk = { .size = 64 }, .bo = &src_bo };
   struct rd_memory dst_memory = { .vk = { .size = 64 }, .bo = &dst_bo };
   struct rd_buffer src = { .vk = { .size = 64, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT },
                            .memory = &src_memory };
   struct rd_buffer dst = { .vk = { .size = 64, .usage = 0 }, .memory = &dst_memory };
   struct rd_command_buffer command;
   VkCommandBuffer handle = (VkCommandBuffer)(uintptr_t)&command;
   VkBufferCopy region = { .size = 16 };

   reset(&command);
   src.vk.usage = 0;
   rd_CmdCopyBuffer(handle, (VkBuffer)(uintptr_t)&src, (VkBuffer)(uintptr_t)&dst, 1, &region);
   assert(command.vk.error == VK_ERROR_UNKNOWN && !command.count);

   reset(&command);
   src.vk.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
   rd_CmdCopyBuffer(handle, (VkBuffer)(uintptr_t)&src, (VkBuffer)(uintptr_t)&dst, 1, &region);
   assert(command.vk.error == VK_ERROR_UNKNOWN && !command.count);

   reset(&command);
   dst.vk.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
   rd_CmdCopyBuffer(handle, (VkBuffer)(uintptr_t)&src, (VkBuffer)(uintptr_t)&dst, 1, &region);
   assert(!command.vk.error && command.count == 1 && command.commands[0].type == RD_CMD_COPY);
   assert(command.commands[0].transfer.src == &src && command.commands[0].transfer.dst == &dst);
   assert(command.commands[0].transfer.size == 16);

   reset(&command);
   region.size = 0;
   rd_CmdCopyBuffer(handle, (VkBuffer)(uintptr_t)&src, (VkBuffer)(uintptr_t)&dst, 1, &region);
   assert(!command.vk.error && !command.count);
   reset(&command);
   region.srcOffset = region.dstOffset = 64;
   rd_CmdCopyBuffer(handle, (VkBuffer)(uintptr_t)&src, (VkBuffer)(uintptr_t)&dst, 1, &region);
   assert(!command.vk.error && !command.count);
   reset(&command);
   dst.memory = NULL;
   rd_CmdCopyBuffer(handle, (VkBuffer)(uintptr_t)&src, (VkBuffer)(uintptr_t)&dst, 1, &region);
   assert(command.vk.error == VK_ERROR_UNKNOWN && !command.count);
   reset(&command);
   rd_CmdFillBuffer(handle, (VkBuffer)(uintptr_t)&dst, 0, 0, 0x89abcdef);
   assert(command.vk.error == VK_ERROR_UNKNOWN && !command.count);
   dst.memory = &dst_memory;
   reset(&command);
   dst_memory.bo = NULL;
   rd_CmdCopyBuffer(handle, (VkBuffer)(uintptr_t)&src, (VkBuffer)(uintptr_t)&dst, 1, &region);
   assert(command.vk.error == VK_ERROR_UNKNOWN && !command.count);
   reset(&command);
   rd_CmdFillBuffer(handle, (VkBuffer)(uintptr_t)&dst, 0, 0, 0x89abcdef);
   assert(command.vk.error == VK_ERROR_UNKNOWN && !command.count);
   dst_memory.bo = &dst_bo;
   reset(&command);
   src.memory = NULL;
   rd_CmdCopyBuffer(handle, (VkBuffer)(uintptr_t)&src, (VkBuffer)(uintptr_t)&dst, 1, &region);
   assert(command.vk.error == VK_ERROR_UNKNOWN && !command.count);
   src.memory = &src_memory;
   reset(&command);
   src_memory.bo = NULL;
   rd_CmdCopyBuffer(handle, (VkBuffer)(uintptr_t)&src, (VkBuffer)(uintptr_t)&dst, 1, &region);
   assert(command.vk.error == VK_ERROR_UNKNOWN && !command.count);
   src_memory.bo = &src_bo;
   region.srcOffset = region.dstOffset = 65;
   rd_CmdCopyBuffer(handle, (VkBuffer)(uintptr_t)&src, (VkBuffer)(uintptr_t)&dst, 1, &region);
   assert(command.vk.error == VK_ERROR_UNKNOWN && !command.count);
   region.srcOffset = region.dstOffset = 0;
   region.size = 16;

   VkBufferCopy regions[2] = { { .size = 0 }, { .size = 16 } };
   reset(&command);
   rd_CmdCopyBuffer(handle, (VkBuffer)(uintptr_t)&src, (VkBuffer)(uintptr_t)&dst, 2, regions);
   assert(!command.vk.error && command.count == 1);
   assert(command.commands[0].transfer.size == 16);
   reset(&command);
   rd_CmdCopyBuffer(handle, (VkBuffer)(uintptr_t)&src, (VkBuffer)(uintptr_t)&dst, 1, NULL);
   assert(command.vk.error == VK_ERROR_UNKNOWN && !command.count);

   VkCopyBufferInfo2 info = {
      .sType = VK_STRUCTURE_TYPE_COPY_BUFFER_INFO_2,
      .srcBuffer = (VkBuffer)(uintptr_t)&src,
      .dstBuffer = (VkBuffer)(uintptr_t)&dst,
      .regionCount = 1,
   };
   VkBufferCopy2 region2 = {
      .sType = VK_STRUCTURE_TYPE_BUFFER_COPY_2,
      .srcOffset = 0, .dstOffset = 0, .size = 16,
   };
   info.pRegions = &region2;
   reset(&command);
   dst.vk.usage = 0;
   rd_CmdCopyBuffer2(handle, &info);
   assert(command.vk.error == VK_ERROR_UNKNOWN && !command.count);
   reset(&command);
   dst.vk.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
   rd_CmdCopyBuffer2(handle, &info);
   assert(!command.vk.error && command.count == 1 && command.commands[0].type == RD_CMD_COPY);
   reset(&command);
   rd_CmdCopyBuffer2(handle, NULL);
   assert(command.vk.error == VK_ERROR_UNKNOWN && !command.count);
   info.pRegions = NULL;
   reset(&command);
   rd_CmdCopyBuffer2(handle, &info);
   assert(command.vk.error == VK_ERROR_UNKNOWN && !command.count);
   info.regionCount = 0;
   reset(&command);
   rd_CmdCopyBuffer2(handle, &info);
   assert(!command.vk.error && !command.count);
   info.regionCount = 1;
   info.pRegions = &region2;

   reset(&command);
   dst.vk.usage = 0;
   rd_CmdFillBuffer(handle, (VkBuffer)(uintptr_t)&dst, 0, 16, 0x12345678);
   assert(command.vk.error == VK_ERROR_UNKNOWN && !command.count);

   reset(&command);
   dst.vk.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
   rd_CmdFillBuffer(handle, (VkBuffer)(uintptr_t)&dst, 0, 16, 0x12345678);
   assert(!command.vk.error && command.count == 1 && command.commands[0].type == RD_CMD_FILL);
   assert(command.commands[0].transfer.value == 0x12345678);

   reset(&command);
   dst.vk.size = 62;
   rd_CmdFillBuffer(handle, (VkBuffer)(uintptr_t)&dst, 4, VK_WHOLE_SIZE, 0x89abcdef);
   assert(!command.vk.error && command.count == 1);
   assert(command.commands[0].transfer.size == 56 &&
          command.commands[0].transfer.dst_offset == 4);
   dst.vk.size = 64;

   reset(&command);
   rd_CmdFillBuffer(handle, (VkBuffer)(uintptr_t)&dst, 0, 0, 0x89abcdef);
   assert(!command.vk.error && !command.count);
   reset(&command);
   rd_CmdFillBuffer(handle, (VkBuffer)(uintptr_t)&dst, dst.vk.size, VK_WHOLE_SIZE, 0x89abcdef);
   assert(!command.vk.error && !command.count);

   const uint32_t values[4] = { 1, 2, 3, 4 };
   reset(&command);
   dst.vk.usage = 0;
   rd_CmdUpdateBuffer(handle, (VkBuffer)(uintptr_t)&dst, 0, sizeof(values), values);
   assert(command.vk.error == VK_ERROR_UNKNOWN && !command.count);

   reset(&command);
   dst.vk.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
   rd_CmdUpdateBuffer(handle, (VkBuffer)(uintptr_t)&dst, 0, sizeof(values), values);
   assert(!command.vk.error && command.count == 1 && command.commands[0].type == RD_CMD_UPDATE);
   assert(command.commands[0].transfer.data == update_copy);
   assert(!memcmp(update_copy, values, sizeof(values)));

   struct rd_transfer execution = { .src = &src, .dst = &dst, .size = 16 };
   dst.vk.usage = 0;
   assert(!rd_transfer_valid(RD_CMD_COPY, &execution));
   dst.vk.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
   src.vk.usage = 0;
   assert(!rd_transfer_valid(RD_CMD_COPY, &execution));
   src.vk.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
   assert(rd_transfer_valid(RD_CMD_COPY, &execution));
   struct rd_transfer fill = { .dst = &dst, .size = 16 };
   assert(rd_transfer_valid(RD_CMD_FILL, &fill));
   assert(!rd_transfer_valid(RD_CMD_UPDATE, &fill));
   fill.data = update_copy;
   dst.vk.size = dst_memory.vk.size = 65537;
   fill.size = 65537;
   assert(!rd_transfer_valid(RD_CMD_UPDATE, &fill));
   fill.size = 65536;
   assert(rd_transfer_valid(RD_CMD_UPDATE, &fill));
   dst.vk.size = dst_memory.vk.size = 64;
   execution.dst_offset = 1;
   assert(!rd_transfer_valid(RD_CMD_FILL, &execution));
   assert(rd_transfer_valid(RD_CMD_COPY, &execution));
   execution.data = update_copy;
   assert(!rd_transfer_valid(RD_CMD_UPDATE, &execution));
   execution.data = NULL;
   execution.dst_offset = 0;
   dst.offset = 32;
   dst_memory.vk.size = 96;
   assert(rd_transfer_valid(RD_CMD_COPY, &execution));
   dst.offset = 64;
   assert(!rd_transfer_valid(RD_CMD_COPY, &execution));
   dst.offset = 0;
   dst_memory.vk.size = 64;
   src.offset = 32;
   src_memory.vk.size = 96;
   assert(rd_transfer_valid(RD_CMD_COPY, &execution));
   src.offset = 64;
   assert(!rd_transfer_valid(RD_CMD_COPY, &execution));
   src.offset = 0;
   src_memory.vk.size = 64;
   dst.memory = NULL;
   assert(!rd_transfer_valid(RD_CMD_COPY, &execution));
   dst.memory = &dst_memory;
   dst_memory.bo = NULL;
   assert(!rd_transfer_valid(RD_CMD_COPY, &execution));
   dst_memory.bo = &dst_bo;
   src.memory = NULL;
   assert(!rd_transfer_valid(RD_CMD_COPY, &execution));
   src.memory = &src_memory;
   src_memory.bo = NULL;
   assert(!rd_transfer_valid(RD_CMD_COPY, &execution));
   src_memory.bo = &src_bo;
   puts("TRANSFER_RECORD PASS: transfer usage is required for copy, fill, and update");
   return 0;
}
